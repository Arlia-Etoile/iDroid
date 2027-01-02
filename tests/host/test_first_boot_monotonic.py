# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI.waitForFirstBootSettle uses monotonic uptime instead of Date()."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/GuestAPI+FirstBoot.swift"


def extract_wait_swift() -> str:
    src = SOURCE.read_text(encoding="utf-8")
    start = src.index("    private static func waitForFirstBootSettle(")
    end = src.index("\n    private static func firstBootSample(", start)
    fn = (
        src[start:end]
        .replace("private static func waitForFirstBootSettle(", "static func waitForFirstBootSettle(")
        .replace("Date()", "FakeWallClock.now()")
        .replace("ProcessInfo.processInfo", "FakeProcessInfo.processInfo")
        .replace("Thread.sleep(forTimeInterval: poll)", "hookSleep(poll)")
    )
    return """
import Foundation

enum GuestAPIError: Error {
    case invalidRequest(String, hint: String)
}

enum FakeWallClock {
    static var time: TimeInterval = 1_700_000_000
    static func now() -> Date { Date(timeIntervalSince1970: time) }
}

final class FakeProcessInfo {
    static let processInfo = FakeProcessInfo()
    var systemUptime: TimeInterval = 500
    func reset(_ value: TimeInterval) {
        systemUptime = value
    }
}

enum GuestFirstBootSettle {
    struct Sample {
        var time: Double
        var stagedSystemApps: Int? = 0
        var appCount: Int? = 10
        var installdPID: Int? = nil
        var installdCPUSeconds: Double? = nil
        var dataMigrationDone: Bool? = true
    }
    struct Verdict {
        var settled: Bool
        var reasons: [String]
        var installdCPUDelta: Double?
    }
    static func evaluate(_ samples: [Sample], stablePolls: Int) -> Verdict {
        let ready = gSettleAtPoll > 0 && samples.count >= gSettleAtPoll
        return Verdict(settled: ready, reasons: ready ? [] : ["waiting"], installdCPUDelta: 0)
    }
}

var gSettleAtPoll = 0
var gSampleTimes: [Double] = []
var gWallJumpAfterFirstPoll: TimeInterval = 0
var gMonoJumpBackAfterFirstPoll: TimeInterval = 0
var gSleepCalls = 0
var gMaxSleeps = 20

func number(_ params: [String: Any], _ key: String, default fallback: Double) -> Double {
    (params[key] as? NSNumber)?.doubleValue ?? fallback
}

func setupAssistantPending() -> Bool { false }
func dataMigrationDone() -> Bool? { true }

func firstBootSample(time: Double) -> GuestFirstBootSettle.Sample {
    gSampleTimes.append(time)
    if gSampleTimes.count == 1 {
        FakeWallClock.time += gWallJumpAfterFirstPoll
        FakeProcessInfo.processInfo.systemUptime -= gMonoJumpBackAfterFirstPoll
    }
    return GuestFirstBootSettle.Sample(time: time)
}

func hookSleep(_ seconds: TimeInterval) {
    gSleepCalls += 1
    if gSleepCalls > gMaxSleeps {
        fputs("FAIL: waitForFirstBootSettle exceeded sleep bound (wall-clock stall)\\n", stderr)
        exit(2)
    }
    FakeProcessInfo.processInfo.systemUptime += seconds
    FakeWallClock.time += seconds
}

enum GuestAPI {
    static let settleMaximumTimeout = 110.0
""" + fn + """
}

func resetCase(settleAtPoll: Int, wallJump: TimeInterval = 0, monoBack: TimeInterval = 0) {
    FakeWallClock.time = 1_700_000_000
    FakeProcessInfo.processInfo.reset(500)
    gSettleAtPoll = settleAtPoll
    gSampleTimes = []
    gWallJumpAfterFirstPoll = wallJump
    gMonoJumpBackAfterFirstPoll = monoBack
    gSleepCalls = 0
}

func expect(_ ok: Bool, _ msg: String) {
    if !ok {
        fputs("FAIL: \\(msg)\\n", stderr)
        exit(1)
    }
}

// 1. Forward wall-clock jump (+120 s) must not prematurely end setup.settle.
resetCase(settleAtPoll: 3, wallJump: 120)
let fwd = try GuestAPI.waitForFirstBootSettle(["timeout_ms": 20_000, "poll_ms": 5_000, "stable_polls": 3])
expect(fwd["settled"] as? Bool == true, "forward jump settled=\\(String(describing: fwd["settled"]))")
expect(fwd["polls"] as? Int == 3, "forward jump polls=\\(String(describing: fwd["polls"]))")
expect(fwd["elapsed_ms"] as? Double == 10_000, "forward jump elapsed_ms=\\(String(describing: fwd["elapsed_ms"]))")
expect(fwd["elapsed_s"] as? Double == 10.0, "forward jump elapsed_s=\\(String(describing: fwd["elapsed_s"]))")
expect(gSampleTimes == [0, 5, 10], "forward jump sample times=\\(gSampleTimes)")

// 2. Backward wall-clock jump (-120 s) must not stall past timeout or report negative elapsed.
resetCase(settleAtPoll: 0, wallJump: -120)
let bwd = try GuestAPI.waitForFirstBootSettle(["timeout_ms": 10_000, "poll_ms": 5_000, "stable_polls": 3])
expect(bwd["settled"] as? Bool == false, "backward jump settled=\\(String(describing: bwd["settled"]))")
expect(bwd["polls"] as? Int == 3, "backward jump polls=\\(String(describing: bwd["polls"]))")
expect(bwd["elapsed_ms"] as? Double == 10_000, "backward jump elapsed_ms=\\(String(describing: bwd["elapsed_ms"]))")
expect(bwd["elapsed_s"] as? Double == 10.0, "backward jump elapsed_s=\\(String(describing: bwd["elapsed_s"]))")
expect(gSampleTimes == [0, 5, 10], "backward jump sample times=\\(gSampleTimes)")

// 3. Normal timeout stops before sleeping past the requested budget.
resetCase(settleAtPoll: 0)
let timedOut = try GuestAPI.waitForFirstBootSettle(["timeout_ms": 12_000, "poll_ms": 5_000, "stable_polls": 3])
expect(timedOut["settled"] as? Bool == false, "timeout settled")
expect(timedOut["polls"] as? Int == 3, "timeout polls")
expect(timedOut["elapsed_ms"] as? Double == 10_000, "timeout elapsed_ms=\\(String(describing: timedOut["elapsed_ms"]))")
expect(timedOut["elapsed_s"] as? Double == 10.0, "timeout elapsed_s=\\(String(describing: timedOut["elapsed_s"]))")

// 4. Negative monotonic delta is clamped to 0.
resetCase(settleAtPoll: 1, monoBack: 2)
let clamped = try GuestAPI.waitForFirstBootSettle(["timeout_ms": 10_000, "poll_ms": 5_000, "stable_polls": 3])
expect(clamped["settled"] as? Bool == true, "clamped settled")
expect(clamped["elapsed_ms"] as? Double == 0, "clamped elapsed_ms=\\(String(describing: clamped["elapsed_ms"]))")
expect(clamped["elapsed_s"] as? Double == 0.0, "clamped elapsed_s=\\(String(describing: clamped["elapsed_s"]))")

print("first-boot monotonic clock: ok")
"""


class FirstBootMonotonicClockTest(unittest.TestCase):
    def test_wait_for_first_boot_settle_uses_monotonic_clock(self):
        swiftc = shutil.which("swiftc")
        if not swiftc:
            self.skipTest("swiftc unavailable")
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "main.swift"
            exe = Path(td) / "test"
            src.write_text(extract_wait_swift(), encoding="utf-8")
            subprocess.run([swiftc, str(src), "-o", str(exe)], check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("first-boot monotonic clock: ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
