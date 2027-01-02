# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for LTPO/ARR refresh-rate capability detection (PanelView.java) and
native ASurfaceTransaction frame-rate setter behavior across Android API 29-34 (display.c)."""

import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
DISPLAY_C = (ROOT / "app/jni/display.c").read_text()
PANEL_VIEW = (ROOT / "app/src/dev/idroid/panel/PanelView.java").read_text()


def extract_c_block(source: str, start_marker: str, end_marker: str) -> str:
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    return source[start:end]


def extract_java_method(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        ch = source[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
    raise AssertionError(f"unclosed method: {signature}")


NATIVE_HARNESS = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app/jni/display_rate.h"

typedef struct ASurfaceTransaction { int id; } ASurfaceTransaction;
typedef struct ASurfaceControl { int id; } ASurfaceControl;

struct Layer { ASurfaceControl* control; };

static ASurfaceControl fake_ctrl = {1};
static struct Layer fake_layer = {&fake_ctrl};
static struct Layer* g_layer = &fake_layer;
static struct DisplayRateVote g_rate_vote;
static float g_rate_set;
static int8_t g_rate_strategy_set = -1;
static _Atomic int g_rate_boosted_atomic;

static int tx_created, tx_applied, tx_deleted;
static int clear_calls, strategy_calls, compat_calls;
static float last_hz;
static int8_t last_strategy;
static int mode_api;  // 29, 30, 31, 34

static ASurfaceTransaction fake_tx = {1};
static ASurfaceTransaction* ASurfaceTransaction_create(void) { ++tx_created; return &fake_tx; }
static void ASurfaceTransaction_apply(ASurfaceTransaction* t) { assert(t == &fake_tx); ++tx_applied; }
static void ASurfaceTransaction_delete(ASurfaceTransaction* t) { assert(t == &fake_tx); ++tx_deleted; }

static void fake_clear(ASurfaceTransaction* t, ASurfaceControl* c) {
  assert(t == &fake_tx && c == &fake_ctrl);
  ++clear_calls;
  last_hz = 0.0f;
  last_strategy = 0;
}
static void fake_strategy(ASurfaceTransaction* t, ASurfaceControl* c, float hz, int8_t compat, int8_t strat) {
  assert(t == &fake_tx && c == &fake_ctrl && compat == 0);
  ++strategy_calls;
  last_hz = hz;
  last_strategy = strat;
}
static void fake_compat(ASurfaceTransaction* t, ASurfaceControl* c, float hz, int8_t compat) {
  assert(t == &fake_tx && c == &fake_ctrl && compat == 0);
  ++compat_calls;
  last_hz = hz;
  last_strategy = 0;
}

#define RTLD_DEFAULT NULL
static void* dlsym(void* h, const char* name) {
  (void)h;
  if (strcmp(name, "ASurfaceTransaction_clearFrameRate") == 0)
    return mode_api >= 34 ? (void*)fake_clear : NULL;
  if (strcmp(name, "ASurfaceTransaction_setFrameRateWithChangeStrategy") == 0)
    return mode_api >= 31 ? (void*)fake_strategy : NULL;
  if (strcmp(name, "ASurfaceTransaction_setFrameRate") == 0)
    return mode_api >= 30 ? (void*)fake_compat : NULL;
  return NULL;
}
"""

