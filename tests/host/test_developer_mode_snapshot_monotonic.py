#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestDeveloperModeSnapshot uses monotonic DispatchTime for cache staleness."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SNAPSHOT_SWIFT = ROOT / "guest/daemon/Daemon/GuestDeveloperModeSnapshot.swift"

HARNESS = r"""
import Foundation

final class TestDate {
    static var nowSeconds: TimeInterval = 1_700_000_000
    let seconds: TimeInterval
    init() { self.seconds = Self.nowSeconds }
    func timeIntervalSince(_ other: TestDate) -> TimeInterval { seconds - other.seconds }
}

enum TestDispatchTimeInterval {
    case seconds(Int)
    case milliseconds(Int)
    case nanoseconds(Int)

    var nanos: UInt64 {
        switch self {
        case .seconds(let s): return UInt64(s) * 1_000_000_000
        case .milliseconds(let ms): return UInt64(ms) * 1_000_000
        case .nanoseconds(let ns): return UInt64(ns)
        }
    }
}

struct TestDispatchTime: Comparable {
    static var uptimeNs: UInt64 = 10_000_000_000
    let uptimeNanoseconds: UInt64

    static func now() -> TestDispatchTime {
        TestDispatchTime(uptimeNanoseconds: uptimeNs)
    }

    static func + (lhs: TestDispatchTime, rhs: TestDispatchTimeInterval) -> TestDispatchTime {
        TestDispatchTime(uptimeNanoseconds: lhs.uptimeNanoseconds + rhs.nanos)
    }

    static func < (lhs: TestDispatchTime, rhs: TestDispatchTime) -> Bool {
        lhs.uptimeNanoseconds < rhs.uptimeNanoseconds
    }
}

final class TestDispatchQueue {
    enum QoSClass { case utility }
    static var pending: [() -> Void] = []
    static func global(qos: QoSClass) -> TestDispatchQueue { TestDispatchQueue() }
    func async(_ work: @escaping () -> Void) { Self.pending.append(work) }
    static func runOne() {
        let block = pending.removeFirst()
        block()
    }
}

var fetchCount = 0
var nextStatus: [String: Any] = ["enabled": true, "seq": 1]
func developerModeStatus() throws -> [String: Any] {
    fetchCount += 1
    return nextStatus
}
"""

DRIVER = r"""
let snap = GuestDeveloperModeSnapshot()

// 1. Cold start schedules one background fetch and returns empty until complete.
snap.startOnStartup()
precondition(TestDispatchQueue.pending.count == 1, "expected 1 initial fetch")
precondition(snap.current().isEmpty, "expected empty status before initial fetch finishes")
precondition(TestDispatchQueue.pending.count == 1, "expected no duplicate fetch while in flight")
TestDispatchQueue.runOne()
precondition(fetchCount == 1, "expected fetchCount == 1 after initial completion")
precondition(snap.current()["seq"] as? Int == 1, "expected cached seq == 1")
precondition(TestDispatchQueue.pending.isEmpty, "expected fresh cache to avoid refetch")

// 2. Forward wall-clock jump (+600 s) with only 5 s monotonic advance must keep cache fresh.
TestDate.nowSeconds += 600
TestDispatchTime.uptimeNs += 5_000_000_000
nextStatus = ["enabled": false, "seq": 2]
precondition(snap.current()["seq"] as? Int == 1, "expected seq == 1 during forward clock jump")
precondition(TestDispatchQueue.pending.isEmpty, "expected no refetch on forward wall-clock jump")

// 3. Monotonic advance past 30 s (even after a backward wall-clock jump of -1200 s) must refresh.
TestDate.nowSeconds -= 1200
TestDispatchTime.uptimeNs += 26_000_000_000
precondition(snap.current()["seq"] as? Int == 1, "expected stale cache returned while refreshing")
precondition(TestDispatchQueue.pending.count == 1, "expected refetch after >30 s monotonic uptime despite backward wall-clock jump")
TestDispatchQueue.runOne()
precondition(fetchCount == 2, "expected fetchCount == 2 after monotonic expiry")
precondition(snap.current()["seq"] as? Int == 2, "expected refreshed seq == 2")

// 4. Exact boundary (30 s) remains fresh until strictly past maximumAge.
TestDispatchTime.uptimeNs += 30_000_000_000
_ = snap.current()
precondition(TestDispatchQueue.pending.isEmpty, "expected cache fresh at exact 30 s boundary")
TestDispatchTime.uptimeNs += 1
_ = snap.current()
precondition(TestDispatchQueue.pending.count == 1, "expected cache stale past 30 s boundary")
TestDispatchQueue.runOne()
precondition(fetchCount == 3, "expected fetchCount == 3")

print("developer_mode_snapshot_monotonic: ok")
"""


def run_snapshot_test(source_path: Path) -> subprocess.CompletedProcess[str]:
    source = source_path.read_text(encoding="utf-8")
    for needle in ("import IcliKit\n", "import IcliSystem\n", "import VphonedNative\n"):
        source = source.replace(needle, "")
    source = re.sub(r"\bDate\b", "TestDate", source)
    source = re.sub(r"\bDispatchTimeInterval\b", "TestDispatchTimeInterval", source)
    source = re.sub(r"\bDispatchTime\b", "TestDispatchTime", source)
    source = re.sub(r"\bDispatchQueue\b", "TestDispatchQueue", source)
    with tempfile.TemporaryDirectory() as tmp:
        main_swift = Path(tmp) / "main.swift"
        main_swift.write_text(HARNESS + "\n" + source + "\n" + DRIVER, encoding="utf-8")
        return subprocess.run(
            ["swift", str(main_swift)],
            capture_output=True,
            text=True,
            timeout=60,
        )


@unittest.skipUnless(shutil.which("swift"), "swift compiler not installed")
class DeveloperModeSnapshotMonotonicTest(unittest.TestCase):
    def test_monotonic_cache_expiry_across_wall_clock_jumps(self) -> None:
        result = run_snapshot_test(SNAPSHOT_SWIFT)
        self.assertEqual(
            result.returncode,
            0,
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}",
        )
        self.assertIn("developer_mode_snapshot_monotonic: ok", result.stdout)


if __name__ == "__main__":
    unittest.main()
