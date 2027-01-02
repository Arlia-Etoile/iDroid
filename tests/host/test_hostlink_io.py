# SPDX-License-Identifier: GPL-3.0-or-later

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r"""
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "kernel/hostlink_io.h"

static std::atomic<int> g_signals{0};
static void on_sigusr1(int) { g_signals.fetch_add(1, std::memory_order_relaxed); }

static int64_t elapsed_ms_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}

static size_t fill_socket_buffer(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  assert(flags >= 0);
  assert(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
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

static void test_zero_and_normal() {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  assert(idroid::hostlink_io::write_all_deadline(fds[0], nullptr, 0, 50'000));
  const char msg[] = "hostlink-ok";
  assert(idroid::hostlink_io::write_all_deadline(fds[0], msg, sizeof msg, 200'000));
  char got[sizeof msg]{};
  assert(recv(fds[1], got, sizeof got, 0) == static_cast<ssize_t>(sizeof got));
  assert(memcmp(got, msg, sizeof msg) == 0);
  close(fds[0]);
  close(fds[1]);
}

static void test_eintr_storm_and_deadline() {
  g_signals.store(0, std::memory_order_relaxed);
  struct sigaction sa{};
  sa.sa_handler = on_sigusr1;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  struct sigaction old_sa{};
  assert(sigaction(SIGUSR1, &sa, &old_sa) == 0);

  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  int buf_sz = 4096;
  setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz);
  setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz);
  (void)fill_socket_buffer(fds[0]);

  std::atomic<bool> done{false};
  std::atomic<bool> ok{true};
  std::atomic<int> err{0};
  std::atomic<int64_t> elapsed{0};
  std::atomic<pthread_t> tid{};
  std::atomic<bool> ready{false};
  const char payload[64] = {};

  std::thread sender([&] {
    tid.store(pthread_self(), std::memory_order_release);
    ready.store(true, std::memory_order_release);
    auto start = std::chrono::steady_clock::now();
    bool res = idroid::hostlink_io::write_all_deadline(fds[0], payload, sizeof payload, 150'000);
    err.store(errno, std::memory_order_release);
    ok.store(res, std::memory_order_release);
    elapsed.store(elapsed_ms_since(start), std::memory_order_release);
    done.store(true, std::memory_order_release);
  });
  while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();

  for (int i = 0; i < 12 && !done.load(std::memory_order_acquire); ++i) {
    usleep(35'000);
    if (done.load(std::memory_order_acquire)) break;
    pthread_kill(tid.load(std::memory_order_acquire), SIGUSR1);
  }
  sender.join();
  assert(!ok.load(std::memory_order_acquire));
  assert(err.load(std::memory_order_acquire) == EAGAIN ||
         err.load(std::memory_order_acquire) == EWOULDBLOCK);
  assert(g_signals.load(std::memory_order_acquire) >= 1);
  assert(elapsed.load(std::memory_order_acquire) >= 130);
  assert(elapsed.load(std::memory_order_acquire) < 300);

  timeval after{};
  socklen_t len = sizeof after;
  assert(getsockopt(fds[0], SOL_SOCKET, SO_SNDTIMEO, &after, &len) == 0);
  assert(after.tv_sec == 0 && after.tv_usec == 0);

  assert(sigaction(SIGUSR1, &old_sa, nullptr) == 0);
  close(fds[0]);
  close(fds[1]);
}

static void test_slow_drain_deadline(bool nonblock_fd) {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  int buf_sz = 4096;
  setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz);
  setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz);
  const size_t prefilled = fill_socket_buffer(fds[0]);
  if (nonblock_fd) {
    int flags = fcntl(fds[0], F_GETFL, 0);
    assert(flags >= 0 && fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) == 0);
  }

  std::vector<uint8_t> payload(prefilled + 65536, 0x33);
  std::atomic<bool> done{false};
  std::atomic<bool> ok{true};
  std::atomic<int64_t> elapsed{0};
  std::atomic<size_t> drained{0};
  std::atomic<size_t> payload_bytes{0};

  std::thread reader([&] {
    uint8_t chunk[4096];
    for (int i = 0; i < 8 && !done.load(std::memory_order_acquire); ++i) {
      usleep(45'000);
      if (done.load(std::memory_order_acquire)) break;
      ssize_t n = recv(fds[1], chunk, sizeof chunk, MSG_DONTWAIT);
      if (n > 0) {
        drained.fetch_add(static_cast<size_t>(n), std::memory_order_relaxed);
        for (ssize_t k = 0; k < n; ++k) {
          if (chunk[k] == 0x33) payload_bytes.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  });

  auto start = std::chrono::steady_clock::now();
  ok.store(idroid::hostlink_io::write_all_deadline(fds[0], payload.data(), payload.size(), 150'000),
           std::memory_order_release);
  elapsed.store(elapsed_ms_since(start), std::memory_order_release);
  done.store(true, std::memory_order_release);
  reader.join();

  assert(!ok.load(std::memory_order_acquire));
  assert(drained.load(std::memory_order_acquire) >= 4096);
  // Confirm partial sends wrote new payload bytes once the peer drained the prefill.
  assert(payload_bytes.load(std::memory_order_acquire) > 0);
  assert(elapsed.load(std::memory_order_acquire) >= 130);
  assert(elapsed.load(std::memory_order_acquire) < 300);

  close(fds[0]);
  close(fds[1]);
}

static void test_closed_peer() {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  close(fds[1]);
  const char msg[] = "bye";
  assert(!idroid::hostlink_io::write_all_deadline(fds[0], msg, sizeof msg, 200'000));
  close(fds[0]);
}

int main() {
  test_zero_and_normal();
  test_eintr_storm_and_deadline();
#ifdef __linux__
  test_slow_drain_deadline(false);
#else
  // On macOS, MSG_DONTWAIT ignores nonblocking semantics for send() larger than SO_SNDBUF.
  test_slow_drain_deadline(true);
#endif
  test_closed_peer();
  puts("hostlink_io deadline: ok");
  return 0;
}
"""


class HostlinkIoTest(unittest.TestCase):
    def test_write_all_deadline(self):
        compiler = shutil.which("clang++") or shutil.which("g++")
        if not compiler:
            self.skipTest("no C++ compiler available")
        with tempfile.TemporaryDirectory(prefix="idroid-hostlink-io-") as tmp:
            src = Path(tmp) / "harness.cpp"
            exe = Path(tmp) / "harness"
            src.write_text(HARNESS, encoding="utf-8")
            cmd = [compiler, "-std=c++20", "-O1", "-pthread", f"-I{ROOT}", str(src), "-o", str(exe)]
            subprocess.run(cmd, check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("hostlink_io deadline: ok", out.stdout)


if __name__ == "__main__":
    unittest.main()
