# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify unregisterSystemApp measures settle wait with monotonic DispatchTime."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
RESTORE_SWIFT = REPO / "guest/daemon/Daemon/GuestAPI+SystemAppsRestore.swift"
POLICY_SWIFT = REPO / "guest/daemon/Daemon/GuestSystemAppPolicy.swift"

MOCK_HARNESS = r"""
import Foundation

enum GuestAPIError: Error {
    case operationFailed(String)
}

func describe(_ error: Error) -> String {
    return "\(error)"
}

struct FakeDate {
    static var now: TimeInterval = 1000
    let t: TimeInterval
    init() { self.t = FakeDate.now }
    func timeIntervalSince(_ other: FakeDate) -> TimeInterval { return t - other.t }
}

struct FakeDispatchTime {
    static var nowNs: UInt64 = 10_000_000_000
    let uptimeNanoseconds: UInt64
    static func now() -> FakeDispatchTime { FakeDispatchTime(uptimeNanoseconds: nowNs) }
}

enum FakeThread {
    static var sleeps: [TimeInterval] = []
    static func sleep(forTimeInterval ti: TimeInterval) {
        sleeps.append(ti)
        FakeDispatchTime.nowNs &+= UInt64(ti * 1_000_000_000.0)
        FakeDate.now += ti
    }
}

var g_unregisterCalls = 0
var g_stateCalls = 0
var g_registeredOnCall: (Int) -> Bool = { _ in true }
var g_onStateCall: (Int) -> Void = { _ in }

func vp_ls_unregister_system_app(_ id: String, _ path: String) -> UnsafeMutablePointer<CChar>? {
    g_unregisterCalls += 1
    return nil
}

func systemAppState(_ id: String) throws -> [String: Any] {
    g_stateCalls += 1
    g_onStateCall(g_stateCalls)
    return ["registered": g_registeredOnCall(g_stateCalls)]
}

typealias Date = FakeDate
typealias DispatchTime = FakeDispatchTime
typealias Thread = FakeThread

func resetState() {
    FakeDate.now = 1000
    FakeDispatchTime.nowNs = 10_000_000_000
    FakeThread.sleeps = []
    g_unregisterCalls = 0
    g_stateCalls = 0
    g_registeredOnCall = { _ in true }
    g_onStateCall = { _ in }
}

func check(_ ok: Bool, _ msg: String) {
    if !ok {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

// __ENUM_AND_FUNC__

@main
struct Runner {
    static func main() throws {
        // 1. Forward wall-clock jump (+10 s) must not trigger a premature retry before settleTimeout (2.5 s).
        resetState()
        g_onStateCall = { call in
            if call == 2 { FakeDate.now += 10.0 }
        }
        g_registeredOnCall = { call in call < 5 }
        let r1 = try unregisterSystemApp("/Applications/Test.app", id: "com.example.test")
        check((r1["attempts"] as? Int) == 1, "forward jump should stay on attempt 1, got \(r1)")
        check(g_unregisterCalls == 1, "forward jump should unregister once, got \(g_unregisterCalls)")
        check(FakeThread.sleeps.count == 4, "forward jump should poll 4 times, got \(FakeThread.sleeps.count)")

        // 2. Backward wall-clock jump (-60 s) must not extend polling past settleTimeout (2.5 s per attempt).
        resetState()
        g_onStateCall = { call in
            if call == 2 { FakeDate.now -= 60.0 }
        }
        var failed = false
        do {
            _ = try unregisterSystemApp("/Applications/Test.app", id: "com.example.test")
        } catch {
            failed = true
        }
        check(failed, "persistently registered app must fail after two attempts")
        check(g_unregisterCalls == 2, "backward jump should still stop at 2 attempts, got \(g_unregisterCalls)")
        // 2.5 s / 0.1 s = 25 exact monotonic sleeps per attempt (50 total).
        check(FakeThread.sleeps.count == 50, "backward jump stalled polling: \(FakeThread.sleeps.count) sleeps")

        // 3. Exact boundary: 2.5 s monotonic elapsed retries once, then fails at 2.5 s on attempt 2.
        resetState()
        var failedAtBoundary = false
        do {
            _ = try unregisterSystemApp("/Applications/Test.app", id: "com.example.test")
        } catch {
            failedAtBoundary = true
        }
        check(failedAtBoundary, "boundary test should fail after 2 attempts")
        check(g_unregisterCalls == 2, "boundary test should unregister twice")
        check(FakeThread.sleeps.count == 50,
              "boundary test expected exact 50 sleeps, got \(FakeThread.sleeps.count)")

        print("system_app_unregister_monotonic: all passed")
    }
}
"""

TYPECHECK_HARNESS = r"""
import Foundation

enum GuestAPIError: Error {
    case operationFailed(String)
}

func describe(_ error: Error) -> String { "\(error)" }
func vp_ls_unregister_system_app(_ id: String, _ path: String) -> UnsafeMutablePointer<CChar>? { nil }
func systemAppState(_ id: String) throws -> [String: Any] { ["registered": false] }

// __ENUM_AND_FUNC__
"""


def extract_block(source: str, pattern: str) -> str:
    match = re.search(pattern, source)
    if not match:
        raise AssertionError(f"Could not find pattern: {pattern}")
    start = match.start()
    brace = source.index("{", match.end() - 1)
    depth = 0
    for idx in range(brace, len(source)):
        ch = source[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : idx + 1]
    raise AssertionError(f"Unbalanced braces for pattern: {pattern}")


class SystemAppUnregisterMonotonicTest(unittest.TestCase):
    def test_unregister_settle_wait_uses_monotonic_clock(self) -> None:
        if shutil.which("swiftc") is None:
            self.skipTest("requires swiftc")

        policy_src = POLICY_SWIFT.read_text(encoding="utf-8")
        restore_src = RESTORE_SWIFT.read_text(encoding="utf-8")
        enum_code = extract_block(policy_src, r"enum GuestAppUnregistration\s*\{")
        func_code = extract_block(restore_src, r"static func unregisterSystemApp\([^)]*\)[^{]*\{")
        func_code = func_code.replace("static func unregisterSystemApp", "func unregisterSystemApp", 1)
        combined = enum_code + "\n\n" + func_code

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mock_file = root / "mock.swift"
            mock_file.write_text(MOCK_HARNESS.replace("// __ENUM_AND_FUNC__", combined), encoding="utf-8")
            binary = root / "mock_bin"
            subprocess.run(
                ["swiftc", "-parse-as-library", "-O", str(mock_file), "-o", str(binary)],
                check=True,
                capture_output=True,
                text=True,
            )
            proc = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("system_app_unregister_monotonic: all passed", proc.stdout)

            typecheck_file = root / "typecheck.swift"
            typecheck_file.write_text(TYPECHECK_HARNESS.replace("// __ENUM_AND_FUNC__", combined), encoding="utf-8")
            subprocess.run(["swiftc", "-typecheck", str(typecheck_file)], check=True, capture_output=True, text=True)


if __name__ == "__main__":
    unittest.main()
