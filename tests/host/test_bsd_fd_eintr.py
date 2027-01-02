# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify kernel/bsd_fd.cpp getdirentries64 retries EINTR on SYS_getdents64."""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

HARNESS = r"""
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "bsd_fd.h"
#include "darwin.h"

namespace {
int g_target_fd = -1;
int g_getdents_calls = 0;
int g_eintr_injected = 0;
int g_fail_errno = 0;
bool g_inject_eintr = false;
}  // namespace

extern "C" long __real_syscall(long number, ...);
extern "C" long __wrap_syscall(long number, ...) {
  va_list ap;
  va_start(ap, number);
  long a0 = va_arg(ap, long);
  long a1 = va_arg(ap, long);
  long a2 = va_arg(ap, long);
  long a3 = va_arg(ap, long);
  long a4 = va_arg(ap, long);
  long a5 = va_arg(ap, long);
  va_end(ap);
  if (number == SYS_getdents64 && static_cast<int>(a0) == g_target_fd) {
    int call = ++g_getdents_calls;
    if (g_fail_errno) {
      errno = g_fail_errno;
      return -1;
    }
    if (g_inject_eintr && (call == 1 || call == 3)) {
      ++g_eintr_injected;
      errno = EINTR;
      return -1;
    }
  }
  return __real_syscall(number, a0, a1, a2, a3, a4, a5);
}

int main() {
  char tmpl[] = "/tmp/idroid-bsdfd-eintr-XXXXXX";
  const char* dir = getenv("TMPDIR");
  std::string path_tmpl = dir && *dir ? std::string(dir) + "/idroid-bsdfd-eintr-XXXXXX" : tmpl;
  std::vector<char> path(path_tmpl.begin(), path_tmpl.end());
  path.push_back('\0');
  if (!mkdtemp(path.data())) {
    perror("mkdtemp");
    return 1;
  }

  for (const char* name : {"alpha", "beta", "gamma"}) {
    std::string p = std::string(path.data()) + "/" + name;
    int f = open(p.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    if (f < 0) {
      perror("open file");
      return 2;
    }
    close(f);
  }

  int dfd = open(path.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd < 0) {
    perror("open dir");
    return 3;
  }

  // Inject EINTR on SYS_getdents64 calls 1 and 3; all entries must still be returned.
  uint8_t buf[4096];
  int64_t base = -1;
  int err = 0;
  g_target_fd = dfd;
  g_getdents_calls = 0;
  g_eintr_injected = 0;
  g_fail_errno = 0;
  g_inject_eintr = true;

  std::vector<std::string> seen;
  for (int iter = 0; iter < 16; ++iter) {
    err = 0;
    base = -1;
    int64_t n = idroid::bsd_fd::getdirentries64(dfd, buf, sizeof buf, &base, &err);
    if (n < 0) {
      fprintf(stderr, "getdirentries64 failed on iter %d: err=%d eintr=%d calls=%d\n",
              iter, err, g_eintr_injected, g_getdents_calls);
      return 4;
    }
    if (n == 0) break;
    size_t at = 0;
    idroid::bsd_fd::Listed item{};
    while (idroid::bsd_fd::listed_at(buf, static_cast<size_t>(n), &at, &item)) {
      seen.emplace_back(item.name, item.namlen);
    }
    if (at != static_cast<size_t>(n)) {
      fprintf(stderr, "unparsed bytes in getdirentries64 output: %zu != %lld\n",
              at, static_cast<long long>(n));
      return 5;
    }
  }
  g_inject_eintr = false;

  auto has = [&](const char* name) {
    for (const auto& s : seen) if (s == name) return true;
    return false;
  };
  if (g_eintr_injected < 1 || !has("alpha") || !has("beta") || !has("gamma")) {
    fprintf(stderr, "missing entries after EINTR: eintr=%d calls=%d count=%zu\n",
            g_eintr_injected, g_getdents_calls, seen.size());
    return 6;
  }

  // Non-EINTR errors (EIO) must stop immediately and translate to Darwin EIO.
  if (lseek(dfd, 0, SEEK_SET) != 0) {
    perror("lseek");
    return 7;
  }
  g_getdents_calls = 0;
  g_fail_errno = EIO;
  err = 0;
  int64_t bad = idroid::bsd_fd::getdirentries64(dfd, buf, sizeof buf, &base, &err);
  g_fail_errno = 0;
  g_target_fd = -1;
  if (bad != -1 || err != idroid::darwin::EIO_ || g_getdents_calls != 1) {
    fprintf(stderr, "non-EINTR check failed: bad=%lld err=%d calls=%d\n",
            static_cast<long long>(bad), err, g_getdents_calls);
    return 8;
  }

  close(dfd);
  for (const char* name : {"alpha", "beta", "gamma"}) {
    std::string p = std::string(path.data()) + "/" + name;
    unlink(p.c_str());
  }
  rmdir(path.data());
  printf("bsd_fd getdirentries64 EINTR: ok (eintr_injected=%d, entries=%zu)\n",
         g_eintr_injected, seen.size());
  return 0;
}
"""


class BsdFdEintrTest(unittest.TestCase):
    def test_getdirentries64_retries_eintr(self):
        if not sys.platform.startswith("linux"):
            self.skipTest("requires Linux and --wrap linker support")
        cxx = shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("C++ compiler unavailable")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "harness.cpp")
            exe = os.path.join(td, "harness")
            with open(src, "w", encoding="utf-8") as f:
                f.write(HARNESS)
            cmd = [
                cxx, "-std=gnu++20", "-O2", "-fno-exceptions", "-fno-rtti",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-I", os.path.join(REPO, "kernel"),
                "-Wl,--wrap=syscall",
                src,
                os.path.join(REPO, "kernel", "bsd_fd.cpp"),
                os.path.join(REPO, "kernel", "darwin.cpp"),
                os.path.join(REPO, "kernel", "path.cpp"),
                "-o", exe,
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([exe], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
