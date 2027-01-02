# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI.springBoardFold uses a monotonic deadline and elapsed check."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/GuestAPI+Device.swift"


def extract_fold_swift() -> str:
    src = SOURCE.read_text()
    start = src.index("    private static func springBoardFold(")
    end = src.index("\n    }", start) + len("\n    }")
    fn = (
        src[start:end]
        .replace("private static func springBoardFold(", "static func springBoardFold(")
        .replace("DispatchTime.now()", "FakeClock.now()")
        .replace("Thread.sleep(forTimeInterval: 0.25)", "hookSleep()")
    )
    return """
import Foundation

enum GuestAPIError: Error, Equatable {
    case operationFailed(String)
}

struct FakeTime { let uptimeNanoseconds: UInt64 }
enum FakeClock {
    static var ns: UInt64 = 100_000_000_000
    static func now() -> FakeTime { FakeTime(uptimeNanoseconds: ns) }
}

var gHingeAngle: Double = 0
var gHingeSets: [Double] = []
var gSwapTimeouts: [Double] = []
var gSwapResults: [Int32] = []
var gSwapDurationsNs: [UInt64] = []
var gSleepCalls = 0

func vp_hinge_get() -> [String: Any] { ["angle": gHingeAngle] }
@discardableResult
func vp_hinge_set(_ angle: Double, _ orientation: Int32) -> Bool {
    gHingeSets.append(angle)
    gHingeAngle = angle
    return true
}

func vp_display_swap(_ position: Double, _ duration: Double, _ orientation: Int32, _ profile: Int32,
                     _ timeout: Double) -> Int32 {
    gSwapTimeouts.append(timeout)
    let idx = gSwapTimeouts.count - 1
    let step = idx < gSwapDurationsNs.count ? gSwapDurationsNs[idx] : 0
    FakeClock.ns = FakeClock.ns &+ step
    return idx < gSwapResults.count ? gSwapResults[idx] : 1
}

func hookSleep() {
    gSleepCalls += 1
    FakeClock.ns = FakeClock.ns &+ 1_000_000_000
}

enum GuestAPI {
""" + fn + """
}

func expect(_ condition: Bool, _ msg: String) {
    if !condition {
        fputs("FAIL: \\(msg)\\n", stderr)
        exit(1)
    }
}

// 1. Fast reply (50 ms) is treated as a refusal and retried; slow reply (350 ms) completes.
gHingeAngle = 0; gHingeSets = []; gSwapTimeouts = []; gSwapDurationsNs = [50_000_000, 350_000_000]
gSwapResults = [1, 1]; gSleepCalls = 0; FakeClock.ns = 100_000_000_000
let ok1 = try! GuestAPI.springBoardFold(to: 180, seconds: 2.0, orientation: 0, profile: 0)
expect(ok1 && gSwapTimeouts.count == 2 && gSleepCalls == 1 && gHingeSets == [180.0],
       "case 1 unexpected: ok=\\(ok1) timeouts=\\(gSwapTimeouts) sleeps=\\(gSleepCalls) hinges=\\(gHingeSets)")
expect(abs(gSwapTimeouts[0] - 12.0) < 1e-6 && abs(gSwapTimeouts[1] - 10.95) < 1e-6,
       "case 1 remaining timeouts unexpected: \\(gSwapTimeouts)")

// 2. Repeated refusals time out at the exact 12 s monotonic budget and restore the hinge angle.
gHingeAngle = 0; gHingeSets = []; gSwapTimeouts = []; gSwapDurationsNs = Array(repeating: 0, count: 20)
gSwapResults = Array(repeating: 1, count: 20); gSleepCalls = 0; FakeClock.ns = 100_000_000_000
var threw = false
do {
    _ = try GuestAPI.springBoardFold(to: 180, seconds: 2.0, orientation: 0, profile: 0)
} catch GuestAPIError.operationFailed(let msg) {
    threw = msg.contains("SpringBoard kept refusing the fold")
} catch {
    expect(false, "case 2 unexpected error: \\(error)")
}
expect(threw && gSwapTimeouts.count == 13 && gSleepCalls == 12 && FakeClock.ns == 112_000_000_000
       && gHingeSets == [180.0, 0.0],
       "case 2 unexpected: threw=\\(threw) count=\\(gSwapTimeouts.count) sleeps=\\(gSleepCalls) clock=\\(FakeClock.ns) hinges=\\(gHingeSets)")

// 3. Passing 0 or negative (-1, missing service) reply returns false immediately and restores the hinge angle.
for reply: Int32 in [0, -1] {
    gHingeAngle = 15; gHingeSets = []; gSwapTimeouts = []; gSwapDurationsNs = [0]
    gSwapResults = [reply]; gSleepCalls = 0; FakeClock.ns = 100_000_000_000
    let ok3 = try! GuestAPI.springBoardFold(to: 180, seconds: 1.0, orientation: 0, profile: 0)
    expect(!ok3 && gSwapTimeouts.count == 1 && gSleepCalls == 0 && gHingeSets == [180.0, 15.0],
           "case 3 reply=\\(reply) unexpected: ok=\\(ok3) hinges=\\(gHingeSets)")
}

// 4. Huge/NaN duration values and near-max uptime never trap.
gHingeAngle = 0; gHingeSets = []; gSwapTimeouts = []; gSwapDurationsNs = [350_000_000]
gSwapResults = [1]; gSleepCalls = 0; FakeClock.ns = UInt64.max - 5_000_000_000
let ok4a = try! GuestAPI.springBoardFold(to: 180, seconds: .infinity, orientation: 0, profile: 0)
expect(ok4a && gSwapTimeouts.count == 1 && gHingeSets == [180.0], "case 4a unexpected")

gHingeAngle = 0; gHingeSets = []; gSwapTimeouts = []; gSwapDurationsNs = [350_000_000]
gSwapResults = [1]; gSleepCalls = 0; FakeClock.ns = 100_000_000_000
let ok4b = try! GuestAPI.springBoardFold(to: 180, seconds: .nan, orientation: 0, profile: 0)
expect(ok4b && abs(gSwapTimeouts[0] - 10.0) < 1e-6, "case 4b unexpected: \\(gSwapTimeouts)")

print("fold_deadline: ok")
"""


class FoldDeadlineTest(unittest.TestCase):
    @unittest.skipUnless(
        sys.platform == "darwin" and shutil.which(os.environ.get("SWIFTC", "swiftc")),
        "requires Darwin swiftc",
    )
    def test_springboard_fold_uses_monotonic_deadline(self):
        swiftc = os.environ.get("SWIFTC", "swiftc")
        source = extract_fold_swift()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "fold_deadline.swift"
            exe = Path(tmp) / "fold_deadline"
            src.write_text(source)
            subprocess.run([swiftc, "-O", str(src), "-o", str(exe)], check=True)
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("fold_deadline: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
