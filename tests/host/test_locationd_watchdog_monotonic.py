#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestLocationdWatchdog uses monotonic DispatchTime for its startup period."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
WATCHDOG_SWIFT = ROOT / "guest/daemon/Daemon/GuestLocationdWatchdog.swift"

HARNESS = r"""
import Foundation

final class TestDate {
    static var nowSeconds: TimeInterval = 1_700_000_000
    let seconds: TimeInterval
    init() { self.seconds = Self.nowSeconds }
    func timeIntervalSince(_ other: TestDate) -> TimeInterval { seconds - other.seconds }
}

enum TestDispatchTime: Comparable {
    case ns(UInt64)
    static var nowNs: UInt64 = 1_000_000_000_000
    static func now() -> TestDispatchTime { .ns(nowNs) }
    static func + (lhs: TestDispatchTime, rhs: DispatchTimeInterval) -> TestDispatchTime {
        let base: UInt64
        switch lhs { case .ns(let v): base = v }
        switch rhs {
        case .seconds(let s): return .ns(base + UInt64(s) * 1_000_000_000)
        case .milliseconds(let m): return .ns(base + UInt64(m) * 1_000_000)
        default: fatalError("unexpected interval")
        }
    }
    static func < (lhs: TestDispatchTime, rhs: TestDispatchTime) -> Bool {
        switch (lhs, rhs) { case (.ns(let a), .ns(let b)): return a < b }
    }
}

final class FakeCLLocationManager {
    static func locationServicesEnabled() -> Bool { true }
}

func listProcesses(filter: String) throws -> [String: Any] { ["processes": []] }

@main
struct Main {
    static func main() {
        let w = GuestLocationdWatchdog()
        // 1. Forward wall-clock jump (+600 s) right after boot must NOT drop startup polling to 60 s.
        TestDate.nowSeconds += 600
        TestDispatchTime.nowNs += 15 * 1_000_000_000
        precondition(w.probeNextInterval(restarted: false) == .seconds(15),
                     "expected 15 s startup interval after forward wall-clock jump")

        // 2. Backward wall-clock jump (-600 s) must NOT pin the watchdog on 15 s past 300 s uptime.
        TestDate.nowSeconds -= 1200
        TestDispatchTime.nowNs += 285 * 1_000_000_000
        precondition(w.probeNextInterval(restarted: false) == .seconds(60),
                     "expected 60 s steady interval once 300 s monotonic uptime elapses")

        // 3. Restart path always retries after 1 s regardless of startup window.
        precondition(w.probeNextInterval(restarted: true) == .seconds(1),
                     "expected 1 s interval after restart")

        print("locationd watchdog monotonic: ok")
    }
}
"""


def build_source(watchdog_src: str) -> str:
    # Replace only framework types so the real deadline fields and branch run unchanged.
    body = watchdog_src
    for imp in ("import CoreLocation\n", "import Darwin\n", "import Foundation\n", "import IcliKit\n"):
        body = body.replace(imp, "")
    body = body.replace("CLLocationManager", "FakeCLLocationManager")
    body = body.replace("DispatchTime.now()", "TestDispatchTime.now()")
    body = body.replace("Date()", "TestDate()")
    # Expose the exact `let next: ...` expression from check() for deterministic unit testing.
    start = body.index("        let next: DispatchTimeInterval =")
    end = body.index("        queue.asyncAfter(", start)
    next_block = body[start:end]
    body = body.replace(
        "    func startOnStartup()",
        f"    func probeNextInterval(restarted: Bool) -> DispatchTimeInterval {{\n{next_block}        return next\n    }}\n\n    func startOnStartup()",
    )
    # Remove real DispatchQueue.asyncAfter / restartLocationd bodies that depend on IcliKit/CoreLocation.
    body = body.replace("        queue.asyncAfter(deadline: .now() + Self.startupInterval) { self.check() }", "")
    body = body.replace("        queue.asyncAfter(deadline: .now() + next) { self.check() }", "")
    check_start = body.index("    private func check() {")
    check_end = body.index("    /// Whether a locationd was killed.")
    body = body[:check_start] + body[check_end:]
    restart_start = body.index("    private func restartLocationd() -> Bool {")
    body = body[:restart_start] + "}\n"
    return HARNESS + "\n" + body


class LocationdWatchdogMonotonicTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("swiftc"), "requires swiftc")
    def test_startup_period_ignores_wall_clock_jumps(self):
        src = WATCHDOG_SWIFT.read_text()
        self.assertNotIn("Date(", src)
        self.assertIn("DispatchTime.now()", src)
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            swift_file = t / "main.swift"
            bin_file = t / "test_bin"
            swift_file.write_text(build_source(src))
            subprocess.run(["swiftc", "-parse-as-library", str(swift_file), "-o", str(bin_file)], check=True)
            out = subprocess.check_output([str(bin_file)], text=True)
            self.assertIn("locationd watchdog monotonic: ok", out)


if __name__ == "__main__":
    unittest.main()
