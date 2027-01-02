# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI.resolveHost measures elapsed_ms with monotonic uptime."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SWIFT_SRC = ROOT / "guest/daemon/Daemon/GuestAPI+NetworkConfig.swift"


def extract_resolve_host(source: str) -> str:
    match = re.search(r"(    static func resolveHost\([\s\S]*?\n    \}\n)", source)
    if not match:
        raise AssertionError("could not locate resolveHost in GuestAPI+NetworkConfig.swift")
    return match.group(1)


HARNESS = """// SPDX-License-Identifier: GPL-3.0-or-later
import Foundation
#if canImport(Glibc)
import Glibc
private let streamSockType = Int32(SOCK_STREAM.rawValue)
#else
private let streamSockType = SOCK_STREAM
#endif

struct FakeDate {
    static var nowSeconds: Double = 1_700_000_000.0
    let seconds: Double
    init() { seconds = FakeDate.nowSeconds }
    func timeIntervalSince(_ other: FakeDate) -> Double { seconds - other.seconds }
}

struct FakeDispatchTime {
    static var nowNs: UInt64 = 10_000_000_000
    let uptimeNanoseconds: UInt64
    static func now() -> FakeDispatchTime { FakeDispatchTime(uptimeNanoseconds: nowNs) }
}

enum GuestAPI {
    private struct ResolvedAddress {
        let text: String
        let family: Int32
        let storage: Data
    }

    private final class ResolutionResult: @unchecked Sendable {
        private let lock = NSLock()
        private var value: (status: Int32, addresses: [ResolvedAddress])?
        func set(_ status: Int32, _ addresses: [ResolvedAddress]) {
            lock.withLock { value = (status, addresses) }
        }
        func get() -> (status: Int32, addresses: [ResolvedAddress])? {
            lock.withLock { value }
        }
    }

    private static var onResolve: (() -> Void)?

    private static func numericHost(_ address: UnsafePointer<sockaddr>, length: socklen_t) -> String {
        "127.0.0.1"
    }

    private static func connectTest(_ address: ResolvedAddress) -> [String: Any] {
        ["connect": "connected"]
    }

    private static func fakeGetAddrInfo(
        _ host: String,
        _ service: String?,
        _ hints: inout addrinfo,
        _ list: inout UnsafeMutablePointer<addrinfo>?
    ) -> Int32 {
        onResolve?()
        return EAI_NONAME
    }

    private static func fakeFreeAddrInfo(_ list: UnsafeMutablePointer<addrinfo>?) {}

    static func runCase(
        name: String,
        wallDelta: Double,
        uptimeDeltaNs: Int64,
        expectElapsedMs: Int
    ) throws {
        FakeDate.nowSeconds = 1_700_000_000.0
        FakeDispatchTime.nowNs = 10_000_000_000
        onResolve = {
            FakeDate.nowSeconds += wallDelta
            if uptimeDeltaNs >= 0 {
                FakeDispatchTime.nowNs += UInt64(uptimeDeltaNs)
            } else {
                let sub = UInt64(-uptimeDeltaNs)
                FakeDispatchTime.nowNs = FakeDispatchTime.nowNs >= sub ? FakeDispatchTime.nowNs - sub : 0
            }
        }
        let reply = try resolveHost("example.invalid", family: AF_INET, port: nil, firstOnly: true, timeout: 1.0)
        guard let elapsed = reply["elapsed_ms"] as? Int else {
            throw NSError(domain: "test", code: 1, userInfo: [NSLocalizedDescriptionKey: "\\(name): missing elapsed_ms"])
        }
        guard elapsed == expectElapsedMs else {
            throw NSError(
                domain: "test",
                code: 2,
                userInfo: [NSLocalizedDescriptionKey: "\\(name): expected elapsed_ms=\\(expectElapsedMs), got \\(elapsed)"]
            )
        }
        print("ok \\(name): elapsed_ms=\\(elapsed)")
    }

__METHOD__
}

@main
struct Runner {
    static func main() throws {
        try GuestAPI.runCase(name: "normal", wallDelta: 0.042, uptimeDeltaNs: 42_900_000, expectElapsedMs: 42)
        try GuestAPI.runCase(name: "wall_jump_forward", wallDelta: 3600.0, uptimeDeltaNs: 120_000_000, expectElapsedMs: 120)
        try GuestAPI.runCase(name: "wall_jump_backward", wallDelta: -3600.0, uptimeDeltaNs: 85_000_000, expectElapsedMs: 85)
        try GuestAPI.runCase(name: "monotonic_clamp_zero", wallDelta: 0.0, uptimeDeltaNs: -1_000_000, expectElapsedMs: 0)
        print("test_resolve_host_monotonic: ok")
    }
}
"""


class ResolveHostMonotonicTest(unittest.TestCase):
    def test_elapsed_ms_ignores_wall_clock_jumps(self) -> None:
        swiftc = shutil.which("swiftc")
        if not swiftc:
            self.skipTest("swiftc unavailable")
        method = extract_resolve_host(SWIFT_SRC.read_text(encoding="utf-8"))
        # Redirect clock and resolver calls in the extracted production method.
        adapted = (
            method.replace("Date()", "FakeDate()")
            .replace("DispatchTime.now()", "FakeDispatchTime.now()")
            .replace("hints.ai_socktype = SOCK_STREAM", "hints.ai_socktype = streamSockType")
            .replace("getaddrinfo(", "fakeGetAddrInfo(")
            .replace("freeaddrinfo(", "fakeFreeAddrInfo(")
        )
        source = HARNESS.replace("__METHOD__", adapted)
        with tempfile.TemporaryDirectory() as td:
            swift_file = Path(td) / "test.swift"
            binary = Path(td) / "test_bin"
            swift_file.write_text(source, encoding="utf-8")
            comp = subprocess.run(
                [swiftc, "-parse-as-library", str(swift_file), "-o", str(binary)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
