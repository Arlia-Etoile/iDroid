# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify kernel/bsd_if.cpp retries EINTR on connection_info poll() and net_route_write send()."""

import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

HARNESS = r"""
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "darwin.h"
#include "network_route.h"
#include "proc.h"
#include "trap.h"
#include "wifi.h"

namespace idroid::wifi {
CarPlayLink carplay_link() { return {}; }
bool enabled() { return false; }
bool powered() { return false; }
bool associated() { return false; }
bool control_plane() { return false; }
}  // namespace idroid::wifi

namespace idroid::proc {
int32_t self_pid() { return 42; }
Transfers& transfers() {
  static Transfers value{};
  return value;
}
}  // namespace idroid::proc

namespace idroid::path {
const char* root() { return "/"; }
size_t root_len() { return 1; }
}  // namespace idroid::path

namespace idroid::trap {
static NetworkRoute fixture;
NetworkRoute network_route() { return fixture; }
bool copy_in(void* dst, uint64_t src, size_t n) {
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
uint32_t net_guest_ifindex_to_host(uint32_t) { return 0; }
uint32_t net_host_ifindex_to_guest(uint32_t) { return 0; }
bool net_loopback(const sockaddr_storage&) { return true; }
bool net_multipath(int) { return false; }
bool net_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out);
Sys net_route_write(int fd, uint64_t buf, size_t len);
}  // namespace idroid::trap

namespace {
int g_poll_target = -1;
int g_poll_calls = 0;
int g_poll_eintr = 0;
int g_poll_hard_err = 0;

int g_send_target = -1;
int g_send_calls = 0;
int g_send_eintr = 0;
int g_send_hard_err = 0;

struct ConnInfoReq {
  uint32_t cid, flags, index;
  int32_t error;
  uint64_t src;
  uint32_t src_len, pad;
  uint64_t dst;
  uint32_t dst_len, aux_type;
  uint64_t aux;
  uint32_t aux_len, pad2;
};
}  // namespace

extern "C" int __real_poll(struct pollfd*, nfds_t, int);
extern "C" int __wrap_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
  if (nfds == 1 && fds && fds[0].fd == g_poll_target) {
    ++g_poll_calls;
    if (g_poll_hard_err) {
      errno = g_poll_hard_err;
      return -1;
    }
    if (g_poll_eintr > 0) {
      --g_poll_eintr;
      errno = EINTR;
      return -1;
    }
  }
  return __real_poll(fds, nfds, timeout);
}

extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* buf, size_t len, int flags) {
  if (fd == g_send_target) {
    ++g_send_calls;
    if (g_send_hard_err) {
      errno = g_send_hard_err;
      return -1;
    }
    if (g_send_eintr > 0) {
      --g_send_eintr;
      errno = EINTR;
      return -1;
    }
  }
  return __real_send(fd, buf, len, flags);
}

int main() {
  namespace d = idroid::darwin;
  // 1. Create a connected loopback TCP pair for SIOCGCONNINFO64 (0xc0407398u).
  int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listener < 0 || client < 0) return 1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t alen = sizeof addr;
  if (bind(listener, reinterpret_cast<sockaddr*>(&addr), alen) != 0 ||
      listen(listener, 1) != 0 ||
      getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &alen) != 0 ||
      connect(client, reinterpret_cast<sockaddr*>(&addr), alen) != 0) {
    fprintf(stderr, "loopback TCP setup failed: %d\n", errno);
    return 2;
  }
  int server = accept(listener, nullptr, nullptr);
  close(listener);
  if (server < 0) return 3;

  // Retry EINTR twice on poll() and return CIF_CONNECTED | CIF_PREFERRED.
  uint8_t src_buf[32]{}, dst_buf[32]{};
  ConnInfoReq req{};
  req.src = reinterpret_cast<uint64_t>(src_buf);
  req.src_len = sizeof src_buf;
  req.dst = reinterpret_cast<uint64_t>(dst_buf);
  req.dst_len = sizeof dst_buf;
  g_poll_target = client;
  g_poll_calls = 0;
  g_poll_eintr = 2;
  g_poll_hard_err = 0;
  idroid::trap::Sys out{};
  bool handled = idroid::trap::net_ioctl(client, 0xc0407398u, reinterpret_cast<uint64_t>(&req), &out);
  if (!handled || out.err || g_poll_calls != 3 || req.flags != (0x2u | 0x80u) || req.index != 1u ||
      req.error != 0) {
    fprintf(stderr, "conninfo EINTR retry failed: handled=%d err=%d calls=%d flags=0x%x idx=%u\n",
            handled, out.err, g_poll_calls, req.flags, req.index);
    return 4;
  }

  // Non-EINTR poll error must still propagate immediately.
  g_poll_calls = 0;
  g_poll_eintr = 0;
  g_poll_hard_err = EIO;
  handled = idroid::trap::net_ioctl(client, 0xc0407398u, reinterpret_cast<uint64_t>(&req), &out);
  g_poll_target = -1;
  g_poll_hard_err = 0;
  close(client);
  close(server);
  if (!handled || out.err != d::err(EIO) || g_poll_calls != 1) {
    fprintf(stderr, "conninfo non-EINTR failed: handled=%d err=%d calls=%d\n",
            handled, out.err, g_poll_calls);
    return 5;
  }

  // 2. net_route_write() retries EINTR twice on send() and delivers the RTF_DONE reply.
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv) != 0) return 6;
  uint8_t msg[92]{};
  uint16_t sz = sizeof msg;
  memcpy(msg, &sz, 2);
  msg[2] = 5;  // RTM_VERSION
  g_send_target = sv[0];
  g_send_calls = 0;
  g_send_eintr = 2;
  g_send_hard_err = 0;
  out = idroid::trap::net_route_write(sv[0], reinterpret_cast<uint64_t>(msg), sizeof msg);
  uint8_t got[92]{};
  ssize_t r = recv(sv[1], got, sizeof got, MSG_DONTWAIT);
  if (out.err || out.v0 != 92 || g_send_calls != 3 || r != 92 || (got[8] & 0x40u) == 0) {
    fprintf(stderr, "route_write EINTR failed: err=%d v0=%llu calls=%d r=%zd flags=0x%x\n",
            out.err, static_cast<unsigned long long>(out.v0), g_send_calls, r, got[8]);
    return 7;
  }

  // Non-EINTR send error (EAGAIN) must still fail immediately.
  g_send_calls = 0;
  g_send_eintr = 0;
  g_send_hard_err = EAGAIN;
  out = idroid::trap::net_route_write(sv[0], reinterpret_cast<uint64_t>(msg), sizeof msg);
  g_send_target = -1;
  g_send_hard_err = 0;
  close(sv[0]);
  close(sv[1]);
  if (out.err != d::EAGAIN_ || g_send_calls != 1) {
    fprintf(stderr, "route_write non-EINTR failed: err=%d calls=%d\n", out.err, g_send_calls);
    return 8;
  }

  puts("bsd_if poll/send EINTR: ok");
  return 0;
}
"""


class BsdIfEintrTest(unittest.TestCase):
    def test_conninfo_poll_and_route_write_send_retry_eintr(self):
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
                cxx, "-std=gnu++20", "-O2", "-fno-exceptions", "-fno-rtti",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-I", os.path.join(REPO, "kernel"),
                "-Wl,--wrap=poll,--wrap=send",
                src,
                os.path.join(REPO, "kernel", "bsd_if.cpp"),
                os.path.join(REPO, "kernel", "device_id.cpp"),
                os.path.join(REPO, "kernel", "darwin.cpp"),
                "-o", exe,
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([exe], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
