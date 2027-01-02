// SPDX-License-Identifier: GPL-3.0-or-later
// Verify FSE_CONTENT_MODIFIED delivery for iOS FileProvider folders.
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/lock.h"
#include "../../kernel/log.h"
#include "../../kernel/open_guard.h"

#include "syscalls.h"

using trap::Sys;

static int reuse = -1;
static int slot = -1, source = -1;
static const char* replacement = nullptr;
static int ftrunc_write_fd = -1;
static uint64_t ftrunc_write_payload = 0;
static int dup_close_src_fd = -1;
static thread_local int write_race_fd = -1;
static thread_local bool after_write;
static uint64_t write_race_path_guest = 0;
// Stop at the host boundary, with the guest slot still owned by the changer.
// The rival must not take the bitmap shortcut while the slot is in transition.
static thread_local int closing_fd = -1, replacing_fd = -1, exiting_fd = -1;
static uint64_t rival_payload;
static std::thread rival;
static std::atomic<bool> rival_started, rival_done;
static long long rival_result;

template<class F>
static void start_rival(F work) {
  rival_started = rival_done = false;
  rival = std::thread([work] {
    rival_started = true;
    work();
    rival_done = true;
  });
  while (!rival_started) sched_yield();
  // Give the old, unlocked path a chance to complete. Never wait indefinitely
  // here: the caller still owns the lock the rival needs.
  for (int i = 0; i < 20 && !rival_done; ++i) usleep(1000);
  expect("rival waits for the slot", rival_done, 0);
}

static void race_writer(int fd) {
  expect("changing slot stays visible to writers", trap::content_file_is_tracked(fd), 1);
  start_rival([fd] { rival_result = result(call(B_write, fd, rival_payload, 4)); });
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
  if (fd >= 0 && fd == closing_fd) {
    closing_fd = -1;
    race_writer(fd);
  }
  return __real_close(fd);
}

// Host dup2 has installed its result, but the parent still has the old
// metadata. A child needs to classify the descriptor it actually inherited.
static thread_local int fork_target = -1;
static bool fork_provider;
static void check_inheritance(int fd) {
  fork_target = -1;
  pid_t child = fork();
  if (!child) {
    shm::clear_tid_cache();
    shm::reset_after_fork();
    trap::reset_fd_slots_after_fork();
    trap::reset_sync_after_fork(false);
    if (trap::content_file_is_tracked(fd) != fork_provider) _exit(1);
    if (fork_provider && result(call(B_write, fd, rival_payload, 4)) != 4) _exit(2);
    _exit(call(B_close, fd).err ? 3 : 0);
  }
  int st = 0;
  if (child < 0) fatal("fork");
  while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
  expect("fork during dup2 inherits actual file type", WIFEXITED(st) && WEXITSTATUS(st) == 0, 1);
}

extern "C" int __real_dup2(int, int);
extern "C" int __wrap_dup2(int from, int to) {
  int rc = __real_dup2(from, to);
  if (rc >= 0 && to == fork_target) check_inheritance(to);
  if (rc >= 0 && to == replacing_fd) {
    replacing_fd = -1;
    race_writer(to);
  }
  return rc;
}

extern "C" int __real_dup3(int, int, int);
extern "C" int __wrap_dup3(int from, int to, int flags) {
  int rc = __real_dup3(from, to, flags);
  if (rc >= 0 && to == replacing_fd) {
    replacing_fd = -1;
    race_writer(to);
  }
  return rc;
}

extern "C" int __real_ftruncate(int, off_t);
extern "C" int __wrap_ftruncate(int fd, off_t length) {
  int rc = __real_ftruncate(fd, length);
  if (!rc && slot >= 0) {
    std::thread rival([&] {
      expect("pin is an O_PATH descriptor", (fcntl(slot, F_GETFL) & O_PATH) != 0, 1);
      expect("guest cannot replace event pin", call(B_dup2, source, slot).err, darwin::EBADF_);
      expect("guest cannot close event pin", call(B_close, slot).err, darwin::EBADF_);
    });
    rival.join();
  }
  if (!rc && ftrunc_write_fd >= 0 && fd == ftrunc_write_fd) {
    const int wfd = ftrunc_write_fd;
    ftrunc_write_fd = -1;
    expect("concurrent write during ftruncate", result(call(B_write, wfd, ftrunc_write_payload, 4)), 4);
  }
  if (!rc && reuse >= 0) expect("reuse descriptor", dup2(reuse, fd), fd);
  return rc;
}

extern "C" int __real_truncate(const char*, off_t);
extern "C" int __wrap_truncate(const char* path, off_t length) {
  int rc = __real_truncate(path, length);
  if (!rc && replacement) expect("replace path", rename(replacement, path), 0);
  return rc;
}

