# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestAPI+Environment remountRoot retries EINTR and reports waitpid failures."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/GuestAPI+Environment.swift"


def extract_remount_swift() -> str:
    src = SOURCE.read_text()
    start = src.index("    /// `mode` is `-w`")
    end = src.index("\n    /// Copies onto the system volume", start)
    fn = (
        src[start:end]
        .replace("private static func remountRoot", "static func remountRoot")
        .replace("read(errorPipe[0],", "hookRead(errorPipe[0],")
        .replace("waitpid(pid,", "hookWaitpid(pid,")
    )
    return """
import Darwin
import Foundation

enum GuestAPIError: Error, CustomStringConvertible {
    case operationFailed(String)
    var description: String {
        switch self {
        case .operationFailed(let message): return message
        }
    }
}

func vp_spawn_file_actions_init(_ actions: inout posix_spawn_file_actions_t?) {
    actions = nil
}
func vp_spawn_file_actions_adddup2(_ actions: inout posix_spawn_file_actions_t?, _ fd: Int32, _ target: Int32) {}
func vp_spawn_file_actions_addclose(_ actions: inout posix_spawn_file_actions_t?, _ fd: Int32) {}
func vp_spawn_file_actions_destroy(_ actions: inout posix_spawn_file_actions_t?) {}
func vp_spawn(_ pid: inout pid_t, _ path: String, _ actions: inout posix_spawn_file_actions_t?,
              _ attr: UnsafeRawPointer?, _ argv: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>,
              _ envp: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?) -> Int32 {
    pid = 4242
    return 0
}

var gMode = 0
var gReadCalls = 0
var gWaitCalls = 0

func hookRead(_ fd: Int32, _ buf: UnsafeMutableRawPointer!, _ count: Int) -> Int {
    gReadCalls += 1
    if gMode == 1 || gMode == 3 || gMode == 4 {
        if gReadCalls == 1 {
            errno = EINTR
            return -1
        }
        if gReadCalls == 2 {
            let msg = Array("permission denied\\n".utf8)
            let n = min(count, msg.count)
            buf.copyMemory(from: msg, byteCount: n)
            return n
        }
        return 0
    }
    return 0
}

func hookWaitpid(_ pid: pid_t, _ status: UnsafeMutablePointer<Int32>!, _ options: Int32) -> pid_t {
    gWaitCalls += 1
    if gMode == 1 {
        if gWaitCalls == 1 {
            errno = EINTR
            return -1
        }
        status.pointee = 0
        return pid
    }
    if gMode == 2 {
        if gWaitCalls == 1 {
            errno = EINTR
            return -1
        }
        status.pointee = 0
        return pid
    }
    if gMode == 3 {
        if gWaitCalls == 1 {
            errno = EINTR
            return -1
        }
        status.pointee = 1 << 8
        return pid
    }
    if gMode == 4 {
        errno = ECHILD
        return -1
    }
    status.pointee = 0
    return pid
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

// 1. EINTR on read and waitpid retries and succeeds when mount exits 0.
gMode = 1; gReadCalls = 0; gWaitCalls = 0
do {
    try GuestAPI.remountRoot("-w")
    expect(gReadCalls == 3, "expected 3 read calls, got \\(gReadCalls)")
    expect(gWaitCalls == 2, "expected 2 waitpid calls, got \\(gWaitCalls)")
} catch {
    expect(false, "case 1 should succeed, got: \\(error)")
}

// 2. EINTR on waitpid with empty stderr retries and succeeds instead of throwing status 0.
gMode = 2; gReadCalls = 0; gWaitCalls = 0
do {
    try GuestAPI.remountRoot("-r")
    expect(gWaitCalls == 2, "expected 2 waitpid calls, got \\(gWaitCalls)")
} catch {
    expect(false, "case 2 should succeed, got: \\(error)")
}

// 3. EINTR on read and waitpid preserves stderr and real non-zero status.
gMode = 3; gReadCalls = 0; gWaitCalls = 0
do {
    try GuestAPI.remountRoot("-w")
    expect(false, "case 3 should throw")
} catch {
    let text = String(describing: error)
    expect(gReadCalls == 3, "expected 3 read calls, got \\(gReadCalls)")
    expect(gWaitCalls == 2, "expected 2 waitpid calls, got \\(gWaitCalls)")
    expect(text.contains("exited with status 256: permission denied"), "unexpected error: \\(text)")
}

// 4. Non-EINTR waitpid failure reports waitpid error plus stderr instead of status 0.
gMode = 4; gReadCalls = 0; gWaitCalls = 0
do {
    try GuestAPI.remountRoot("-w")
    expect(false, "case 4 should throw")
} catch {
    let text = String(describing: error)
    expect(text.contains("waitpid failed:"), "expected waitpid failed, got: \\(text)")
    expect(text.contains("permission denied"), "expected stderr details, got: \\(text)")
}

print("environment_remount_eintr: ok")
"""


class EnvironmentRemountEintrTest(unittest.TestCase):
    @unittest.skipUnless(
        sys.platform == "darwin" and shutil.which(os.environ.get("SWIFTC", "swiftc")),
        "requires Darwin swiftc",
    )
    def test_remount_root_retries_eintr_and_reports_waitpid_error(self):
        swiftc = os.environ.get("SWIFTC", "swiftc")
        source = extract_remount_swift()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "environment_remount_eintr.swift"
            exe = Path(tmp) / "environment_remount_eintr"
            src.write_text(source)
            subprocess.run([swiftc, "-O", str(src), "-o", str(exe)], check=True)
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("environment_remount_eintr: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
