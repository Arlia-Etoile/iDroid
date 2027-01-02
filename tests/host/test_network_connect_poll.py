# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI+NetworkConfig connectTest poll EINTR, deadline, and error handling."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/GuestAPI+NetworkConfig.swift"


def extract_connect_test_swift() -> str:
    src = SOURCE.read_text()
    num_fn = src[src.index("    private static func numericHost("):
                 src.index("    /// A non-blocking connect")]
    conn_fn = src[src.index("    /// A non-blocking connect"):
                  src.index("\n}", src.index("    /// A non-blocking connect"))]
    patched_conn = (
        conn_fn
        .replace("private static func", "static func")
        .replace("DispatchTime.now()", "FakeClock.now()")
        .replace("connect(descriptor,", "hookConnect(descriptor,")
        .replace("poll(&poller,", "hookPoll(&poller,")
        .replace("getsockopt(descriptor,", "hookGetsockopt(descriptor,")
    )
    return """
import Foundation

struct ResolvedAddress {
    let text: String
    let family: Int32
    let storage: Data
}

struct FakeTime {
    let uptimeNanoseconds: UInt64
}

enum FakeClock {
    static var ns: UInt64 = 10_000_000_000
    static func now() -> FakeTime { FakeTime(uptimeNanoseconds: ns) }
}

var gMode = 0
var gPollCalls = 0
var gPollTimeouts: [Int32] = []

func hookConnect(_ fd: Int32, _ addr: UnsafePointer<sockaddr>!, _ len: socklen_t) -> Int32 {
    if gMode == 0 {
        return 0
    }
    if gMode == 1 || gMode == 2 || gMode == 3 || gMode == 4 {
        errno = EINPROGRESS
        return -1
    }
    return Darwin.connect(fd, addr, len)
}

func hookPoll(_ pfd: UnsafeMutablePointer<pollfd>!, _ nfds: nfds_t, _ timeout: Int32) -> Int32 {
    gPollCalls += 1
    gPollTimeouts.append(timeout)
    if gMode == 1 {
        if gPollCalls == 1 {
            FakeClock.ns += 600_000_000
            errno = EINTR
            return -1
        }
        FakeClock.ns += 250_000_000
        pfd.pointee.revents = Int16(POLLOUT)
        return 1
    }
    if gMode == 2 {
        errno = ENOMEM
        return -1
    }
    if gMode == 3 {
        pfd.pointee.revents = Int16(POLLOUT)
        return 1
    }
    if gMode == 4 {
        FakeClock.ns += 700_000_000
        errno = EINTR
        return -1
    }
    return Darwin.poll(pfd, nfds, timeout)
}

func hookGetsockopt(_ fd: Int32, _ level: Int32, _ opt: Int32,
                    _ val: UnsafeMutableRawPointer!, _ len: UnsafeMutablePointer<socklen_t>!) -> Int32 {
    if gMode == 1 {
        val.assumingMemoryBound(to: Int32.self).pointee = 0
        return 0
    }
    if gMode == 3 {
        errno = EBADF
        return -1
    }
    return Darwin.getsockopt(fd, level, opt, val, len)
}

enum GuestAPI {
""" + num_fn.replace("private static func", "static func") + patched_conn + """
}

func expect(_ condition: Bool, _ msg: String) {
    if !condition {
        fputs("FAIL: \\(msg)\\n", stderr)
        exit(1)
    }
}

var sa = sockaddr_in()
sa.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
sa.sin_family = sa_family_t(AF_INET)
sa.sin_port = in_port_t(80).bigEndian
sa.sin_addr.s_addr = UInt32(0x7f000001).bigEndian
let addr = ResolvedAddress(text: "127.0.0.1", family: AF_INET, storage: withUnsafeBytes(of: &sa) { Data($0) })

// 0. Immediate connect() success skips poll().
gMode = 0; gPollCalls = 0; gPollTimeouts = []; FakeClock.ns = 10_000_000_000
let r0 = GuestAPI.connectTest(addr)
expect(r0["connect"] as? String == "connected", "immediate connect should report connected")
expect(gPollCalls == 0, "immediate connect should not call poll")
print("CASE0_IMMEDIATE: connect=\\(r0["connect"] ?? "nil") poll_calls=\\(gPollCalls)")

// 1. EINTR retries poll() with shrinking remaining monotonic timeout and succeeds.
gMode = 1; gPollCalls = 0; gPollTimeouts = []; FakeClock.ns = 10_000_000_000
let r1 = GuestAPI.connectTest(addr)
expect(r1["connect"] as? String == "connected", "EINTR retry should succeed")
expect(gPollCalls == 2, "expected 2 poll calls")
expect(gPollTimeouts == [2000, 1400], "expected shrinking timeouts [2000, 1400], got \\(gPollTimeouts)")
expect(r1["connect_ms"] as? Int == 850, "expected connect_ms == 850, got \\(r1["connect_ms"] ?? "nil")")
print("CASE1_EINTR_RETRY: connect=\\(r1["connect"] ?? "nil") timeouts=\\(gPollTimeouts) connect_ms=\\(r1["connect_ms"] ?? "nil")")

// 2. Non-EINTR poll failure reports error instead of timeout.
gMode = 2; gPollCalls = 0; gPollTimeouts = []; FakeClock.ns = 10_000_000_000
let r2 = GuestAPI.connectTest(addr)
expect(r2["connect"] as? String == "error", "poll ENOMEM should report error")
expect(r2["connect_error"] as? String == String(cString: strerror(ENOMEM)), "unexpected poll error message")
print("CASE2_POLL_ERR: connect=\\(r2["connect"] ?? "nil") err=\\(r2["connect_error"] ?? "nil")")

// 3. getsockopt failure reports error instead of falsely reporting connected.
gMode = 3; gPollCalls = 0; gPollTimeouts = []; FakeClock.ns = 10_000_000_000
let r3 = GuestAPI.connectTest(addr)
expect(r3["connect"] as? String == "error", "getsockopt EBADF should report error")
expect(r3["connect_error"] as? String == String(cString: strerror(EBADF)), "unexpected getsockopt error message")
print("CASE3_GETSOCKOPT_ERR: connect=\\(r3["connect"] ?? "nil") err=\\(r3["connect_error"] ?? "nil")")

// 4. Repeated EINTR stops once the 2000 ms monotonic budget is exhausted.
gMode = 4; gPollCalls = 0; gPollTimeouts = []; FakeClock.ns = 10_000_000_000
let r4 = GuestAPI.connectTest(addr)
expect(r4["connect"] as? String == "timeout", "exhausted EINTR loop should report timeout")
expect(gPollTimeouts == [2000, 1300, 600], "expected [2000, 1300, 600], got \\(gPollTimeouts)")
print("CASE4_EINTR_DEADLINE: connect=\\(r4["connect"] ?? "nil") timeouts=\\(gPollTimeouts)")

print("network_connect_poll: ok")
"""


class NetworkConnectPollTest(unittest.TestCase):
    @unittest.skipUnless(
        sys.platform == "darwin" and shutil.which(os.environ.get("SWIFTC", "swiftc")),
        "requires Darwin swiftc",
    )
    def test_connect_test_eintr_deadline_and_errors(self):
        swiftc = os.environ.get("SWIFTC", "swiftc")
        source = extract_connect_test_swift()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "network_connect_poll.swift"
            exe = Path(tmp) / "network_connect_poll"
            src.write_text(source)
            subprocess.run([swiftc, "-O", str(src), "-o", str(exe)], check=True)
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("network_connect_poll: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
