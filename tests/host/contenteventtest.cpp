// SPDX-License-Identifier: GPL-3.0-or-later
// Verify FSE_CONTENT_MODIFIED delivery for iOS FileProvider folders.
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstring>
#include <string>
#include <thread>

#include "../../kernel/log.h"
#include "../../kernel/open_guard.h"

#include "syscalls.h"

using trap::Sys;

static int reuse = -1;
static int slot = -1, source = -1;
static const char* replacement = nullptr;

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
  if (!rc && reuse >= 0) expect("reuse descriptor", dup2(reuse, fd), fd);
  return rc;
}

extern "C" int __real_truncate(const char*, off_t);
extern "C" int __wrap_truncate(const char* path, off_t length) {
  int rc = __real_truncate(path, length);
  if (!rc && replacement) expect("replace path", rename(replacement, path), 0);
  return rc;
}

struct ParsedEvent {
  int32_t type = -1;
  int32_t pid = 0;
  uint64_t ino = 0;
  std::string path;
};

static bool parse_event(const uint8_t* p, size_t n, ParsedEvent* out) {
  if (n < 12) return false;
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
    if (tag == 0x000b) return true;  // FSE_ARG_DONE
    if (off + 2 > n) return false;
    uint16_t len = 0;
    memcpy(&len, p + off, 2);
    off += 2;
    if (off + len > n) return false;
    if (tag == 0x0002 && len > 0) {  // FSE_ARG_STRING
      out->path.assign(reinterpret_cast<const char*>(p + off), strnlen(reinterpret_cast<const char*>(p + off), len));
    } else if (tag == 0x0007 && len == 8) {  // FSE_ARG_INO
      memcpy(&out->ino, p + off, 8);
    }
    off += len;
  }
  return false;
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

  // Pre-open a file before the watcher attaches to verify ftruncate still reports it.
  const std::string pre_host = root + "/private/var/mobile/Library/CloudStorage/pre";
  int pre_fd = open(pre_host.c_str(), O_CREAT | O_RDWR, 0600);
  if (pre_fd < 0 || write(pre_fd, "hello", 5) != 5) return 1;

  int error = 0;
  int8_t mask[fsevents::kTypes]{};
  mask[fsevents::kContentModified] = 1;
  int watcher = fsevents::clone(mask, sizeof mask, 16, &error);
  if (watcher < 0) return 1;

  auto pending = [&] {
    pollfd p{watcher, POLLIN, 0};
    return poll(&p, 1, 0);
  };
  auto next_event = [&](ParsedEvent* out) -> bool {
    if (pending() <= 0) return false;
    Sys r = call(B_read, watcher, buf + 4096, 4096);
    if (r.err || r.v0 == 0) return false;
    return parse_event(reinterpret_cast<const uint8_t*>(buf + 4096), r.v0, out);
  };

  // 1. Write + close under CloudStorage and Mobile Documents.
  const char* cs_guest = "/private/var/mobile/Library/CloudStorage/a";
  const char* md_guest = "/private/var/mobile/Library/Mobile Documents/doc";
  const char* out_guest = "/private/var/tmp/plain";
  const uint64_t payload = put(1024, "abcd");

  for (const char* gp : {cs_guest, md_guest}) {
    Sys of = call(B_open, put(0, gp), darwin::O_CREAT_ | darwin::O_RDWR_, 0600);
    expect("open provider file rw", of.err, 0);
    expect("write provider file", result(call(B_write, of.v0, payload, 4)), 4);
    expect("silent before close", pending(), 0);
    expect("close provider file", call(B_close, of.v0).err, 0);
    ParsedEvent ev{};
    expect("content modified delivered on close", next_event(&ev), 1);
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

  // 3. pwrite + close, O_TRUNC on existing file + close without write.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for pwrite", rw.err, 0);
    expect("pwrite", result(call(B_pwrite, rw.v0, payload, 4, 0)), 4);
    expect("close pwrite", call(B_close, rw.v0).err, 0);
    ParsedEvent ev{};
    expect("pwrite emits on close", next_event(&ev) && ev.type == fsevents::kContentModified, 1);

    Sys tr = call(B_open, put(0, cs_guest), darwin::O_WRONLY_ | darwin::O_TRUNC_, 0);
    expect("open O_TRUNC", tr.err, 0);
    expect("close O_TRUNC", call(B_close, tr.v0).err, 0);
    ev = {};
    expect("O_TRUNC existing emits on close", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 4. Unlinked file and replaced file do not emit false events on close.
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

  // 5. dup and dup2 transfer/close semantics.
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
    expect("closing written dup emits", next_event(&ev) && ev.type == fsevents::kContentModified, 1);

    Sys rw2 = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for dup2", rw2.err, 0);
    expect("write before dup2", result(call(B_write, rw2.v0, payload, 4)), 4);
    Sys other = call(B_open, put(0, out_guest), darwin::O_RDONLY_, 0);
    expect("open other", other.err, 0);
    expect("dup2 over dirty slot", call(B_dup2, other.v0, rw2.v0).err, 0);
    ev = {};
    expect("dup2 over dirty slot emits", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
    call(B_close, rw2.v0);
    call(B_close, other.v0);
    expect("no extra event after dup2 close", pending(), 0);
  }

  // 6. MAP_SHARED | PROT_WRITE marks fd dirty for close.
  {
    Sys rw = call(B_open, put(0, cs_guest), darwin::O_RDWR_, 0);
    expect("open for mmap", rw.err, 0);
    Sys m = call(B_mmap, 0, 4096, PROT_READ | PROT_WRITE, darwin::MAP_SHARED_, rw.v0, 0);
    expect("mmap shared rw", m.err, 0);
    expect("munmap", call(B_munmap, m.v0, 4096).err, 0);
    expect("close mmap fd", call(B_close, rw.v0).err, 0);
    ParsedEvent ev{};
    expect("shared writable mmap emits on close", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 7. truncate & ftruncate immediate delivery + concurrent rename/dup2 race protection.
  {
    expect("ftruncate pre-opened fd", call(B_ftruncate, pre_fd, 2).err, 0);
    ParsedEvent ev{};
    expect("ftruncate emits immediately", next_event(&ev), 1);
    expect("ftruncate event type", ev.type, fsevents::kContentModified);
    expect("ftruncate event path", ev.path == "/private/var/mobile/Library/CloudStorage/pre", 1);
    expect("close pre-opened fd silent", call(B_close, pre_fd).err, 0);
    expect("no duplicate on close after ftruncate", pending(), 0);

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
    expect("truncate emits immediately", next_event(&ev) && ev.type == fsevents::kContentModified, 1);

    // Outside provider dir truncate stays silent.
    expect("truncate outside dir", call(B_truncate, put(0, out_guest), 0).err, 0);
    expect("truncate outside dir silent", pending(), 0);
    close(bfd);
  }

  // 8. fork child does not duplicate parent's dirty bit, but emits its own writes.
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
      call(B_write, rw.v0, payload, 4);
      call(B_close, rw.v0);
      _exit(0);
    }
    while (waitpid(c2, &st, 0) < 0 && errno == EINTR) {}
    expect("child2 exited 0", WIFEXITED(st) && WEXITSTATUS(st) == 0, 1);
    ParsedEvent ev{};
    expect("child2 write+close emits", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
    expect("parent close emits", call(B_close, rw.v0).err, 0);
    ev = {};
    expect("parent close emits once", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
  }

  // 9. Pre-chroot descriptor still resolves and guards its ftruncate pin.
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
    expect("pre-chroot ftruncate delivered", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
    expect("write pre-chroot fd", result(call(B_write, rw.v0, payload, 4)), 4);
    expect("close pre-chroot fd", call(B_close, rw.v0).err, 0);
    ev = {};
    expect("pre-chroot close delivered", next_event(&ev) && ev.type == fsevents::kContentModified, 1);
    close(source);
  }

  // 10. g_ios_documents=false disables content modified events.
  darwin::g_ios_documents = false;
  expect("truncate with g_ios_documents=false", call(B_truncate, put(0, "/a"), 0).err, 0);
  expect("g_ios_documents=false silent", pending(), 0);

  close(watcher);
  return finish();
}
