// SPDX-License-Identifier: GPL-3.0-or-later

// A read or write of length 0 does not look at the buffer. The descriptor is still
// checked. The pointers below are not themselves recorded: one is an unmapped page,
// and one is outside the host user range.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include "abi.h"

static void record(const char* key, ssize_t r) {
  REC(key, "r=%zd errno=%d", r, r < 0 ? errno : 0);
}

static void record_zero(int fd, void* buf, const char* tag) {
  char key[32];
  struct iovec one = {buf, 0};

  snprintf(key, sizeof key, "write 0%s", tag);
  record(key, write(fd, buf, 0));
  snprintf(key, sizeof key, "pwrite 0%s", tag);
  record(key, pwrite(fd, buf, 0, 1));
  snprintf(key, sizeof key, "read 0%s", tag);
  record(key, read(fd, buf, 0));
  snprintf(key, sizeof key, "pread 0%s", tag);
  record(key, pread(fd, buf, 0, 0));
  snprintf(key, sizeof key, "writev 0%s", tag);
  record(key, writev(fd, &one, 1));
  snprintf(key, sizeof key, "readv 0%s", tag);
  record(key, readv(fd, &one, 1));
  snprintf(key, sizeof key, "pwritev 0%s", tag);
  record(key, pwritev(fd, &one, 1, 0));
  snprintf(key, sizeof key, "preadv 0%s", tag);
  record(key, preadv(fd, &one, 1, 0));
}

int main(void) {
  char name[] = "/tmp/zerolenio.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0 || unlink(name)) return 1;
  if (write(fd, "ab", 2) != 2 || lseek(fd, 0, SEEK_SET) != 0) return 1;

  void* page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (page == MAP_FAILED || munmap(page, 4096)) return 1;
  void* far = (void*)(uintptr_t)UINTPTR_MAX;

  record_zero(fd, page, "");
  record_zero(fd, far, " far");

  record("write 0 bad fd", write(-1, far, 0));
  record("read 0 bad fd", read(-1, far, 0));
  record("write 1", write(fd, page, 1));
  record("read 1", read(fd, page, 1));
  record("write 1 far", write(fd, far, 1));
  record("read 1 far", read(fd, far, 1));

  char buf[4] = {0};
  record("file", pread(fd, buf, sizeof buf - 1, 0));
  REC("content", "%s", buf);
  REC("offset", "%lld", (long long)lseek(fd, 0, SEEK_CUR));
  close(fd);
  ABI_END();
  return 0;
}
