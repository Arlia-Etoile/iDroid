# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestIrisinInstaller.fetch uses a monotonic deadline."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "guest/daemon/Daemon/Bootstrap/GuestIrisinInstaller+Release.swift"


def extract_fetch_swift() -> str:
    src = SOURCE.read_text()
    start = src.index("    static func fetch(_ url: URL, reportDownload: Bool = false) throws -> Data {")
    end = src.index("\n    }", start) + len("\n    }")
    fn = (
        src[start:end]
        .replace("DispatchTime.now()", "FakeClock.now()")
        .replace("result.semaphore.wait(timeout: .now() + 0.2)", "fakeWait()")
        .replace("URLSession(configuration: configuration)", "FakeURLSession(configuration: configuration)")
    )
    return """
import Foundation

enum GuestAPIError: Error, Equatable {
    case operationFailed(String)
}

struct FakeTime { let uptimeNanoseconds: UInt64 }
enum FakeClock {
    static var ns: UInt64 = 50_000_000_000
    static func now() -> FakeTime { FakeTime(uptimeNanoseconds: ns) }
}

final class FakeTask {
    var countOfBytesReceived: Int64 = 0
    var countOfBytesExpectedToReceive: Int64 = 100
    var cancelled = false
    let onResume: () -> Void
    init(onResume: @escaping () -> Void) { self.onResume = onResume }
    func resume() { onResume() }
    func cancel() { cancelled = true }
}

var gActiveTask: FakeTask?
var gActiveResult: GuestIrisinInstaller.HTTPResult?
var gWaitCalls = 0
var gProgressCalls: [(Int64, Int64)] = []
var gSucceedOnWait: Int?
var gStepNs: UInt64 = 10_000_000_000
var gNextData = Data("ok".utf8)
var gNextStatus = 200

final class FakeURLSession {
    init(configuration: URLSessionConfiguration) {}
    func invalidateAndCancel() {}
    func dataTask(with request: URLRequest,
                  completionHandler: @escaping (Data?, URLResponse?, Error?) -> Void) -> FakeTask {
        let task = FakeTask {
            if gSucceedOnWait == 0 {
                let response = HTTPURLResponse(url: request.url!, statusCode: gNextStatus, httpVersion: nil, headerFields: nil)!
                completionHandler(gNextData, response, nil)
            }
        }
        gActiveTask = task
        return task
    }
}

func fakeWait() -> DispatchTimeoutResult {
    gWaitCalls += 1
    if gWaitCalls > 64 {
        fputs("FAIL: fakeWait exceeded 64 calls (deadline regression?)\\n", stderr)
        exit(1)
    }
    FakeClock.ns = FakeClock.ns &+ gStepNs
    if let task = gActiveTask {
        task.countOfBytesReceived = Int64(gWaitCalls)
        if gSucceedOnWait == gWaitCalls {
            let response = HTTPURLResponse(url: URL(string: "https://example.invalid/pkg.deb")!,
                                           statusCode: gNextStatus, httpVersion: nil, headerFields: nil)!
            gActiveResult?.finish(data: gNextData, response: response, error: nil)
            return .success
        }
    }
    return .timedOut
}

enum GuestIrisinInstaller {
    final class HTTPResult: @unchecked Sendable {
        let semaphore = DispatchSemaphore(value: 0)
        var value: Result<(Data, URLResponse), Error>?
        init() { gActiveResult = self }
        func finish(data: Data?, response: URLResponse?, error: Error?) {
            if let error {
                value = .failure(error)
            } else if let data, let response {
                value = .success((data, response))
            } else {
                value = .failure(GuestAPIError.operationFailed("Empty Irisin download response"))
            }
            semaphore.signal()
        }
    }

    static func downloadProgress(received: Int64, total: Int64) {
        gProgressCalls.append((received, total))
    }

""" + fn + """
}

func expect(_ condition: Bool, _ msg: String) {
    if !condition {
        fputs("FAIL: \\(msg)\\n", stderr)
        exit(1)
    }
}

let testURL = URL(string: "https://example.invalid/pkg.deb")!

// 1. Timeout is driven solely by the 190 s monotonic deadline (19 steps of 10 s).
gWaitCalls = 0; gProgressCalls = []; gSucceedOnWait = nil; gStepNs = 10_000_000_000; FakeClock.ns = 50_000_000_000
var timedOutMessage = ""
do {
    _ = try GuestIrisinInstaller.fetch(testURL, reportDownload: true)
    expect(false, "case 1 should have timed out")
} catch GuestAPIError.operationFailed(let message) {
    timedOutMessage = message
} catch {
    expect(false, "case 1 unexpected error: \\(error)")
}
expect(timedOutMessage == "Irisin download timed out" && gWaitCalls == 19 && gActiveTask?.cancelled == true
       && gProgressCalls.count == 19 && FakeClock.ns == 240_000_000_000,
       "case 1 unexpected: msg=\\(timedOutMessage) waits=\\(gWaitCalls) cancelled=\\(String(describing: gActiveTask?.cancelled)) progress=\\(gProgressCalls.count) clock=\\(FakeClock.ns)")

// 2. Completing before deadline returns payload without cancelling and emits final progress.
gWaitCalls = 0; gProgressCalls = []; gSucceedOnWait = 3; gStepNs = 10_000_000_000; FakeClock.ns = 50_000_000_000
let data = try! GuestIrisinInstaller.fetch(testURL, reportDownload: true)
expect(data == gNextData && gWaitCalls == 3 && gActiveTask?.cancelled == false
       && gProgressCalls.count == 3 && FakeClock.ns == 80_000_000_000,
       "case 2 unexpected: len=\\(data.count) waits=\\(gWaitCalls) cancelled=\\(String(describing: gActiveTask?.cancelled)) progress=\\(gProgressCalls.count) clock=\\(FakeClock.ns)")

// 3. Saturating deadline near UInt64.max does not overflow or trap.
gWaitCalls = 0; gProgressCalls = []; gSucceedOnWait = 2; gStepNs = 1_000_000_000; FakeClock.ns = UInt64.max - 5_000_000_000
let dataSat = try! GuestIrisinInstaller.fetch(testURL, reportDownload: false)
expect(dataSat == gNextData && gWaitCalls == 2 && gActiveTask?.cancelled == false && gProgressCalls.isEmpty,
       "case 3 unexpected: len=\\(dataSat.count) waits=\\(gWaitCalls) progress=\\(gProgressCalls.count)")

print("irisin_download_deadline: ok")
"""


class IrisinDownloadDeadlineTest(unittest.TestCase):
    @unittest.skipUnless(
        sys.platform == "darwin" and shutil.which(os.environ.get("SWIFTC", "swiftc")),
        "requires Darwin swiftc",
    )
    def test_fetch_uses_monotonic_deadline(self):
        swiftc = os.environ.get("SWIFTC", "swiftc")
        source = extract_fetch_swift()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "irisin_download_deadline.swift"
            exe = Path(tmp) / "irisin_download_deadline"
            src.write_text(source)
            subprocess.run([swiftc, "-O", str(src), "-o", str(exe)], check=True)
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=15)
            self.assertIn("irisin_download_deadline: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
