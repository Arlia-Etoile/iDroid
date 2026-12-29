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
  return __real_fgetxattr(fd, name, value, size);
}
ssize_t __wrap_getxattr(const char* path, const char* name, void* value, size_t size) {
  g_getxattr_calls.fetch_add(1, std::memory_order_relaxed);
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
  char root_tmpl[] = "/tmp/datalesstest_XXXXXX";
  assert(mkdtemp(root_tmpl) != nullptr);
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
  assert(g_fstat_calls == 1 && g_fgetxattr_calls == 0);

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
  assert(!dataless::pending_uncached(fd));
  assert(dataless::g_fd_cache[fd].load() == 0);
  dataless::fd_invalidate(dfd);
  assert(!dataless::pending_dir_uncached(dfd));
  assert(dataless::g_fd_cache[dfd].load() == 0);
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
