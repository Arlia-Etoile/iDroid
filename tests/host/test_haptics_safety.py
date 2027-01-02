# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HAPTICS = ROOT / "app/src/dev/idroid/panel/Haptics.java"

STUBS = {
    "android/content/Context.java": """
package android.content;
public class Context {
    public static final String VIBRATOR_SERVICE = "vibrator";
    public Object vibrator;
    public Object getSystemService(String name) { return VIBRATOR_SERVICE.equals(name) ? vibrator : null; }
}
""",
    "android/media/AudioAttributes.java": """
package android.media;
public class AudioAttributes {
    public static final int USAGE_GAME = 14;
    public static final int CONTENT_TYPE_SONIFICATION = 4;
    public static class Builder {
        public Builder setUsage(int u) { return this; }
        public Builder setContentType(int c) { return this; }
        public AudioAttributes build() { return new AudioAttributes(); }
    }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static final class VERSION {
        public static int SDK_INT = 28;
    }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long uptime = 1000L;
    public static long uptimeMillis() { return uptime; }
}
""",
    "android/os/VibrationEffect.java": """
package android.os;
public class VibrationEffect {
    public static final int DEFAULT_AMPLITUDE = -1;
    public static final int EFFECT_TICK = 2;
    public static final int EFFECT_CLICK = 0;
    public static final int EFFECT_HEAVY_CLICK = 5;
    public final long durationMs;
    public final int amplitude;
    private VibrationEffect(long d, int a) { this.durationMs = d; this.amplitude = a; }
    public static VibrationEffect createOneShot(long ms, int amp) {
        if (ms <= 0) throw new IllegalArgumentException("duration must be positive: " + ms);
        return new VibrationEffect(ms, amp);
    }
    public static VibrationEffect createPredefined(int id) { return new VibrationEffect(10, DEFAULT_AMPLITUDE); }
    public static Composition startComposition() { return new Composition(); }
    public static class Composition {
        public static final int PRIMITIVE_CLICK = 1;
        public static final int PRIMITIVE_TICK = 7;
        public Composition addPrimitive(int id, float scale) { return this; }
        public VibrationEffect compose() { return new VibrationEffect(10, DEFAULT_AMPLITUDE); }
    }
}
""",
    "android/os/Vibrator.java": """
package android.os;
import android.media.AudioAttributes;
public class Vibrator {
    public static final int VIBRATION_EFFECT_SUPPORT_YES = 1;
    public boolean hasMotor = true;
    public boolean hasAmp = false;
    public boolean throwOnCancel = false;
    public int vibrateCalls;
    public int cancelCalls;
    public VibrationEffect lastEffect;
    public boolean hasVibrator() { return hasMotor; }
    public boolean hasAmplitudeControl() { return hasAmp; }
    public boolean areAllPrimitivesSupported(int... ids) { return false; }
    public int[] areEffectsSupported(int... ids) { return new int[ids.length]; }
    public void vibrate(VibrationEffect e, AudioAttributes a) { vibrateCalls++; lastEffect = e; }
    public void cancel() {
        cancelCalls++;
        if (throwOnCancel) throw new SecurityException("cancel denied");
    }
}
""",
    "android/util/Log.java": """
package android.util;
public class Log {
    public static int i(String tag, String msg) { return 0; }
    public static int w(String tag, String msg, Throwable t) { return 0; }
}
""",
    "dev/idroid/panel/HapticDetector.java": """
package dev.idroid.panel;
final class HapticDetector {
    static final int AGAIN_MS = 30;
    interface Sink {
        void tap(float strength, float hz);
        void sustain(float strength, float hz);
        void sustainEnd();
    }
}
""",
    "dev/idroid/panel/LinearMotorHaptics.java": """
package dev.idroid.panel;
import android.content.Context;
final class LinearMotorHaptics {
    static Haptics create(Context c) { return null; }
}
""",
    "dev/idroid/panel/RichTapHaptics.java": """
package dev.idroid.panel;
import android.content.Context;
final class RichTapHaptics {
    static Haptics create(Context c) { return null; }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.content.Context;
import android.os.Vibrator;

public class HapticsSafetyHarness {
    public static void main(String[] args) {
        // 1. Null Vibrator service must not throw NPE in of(), tap(), sustain(), sustainEnd().
        Context noService = new Context();
        Haptics none = Haptics.of(noService);
        none.tap(0.5f, 150f);
        none.sustain(0.5f, 150f);
        none.sustainEnd();

        // 2. Vibrator present with hasVibrator() == false must be a no-op.
        Context noMotorCtx = new Context();
        Vibrator noMotor = new Vibrator();
        noMotor.hasMotor = false;
        noMotorCtx.vibrator = noMotor;
        Haptics silent = Haptics.of(noMotorCtx);
        silent.tap(0.5f, 150f);
        silent.sustain(0.5f, 150f);
        silent.sustainEnd();
        if (noMotor.vibrateCalls != 0 || noMotor.cancelCalls != 0) {
            throw new AssertionError("expected no vibrator calls when hasVibrator() is false");
        }

        // 3. Negative and NaN strength must clamp safely without IllegalArgumentException.
        Context ctx = new Context();
        Vibrator v = new Vibrator();
        ctx.vibrator = v;
        Haptics h = new Haptics(ctx);
        h.tap(-5.0f, 100f);
        if (v.lastEffect == null || v.lastEffect.durationMs != 8) {
            throw new AssertionError("expected clamped duration 8 ms, got "
                    + (v.lastEffect == null ? "null" : v.lastEffect.durationMs));
        }
        h.tap(Float.NaN, 100f);
        if (v.lastEffect.durationMs != 8) {
            throw new AssertionError("expected NaN strength clamped to 8 ms");
        }
        if (Float.isNaN(Haptics.felt(Float.NaN)) || Haptics.felt(Float.NaN) < 0.3f) {
            throw new AssertionError("expected felt(NaN) == 0.3f");
        }

        // 4. sustainEnd() catches RuntimeException from vibrator.cancel() and resets state.
        v.throwOnCancel = true;
        h.sustain(0.8f, 100f);
        h.sustainEnd();
        if (v.cancelCalls != 1) throw new AssertionError("expected cancel() called once");
        // Subsequent sustainEnd() is a no-op because until was reset even after exception.
        h.sustainEnd();
        if (v.cancelCalls != 1) throw new AssertionError("expected second sustainEnd() to be no-op");
    }
}
"""


class HapticsSafetyTest(unittest.TestCase):
    def test_haptics_null_vibrator_clamping_and_cancel_safety(self):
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
            harness = src / "dev/idroid/panel/HapticsSafetyHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(HAPTICS)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.HapticsSafetyHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
