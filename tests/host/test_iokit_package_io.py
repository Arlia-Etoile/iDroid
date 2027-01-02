# SPDX-License-Identifier: GPL-3.0-or-later

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r"""
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifndef O_PATH
#define O_PATH O_RDONLY
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// Stub the two unrelated headers included by kernel/iokit_package.h.
#include "kernel/iokit_package.h"

static int64_t elapsed_ms_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}

static size_t fill_socket_buffer(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  assert(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
  std::vector<uint8_t> junk(4096, 0x5a);
  size_t total = 0;
  while (true) {
    ssize_t n = send(fd, junk.data(), junk.size(),
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL | MSG_DONTWAIT
#else
                     MSG_DONTWAIT
#endif
    );
    if (n > 0) {
      total += static_cast<size_t>(n);
      continue;
    }
    assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    break;
  }
  assert(fcntl(fd, F_SETFL, flags) == 0);
  return total;
}

static void test_slow_drain_exchange() {
  using namespace idroid::iokit_package;
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int buf_sz = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz);
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz);
  const size_t prefilled = fill_socket_buffer(sv[0]);

  std::string payload(prefilled + 65536, '\x33');
  std::atomic<bool> done{false};
  std::atomic<size_t> drained{0};
  std::atomic<size_t> payload_bytes{0};
  std::thread reader([&] {
    uint8_t chunk[4096];
    for (int i = 0; i < 12 && !done.load(std::memory_order_acquire); ++i) {
      usleep(45'000);
      if (done.load(std::memory_order_acquire)) break;
      ssize_t n = recv(sv[1], chunk, sizeof chunk, MSG_DONTWAIT);
      if (n > 0) {
        drained.fetch_add(static_cast<size_t>(n), std::memory_order_relaxed);
        for (ssize_t k = 0; k < n; ++k) {
          if (chunk[k] == 0x33) payload_bytes.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  });

  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  bool broken = false;
  auto start = std::chrono::steady_clock::now();
  const int32_t ret =
      exchange(sv[0], kMethod, 1, 1, {}, payload, 0, 0, &oscal, &obytes, &broken, 150);
  const int64_t elapsed = elapsed_ms_since(start);
  done.store(true, std::memory_order_release);
  reader.join();

  assert(ret == kTimeout && broken);
  assert(drained.load(std::memory_order_acquire) >= 4096);
  assert(payload_bytes.load(std::memory_order_acquire) > 0);
  assert(elapsed >= 130 && elapsed < 320);

  timeval snd{}, rcv{};
  socklen_t len = sizeof snd;
  assert(getsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &snd, &len) == 0);
  assert(snd.tv_sec == 0 && snd.tv_usec == 0);
  len = sizeof rcv;
  assert(getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &rcv, &len) == 0);
  assert(rcv.tv_sec == 0 && rcv.tv_usec == 0);
  close(sv[0]);
  close(sv[1]);
}

static void test_short_socket_sndtimeo_honored() {
  using namespace idroid::iokit_package;
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int buf_sz = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz);
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz);
  (void)fill_socket_buffer(sv[0]);
  const timeval short_tv{0, 120000};
  assert(setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &short_tv, sizeof short_tv) == 0);
  timeval before{};
  socklen_t len = sizeof before;
  assert(getsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &before, &len) == 0);

  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  bool broken = false;
  auto start = std::chrono::steady_clock::now();
  const int32_t ret =
      exchange(sv[0], kMethod, 1, 1, {}, "small", 0, 0, &oscal, &obytes, &broken, 1000);
  const int64_t elapsed = elapsed_ms_since(start);
  assert(ret == kTimeout && broken);
  assert(elapsed >= 100 && elapsed < 350);

  timeval after{};
  len = sizeof after;
  assert(getsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &after, &len) == 0);
  assert(after.tv_sec == before.tv_sec && after.tv_usec == before.tv_usec);
  close(sv[0]);
  close(sv[1]);
}

static void test_nonblocking_returns_immediately() {
  using namespace idroid::iokit_package;
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int buf_sz = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz);
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz);
  (void)fill_socket_buffer(sv[0]);
  int flags = fcntl(sv[0], F_GETFL, 0);
  assert(flags >= 0 && fcntl(sv[0], F_SETFL, flags | O_NONBLOCK) == 0);

  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  bool broken = false;
  auto start = std::chrono::steady_clock::now();
  const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "hello", 0, 0, &oscal, &obytes, &broken, 500);
  const int64_t elapsed = elapsed_ms_since(start);
  assert(ret == kTimeout && broken);
  assert(elapsed < 50);
  close(sv[0]);
  close(sv[1]);
}

static void test_overflow_timeout_ms_roundtrip() {
  using namespace idroid::iokit_package;
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  std::thread daemon([&] {
    Header h{};
    assert(recv_all(sv[1], &h, sizeof h));
    assert(h.magic == kMagic);
    Answer a{kMagic, 0, 0, 0};
    assert(send_all(sv[1], &a, sizeof a));
  });
  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  bool broken = true;
  const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, INT64_MAX);
  daemon.join();
  assert(ret == 0 && !broken);
  close(sv[0]);
  close(sv[1]);
}

static void test_eof_clears_errno() {
  using namespace idroid::iokit_package;
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  shutdown(sv[1], SHUT_WR);
  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  bool broken = false;
  errno = EAGAIN;
  const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, 200);
  assert(ret == kNotAttached && broken);
  close(sv[0]);
  close(sv[1]);
}

int main() {
#ifdef __linux__
  test_slow_drain_exchange();
#endif
  test_short_socket_sndtimeo_honored();
  test_nonblocking_returns_immediately();
  test_overflow_timeout_ms_roundtrip();
  test_eof_clears_errno();
  puts("iokit_package io: ok");
  return 0;
}
"""

FILEPORT_STUB = r"""
#pragma once
namespace idroid::fileport {
inline constexpr int kPrivate = 64;
}
"""

PATH_STUB = r"""
#pragma once
#include <cstddef>
namespace idroid::path {
inline constexpr size_t kMax = 4096;
inline int resolve(const char*, bool, char*) { return -1; }
}
"""


class IokitPackageIoTest(unittest.TestCase):
    def test_exchange_deadlines(self):
        compiler = shutil.which("clang++") or shutil.which("g++")
        if not compiler:
            self.skipTest("no C++ compiler available")
        with tempfile.TemporaryDirectory(prefix="idroid-iokit-pkg-io-") as tmp:
            inc = Path(tmp) / "include"
            inc.mkdir()
            (inc / "fileport.h").write_text(FILEPORT_STUB, encoding="utf-8")
            (inc / "path.h").write_text(PATH_STUB, encoding="utf-8")
            src = Path(tmp) / "harness.cpp"
            exe = Path(tmp) / "harness"
            src.write_text(HARNESS, encoding="utf-8")
            cmd = [
                compiler, "-std=c++20", "-O1", "-pthread",
                f"-I{inc}", f"-I{ROOT}", str(src), "-o", str(exe),
            ]
            subprocess.run(cmd, check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("iokit_package io: ok", out.stdout)


if __name__ == "__main__":
    unittest.main()
