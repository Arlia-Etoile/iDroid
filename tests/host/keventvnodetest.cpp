// SPDX-License-Identifier: GPL-3.0-or-later
// EVFILT_VNODE on a real file: which NOTE_* a change of it is told as. A change of the mode or
// of an extended attribute is no new link (SQLite gives a database up at NOTE_LINK).
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../../kernel/kevent.cpp"

namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
ThreadHost* current_thread() { return nullptr; }
namespace commpage { uint64_t absolute_time() { return 0; } }
namespace darwin { int err(int e) { return e; } }
namespace trap {
bool icmp_poll_err_is_readable(int) { return false; }
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!n) return true;
  if (!src) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!n) return true;
  if (!dst) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}
namespace proc {
int32_t self_pid() { return 1; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
// The process watcher's batched reads and EVFILT_PROC subscriptions (it never runs here).
bool watch_proc(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void unwatch_proc(int32_t) {}
void event_states(EventState*, int) {}
void signal_posts_all(int32_t, uint32_t (&out)[32]) {
  for (auto& n : out) n = 0;
}
}
namespace threads {
void workloop_request(uint64_t, int32_t) {}
void kevent_request(bool) {}
}
namespace ipc {
void set_ready_batch_hook(ReadyBatchHook) {}
uint64_t ready_hook_key(uint32_t) { return 0; }
uint64_t set_ready_hook(uint32_t, ReadyHook, uint64_t) { return 0; }
void clear_ready_hook(uint32_t, uint64_t) {}
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*, uint64_t) {
  std::abort();
}

bool peek(uint32_t, uint32_t*, uint32_t*, uint64_t) { return false; }
}  // namespace ipc

namespace kevent {
// What SQLite asks for.
constexpr uint32_t kDatabase = NOTE_DELETE | NOTE_LINK | NOTE_RENAME | NOTE_REVOKE;

struct Watch {
  std::string path;
  int fd, kq;

  explicit Watch(uint32_t fflags) {
    const char* tmp = getenv("TMPDIR");
    path = std::string(tmp && *tmp ? tmp : access("/data/local/tmp", W_OK) ? "/tmp" : "/data/local/tmp") +
           "/keventvnode-XXXXXX";
    fd = mkostemp(path.data(), O_CLOEXEC);
    if (fd < 0) { perror("mkostemp"); exit(1); }
    KevHold hold;
    kq = workq_kq();
    if (change(fflags)) { puts("cannot watch"); exit(1); }
  }
  ~Watch() {
    KevHold hold;
    while (g_kqs[kq].knote_head) drop(g_kqs[kq].knote_head - 1);
    close(fd);
    unlink(path.c_str());
    unlink((path + ".2").c_str());
  }
  int change(uint32_t fflags) {
    Kev c{};
    c.ident = static_cast<uint64_t>(fd);
    c.filter = EVFILT_VNODE;
    c.flags = EV_ADD | EV_CLEAR;
    c.fflags = fflags;
    return apply(kq, c);
  }
  // inotify queues its event before the call that caused it returns: no wait is needed.
  uint32_t notes() {
    KevHold hold;
    drain_vnode_events();
    Kev event{};
    return collect(kq, &event, 1, nullptr, 0, false) == 1 ? event.fflags : 0;
  }
};

bool check(const char* what, uint32_t got, uint32_t want) {
  printf("%s: %#x%s\n", what, got, got == want ? "" : " FAIL");
  if (got != want) printf("  want %#x\n", want);
  return got == want;
}

bool test_vnode() {
  bool ok = true;
  // The watches hang on it. The helper thread that waits there is not started: notes() reads.
  g_epoll = epoll_create1(EPOLL_CLOEXEC);
  {
    Watch w(kDatabase);
    ok &= check("chmod", (chmod(w.path.c_str(), 0640), w.notes()), 0);
    ok &= check("times", (futimens(w.fd, nullptr), w.notes()), 0);
    if (!fsetxattr(w.fd, "user.idroid.owner", "12345678", 8, 0))
      ok &= check("owner", w.notes(), 0);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {  // Android refuses an app this
      ok &= check("link", w.notes(), NOTE_LINK);
      ok &= check("chmod of two links", (chmod(w.path.c_str(), 0600), w.notes()), 0);
      ok &= check("one link less", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_LINK);
    }
    ok &= check("rename", (rename(w.path.c_str(), (w.path + ".2").c_str()), w.notes()), NOTE_RENAME);
    ok &= check("remove", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_DELETE | NOTE_LINK);
  }
  {
    Watch w(NOTE_ATTRIB | NOTE_LINK);
    ok &= check("chmod, attributes asked for", (chmod(w.path.c_str(), 0640), w.notes()), NOTE_ATTRIB);
  }
  {
    Watch w(NOTE_DELETE);
    ok &= check("chmod, removal asked for", (chmod(w.path.c_str(), 0640), w.notes()), 0);
    ok &= check("removal alone", (unlink(w.path.c_str()), w.notes()), NOTE_DELETE);
  }
  {
    Watch w(NOTE_RENAME);
    chmod(w.path.c_str(), 0640);
    { KevHold hold; w.change(kDatabase); }
    ok &= check("other notes asked for later", (chmod(w.path.c_str(), 0600), w.notes()), 0);
  }
  {
    Watch w(NOTE_RENAME);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {
      { KevHold hold; w.change(kDatabase); }
      ok &= check("chmod, linked before links were asked for", (chmod(w.path.c_str(), 0600), w.notes()), 0);
      ok &= check("that link removed", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_LINK);
    }
  }
  {
    Watch w(NOTE_LINK);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {  // its event is still queued
      { KevHold hold; w.change(kDatabase); }
      ok &= check("linked just before a change of the watch", w.notes(), NOTE_LINK);
    }
  }
  return ok;
}
}  // namespace kevent
}  // namespace idroid

int main() {
  alarm(20);
  if (!idroid::kevent::test_vnode()) return 1;
  puts("keventvnodetest: all ok");
  return 0;
}