NATIVE_TESTS = r"""
static void reset_env(int api) {
  mode_api = api;
  g_rate_api_looked = 0;
  g_rate_fn_clear = NULL;
  g_rate_fn_strategy = NULL;
  g_rate_fn_compat = NULL;
  g_layer = &fake_layer;
  memset(&g_rate_vote, 0, sizeof g_rate_vote);
  g_rate_set = 0.0f;
  g_rate_strategy_set = -1;
  atomic_store(&g_rate_boosted_atomic, 0);
  tx_created = tx_applied = tx_deleted = 0;
  clear_calls = strategy_calls = compat_calls = 0;
  last_hz = -1.0f;
  last_strategy = -1;
}

int main(void) {
  const int64_t t0 = 10000000000LL;

  // API 29: no setter exists -> never creates standalone transactions.
  reset_env(29);
  display_rate_set_target(&g_rate_vote, 120.0f, 0, t0);
  rate_apply_now_locked(t0);
  rate_apply_now_locked(t0 + 10000000LL);
  assert(tx_created == 0 && tx_applied == 0 && tx_deleted == 0);
  assert(clear_calls == 0 && strategy_calls == 0 && compat_calls == 0);

  // API 30: set_compat only -> applies once for legacy ALWAYS target, then caches without repeating.
  reset_env(30);
  display_rate_set_target(&g_rate_vote, 120.0f, 0, t0);
  rate_apply_now_locked(t0);
  assert(tx_created == 1 && tx_applied == 1 && compat_calls == 1 && last_hz == 120.0f);
  rate_apply_now_locked(t0 + 10000000LL);
  set_rate(&fake_tx, t0 + 20000000LL);
  assert(tx_created == 1 && compat_calls == 1);

  // API 31: seamless boost uses set_strategy(120, ONLY_IF_SEAMLESS), then idle clears with set_strategy(0, 0).
  reset_env(31);
  display_rate_set_target(&g_rate_vote, 120.0f, 1, t0);
  rate_apply_now_locked(t0);
  assert(tx_created == 1 && strategy_calls == 1 && last_hz == 120.0f && last_strategy == 0);
  rate_apply_now_locked(t0 + 100000000LL);
  assert(tx_created == 1 && strategy_calls == 1);
  rate_apply_now_locked(t0 + kDisplayRateAttachHoldNs);
  assert(tx_created == 2 && strategy_calls == 2 && last_hz == 0.0f && clear_calls == 0);
  rate_apply_now_locked(t0 + kDisplayRateAttachHoldNs + 100000000LL);
  assert(tx_created == 2 && strategy_calls == 2);

  // API 34: seamless idle uses ASurfaceTransaction_clearFrameRate and does not repeat while idle.
  reset_env(34);
  display_rate_set_target(&g_rate_vote, 120.0f, 1, t0);
  rate_apply_now_locked(t0);
  assert(tx_created == 1 && strategy_calls == 1 && last_hz == 120.0f && last_strategy == 0);
  rate_apply_now_locked(t0 + kDisplayRateAttachHoldNs);
  assert(tx_created == 2 && clear_calls == 1 && g_rate_set == 0.0f);
  rate_apply_now_locked(t0 + kDisplayRateAttachHoldNs + 100000000LL);
  assert(tx_created == 2 && clear_calls == 1);

  printf("display rate API capabilities (29/30/31/34): OK\n");
  return 0;
}
"""


class DisplayRatePolicyTest(unittest.TestCase):
    def test_native_api_capability_combinations(self):
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "C compiler required")
        snippet = extract_c_block(
            DISPLAY_C,
            "static void (*g_rate_fn_clear)",
            "// Lock-free fast path for high-frequency touch/motion input:",
        )
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "test.c"
            exe = pathlib.Path(td) / "test"
            src.write_text(NATIVE_HARNESS + snippet + NATIVE_TESTS)
            subprocess.run(
                [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("display rate API capabilities (29/30/31/34): OK", out)

    def test_java_seamless_capability_classification(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("JDK not installed")
        method = extract_java_method(
            PANEL_VIEW,
            "static boolean supportsSeamlessRefresh(int sdkInt, boolean loaded, boolean hasArr,",
        )
        driver = f"""
public class SeamlessTest {{
    {method}
    private static void expect(boolean got, boolean want, String msg) {{
        if (got != want) throw new AssertionError(msg + ": got=" + got + " want=" + want);
    }}
    public static void main(String[] args) {{
        // API < 31 or DisplayLink not loaded -> legacy non-seamless.
        expect(supportsSeamlessRefresh(30, true, false, 1, new float[]{{60f}}, 1, 120), false, "API 30");
        expect(supportsSeamlessRefresh(36, false, true, 1, new float[0], 1, 120), false, "unloaded");

        // API 36 ARR display with empty alternativeRefreshRates -> seamless.
        expect(supportsSeamlessRefresh(36, true, true, 1, new float[0], 1, 120), true, "API 36 ARR");
        expect(supportsSeamlessRefresh(35, true, true, 1, new float[0], 1, 120), false, "API 35 no alts");

        // Non-ARR matching 120 Hz mode with empty alternativeRefreshRates -> NOT seamless (separate groups).
        expect(supportsSeamlessRefresh(34, true, false, 2, new float[0], 2, 120), false, "matching 120Hz no alts");
        expect(supportsSeamlessRefresh(34, true, false, 2, null, 2, 120), false, "matching 120Hz null alts");

        // Same-group seamless 60/120 Hz modes -> seamless both when currently at 120 Hz and at 60 Hz.
        expect(supportsSeamlessRefresh(34, true, false, 2, new float[]{{60f}}, 2, 120), true, "120Hz with 60Hz alt");
        expect(supportsSeamlessRefresh(34, true, false, 1, new float[]{{120f}}, 2, 120), true, "60Hz with 120Hz alt");

        // Seamless 60/90 Hz group cannot reach 120 Hz in another group seamlessly.
        expect(supportsSeamlessRefresh(34, true, false, 1, new float[]{{90f}}, 3, 120), false, "60/90 group to 120Hz");
        System.out.println("seamless refresh classification: OK");
    }}
}}
"""
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "SeamlessTest.java"
            src.write_text(driver)
            subprocess.run([javac, str(src)], check=True)
            out = subprocess.check_output([java, "-cp", td, "SeamlessTest"], text=True)
            self.assertIn("seamless refresh classification: OK", out)


if __name__ == "__main__":
    unittest.main()
