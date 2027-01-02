# SPDX-License-Identifier: GPL-3.0-or-later
"""Verifies app/jni/display.c ADPF session close-on-hide and recreate-on-resume lifecycle."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def extract_function(source: str, signature: str) -> str:
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


HARNESS = r"""
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

static int fake_mgr_obj;
static int fake_session_obj;
static int create_calls;
static int close_calls;
static int refuse_create;
static int32_t last_tid;
static int64_t last_target;

static APerformanceHintManager* fake_get_mgr(void) { return (APerformanceHintManager*)&fake_mgr_obj; }
static APerformanceHintSession* fake_create(APerformanceHintManager* m, const int32_t* tids, size_t n, int64_t target) {
  (void)m;
  ++create_calls;
  assert(n == 1 && tids != NULL);
  last_tid = tids[0];
  last_target = target;
  if (refuse_create) return NULL;
  return (APerformanceHintSession*)&fake_session_obj;
}
static void fake_close(APerformanceHintSession* s) {
  assert(s == (APerformanceHintSession*)&fake_session_obj);
  ++close_calls;
}

#define LOGI(...) ((void)snprintf(NULL, 0, __VA_ARGS__))
#define RTLD_DEFAULT NULL
static void* dlsym(void* h, const char* name) { (void)h; (void)name; return NULL; }

static APerformanceHintManager* (*g_hint_mgr)(void) = fake_get_mgr;
static APerformanceHintSession* (*g_hint_create)(APerformanceHintManager*, const int32_t*, size_t, int64_t) = fake_create;
static void (*g_hint_close)(APerformanceHintSession*) = fake_close;

static pthread_mutex_t g_hint_lock = PTHREAD_MUTEX_INITIALIZER;
static APerformanceHintSession* g_hint_session;
static int32_t g_hint_tid;
static int g_hint_showing;
static int g_hint_refused;
static int64_t g_hint_target_ns = 8333333LL;
static int64_t g_hint_applied_ns;
static _Atomic float g_display_rate = 120.0f;
static struct { float target_hz; } g_rate_vote = {120.0f};
static int g_has_surface = 1;

static int64_t display_refresh_period_ns(float hz) {
  return hz > 1.0f ? (int64_t)(1000000000.0 / hz) : 0;
}
static int64_t display_clamp_period_ns(int64_t target, int64_t period) {
  return (period > 0 && target < period) ? period : target;
}
static void hint_resolve_locked(void) {}
"""

TESTS = r"""
static void reset_state(void) {
  create_calls = close_calls = refuse_create = 0;
  last_tid = 0;
  last_target = 0;
  g_hint_session = NULL;
  g_hint_tid = 0;
  g_hint_showing = 0;
  g_hint_refused = 0;
  g_hint_target_ns = 8333333LL;
  g_hint_applied_ns = 0;
  g_rate_vote.target_hz = 120.0f;
  g_has_surface = 1;
}

int main(void) {
  // 1. Visible init creates session; hiding closes it; creating while hidden is refused; showing recreates it.
  reset_state();
  hint_init_for_tid(412);
  assert(create_calls == 1 && close_calls == 0);
  assert(g_hint_session != NULL && last_tid == 412 && g_hint_applied_ns == 8333333LL);

  hint_set_showing(0);
  assert(close_calls == 1 && g_hint_session == NULL && g_hint_applied_ns == 0 && g_hint_showing == 0);

  // Repeated hide is a no-op, and direct create while hidden declines to reopen.
  hint_set_showing(0);
  pthread_mutex_lock(&g_hint_lock);
  hint_create_locked(8333333LL);
  pthread_mutex_unlock(&g_hint_lock);
  assert(create_calls == 1 && close_calls == 1 && g_hint_session == NULL);

  // Returning to foreground recreates the session for the saved listener tid.
  hint_set_showing(1);
  assert(create_calls == 2 && close_calls == 1 && g_hint_session != NULL && last_tid == 412);

  // 2. Starting while hidden defers creation until the first visible surface arrives.
  reset_state();
  g_has_surface = 0;
  hint_init_for_tid(515);
  assert(create_calls == 0 && g_hint_session == NULL && g_hint_tid == 515);
  hint_set_showing(1);
  assert(create_calls == 1 && g_hint_session != NULL && last_tid == 515);

  // 3. Refused PowerHAL creation is remembered across visibility toggles.
  reset_state();
  refuse_create = 1;
  hint_init_for_tid(616);
  assert(create_calls == 1 && g_hint_session == NULL && g_hint_refused == 1);
  hint_set_showing(0);
  hint_set_showing(1);
  assert(create_calls == 1 && close_calls == 0 && g_hint_session == NULL);

  puts("display ADPF lifecycle: OK");
  return 0;
}
"""


class DisplayAdpfLifecycleTest(unittest.TestCase):
    def test_adpf_session_lifecycle(self):
        source = (ROOT / "app/jni/display.c").read_text()
        extracted = "\n\n".join(
            extract_function(source, sig)
            for sig in (
                "static void hint_create_locked(int64_t initial)",
                "static void hint_close_locked(void)",
                "static int64_t hint_target_locked_from_g_lock(void)",
                "static void hint_init_for_tid(int32_t tid)",
                "static void hint_set_showing(int showing)",
            )
        )
        # Ensure setSurface invokes hint_set_showing(g_has_surface) and serve() gates on g_hint_showing.
        self.assertIn("hint_set_showing(g_has_surface);", source)
        self.assertIn("if (g_hint_showing) {", source)

        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
        self.assertIsNotNone(cc)
        with tempfile.TemporaryDirectory() as tmp:
            c_path = Path(tmp) / "test.c"
            bin_path = Path(tmp) / "test"
            c_path.write_text(HARNESS + "\n" + extracted + "\n" + TESTS)
            subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(c_path), "-pthread", "-o", str(bin_path)], check=True)
            res = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
            self.assertIn("display ADPF lifecycle: OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
