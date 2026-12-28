// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of freadlink (kernel/bsd_fs.cpp): an O_SYMLINK descriptor's target is
// returned truncated to the caller's buffer, bad descriptors are EBADF, non-links are
// EINVAL, zero buffers are EINVAL and a bad destination is EFAULT.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[1024];
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
namespace sandbox {
bool host_path_denied(const char*, bool) { return false; }
}  // namespace sandbox
namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!src) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!dst) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap
}  // namespace idroid

using namespace idroid;
using namespace idroid::trap;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  char dir[256] = {};
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  snprintf(dir, sizeof dir, "%s/freadlinkXXXXXX", tmp);
  if (!mkdtemp(dir)) {
    perror("mkdtemp");
    return 2;
  }
  struct Cleanup {
    const char* d;
    ~Cleanup() {
      char p[512];
      snprintf(p, sizeof p, "%s/target", d);
      unlink(p);
      snprintf(p, sizeof p, "%s/link", d);
      unlink(p);
      snprintf(p, sizeof p, "%s/file", d);
      unlink(p);
      rmdir(d);
    }
  } cleanup{dir};
  path::set_root(dir);
  shm::init();
  proc::init_first(getpid());

  char target_host[512], link_host[512], file_host[512];
  snprintf(target_host, sizeof target_host, "%s/target", dir);
  snprintf(link_host, sizeof link_host, "%s/link", dir);
  snprintf(file_host, sizeof file_host, "%s/file", dir);
  int f = open(target_host, O_CREAT | O_WRONLY, 0600);
  if (f >= 0) close(f);
  if (symlink("target", link_host) != 0) {
    perror("symlink");
    return 2;
  }
  f = open(file_host, O_CREAT | O_WRONLY, 0600);
  if (f >= 0) close(f);

  int link_fd = open(link_host, O_PATH | O_NOFOLLOW | O_CLOEXEC);
  check(link_fd >= 0, "open O_SYMLINK descriptor");
  char buf[64] = {};
  Sys r = freadlink(link_fd, reinterpret_cast<uint64_t>(buf), sizeof buf);
  check(!r.err && r.v0 == 6 && memcmp(buf, "target", 6) == 0,
        "freadlink returns the link target");

  memset(buf, 0, sizeof buf);
  r = freadlink(link_fd, reinterpret_cast<uint64_t>(buf), 3);
  check(!r.err && r.v0 == 3 && memcmp(buf, "tar", 3) == 0,
        "freadlink truncates to the buffer size");
  check(freadlink(link_fd, reinterpret_cast<uint64_t>(buf), 0).err == darwin::EINVAL_,
        "zero buffer is EINVAL");

  int file_fd = open(file_host, O_RDONLY | O_CLOEXEC);
  check(file_fd >= 0, "open regular file");
  check(freadlink(file_fd, reinterpret_cast<uint64_t>(buf), sizeof buf).err == darwin::EINVAL_,
        "a regular file is EINVAL");
  check(freadlink(-1, reinterpret_cast<uint64_t>(buf), sizeof buf).err == darwin::EBADF_,
        "a bad descriptor is EBADF");

  // A null output buffer is EFAULT.
  check(freadlink(link_fd, 0, sizeof buf).err == darwin::EFAULT_, "null buffer is EFAULT");

  close(link_fd);
  close(file_fd);
  if (failures) {
    printf("%d checks failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
