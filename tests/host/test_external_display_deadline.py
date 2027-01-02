# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify waitForExternalDisplayNotification uses a monotonic deadline."""

from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "guest/daemon/Native/vphoned_external_display.m"

STUB_NATIVE_HEADER = r"""
#import <Foundation/Foundation.h>
NSDictionary<NSString *, id> *vp_external_display_status(void);
NSDictionary<NSString *, id> *vp_external_display_diagnostics(void);
NSDictionary<NSString *, id> *vp_external_display_configure(BOOL enabled, NSInteger width, NSInteger height);
NSData *vp_external_display_frame(NSString **error);
"""

STUB_NOTIFY_HEADER = r"""
#pragma once
#include <stdint.h>
#include <dispatch/dispatch.h>
#define NOTIFY_STATUS_OK 0
uint32_t test_notify_register_dispatch(const char *name, int *token, dispatch_queue_t q, void (^handler)(int));
uint32_t test_notify_cancel(int token);
uint32_t test_notify_post(const char *name);
#define notify_register_dispatch test_notify_register_dispatch
#define notify_cancel test_notify_cancel
#define notify_post test_notify_post
"""

HARNESS = r"""
#import <Foundation/Foundation.h>
#include <assert.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static double g_wall_now = 1000.0;
static struct timespec g_mono_now = {100, 0};
static int g_clock_fail = 0;
static int g_notify_status = 0;
static int g_checks = 0;
static int g_answer_on_check = -1;
static int g_waits = 0;
static int g_usleeps = 0;
static useconds_t g_last_usleep = 0;
static int g_step_ns = 100000000;
static double g_wall_step = 0.0;
static int g_jump_on_wait = -1;
static double g_wall_jump = 0.0;
static int g_clock_fail_on_wait = -1;
static int g_canceled = 0;

@interface FakeWallDate : NSObject
@property(nonatomic) double t;
+ (instancetype)date;
+ (instancetype)dateWithTimeIntervalSinceNow:(NSTimeInterval)secs;
- (NSTimeInterval)timeIntervalSinceNow;
- (NSTimeInterval)timeIntervalSince1970;
@end

@implementation FakeWallDate
+ (instancetype)date {
    FakeWallDate *d = [FakeWallDate new];
    d.t = g_wall_now;
    return d;
}
+ (instancetype)dateWithTimeIntervalSinceNow:(NSTimeInterval)secs {
    FakeWallDate *d = [FakeWallDate new];
    d.t = g_wall_now + secs;
    return d;
}
- (NSTimeInterval)timeIntervalSinceNow {
    return self.t - g_wall_now;
}
- (NSTimeInterval)timeIntervalSince1970 {
    return self.t;
}
@end

static int test_clock_gettime(clockid_t clk, struct timespec *ts) {
    (void)clk;
    if (g_clock_fail) return -1;
    *ts = g_mono_now;
    return 0;
}

static long test_semaphore_wait(dispatch_semaphore_t sem, dispatch_time_t timeout) {
    (void)sem;
    (void)timeout;
    g_waits++;
    if (g_waits == g_jump_on_wait) g_wall_now += g_wall_jump;
    if (g_waits == g_clock_fail_on_wait) g_clock_fail = 1;
    g_wall_now += g_wall_step;
    long long nsec = (long long)g_mono_now.tv_nsec + g_step_ns;
    g_mono_now.tv_sec += nsec / 1000000000LL;
    g_mono_now.tv_nsec = (long)(nsec % 1000000000LL);
    return 1;
}

static int test_usleep(useconds_t usec) {
    g_usleeps++;
    g_last_usleep = usec;
    long long nsec = (long long)g_mono_now.tv_nsec + (long long)usec * 1000LL;
    g_mono_now.tv_sec += nsec / 1000000000LL;
    g_mono_now.tv_nsec = (long)(nsec % 1000000000LL);
    g_wall_now += (double)usec / 1e6;
    return 0;
}

uint32_t test_notify_register_dispatch(const char *name, int *token, dispatch_queue_t q, void (^handler)(int)) {
    (void)name;
    (void)q;
    (void)handler;
    if (token) *token = 7;
    return (uint32_t)g_notify_status;
}

uint32_t test_notify_cancel(int token) {
    (void)token;
    g_canceled++;
    return 0;
}

uint32_t test_notify_post(const char *name) {
    (void)name;
    return 0;
}

#define NSDate FakeWallDate
#define clock_gettime test_clock_gettime
#define dispatch_semaphore_wait test_semaphore_wait
#define usleep test_usleep
#include "vphoned_external_display_impl.m"
#undef usleep
#undef dispatch_semaphore_wait
#undef clock_gettime
#undef NSDate

static void reset_state(void) {
    g_wall_now = 1000.0;
    g_mono_now = (struct timespec){100, 0};
    g_clock_fail = 0;
    g_notify_status = 0;
    g_checks = 0;
    g_answer_on_check = -1;
    g_waits = 0;
    g_usleeps = 0;
    g_last_usleep = 0;
    g_step_ns = 100000000;
    g_wall_step = 0.1;
    g_jump_on_wait = -1;
    g_wall_jump = 0.0;
    g_clock_fail_on_wait = -1;
    g_canceled = 0;
}

static NSDictionary<NSString *, id> *run_wait(double timeout_s) {
    return waitForExternalDisplayNotification("com.vphone.test", timeout_s, nil, ^NSDictionary *{
        g_checks++;
        if (g_answer_on_check > 0 && g_checks >= g_answer_on_check) {
            return @{@"ok": @YES};
        }
        return nil;
    });
}

int main(void) {
    @autoreleasepool {
        // 1. Forward wall-clock jump (+60 s) must not expire a 0.5 s monotonic wait early.
        reset_state();
        g_jump_on_wait = 1;
        g_wall_jump = 60.0;
        g_answer_on_check = 4; // check 1 (initial), wait 1 (+jump), wait 2, wait 3 -> check 4
        NSDictionary *r1 = run_wait(0.5);
        assert([r1[@"ok"] boolValue]);
        assert(g_waits == 3);
        assert(g_canceled == 1);

        // 2. Backward wall-clock jump (-60 s) must not extend a 0.5 s monotonic timeout.
        reset_state();
        g_jump_on_wait = 1;
        g_wall_jump = -60.0;
        NSDictionary *r2 = run_wait(0.5);
        assert(r2 == nil);
        assert(g_waits == 5);
        assert(g_canceled == 1);

        // 3. Fallback usleep clamps to the remaining budget instead of oversleeping 50 ms.
        reset_state();
        g_notify_status = 1;
        NSDictionary *r3 = run_wait(0.012);
        assert(r3 == nil);
        assert(g_usleeps == 1);
        assert(g_last_usleep >= 11000 && g_last_usleep <= 12000);
        assert(g_canceled == 0);

        // 4. clock_gettime failure stops cleanly without hanging.
        reset_state();
        g_clock_fail = 1;
        NSDictionary *r4 = run_wait(0.5);
        assert(r4 == nil);
        assert(g_waits == 0);
        assert(g_canceled == 1);

        // 5. Mid-wait clock_gettime failure also terminates cleanly.
        reset_state();
        g_clock_fail_on_wait = 1;
        NSDictionary *r5 = run_wait(0.5);
        assert(r5 == nil);
        assert(g_waits == 1);
        assert(g_canceled == 1);

        // 6. Zero/negative timeout returns nil immediately without waiting.
        reset_state();
        NSDictionary *r6 = run_wait(0.0);
        assert(r6 == nil);
        assert(g_waits == 0);
        assert(g_canceled == 1);

        printf("external_display_deadline: all passed\n");
    }
    return 0;
}
"""


class ExternalDisplayDeadlineTest(unittest.TestCase):
    def test_monotonic_deadline_ignores_wall_clock_jumps(self) -> None:
        if platform.system() != "Darwin" or shutil.which("clang") is None:
            self.skipTest("requires Darwin clang and Foundation")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "Include").mkdir()
            (root / "Include/VphonedNative.h").write_text(STUB_NATIVE_HEADER, encoding="utf-8")
            (root / "notify.h").write_text(STUB_NOTIFY_HEADER, encoding="utf-8")
            (root / "vphoned_external_display_impl.m").write_text(
                SOURCE.read_text(encoding="utf-8"), encoding="utf-8"
            )
            harness = root / "test.m"
            harness.write_text(HARNESS, encoding="utf-8")
            binary = root / "test_bin"

            subprocess.run(
                [
                    "clang",
                    "-x",
                    "objective-c",
                    "-fobjc-arc",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-unused-function",
                    f"-I{root}",
                    "-framework",
                    "Foundation",
                    "-framework",
                    "CoreGraphics",
                    "-framework",
                    "ImageIO",
                    str(harness),
                    "-o",
                    str(binary),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            proc = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("external_display_deadline: all passed", proc.stdout)


if __name__ == "__main__":
    unittest.main()
