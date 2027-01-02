# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify kernel/fsevents.cpp drain() retries EINTR until the doorbell socket is empty."""

import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

HARNESS = r"""
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include "darwin.h"
#include "fileport.h"
#include "fsevents.h"
#include "proc.h"
#include "shm.h"

namespace {
int g_ringer_fd = -1;
int g_target_fd = -1;
int g_recv_calls = 0;
int g_eintr_injected = 0;
int g_fail_errno = 0;
}  // namespace

namespace idroid {
bool thread_ending() { return false; }
namespace proc {
void* shared_slot(const char*, size_t size) {
  static void* slot = shm::alloc(size);
  return slot;
}
}  // namespace proc
namespace fileport {
int add_endpoint(int fd) {
  int high = fcntl(fd, F_DUPFD_CLOEXEC, 900);
  close(fd);
  g_ringer_fd = high;
  return high;
}
}  // namespace fileport
}  // namespace idroid

extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int fd, void* buf, size_t len, int flags) {
  if (fd == g_target_fd) {
    int call = ++g_recv_calls;
    if (g_fail_errno) {
      errno = g_fail_errno;
      return -1;
    }
    if (call == 1 || call == 3) {
      ++g_eintr_injected;
      errno = EINTR;
      return -1;
    }
  }
  return __real_recv(fd, buf, len, flags);
}

int main() {
  namespace f = idroid::fsevents;
  idroid::shm::init();
  f::init();
  int8_t list[f::kTypes] = {};
  int err = 0;
  int fd = f::clone(list, f::kTypes, 64, &err);
  if (fd < 0) {
    fprintf(stderr, "clone failed: %d\n", err);
    return 1;
  }
  uint64_t name = f::watcher(fd);
  if (!name) {
    fprintf(stderr, "watcher lookup failed\n");
    return 2;
  }

  // Ring the watcher's abstract doorbell address three times (same prefix as fsevents.cpp).
  constexpr char kPrefix[] = "\0idroid-fsevents-";
  constexpr size_t kPrefixBytes = sizeof kPrefix - 1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, kPrefix, kPrefixBytes);
  memcpy(addr.sun_path + kPrefixBytes, &name, sizeof name);
  const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + kPrefixBytes + sizeof name);
  // Ring from g_ringer_fd because clone() connects the watcher socket to the ringer endpoint.
  if (g_ringer_fd < 0) {
    fprintf(stderr, "ringer endpoint missing\n");
    return 3;
  }
  for (int i = 0; i < 3; ++i) {
    char bell = 0;
    if (sendto(g_ringer_fd, &bell, 1, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&addr), addr_len) != 1) {
      fprintf(stderr, "sendto %d failed: %d\n", i, errno);
      close(fd);
      return 4;
    }
  }

  // Inject EINTR on recv calls 1 and 3 while draining; all 3 bells must still be consumed
  // and the caller's errno (EPIPE) must be preserved.
  g_target_fd = fd;
  g_recv_calls = 0;
  g_eintr_injected = 0;
  g_fail_errno = 0;
  errno = EPIPE;
  f::settle(name, fd, false);
  const int after_errno = errno;
  g_target_fd = -1;

  pollfd p{fd, POLLIN, 0};
  const int left = poll(&p, 1, 0);
  if (after_errno != EPIPE || g_eintr_injected != 2 || left != 0) {
    fprintf(stderr, "drain EINTR failed: errno=%d eintr=%d calls=%d left_poll=%d\n",
            after_errno, g_eintr_injected, g_recv_calls, left);
    close(fd);
    return 5;
  }

  // Non-EINTR errors (e.g. ECONNRESET) must stop immediately and preserve caller errno.
  g_target_fd = fd;
  g_recv_calls = 0;
  g_fail_errno = ECONNRESET;
  errno = ENOENT;
  f::settle(name, fd, false);
  const int after_err2 = errno;
  const int err2_calls = g_recv_calls;
  g_target_fd = -1;
  g_fail_errno = 0;
  close(fd);
  if (after_err2 != ENOENT || err2_calls != 1) {
    fprintf(stderr, "non-EINTR stop failed: errno=%d calls=%d\n", after_err2, err2_calls);
    return 6;
  }

  puts("fsevents drain EINTR: ok");
  return 0;
}
"""


class FseventsDrainEintrTest(unittest.TestCase):
    def test_drain_retries_eintr(self):
        if not sys.platform.startswith("linux") or platform.machine().lower() not in ("aarch64", "arm64"):
            self.skipTest("requires Linux arm64 and --wrap linker support")
        cxx = shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("C++ compiler unavailable")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "harness.cpp")
            exe = os.path.join(td, "harness")
            with open(src, "w", encoding="utf-8") as f:
                f.write(HARNESS)
            cmd = [
                cxx, "-std=gnu++20", "-O2", "-fno-exceptions", "-fno-rtti", "-pthread",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-I", os.path.join(REPO, "kernel"),
                "-Wl,--wrap=recv",
                src,
                os.path.join(REPO, "kernel", "fsevents.cpp"),
                os.path.join(REPO, "kernel", "shm.cpp"),
                os.path.join(REPO, "kernel", "counter.cpp"),
                os.path.join(REPO, "kernel", "darwin.cpp"),
                os.path.join(REPO, "kernel", "log.cpp"),
                "-o", exe,
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([exe], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
