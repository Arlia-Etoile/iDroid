# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI+Process runProgram monotonic deadline and waitpid handling."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/GuestAPI+Process.swift"


def extract_run_program_swift() -> str:
    src = SOURCE.read_text()
    start = src.index("    struct ProgramRun {")
    end = src.index("\n    static func drainSpawnPipe", start)
    fn = (
        src[start:end]
        .replace("DispatchTime.now()", "FakeClock.now()")
        .replace("waitpid(pid,", "hookWaitpid(pid,")
        .replace("kill(pid,", "hookKill(pid,")
        .replace("usleep(10_000)", "hookSleep()")
    )
    return """
import Darwin
import Foundation

enum GuestAPIError: Error {
    case operationFailed(String)
    case fromErrno(Int32, String)
}

final class GuestProcessPipe {
    let readEnd: Int32
    var writeEnd: Int32
    init() throws {
        var fds: [Int32] = [0, 0]
        guard pipe(&fds) == 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        readEnd = fds[0]
        writeEnd = fds[1]
    }
    func closeWriteEnd() {
        if writeEnd >= 0 { close(writeEnd); writeEnd = -1 }
    }
    deinit {
        if readEnd >= 0 { close(readEnd) }
        if writeEnd >= 0 { close(writeEnd) }
    }
}

func vp_spawn_file_actions_init(_ actions: inout posix_spawn_file_actions_t?) { actions = nil }
func vp_spawn_file_actions_adddup2(_ actions: inout posix_spawn_file_actions_t?, _ fd: Int32, _ target: Int32) {}
func vp_spawn_file_actions_addclose(_ actions: inout posix_spawn_file_actions_t?, _ fd: Int32) {}
func vp_spawn_file_actions_destroy(_ actions: inout posix_spawn_file_actions_t?) {}
func vp_spawn(_ pid: inout pid_t, _ path: String, _ actions: inout posix_spawn_file_actions_t?,
              _ attr: UnsafeRawPointer?, _ argv: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>,
              _ envp: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?) -> Int32 {
    pid = 5150
    return 0
}

struct FakeTime { let uptimeNanoseconds: UInt64 }
enum FakeClock {
    static var ns: UInt64 = 10_000_000_000
    static func now() -> FakeTime { FakeTime(uptimeNanoseconds: ns) }
}

var gMode = 0
var gWaitCalls = 0
var gNonBlockingWaitCalls = 0
var gBlockingWaitCalls = 0
var gKillCalls = 0
var gSleepCalls = 0

func hookSleep() {
    gSleepCalls += 1
    FakeClock.ns += 10_000_000
}

@discardableResult
func hookKill(_ pid: pid_t, _ sig: Int32) -> Int32 {
    gKillCalls += 1
    return 0
}

func hookWaitpid(_ pid: pid_t, _ status: UnsafeMutablePointer<Int32>!, _ options: Int32) -> pid_t {
    gWaitCalls += 1
    if options == WNOHANG { gNonBlockingWaitCalls += 1 }
    if options == 0 { gBlockingWaitCalls += 1 }
    if gMode == 1 {
        if gWaitCalls == 1 {
            errno = EINTR
            return -1
        }
        status.pointee = 0
        return pid
    }
    if gMode == 2 {
        errno = ECHILD
        return -1
    }
    if gMode == 3 {
        if options == WNOHANG { return 0 }
        if gBlockingWaitCalls <= 2 {
            errno = EINTR
            return -1
        }
        status.pointee = SIGKILL
        return pid
    }
    if gMode == 4 {
        if gWaitCalls < 3 { return 0 }
        status.pointee = 7 << 8
        return pid
    }
    return 0
}

enum GuestAPI {
""" + fn + """
    static func drainSpawnPipe(_ fd: Int32, into data: inout Data) {}
}

func expect(_ condition: Bool, _ msg: String) {
    if !condition {
        fputs("FAIL: \\(msg)\\n", stderr)
        exit(1)
    }
}

// 1. EINTR on WNOHANG retries and succeeds without killing child.
gMode = 1; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r1 = try! GuestAPI.runProgram("/bin/true", [], timeout: 1.0) { _, _ in }
expect(!r1.timedOut && r1.exitCode == 0 && gKillCalls == 0 && gWaitCalls == 2,
       "case 1 unexpected: \\(r1) kills=\\(gKillCalls) waits=\\(gWaitCalls)")

// 2. Non-EINTR WNOHANG failure (ECHILD) stops immediately without calling kill().
gMode = 2; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r2 = try! GuestAPI.runProgram("/bin/true", [], timeout: 5.0) { _, _ in }
expect(!r2.timedOut && r2.exitCode == nil && r2.signal == nil && gKillCalls == 0 && gWaitCalls == 1,
       "case 2 unexpected: \\(r2) kills=\\(gKillCalls) waits=\\(gWaitCalls)")

// 3. Monotonic timeout kills child and retries blocking waitpid across EINTR.
gMode = 3; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r3 = try! GuestAPI.runProgram("/bin/sleep", ["10"], timeout: 0.05) { _, _ in }
expect(r3.timedOut && gKillCalls == 1 && gNonBlockingWaitCalls == 5 && gSleepCalls == 5 && gBlockingWaitCalls == 3 && FakeClock.ns == 10_050_000_000,
       "case 3 unexpected: \\(r3) kills=\\(gKillCalls) wnohang=\\(gNonBlockingWaitCalls) sleeps=\\(gSleepCalls) blocking=\\(gBlockingWaitCalls) clock=\\(FakeClock.ns)")

// 4. Huge, infinite, zero, and NaN timeouts never trap.
gMode = 4; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r4a = try! GuestAPI.runProgram("/bin/true", [], timeout: 1e15) { _, _ in }
expect(!r4a.timedOut && r4a.exitCode == 7, "case 4a unexpected: \\(r4a)")

gMode = 4; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r4b = try! GuestAPI.runProgram("/bin/true", [], timeout: .infinity) { _, _ in }
expect(!r4b.timedOut && r4b.exitCode == 7, "case 4b unexpected: \\(r4b)")

gMode = 3; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r4c = try! GuestAPI.runProgram("/bin/true", [], timeout: .nan) { _, _ in }
expect(r4c.timedOut && gKillCalls == 1 && gNonBlockingWaitCalls == 0 && gSleepCalls == 0 && gBlockingWaitCalls == 3 && FakeClock.ns == 10_000_000_000,
       "case 4c unexpected: \\(r4c) wnohang=\\(gNonBlockingWaitCalls) sleeps=\\(gSleepCalls) clock=\\(FakeClock.ns)")

gMode = 3; gWaitCalls = 0; gNonBlockingWaitCalls = 0; gBlockingWaitCalls = 0; gKillCalls = 0; gSleepCalls = 0; FakeClock.ns = 10_000_000_000
let r4d = try! GuestAPI.runProgram("/bin/true", [], timeout: 0) { _, _ in }
expect(r4d.timedOut && gKillCalls == 1 && gNonBlockingWaitCalls == 0 && gSleepCalls == 0 && gBlockingWaitCalls == 3 && FakeClock.ns == 10_000_000_000,
       "case 4d unexpected: \\(r4d) wnohang=\\(gNonBlockingWaitCalls) sleeps=\\(gSleepCalls) clock=\\(FakeClock.ns)")

print("process_run_deadline: ok")
"""


class ProcessRunDeadlineTest(unittest.TestCase):
    @unittest.skipUnless(
        sys.platform == "darwin" and shutil.which(os.environ.get("SWIFTC", "swiftc")),
        "requires Darwin swiftc",
    )
    def test_run_program_monotonic_deadline_and_waitpid(self):
        swiftc = os.environ.get("SWIFTC", "swiftc")
        source = extract_run_program_swift()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "process_run_deadline.swift"
            exe = Path(tmp) / "process_run_deadline"
            src.write_text(source)
            subprocess.run([swiftc, "-O", str(src), "-o", str(exe)], check=True)
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("process_run_deadline: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