static thread_local bool drain_before_registration;
extern "C" void __real__ZN6idroid4trap19content_file_openedEibPKc(int, bool, const char*);
extern "C" void __wrap__ZN6idroid4trap19content_file_openedEibPKc(int fd, bool truncated, const char* path) {
  if (truncated && drain_before_registration) {
    drain_before_registration = false;
    trap::content_files_ending();
  }
  __real__ZN6idroid4trap19content_file_openedEibPKc(fd, truncated, path);
}

static thread_local int unguarded_fd = -1;
static thread_local int install_provider = -1;
extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* buf, size_t count) {
  if (fd >= 0 && fd == unguarded_fd) {
    unguarded_fd = -1;
    auto& lock = trap::fd_slot(fd);
    bool free = lock.try_lock();
    if (free) lock.unlock();
    expect("blocking I/O leaves the slot free", free, 1);
  }
  if (install_provider >= 0) {
    int from = install_provider;
    install_provider = -1;
    start_rival([fd, from] { rival_result = result(call(B_dup2, from, fd)); });
  }
  auto replace = [fd] {
    write_race_fd = -1;
    start_rival([fd] {
      Sys closed = call(B_close, fd);
      if (closed.err) rival_result = -closed.err;
      else rival_result = result(call(B_open, write_race_path_guest, darwin::O_CREAT_ | darwin::O_RDWR_, 0600));
    });
  };
  if (fd >= 0 && fd == write_race_fd && !after_write) replace();
  ssize_t rc = __real_write(fd, buf, count);
  if (rc > 0 && fd == write_race_fd && after_write) replace();
  if (rc > 0 && fd == exiting_fd) {
    exiting_fd = -1;
    start_rival([] { trap::content_files_ending(); });
  }
  return rc;
}

extern "C" int __real_dup(int);
extern "C" int __wrap_dup(int oldfd) {
  int newfd = __real_dup(oldfd);
  if (newfd >= 0 && dup_close_src_fd >= 0 && oldfd == dup_close_src_fd) {
    dup_close_src_fd = -1;
    expect("close source immediately after host dup", call(B_close, oldfd).err, 0);
  }
  return newfd;
}

struct ParsedEvent {
  int32_t type = -1;
  int32_t pid = 0;
  uint64_t ino = 0;
  std::string path;
};

// Parse one complete FSEvents record through FSE_ARG_DONE (0xb33f) and return
// the exact byte length consumed, or 0 if truncated/malformed.
static size_t parse_event(const uint8_t* p, size_t n, ParsedEvent* out) {
  if (n < 10) return 0;
  *out = {};
  int32_t type = 0, pid = 0;
  memcpy(&type, p, 4);
  memcpy(&pid, p + 4, 4);
  out->type = type & 0x0fff;
  out->pid = pid;
  size_t off = 8;
  while (off + 2 <= n) {
    uint16_t tag = 0;
    memcpy(&tag, p + off, 2);
    off += 2;
    if (tag == 0xb33f) return off;  // FSE_ARG_DONE
    if (off + 2 > n) return 0;
    uint16_t len = 0;
    memcpy(&len, p + off, 2);
    off += 2;
    if (off + len > n) return 0;
    if (tag == 0x0002 && len > 0) {  // FSE_ARG_STRING
      out->path.assign(reinterpret_cast<const char*>(p + off), strnlen(reinterpret_cast<const char*>(p + off), len));
    } else if (tag == 0x0007 && len == 8) {  // FSE_ARG_INO
      memcpy(&out->ino, p + off, 8);
    }
    off += len;
  }
  return 0;
}

