// SPDX-License-Identifier: GPL-3.0-or-later
// Host test for kernel/dataless.h and kernel/path.cpp:
// 1. Exact syscall counts via -Wl,--wrap=fstat,--wrap=lstat,--wrap=fgetxattr,--wrap=getxattr,--wrap=lgetxattr:
//    - Zero extra syscalls when dataless::active() == false.
//    - O(1) per-fd epoch cache hits on guest fds when active.
//    - pending_uncached() never mutates g_fd_cache[] (prevents stale cache on raw-closed private fds).
//    - Zero extra lstat() per path component under /private/var during path::resolve walk.
// 2. ensure_stamp() creates & fsyncs .dataless_ever on writable dir, fails cleanly on unwritable dir.
// 3. st_nlink >= 3 directory carrying user.com.apple.decmpfs remains protected.
// 4. path::resolve through a dataless directory returns EAGAIN/EDEADLK (never ENOENT)
//    for non-manipulators, and succeeds for dataless manipulators.

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <thread>

#include "../../kernel/darwin.h"
#include "../../kernel/dataless.h"
#include "../../kernel/path.h"

namespace idroid {
char g_exe_path[1024] = "/usr/bin/test";
}  // namespace idroid

extern "C" {
int __real_fstat(int fd, struct stat* st);
int __real_lstat(const char* path, struct stat* st);
ssize_t __real_fgetxattr(int fd, const char* name, void* value, size_t size);
ssize_t __real_getxattr(const char* path, const char* name, void* value, size_t size);
ssize_t __real_lgetxattr(const char* path, const char* name, void* value, size_t size);

static std::atomic<int> g_fstat_calls{0};
static std::atomic<int> g_lstat_calls{0};
static std::atomic<int> g_fgetxattr_calls{0};
static std::atomic<int> g_getxattr_calls{0};
static std::atomic<int> g_lgetxattr_calls{0};
static int g_lgetxattr_fail = 0;
static int g_getxattr_fail = 0;
static int g_fgetxattr_fail = 0;
static void (*g_fgetxattr_hook)(int fd) = nullptr;

int __wrap_fstat(int fd, struct stat* st) {
  g_fstat_calls.fetch_add(1, std::memory_order_relaxed);
  return __real_fstat(fd, st);
}
int __wrap_lstat(const char* path, struct stat* st) {
  g_lstat_calls.fetch_add(1, std::memory_order_relaxed);
  return __real_lstat(path, st);
}
ssize_t __wrap_fgetxattr(int fd, const char* name, void* value, size_t size) {
  g_fgetxattr_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_fgetxattr_fail) { errno = g_fgetxattr_fail; return -1; }
  ssize_t r = __real_fgetxattr(fd, name, value, size);
  int saved = errno;
  if (g_fgetxattr_hook) g_fgetxattr_hook(fd);
  errno = saved;
  return r;
}
ssize_t __wrap_getxattr(const char* path, const char* name, void* value, size_t size) {
  g_getxattr_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_getxattr_fail) { errno = g_getxattr_fail; return -1; }
  return __real_getxattr(path, name, value, size);
}
ssize_t __wrap_lgetxattr(const char* path, const char* name, void* value, size_t size) {
  g_lgetxattr_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_lgetxattr_fail) { errno = g_lgetxattr_fail; return -1; }
  return __real_lgetxattr(path, name, value, size);
}
}

using namespace idroid;

static bool g_fake_manipulator = false;
static int g_fake_dir_err = darwin::EAGAIN_;
static bool fake_manipulator() { return g_fake_manipulator; }
static int fake_dir_err() { return g_fake_manipulator ? 0 : g_fake_dir_err; }

static void reset_counts() {
  g_fstat_calls = 0;
  g_lstat_calls = 0;
  g_fgetxattr_calls = 0;
  g_getxattr_calls = 0;
  g_lgetxattr_calls = 0;
}

