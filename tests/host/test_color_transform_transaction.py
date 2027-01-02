# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
COLOR_TRANSFORM = ROOT / "app/src/dev/idroid/panel/ColorTransform.java"
COLOR_TRANSFORM_STATE = ROOT / "app/src/dev/idroid/panel/ColorTransformState.java"

STUBS = {
    "android/os/Build.java": """
package android.os;
public class Build {
    public static final class VERSION {
        public static final int SDK_INT = 35;
    }
}
""",
    "android/os/Handler.java": """
package android.os;
public class Handler {
    public Handler(Looper l) {}
    public boolean postDelayed(Runnable r, long ms) { return true; }
    public void removeCallbacks(Runnable r) {}
}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    public static Looper getMainLooper() { return new Looper(); }
}
""",
    "android/util/Log.java": """
package android.util;
public class Log {
    public static int w(String tag, String msg, Throwable t) { return 0; }
}
""",
    "android/view/SurfaceControl.java": """
package android.view;
public class SurfaceControl {
    public boolean isValid() { return true; }
    public static class Transaction implements AutoCloseable {
        public static int created;
        public static int closed;
        public static int applied;
        public Transaction() { created++; }
        public void apply() { applied++; }
        @Override public void close() { closed++; }
    }
}
""",
    "android/view/SurfaceView.java": """
package android.view;
public class SurfaceView {
    private final SurfaceControl sc = new SurfaceControl();
    public SurfaceControl getSurfaceControl() { return sc; }
}
""",
    "org/lsposed/hiddenapibypass/HiddenApiBypass.java": """
package org.lsposed.hiddenapibypass;
public final class HiddenApiBypass {
    public static boolean throwOnInvoke;
    public static Object invoke(Class<?> cls, Object recv, String method, Object... args) throws Exception {
        if (throwOnInvoke) throw new IllegalStateException("invoke failed");
        return null;
    }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.view.SurfaceControl;
import android.view.SurfaceView;
import org.lsposed.hiddenapibypass.HiddenApiBypass;

public class ColorTransformTransactionHarness {
    public static void main(String[] args) {
        SurfaceView view = new SurfaceView();

        // 1. applyToSurface() closes Transaction on normal apply.
        SurfaceControl.Transaction.created = 0;
        SurfaceControl.Transaction.closed = 0;
        SurfaceControl.Transaction.applied = 0;
        HiddenApiBypass.throwOnInvoke = false;
        ColorTransform ct = new ColorTransform();
        ct.target(view);
        ct.set(new float[] {0.9f, 0, 0, 0, 0.9f, 0, 0, 0, 0.8f});
        if (SurfaceControl.Transaction.created == 0 || SurfaceControl.Transaction.applied == 0) {
            throw new AssertionError("expected Transaction created and applied");
        }
        if (SurfaceControl.Transaction.closed != SurfaceControl.Transaction.created) {
            throw new AssertionError("Transaction leaked on apply: created="
                    + SurfaceControl.Transaction.created + " closed=" + SurfaceControl.Transaction.closed);
        }

        // 2. applyToSurface() closes Transaction when HiddenApiBypass.invoke throws.
        SurfaceControl.Transaction.created = 0;
        SurfaceControl.Transaction.closed = 0;
        HiddenApiBypass.throwOnInvoke = true;
        ColorTransform ctFail = new ColorTransform();
        ctFail.target(view);
        ctFail.set(new float[] {0.8f, 0, 0, 0, 0.8f, 0, 0, 0, 0.7f});
        if (SurfaceControl.Transaction.created == 0
                || SurfaceControl.Transaction.closed != SurfaceControl.Transaction.created) {
            throw new AssertionError("Transaction leaked on invoke failure: created="
                    + SurfaceControl.Transaction.created + " closed=" + SurfaceControl.Transaction.closed);
        }

        // 3. applyGpuBakedAtomic() closes staged Transaction when HiddenApiBypass.invoke throws.
        SurfaceControl.Transaction.created = 0;
        SurfaceControl.Transaction.closed = 0;
        HiddenApiBypass.throwOnInvoke = false;
        ColorTransform ctAtomic = new ColorTransform();
        ctAtomic.target(view);
        ctAtomic.set(new float[] {0.9f, 0, 0, 0, 0.9f, 0, 0, 0, 0.8f});
        SurfaceControl.Transaction.created = 0;
        SurfaceControl.Transaction.closed = 0;
        HiddenApiBypass.throwOnInvoke = true;
        ctAtomic.applyGpuBakedAtomic(new float[] {0.9f, 0, 0, 0, 0.9f, 0, 0, 0, 0.8f}, tx -> true);
        if (SurfaceControl.Transaction.created != 1 || SurfaceControl.Transaction.closed != 1) {
            throw new AssertionError("staged Transaction leaked in applyGpuBakedAtomic: created="
                    + SurfaceControl.Transaction.created + " closed=" + SurfaceControl.Transaction.closed);
        }
    }
}
"""


class ColorTransformTransactionTest(unittest.TestCase):
    def test_transactions_always_closed(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            classes.mkdir()
            for rel, content in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            harness = src / "dev/idroid/panel/ColorTransformTransactionHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(COLOR_TRANSFORM_STATE), str(COLOR_TRANSFORM)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.ColorTransformTransactionHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