static int send_and_recv_fd(int fd_to_send) {
  int sv[2]{-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
  char dummy = 'x';
  iovec iov{&dummy, 1};
  union {
    cmsghdr hdr;
    char buf[CMSG_SPACE(sizeof(int))];
  } ctrl{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctrl.buf;
  msg.msg_controllen = sizeof ctrl.buf;
  cmsghdr* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &fd_to_send, sizeof(int));
  if (sendmsg(sv[0], &msg, 0) != 1) {
    close(sv[0]);
    close(sv[1]);
    return -1;
  }
  // Exercise the guest copyout, including a fault in the final header
  // after the control data has been written and the descriptor allocated.
  uint64_t page = guest_pages(16384);
  struct Header {
    uint64_t name;
    uint32_t name_len;
    uint64_t iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  auto* h = reinterpret_cast<Header*>(page);
  auto* iov_out = reinterpret_cast<iovec*>(page + 128);
  *iov_out = {reinterpret_cast<void*>(page + 256), 1};
  *h = {0, 0, page + 128, 1, page + 512, 16, 0};
  uint64_t header = guest_pages(16384);
  memcpy(reinterpret_cast<void*>(header), h, sizeof *h);
  if (mprotect(reinterpret_cast<void*>(header), 16384, PROT_READ)) return -1;
  expect("fault on recvmsg header", call(B_recvmsg, sv[1], header).err, darwin::EFAULT_);
  int failed = -1;
  memcpy(&failed, reinterpret_cast<void*>(h->control + 12), sizeof failed);
  if (failed <= 0) return -1;
  int pipes[2];
  if (pipe(pipes)) return -1;
  expect("pipe reuses rolled back fd", pipes[0], failed);
  expect("pipe is not tracked", trap::content_file_is_tracked(failed), 0);
  close(pipes[0]);
  close(pipes[1]);

  if (sendmsg(sv[0], &msg, 0) != 1 || result(call(B_recvmsg, sv[1], page)) != 1) return -1;
  int got = -1;
  memcpy(&got, reinterpret_cast<void*>(h->control + 12), sizeof got);
  expect("successful recvmsg tracked", trap::content_file_is_tracked(got), 1);
  close(sv[0]);
  close(sv[1]);
  return got;
}

int main() {
  start("contenteventtest");
  darwin::g_ios_documents = true;
  trap::init_ino_cache();
  fsevents::init();

  std::string root = path::root();
  auto mk = [&](const char* rel) {
    if (mkdir((root + rel).c_str(), 0700) && errno != EEXIST) fatal("mkdir %s", rel);
  };
  mk("/private");
  mk("/private/var");
  mk("/private/var/tmp");
  mk("/private/var/mobile");
  mk("/private/var/mobile/Library");
  mk("/private/var/mobile/Library/CloudStorage");
  mk("/private/var/mobile/Library/Mobile Documents");

  const uint64_t buf = guest_pages(8192);
  auto put = [&](size_t off, const char* s) { return put_text(buf + off, s); };
  const uint64_t payload = put(1024, "abcd");

  // Open/receive provider files BEFORE any watcher attaches.
  const std::string pre_host = root + "/private/var/mobile/Library/CloudStorage/pre";
  int pre_fd = open(pre_host.c_str(), O_CREAT | O_RDWR, 0600);
  if (pre_fd < 0 || write(pre_fd, "hello", 5) != 5) return 1;

  const char* early_guest = "/private/var/mobile/Library/CloudStorage/early";
  Sys early_open = call(B_open, put(0, early_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
  expect("open before watcher clone", early_open.err, 0);

  const char* recv_guest = "/private/var/mobile/Library/CloudStorage/recv";
  int recv_src = open((root + recv_guest).c_str(), O_CREAT | O_RDWR, 0600);
  if (recv_src < 0) return 1;
  int recv_fd = send_and_recv_fd(recv_src);
  close(recv_src);
  if (recv_fd < 0) return 1;

  int error = 0;
  int8_t mask[fsevents::kTypes]{};
  mask[fsevents::kContentModified] = 1;
  int watcher = fsevents::clone(mask, sizeof mask, 16, &error);
  if (watcher < 0) return 1;

  auto pending = [&] {
    pollfd p{watcher, POLLIN, 0};
    return poll(&p, 1, 0);
  };
  auto read_events = [&](std::vector<ParsedEvent>* out) -> bool {
    out->clear();
    if (pending() <= 0) return false;
    Sys r = call(B_read, watcher, buf + 4096, 4096);
    if (r.err || r.v0 == 0) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(buf + 4096);
    size_t pos = 0;
    while (pos < r.v0) {
      ParsedEvent ev{};
      size_t used = parse_event(p + pos, r.v0 - pos, &ev);
      if (!used) return false;
      out->push_back(ev);
      pos += used;
    }
    return !out->empty();
  };
  auto next_single_event = [&](ParsedEvent* out) -> bool {
    std::vector<ParsedEvent> evs;
    if (!read_events(&evs) || evs.size() != 1) return false;
    *out = evs[0];
    return pending() == 0;
  };

  // 0. Files opened or received BEFORE watcher clone emit when written & closed after clone.
  {
    expect("write pre-watcher B_open fd", result(call(B_write, early_open.v0, payload, 4)), 4);
    expect("close pre-watcher B_open fd", call(B_close, early_open.v0).err, 0);
    ParsedEvent ev{};
    expect("pre-watcher open write+close emits single event", next_single_event(&ev), 1);
    expect("pre-watcher open type", ev.type, fsevents::kContentModified);
    expect("pre-watcher open path", ev.path == early_guest, 1);

    expect("write pre-watcher received fd", result(call(B_write, recv_fd, payload, 4)), 4);
    expect("close pre-watcher received fd", call(B_close, recv_fd).err, 0);
    ev = {};
    expect("pre-watcher received write+close emits single event", next_single_event(&ev), 1);
    expect("pre-watcher received type", ev.type, fsevents::kContentModified);
    expect("pre-watcher received path", ev.path == recv_guest, 1);
  }

  // 1. Write + close under CloudStorage and Mobile Documents.
  const char* cs_guest = "/private/var/mobile/Library/CloudStorage/a";
  const char* md_guest = "/private/var/mobile/Library/Mobile Documents/doc";
  const char* out_guest = "/private/var/tmp/plain";

  for (const char* gp : {cs_guest, md_guest}) {
    Sys of = call(B_open, put(0, gp), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open provider file rw", of.err, 0);
    expect("write provider file", result(call(B_write, of.v0, payload, 4)), 4);
    expect("silent before close", pending(), 0);
    expect("close provider file", call(B_close, of.v0).err, 0);
    ParsedEvent ev{};
    expect("content modified delivered on close", next_single_event(&ev), 1);
    expect("event type is FSE_CONTENT_MODIFIED", ev.type, fsevents::kContentModified);
    expect("event path matches", ev.path == gp, 1);
    struct stat st{};
    expect("stat target", lstat((root + gp).c_str(), &st), 0);
    expect("event inode matches", ev.ino, st.st_ino);
  }

  // 2. Silence guarantees: outside provider dir, O_RDONLY, O_RDWR without writes, 0-byte write.
  {
    Sys of = call(B_open, put(0, out_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open outside dir", of.err, 0);
    expect("write outside dir", result(call(B_write, of.v0, payload, 4)), 4);
    expect("close outside dir", call(B_close, of.v0).err, 0);
    expect("outside dir stays silent", pending(), 0);

    Sys ro = call(B_open, put(0, cs_guest), darwin::O_RDONLY_, 0);
    expect("open provider ro", ro.err, 0);
    expect("close provider ro", call(B_close, ro.v0).err, 0);
    expect("ro open stays silent", pending(), 0);

    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open provider rw no-write", rw.err, 0);
    expect("zero-byte write", result(call(B_write, rw.v0, payload, 0)), 0);
    expect("close provider rw no-write", call(B_close, rw.v0).err, 0);
    expect("unwritten rw open stays silent", pending(), 0);
  }

  // 3. pwrite, writev, pwritev, O_TRUNC on existing file.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for pwrite", rw.err, 0);
    expect("pwrite", result(call(B_pwrite, rw.v0, payload, 4, 0)), 4);
    expect("close pwrite", call(B_close, rw.v0).err, 0);
    ParsedEvent ev{};
    expect("pwrite emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    iovec vec[2]{{reinterpret_cast<void*>(payload), 2}, {reinterpret_cast<void*>(payload + 2), 2}};
    memcpy(reinterpret_cast<void*>(buf + 2048), vec, sizeof vec);
    Sys wv = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for writev", wv.err, 0);
    expect("writev", result(call(B_writev, wv.v0, buf + 2048, 2)), 4);
    expect("close writev", call(B_close, wv.v0).err, 0);
    ev = {};
    expect("writev emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    Sys pwv = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for pwritev", pwv.err, 0);
    expect("pwritev", result(call(B_pwritev, pwv.v0, buf + 2048, 2, 0)), 4);
    expect("close pwritev", call(B_close, pwv.v0).err, 0);
    ev = {};
    expect("pwritev emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    Sys tr = call(B_open, put(0, cs_guest), darwin::O_WRONLY_ | darwin::O_TRUNC_, 0);
    expect("open O_TRUNC", tr.err, 0);
    expect("close O_TRUNC", call(B_close, tr.v0).err, 0);
    ev = {};
    expect("O_TRUNC existing emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 4. Race close+reopen both immediately before and immediately after host write:
  // fd_slot(fd) holds the close until write+mark_dirty finish, so edited race1 emits
  // and untouched replacement race2 reopened on the same fd stays silent.
  for (bool after : {false, true}) {
    after_write = after;
    const char* r1_guest = "/private/var/mobile/Library/CloudStorage/race1";
    const char* r2_guest = "/private/var/mobile/Library/CloudStorage/race2";
    Sys f1 = call(B_open, put(0, r1_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open race1", f1.err, 0);
    write_race_path_guest = put(512, r2_guest);
    write_race_fd = static_cast<int>(f1.v0);
    expect("write serialized with rival close+reopen", result(call(B_write, f1.v0, payload, 4)), 4);
    if (!rival.joinable()) return 1;
    rival.join();
    const int rep_fd = static_cast<int>(rival_result);
    expect("replacement reused exact fd", rep_fd, static_cast<int>(f1.v0));
    ParsedEvent ev{};
    expect("original edited file emitted despite race", next_single_event(&ev), 1);
    expect("race event type", ev.type, fsevents::kContentModified);
    expect("race event path is race1", ev.path == r1_guest, 1);
    struct stat st1{};
    expect("stat race1", lstat((root + r1_guest).c_str(), &st1), 0);
    expect("race event inode matches race1", ev.ino, st1.st_ino);
    expect("close untouched replacement", call(B_close, rep_fd).err, 0);
    expect("untouched replacement stays silent", pending(), 0);
  }

  // The reverse ordering: close has started, or dup has installed a
  // provider over an untracked file but has not returned to the guest.
  {
    rival_payload = payload;
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_);
    expect("open for close first", rw.err, 0);
    closing_fd = rw.v0;
    expect("close first", call(B_close, rw.v0).err, 0);
    if (!rival.joinable()) return 1;
    rival.join();
    expect("writer sees closed descriptor", rival_result, -darwin::EBADF_);
    expect("no event on clean close", pending(), 0);

    for (int op : {B_dup2, B_dup3}) {
      Sys src = call(B_open, put(0, cs_guest), darwin::O_RDWR_);
      Sys dst = call(B_open, put(0, "/private/var/tmp/dst"), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
      if (src.err || dst.err) return 1;
      expect("failed replacement over ordinary file", call(op, -1, dst.v0, darwin::O_CLOEXEC_).err, darwin::EBADF_);
      expect("ordinary file remains untracked", trap::content_file_is_tracked(dst.v0), 0);
      replacing_fd = dst.v0;
      expect("replace first", call(op, src.v0, dst.v0, darwin::O_CLOEXEC_).err, 0);
      if (!rival.joinable()) return 1;
      rival.join();
      expect("writer edits replacement", rival_result, 4);
      expect("close new destination", call(B_close, dst.v0).err, 0);
      expect("close unedited source", call(B_close, src.v0).err, 0);
      ParsedEvent ev{};
      expect("one event for replaced destination", next_single_event(&ev) && ev.path == cs_guest, 1);
    }
  }

  // Write started on an ordinary file, just before a provider replaces it.
  {
    Sys src = call(B_open, put(0, cs_guest), darwin::O_RDWR_);
    Sys dst = call(B_open, put(0, out_guest), darwin::O_RDWR_ | darwin::O_TRUNC_);
    if (src.err || dst.err) return 1;
    install_provider = src.v0;
    expect("write to ordinary file", result(call(B_write, dst.v0, payload, 4)), 4);
    if (!rival.joinable()) return 1;
    rival.join();
    expect("provider installed after ordinary write", rival_result, dst.v0);
    struct stat written{};
    expect("stat original destination", stat((root + out_guest).c_str(), &written), 0);
    expect("ordinary file received the bytes", written.st_size, 4);
    expect("untouched provider close", call(B_close, dst.v0).err, 0);
    expect("untouched provider silent", pending(), 0);

    int pipes[2];
    if (pipe(pipes)) return 1;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) return 1;
    for (int fd : {pipes[1], sockets[1]}) {
      unguarded_fd = fd;
      expect("write to pipe or socket", result(call(B_write, fd, payload, 4)), 4);
      expect("nonregular write hook fired", unguarded_fd, -1);
    }
    close(sockets[0]);
    close(sockets[1]);
    fork_provider = true;
    fork_target = pipes[1];
    expect("fork while replacing pipe", call(B_dup2, src.v0, pipes[1]).err, 0);
    expect("fork on provider fired", fork_target, -1);
    ParsedEvent ev{};
    expect("child write notified", next_single_event(&ev) && ev.path == cs_guest, 1);
    fork_provider = false;
    fork_target = pipes[1];
    expect("fork while replacing provider", call(B_dup2, pipes[0], pipes[1]).err, 0);
    expect("fork on pipe fired", fork_target, -1);
    call(B_close, pipes[0]);
    call(B_close, pipes[1]);
    call(B_close, src.v0);
    expect("child pipe silent", pending(), 0);
  }

  // An existing file has been truncated but its open has yet to register
  // when exit collects this descriptor's bitmap word.
  {
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
      shm::clear_tid_cache();
      shm::reset_after_fork();
      trap::reset_sync_after_fork(false);
      drain_before_registration = true;
      Sys fd = call(B_open, put(0, cs_guest), darwin::O_RDWR_ | darwin::O_TRUNC_);
      if (fd.err || drain_before_registration) _exit(1);
      _exit(0);
    }
    int st = 0;
    while (waitpid(child, &st, 0) < 0 && errno == EINTR) {}
    expect("late truncating open succeeded", WIFEXITED(st) && WEXITSTATUS(st) == 0, 1);
    ParsedEvent ev{};
    expect("late truncation delivered once", next_single_event(&ev) && ev.path == cs_guest, 1);
  }

  // 5. Unlinked file and replaced file do not emit false events on close.
  {
    const char* gone_guest = "/private/var/mobile/Library/CloudStorage/gone";
    Sys rw = call(B_open, put(0, gone_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open gone", rw.err, 0);
    expect("write gone", result(call(B_write, rw.v0, payload, 4)), 4);
    expect("unlink gone", unlink((root + gone_guest).c_str()), 0);
    expect("close gone", call(B_close, rw.v0).err, 0);
    expect("unlinked file stays silent", pending(), 0);

    const char* rep_guest = "/private/var/mobile/Library/CloudStorage/rep";
    const char* alt_guest = "/private/var/mobile/Library/CloudStorage/alt";
    Sys r1 = call(B_open, put(0, rep_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open rep", r1.err, 0);
    expect("write rep", result(call(B_write, r1.v0, payload, 4)), 4);
    int afd = open((root + alt_guest).c_str(), O_CREAT | O_RDWR, 0600);
    if (afd < 0) return 1;
    close(afd);
    expect("rename alt over rep", rename((root + alt_guest).c_str(), (root + rep_guest).c_str()), 0);
    expect("close replaced rep", call(B_close, r1.v0).err, 0);
    expect("replaced file stays silent", pending(), 0);
  }

  // 6. dup (including source closed immediately after host dup), dup2, and failed dup2.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for dup", rw.err, 0);
    Sys cp = call(B_dup, rw.v0);
    expect("dup", cp.err, 0);
    expect("write dup", result(call(B_write, cp.v0, payload, 4)), 4);
    expect("close original silent", call(B_close, rw.v0).err, 0);
    expect("closing unwritten original silent", pending(), 0);
    expect("close written dup", call(B_close, cp.v0).err, 0);
    ParsedEvent ev{};
    expect("closing written dup emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Source closed immediately after host dup() returns before content_file_duplicated runs.
    Sys rw_src = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for dup-close-src", rw_src.err, 0);
    dup_close_src_fd = static_cast<int>(rw_src.v0);
    Sys cp_live = call(B_dup, rw_src.v0);
    expect("dup with immediate source close", cp_live.err, 0);
    expect("dup-close-src hook fired", dup_close_src_fd, -1);
    expect("write dup after source closed", result(call(B_write, cp_live.v0, payload, 4)), 4);
    expect("close dup after source closed", call(B_close, cp_live.v0).err, 0);
    ev = {};
    expect("dup with closed source still emits", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Failed dup2(closed_fd, dirty_fd) must preserve destination tracking and pending dirty state.
    Sys rw_bad = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for failed dup2", rw_bad.err, 0);
    expect("write before failed dup2", result(call(B_write, rw_bad.v0, payload, 4)), 4);
    Sys bad_src = call(B_open, put(0, out_guest), darwin::O_RDONLY_, 0);
    expect("open temp src", bad_src.err, 0);
    const int closed_src = static_cast<int>(bad_src.v0);
    expect("close temp src", call(B_close, closed_src).err, 0);
    expect("dup2 from closed src fails EBADF", call(B_dup2, closed_src, rw_bad.v0).err, darwin::EBADF_);
    expect("failed dup2 emits nothing", pending(), 0);
    expect("write after failed dup2", result(call(B_write, rw_bad.v0, payload, 4)), 4);
    expect("close after failed dup2", call(B_close, rw_bad.v0).err, 0);
    ev = {};
    expect("close after failed dup2 emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Succeeding dup2 over dirty slot emits once and transfers non-tracked source.
    Sys rw2 = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for dup2", rw2.err, 0);
    expect("write before dup2", result(call(B_write, rw2.v0, payload, 4)), 4);
    Sys other = call(B_open, put(0, out_guest), darwin::O_RDONLY_, 0);
    expect("open other", other.err, 0);
    expect("dup2 over dirty slot", call(B_dup2, other.v0, rw2.v0).err, 0);
    ev = {};
    expect("dup2 over dirty slot emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
    call(B_close, rw2.v0);
    call(B_close, other.v0);
    expect("no extra event after dup2 close", pending(), 0);
  }

  // 7. openbyid_np with O_SYMLINK | O_RDWR on a regular provider file.
  {
    const char* sym_guest = "/private/var/mobile/Library/CloudStorage/byid";
    Sys mkf = call(B_open, put(0, sym_guest), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("create byid file", mkf.err, 0);
    expect("close byid creator", call(B_close, mkf.v0).err, 0);
    struct stat st{};
    expect("stat byid", lstat((root + sym_guest).c_str(), &st), 0);
    const int32_t fsid[2]{trap::volume_dev((root + sym_guest).c_str()), 0};
    const uint64_t objid = st.st_ino;
    memcpy(reinterpret_cast<void*>(buf + 256), fsid, sizeof fsid);
    memcpy(reinterpret_cast<void*>(buf + 272), &objid, sizeof objid);
    Sys byid = call(B_openbyid_np, buf + 256, buf + 272, darwin::O_SYMLINK_ | darwin::O_RDWR_);
    expect("openbyid_np O_SYMLINK|O_RDWR", byid.err, 0);
    expect("write openbyid_np fd", result(call(B_write, byid.v0, payload, 4)), 4);
    expect("close openbyid_np fd", call(B_close, byid.v0).err, 0);
    ParsedEvent ev{};
    expect("openbyid_np O_SYMLINK|O_RDWR emits single event", next_single_event(&ev), 1);
    expect("openbyid_np event type", ev.type, fsevents::kContentModified);
    expect("openbyid_np event path", ev.path == sym_guest, 1);
  }

  // 8. MAP_SHARED | PROT_WRITE marks fd dirty inside map_file's fd_slot guard.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for mmap", rw.err, 0);
    Sys m = call(B_mmap, 0, 4096, PROT_READ | PROT_WRITE, darwin::MAP_SHARED_, rw.v0, 0);
    expect("mmap shared rw", m.err, 0);
    expect("munmap", call(B_munmap, m.v0, 4096).err, 0);
    expect("close mmap fd", call(B_close, rw.v0).err, 0);
    ParsedEvent ev{};
    expect("shared writable mmap emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 9. truncate & ftruncate: immediate delivery, newer-write preservation, full-fd-table preservation, race protection.
  {
    expect("ftruncate pre-opened fd", call(B_ftruncate, pre_fd, 2).err, 0);
    ParsedEvent ev{};
    expect("ftruncate emits immediately", next_single_event(&ev), 1);
    expect("ftruncate event type", ev.type, fsevents::kContentModified);
    expect("ftruncate event path", ev.path == "/private/var/mobile/Library/CloudStorage/pre", 1);
    expect("close pre-opened fd silent", call(B_close, pre_fd).err, 0);
    expect("no duplicate on close after ftruncate", pending(), 0);

    // Newer write completing during ftruncate must NOT be cleared by ftruncate's clear_dirty.
    Sys fnewer = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for ftruncate+newer write", fnewer.err, 0);
    ftrunc_write_payload = payload;
    ftrunc_write_fd = static_cast<int>(fnewer.v0);
    expect("ftruncate with concurrent newer write", call(B_ftruncate, fnewer.v0, 2).err, 0);
    expect("ftruncate concurrent write hook fired", ftrunc_write_fd, -1);
    ev = {};
    expect("ftruncate emits its own event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
    expect("close after newer write", call(B_close, fnewer.v0).err, 0);
    ev = {};
    expect("newer write survived ftruncate clear and emitted on close",
           next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Full descriptor table during ftruncate: hold_file fails, so pending write must survive until close.
    Sys ffull = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for full-table ftruncate", ffull.err, 0);
    expect("write before full-table ftruncate", result(call(B_write, ffull.v0, payload, 4)), 4);
    rlimit saved_rl{};
    expect("getrlimit NOFILE", getrlimit(RLIMIT_NOFILE, &saved_rl), 0);
    std::vector<int> fillers;
    rlimit tight = saved_rl;
    const rlim_t cap = std::max<rlim_t>(static_cast<rlim_t>(ffull.v0) + 16, 64);
    if (cap < tight.rlim_cur) {
      tight.rlim_cur = cap;
      expect("lower RLIMIT_NOFILE", setrlimit(RLIMIT_NOFILE, &tight), 0);
    }
    for (;;) {
      int d = dup(0);
      if (d < 0) break;
      fillers.push_back(d);
    }
    expect("ftruncate succeeds with full fd table", call(B_ftruncate, ffull.v0, 2).err, 0);
    expect("ftruncate with full table did not emit", pending(), 0);
    for (int d : fillers) close(d);
    expect("restore RLIMIT_NOFILE", setrlimit(RLIMIT_NOFILE, &saved_rl), 0);
    expect("close after full-table ftruncate", call(B_close, ffull.v0).err, 0);
    ev = {};
    expect("preserved dirty bit emits on close", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    const std::string b_host = root + "/private/var/mobile/Library/CloudStorage/b";
    int bfd = open(b_host.c_str(), O_CREAT | O_RDWR, 0600);
    if (bfd < 0 || write(bfd, "1234", 4) != 4) return 1;

    // Concurrent dup2 during ftruncate suppresses event.
    int tfd = open((root + cs_guest).c_str(), O_RDWR);
    if (tfd < 0) return 1;
    reuse = bfd;
    expect("ftruncate with dup2 race", call(B_ftruncate, tfd, 1).err, 0);
    reuse = -1;
    expect("no false ftruncate event after dup2", pending(), 0);
    close(tfd);

    // Concurrent rename during truncate suppresses event.
    replacement = b_host.c_str();
    expect("truncate with rename race", call(B_truncate, put(0, cs_guest), 1).err, 0);
    replacement = nullptr;
    expect("no false truncate event after rename", pending(), 0);

    // Plain truncate succeeds and emits.
    expect("truncate replacement", call(B_truncate, put(0, cs_guest), 0).err, 0);
    ev = {};
    expect("truncate emits immediately", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Outside provider dir truncate stays silent.
    expect("truncate outside dir", call(B_truncate, put(0, out_guest), 0).err, 0);
    expect("truncate outside dir silent", pending(), 0);
    close(bfd);
  }

  // 10. fork child does not duplicate parent's dirty bit, emits its own writes, and delivers on process exit.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open before fork", rw.err, 0);
    expect("parent write before fork", result(call(B_write, rw.v0, payload, 4)), 4);
    pid_t c1 = fork();
    if (c1 < 0) return 1;
    if (!c1) {
      shm::clear_tid_cache();
      shm::reset_after_fork();
      trap::reset_sync_after_fork(false);
      call(B_close, rw.v0);
      _exit(0);
    }
    int st = 0;
    while (waitpid(c1, &st, 0) < 0 && errno == EINTR) {}
    expect("child1 exited 0", WIFEXITED(st) && WEXITSTATUS(st) == 0, 1);
    expect("child1 closing inherited dirty fd is silent", pending(), 0);

    pid_t c2 = fork();
    if (c2 < 0) return 1;
    if (!c2) {
      shm::clear_tid_cache();
      shm::reset_after_fork();
      trap::reset_sync_after_fork(false);
      g_failures = 0;
      exiting_fd = rw.v0;
      if (result(call(B_write, rw.v0, payload, 4)) != 4 || !rival.joinable()) _exit(1);
      rival.join();
      if (call(B_write, rw.v0, payload, 4).err != darwin::EBADF_) _exit(2);
      if (!call(B_mmap, 0, 4096, PROT_READ | PROT_WRITE, darwin::MAP_SHARED_, rw.v0, 0).err) _exit(4);
      trap::content_files_ending();
      if (g_failures) _exit(3);
      _exit(0);
    }
    while (waitpid(c2, &st, 0) < 0 && errno == EINTR) {}
    expect("child2 exited 0", WIFEXITED(st) && WEXITSTATUS(st) == 0, 1);
    ParsedEvent ev{};
    expect("child2 exit delivery emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
    expect("parent close emits", call(B_close, rw.v0).err, 0);
    ev = {};
    expect("parent close emits single event", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 11. Pre-chroot descriptor still resolves and guards its ftruncate pin.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open pre-chroot", rw.err, 0);
    const std::string a_host = root + cs_guest;
    expect("chroot into CloudStorage", call(B_chroot, put(0, "/private/var/mobile/Library/CloudStorage")).err, 0);
    source = open(a_host.c_str(), O_RDONLY);
    slot = open(a_host.c_str(), O_PATH);
    if (source < 0 || slot < 0) return 1;
    close(slot);
    expect("ftruncate pre-chroot fd", call(B_ftruncate, rw.v0, 2).err, 0);
    expect("event pin closed", fcntl(slot, F_GETFD), -1);
    expect("no pending pin", trap::g_pending_opens.empty(), 1);
    ParsedEvent ev{};
    expect("pre-chroot ftruncate delivered", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
    expect("write pre-chroot fd", result(call(B_write, rw.v0, payload, 4)), 4);
    expect("close pre-chroot fd", call(B_close, rw.v0).err, 0);
    ev = {};
    expect("pre-chroot close delivered", next_single_event(&ev) && ev.type == fsevents::kContentModified, 1);
    close(source);
  }

  // 12. g_ios_documents=false disables content modified events.
  darwin::g_ios_documents = false;
  expect("truncate with g_ios_documents=false", call(B_truncate, put(0, "/a"), 0).err, 0);
  expect("g_ios_documents=false silent", pending(), 0);

  close(watcher);
  return finish();
}