static void make_hdr(uint8_t out[36], uint64_t sz, uint8_t tag) {
  memset(out, 0, 36);
  uint32_t magic = 0x636d7066u, type = 0x80000001u, ver = 2u;
  memcpy(out + 0, &magic, 4);
  memcpy(out + 4, &type, 4);
  memcpy(out + 8, &sz, 8);
  memcpy(out + 16, &ver, 4);
  memset(out + 20, tag, 16);
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root_tmpl[256];
  snprintf(root_tmpl, sizeof root_tmpl, "%s/datalesstest_XXXXXX", tmp);
  if (!mkdtemp(root_tmpl)) {
    perror("mkdtemp");
    return 2;
  }
  std::string root(root_tmpl);
  assert(mkdir((root + "/private").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var/idroid").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var/tmp").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var/tmp/a").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var/tmp/a/b").c_str(), 0755) == 0);
  assert(mkdir((root + "/private/var/tmp/a/b/c").c_str(), 0755) == 0);

  path::set_root(root.c_str());

  std::string fpath = root + "/private/var/tmp/reg";
  int fd = open(fpath.c_str(), O_CREAT | O_RDWR, 0644);
  assert(fd >= 0);
  assert(write(fd, "hello", 5) == 5);

  std::string dpath = root + "/private/var/tmp/dir";
  assert(mkdir(dpath.c_str(), 0755) == 0);
  int dfd = open(dpath.c_str(), O_RDONLY | O_DIRECTORY);
  assert(dfd >= 0);

  // --- Phase 1: Inactive -> ZERO extra syscalls ---
  dataless::Shared sh{};
  std::string stamp = root + "/private/var/idroid/.dataless_ever";
  dataless::init(&sh, false, stamp.c_str(), fake_manipulator, fake_dir_err);
  assert(!dataless::active());

  reset_counts();
  for (int i = 0; i < 1000; ++i) {
    assert(!dataless::pending(fd));
    assert(!dataless::pending_dir(dfd));
    assert(!dataless::pending_dir_path(dpath.c_str()));
  }
  char resolved[path::kMax];
  assert(path::resolve("/private/var/tmp/a/b/c/d", true, resolved) == 0);
  const int inactive_lstat = g_lstat_calls.load();
  assert(g_fstat_calls == 0);
  assert(g_fgetxattr_calls == 0);
  assert(g_getxattr_calls == 0);
  assert(g_lgetxattr_calls == 0);
  printf("phase1 (inactive): fstat=0 fgetxattr=0 getxattr=0 lgetxattr=0 path_lstat=%d\n", inactive_lstat);

  // --- Phase 2: Active -> per-fd epoch cache O(1), ZERO extra lstat in path walk (Item 12) ---
  dataless::init(&sh, true, stamp.c_str(), fake_manipulator, fake_dir_err);
  assert(dataless::active());

  dataless::fd_invalidate(fd);
  reset_counts();
  for (int i = 0; i < 1000; ++i) assert(!dataless::pending(fd));
  assert(g_fstat_calls == 1 && g_fgetxattr_calls <= 1);

  dataless::fd_invalidate(dfd);
  reset_counts();
  for (int i = 0; i < 1000; ++i) assert(!dataless::pending_dir(dfd));
  assert(g_fstat_calls == 1 && g_fgetxattr_calls == 1);

  // Active path::resolve under /private/var must NOT add extra lstat calls!
  reset_counts();
  assert(path::resolve("/private/var/tmp/a/b/c/d", true, resolved) == 0);
  const int active_lstat = g_lstat_calls.load();
  printf("phase2 (active walk): inactive_lstat=%d active_lstat=%d lgetxattr=%d\n",
         inactive_lstat, active_lstat, g_lgetxattr_calls.load());
  assert(active_lstat == inactive_lstat);

  // A parent removed after the walk's lstat is missing; any other failure stays closed.
  g_lgetxattr_fail = ENOENT;
  assert(path::resolve("/private/var/tmp/a/b", true, resolved) == darwin::ENOENT_);
  g_lgetxattr_fail = EIO;
  const int closed = path::resolve("/private/var/tmp/a/b", true, resolved);
  assert(closed == darwin::EAGAIN_ || closed == darwin::EDEADLK_);
  g_lgetxattr_fail = 0;
  printf("phase2a (parent gone / unreadable): PASSED\n");

  // pending_uncached must NOT write g_fd_cache[]
  dataless::fd_invalidate(fd);
  const uint64_t fd_slot_before = dataless::g_fd_cache[fd].load();
  assert((fd_slot_before & 3u) == dataless::kFdUnknown);
  assert(!dataless::pending_uncached(fd));
  assert(dataless::g_fd_cache[fd].load() == fd_slot_before);
  dataless::fd_invalidate(dfd);
  const uint64_t dfd_slot_before = dataless::g_fd_cache[dfd].load();
  assert((dfd_slot_before & 3u) == dataless::kFdUnknown);
  assert(!dataless::pending_dir_uncached(dfd));
  assert(dataless::g_fd_cache[dfd].load() == dfd_slot_before);
  printf("phase2b (uncached does not poison fd cache): PASSED\n");

  // ensure_stamp fails on unwritable path and succeeds on writable path
  std::string bad_stamp = root + "/private/var/no_such_dir/.dataless_ever";
  assert(!dataless::ensure_stamp(bad_stamp.c_str()));
  assert(access(bad_stamp.c_str(), F_OK) != 0);
  assert(dataless::ensure_stamp(stamp.c_str()));
  assert(access(stamp.c_str(), F_OK) == 0);
  unlink(stamp.c_str());
  printf("phase2c (ensure_stamp fail-safe & persist): PASSED\n");

  // --- Phase 3: Mark dir dataless, add subdir (st_nlink == 3), test lookup & enum ---
  uint8_t hdr[36];
  make_hdr(hdr, 0xfffd, 0x77);
  if (fsetxattr(dfd, dataless::key, hdr, sizeof hdr, XATTR_CREATE) == 0) {
    dataless::note_marker_created(dfd, true);

    std::string sub = dpath + "/sub";
    assert(mkdir(sub.c_str(), 0755) == 0);
    struct stat dst{};
    assert(__real_lstat(dpath.c_str(), &dst) == 0 && dst.st_nlink == 3);

    dataless::fd_invalidate(dfd);
    assert(dataless::pending_dir(dfd));
    assert(dataless::pending_dir_path(dpath.c_str()));
    uint32_t fl = 0;
    assert(dataless::describe_dir(dpath.c_str(), -1, true, fl) == 0 && fl == dataless::flags);

    g_fake_manipulator = false;
    g_fake_dir_err = darwin::EAGAIN_;
    assert(path::resolve("/private/var/tmp/dir", true, resolved) == 0);
    assert(path::resolve("/private/var/tmp/dir/", true, resolved) == 0);
    assert(path::resolve("/private/var/tmp/dir/.", true, resolved) == 0);
    assert(path::resolve("/private/var/tmp/dir/..", true, resolved) == 0);
    assert(path::resolve("/private/var/tmp/dir/missing", true, resolved) == darwin::EAGAIN_);
    assert(path::resolve("/private/var/tmp/dir/sub", true, resolved) == darwin::EAGAIN_);
    assert(path::resolve("sub", true, resolved, nullptr, "/private/var/tmp/dir") == darwin::EAGAIN_);

    g_fake_dir_err = darwin::EDEADLK_;
    assert(path::resolve("/private/var/tmp/dir/sub", true, resolved) == darwin::EDEADLK_);

    g_fake_manipulator = true;
    assert(path::resolve("/private/var/tmp/dir/sub", true, resolved) == 0);
    g_fake_manipulator = false;

    assert(fremovexattr(dfd, dataless::key) == 0);
    dataless::note_marker_removed();
    assert(!dataless::pending_dir(dfd));
    assert(path::resolve("/private/var/tmp/dir/sub", true, resolved) == 0);

    assert(rmdir(sub.c_str()) == 0);
    unlink(stamp.c_str());
    printf("phase3 (nlink==3 + lookup + epoch invalidation): PASSED\n");
  } else {
    fprintf(stderr, "ERROR: user.* xattr required on /tmp (errno=%d)\n", errno);
    return 1;
  }

  // --- Phase 4: Regular placeholder with partial contents (marker-only, ignores st_size) ---
  {
    std::string ppath = root + "/private/var/tmp/reg_partial";
    int pfd = open(ppath.c_str(), O_CREAT | O_RDWR | O_EXCL, 0644);
    assert(pfd >= 0);
    uint8_t phdr[36];
    make_hdr(phdr, 8192, 0x42);
    assert(fsetxattr(pfd, dataless::key, phdr, sizeof phdr, XATTR_CREATE) == 0);
    dataless::note_marker_created(pfd, false);

    // Open a separate read-only fd (simulating another process) before partial write.
    int ro_old = open(ppath.c_str(), O_RDONLY);
    assert(ro_old >= 0);
    assert(dataless::pending(ro_old));

    // Simulate in-progress materialization: 4096 of 8192 bytes written, marker still present.
    char half[4096];
    memset(half, 'A', sizeof half);
    assert(pwrite(pfd, half, sizeof half, 0) == static_cast<ssize_t>(sizeof half));

    // Fresh fd and path checks MUST still see dataless regardless of st_size > 0.
    int ro_mid = open(ppath.c_str(), O_RDONLY);
    assert(ro_mid >= 0);
    if (!dataless::pending_uncached(ro_mid)) {
      fprintf(stderr, "FAIL phase4: pending_uncached(half-written) returned false\n");
      return 1;
    }
    // pending_dir on a half-written regular placeholder must NOT poison cache as kFdClean.
    assert(!dataless::pending_dir(ro_mid));
    if (!dataless::pending(ro_mid)) {
      fprintf(stderr, "FAIL phase4: pending(half-written) returned false\n");
      return 1;
    }
    if (!dataless::pending_reg_path(ppath.c_str())) {
      fprintf(stderr, "FAIL phase4: pending_reg_path(half-written) returned false\n");
      return 1;
    }
    int64_t logical_sz = 0;
    uint32_t attrs = 0;
    assert(dataless::describe(ppath.c_str(), -1, true, logical_sz, attrs) == 0);
    assert(logical_sz == 8192 && attrs == dataless::flags);

    // Complete remaining 4096 bytes and clear marker -> epoch invalidates old ro_old & ro_mid.
    assert(pwrite(pfd, half, sizeof half, 4096) == static_cast<ssize_t>(sizeof half));
    assert(fremovexattr(pfd, dataless::key) == 0);
    dataless::note_marker_removed();
    assert(!dataless::pending(ro_old));
    assert(!dataless::pending(ro_mid));
    assert(!dataless::pending_uncached(ro_mid));
    assert(!dataless::pending_reg_path(ppath.c_str()));

    close(ro_mid);
    close(ro_old);
    close(pfd);
    unlink(ppath.c_str());
    unlink(stamp.c_str());
    // write_open_allowed policy matrix
    g_fake_manipulator = false;
    assert(!dataless::write_open_allowed(true, O_WRONLY));
    assert(!dataless::write_open_allowed(true, O_RDWR));
    g_fake_manipulator = true;
    assert(dataless::write_open_allowed(true, O_WRONLY));
    assert(dataless::write_open_allowed(true, O_RDWR));
    assert(!dataless::write_open_allowed(true, O_WRONLY | O_TRUNC));
    assert(!dataless::write_open_allowed(true, O_RDWR | O_TRUNC));
    assert(!dataless::write_open_allowed(true, O_RDONLY | O_TRUNC));
    assert(!dataless::write_open_allowed(false, O_WRONLY));
    g_fake_manipulator = false;

    printf("phase4 (half-written regular placeholder + old-fd epoch invalidation + write_open_allowed): PASSED\n");
  }

  // --- Phase 5: Write-only (0200 / EACCES) ordinary files vs placeholders ---
  {
    std::string wo_plain = root + "/private/var/tmp/wo_plain";
    std::string wo_ph = root + "/private/var/tmp/wo_ph";
    int wfd = open(wo_plain.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0200);
    assert(wfd >= 0);
    assert(write(wfd, "ok", 2) == 2);

    int phfd = open(wo_ph.c_str(), O_CREAT | O_RDWR | O_EXCL, 0644);
    assert(phfd >= 0);
    uint8_t whdr[36];
    make_hdr(whdr, 4096, 0x91);
    assert(fsetxattr(phfd, dataless::key, whdr, sizeof whdr, XATTR_CREATE) == 0);
    assert(fchmod(phfd, 0200) == 0);

    // Even when running host tests as root (CAP_DAC_OVERRIDE), force EACCES on
    // getxattr/fgetxattr/lgetxattr to exercise the exact Linux non-root 0200 path.
    g_fgetxattr_fail = EACCES;
    g_getxattr_fail = EACCES;
    g_lgetxattr_fail = EACCES;

    dataless::fd_invalidate(wfd);
    assert(!dataless::xattr_present_fd(wfd));
    assert(!dataless::pending_uncached(wfd));
    assert(!dataless::pending(wfd));
    assert(!dataless::has_marker(wo_plain.c_str(), true));
    assert(!dataless::has_marker(wo_plain.c_str(), false));
    assert(!dataless::pending_reg_path(wo_plain.c_str()));
    int64_t isz = -1;
    assert(dataless::inspect(wo_plain.c_str(), -1, true, isz) == ENODATA);
    assert(dataless::inspect(nullptr, wfd, true, isz) == ENODATA);

    // Real placeholder returning EACCES on getxattr MUST still be detected via listxattr.
    dataless::fd_invalidate(phfd);
    assert(dataless::xattr_present_fd(phfd));
    assert(dataless::pending_uncached(phfd));
    assert(dataless::pending(phfd));
    assert(dataless::has_marker(wo_ph.c_str(), true));
    assert(dataless::has_marker(wo_ph.c_str(), false));
    assert(dataless::pending_reg_path(wo_ph.c_str()));
    assert(dataless::inspect(wo_ph.c_str(), -1, true, isz) == EACCES);
    assert(dataless::inspect(nullptr, phfd, true, isz) == EACCES);

    // When listxattr itself fails (e.g. bad fd / missing path), fail closed (protect).
    assert(dataless::xattr_present_fd(99999));
    assert(dataless::has_marker((root + "/private/var/tmp/no_such_wo").c_str(), false));

    g_fgetxattr_fail = 0;
    g_getxattr_fail = 0;
    g_lgetxattr_fail = 0;

    // Also test real 0200 without wrapper overrides (exercises non-root Android shell).
    dataless::fd_invalidate(wfd);
    assert(!dataless::pending_uncached(wfd));
    assert(!dataless::pending(wfd));

    close(phfd);
    close(wfd);
    unlink(wo_ph.c_str());
    unlink(wo_plain.c_str());
    printf("phase5 (write-only 0200 / EACCES listxattr fallback): PASSED\n");
  }

  // --- Phase 6: Stale cache fill vs concurrent descriptor reuse of existing placeholder ---
  {
    // 6a. Deterministic interleaving for pending(): thread probes ordinary file,
    //     another thread closes & reuses the slot for an EXISTING placeholder (no epoch bump!)
    //     before the first thread attempts to publish kFdClean.
    std::string ex_ph = root + "/private/var/tmp/existing_ph";
    int ph_src = open(ex_ph.c_str(), O_CREAT | O_RDWR | O_EXCL, 0644);
    assert(ph_src >= 0);
    uint8_t phdr[36];
    make_hdr(phdr, 4096, 0x55);
    assert(fsetxattr(ph_src, dataless::key, phdr, sizeof phdr, XATTR_CREATE) == 0);
    dataless::note_marker_created(ph_src, false);

    static int s_replace_target = -1;
    static int s_replace_from = -1;
    static int s_hook_fired = 0;
    int victim = open(fpath.c_str(), O_RDONLY);
    assert(victim >= 0);
    dataless::fd_invalidate(victim);
    const uint64_t ep_before = dataless::epoch();

    s_replace_target = victim;
    s_replace_from = ph_src;
    s_hook_fired = 0;
    g_fgetxattr_hook = [](int probed_fd) {
      if (probed_fd == s_replace_target && !s_hook_fired) {
        s_hook_fired = 1;
        assert(dup2(s_replace_from, s_replace_target) == s_replace_target);
        dataless::fd_invalidate(s_replace_target);
      }
    };
    // Stale probe saw the old ordinary file before replacement...
    assert(!dataless::pending(victim));
    g_fgetxattr_hook = nullptr;
    assert(s_hook_fired == 1);
    // Epoch did NOT change during reuse of an already-existing placeholder!
    assert(dataless::epoch() == ep_before);
    // Stale kFdClean MUST NOT have survived fd_invalidate(): next call sees placeholder!
    assert(dataless::pending(victim));
    close(victim);
    dataless::fd_invalidate(victim);
    close(ph_src);
    unlink(ex_ph.c_str());

    // 6b. Deterministic interleaving for pending_dir() with an EXISTING dataless dir.
    std::string ex_pdir = root + "/private/var/tmp/existing_pdir";
    assert(mkdir(ex_pdir.c_str(), 0755) == 0);
    int pdir_src = open(ex_pdir.c_str(), O_RDONLY | O_DIRECTORY);
    assert(pdir_src >= 0);
    make_hdr(phdr, 0xfffd, 0x66);
    assert(fsetxattr(pdir_src, dataless::key, phdr, sizeof phdr, XATTR_CREATE) == 0);
    dataless::note_marker_created(pdir_src, true);

    int dvictim = open(dpath.c_str(), O_RDONLY | O_DIRECTORY);
    assert(dvictim >= 0);
    dataless::fd_invalidate(dvictim);
    const uint64_t dep_before = dataless::epoch();

    s_replace_target = dvictim;
    s_replace_from = pdir_src;
    s_hook_fired = 0;
    g_fgetxattr_hook = [](int probed_fd) {
      if (probed_fd == s_replace_target && !s_hook_fired) {
        s_hook_fired = 1;
        assert(dup2(s_replace_from, s_replace_target) == s_replace_target);
        dataless::fd_invalidate(s_replace_target);
      }
    };
    assert(!dataless::pending_dir(dvictim));
    g_fgetxattr_hook = nullptr;
    assert(s_hook_fired == 1);
    assert(dataless::epoch() == dep_before);
    assert(dataless::pending_dir(dvictim));
    close(dvictim);
    dataless::fd_invalidate(dvictim);
    close(pdir_src);
    rmdir(ex_pdir.c_str());

    // 6c. Concurrent stress test: reader races pending() while replacer swaps ordinary -> placeholder.
    int ph2 = open(ex_ph.c_str(), O_CREAT | O_RDWR | O_EXCL, 0644);
    assert(ph2 >= 0);
    make_hdr(phdr, 4096, 0x77);
    assert(fsetxattr(ph2, dataless::key, phdr, sizeof phdr, XATTR_CREATE) == 0);
    dataless::note_marker_created(ph2, false);
    int slot = open(fpath.c_str(), O_RDONLY);
    assert(slot >= 0);
    for (int iter = 0; iter < 128; ++iter) {
      assert(dup2(fd, slot) == slot);
      dataless::fd_invalidate(slot);
      std::atomic<bool> go{false};
      std::thread reader([&] {
        while (!go.load(std::memory_order_acquire)) {}
        (void)dataless::pending(slot);
      });
      go.store(true, std::memory_order_release);
      assert(dup2(ph2, slot) == slot);
      dataless::fd_invalidate(slot);
      reader.join();
      // Once both threads quiesce with `slot` pointing at `ph2`, cache MUST NOT say kFdClean!
      assert(dataless::pending(slot));
    }
    close(slot);
    dataless::fd_invalidate(slot);
    close(ph2);
    unlink(ex_ph.c_str());
    unlink(stamp.c_str());
    printf("phase6 (stale cache fill vs concurrent fd reuse): PASSED\n");
  }

  close(dfd);
  close(fd);
  unlink(fpath.c_str());
  rmdir(dpath.c_str());
  rmdir((root + "/private/var/tmp/a/b/c").c_str());
  rmdir((root + "/private/var/tmp/a/b").c_str());
  rmdir((root + "/private/var/tmp/a").c_str());
  rmdir((root + "/private/var/tmp").c_str());
  rmdir((root + "/private/var/idroid").c_str());
  rmdir((root + "/private/var").c_str());
  rmdir((root + "/private").c_str());
  rmdir(root.c_str());
  printf("ALL datalesstest PASSED\n");
  return 0;
}
