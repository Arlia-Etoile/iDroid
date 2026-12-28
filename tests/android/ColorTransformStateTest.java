// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Host JVM unit tests for ColorTransformState matrix arithmetic and idle fallback debounce.
 */
public final class ColorTransformStateTest {
    private static int failures;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            System.err.println("FAIL: " + msg);
            failures++;
        } else {
            System.out.println("ok " + msg);
        }
    }

    private static boolean approxEqual(float[] a, float[] b, float eps) {
        if (a == null || b == null || a.length != b.length) return false;
        for (int i = 0; i < a.length; i++) {
            if (Math.abs(a[i] - b[i]) > eps) return false;
        }
        return true;
    }

    /** Converts column-major SurfaceFlinger columns back to row-major 3x3 for verification. */
    private static float[] fromColumns(float[] cols) {
        return new float[] {
            cols[0], cols[3], cols[6],
            cols[1], cols[4], cols[7],
            cols[2], cols[5], cols[8],
        };
    }

    private static void testMatrixMath() {
        float[] id = ColorTransformState.IDENTITY;
        float[] calib = {0.998f, 0, 0, 0, 0.997f, 0, 0, 0, 0.996f};
        float[] warm = {1.0f, 0, 0, 0, 0.85f, 0, 0, 0, 0.65f};
        float[] general = {
            0.92f, 0.05f, 0.01f,
            0.03f, 0.86f, 0.04f,
            0.02f, 0.06f, 0.72f,
        };
        float[] singular = {
            0.3f, 0.59f, 0.11f,
            0.3f, 0.59f, 0.11f,
            0.3f, 0.59f, 0.11f,
        };

        check(ColorTransformState.isNeutral(id), "identity is neutral");
        check(ColorTransformState.isNeutral(calib), "factory calibration (~0.998) is neutral");
        check(!ColorTransformState.isNeutral(warm), "warm matrix is not neutral");
        check(!ColorTransformState.isNeutral(new float[] {Float.NaN, 0, 0, 0, 1, 0, 0, 0, 1}),
                "NaN matrix is not neutral");

        float[] inv = ColorTransformState.invert3x3(general);
        check(inv != null, "non-diagonal matrix is invertible");
        check(approxEqual(ColorTransformState.mul3x3(general, inv), id, 1e-5f),
                "A * A^-1 == I for general 3x3");
        check(approxEqual(ColorTransformState.mul3x3(inv, general), id, 1e-5f),
                "A^-1 * A == I for general 3x3");
        check(ColorTransformState.invert3x3(singular) == null, "singular grayscale matrix returns null inverse");

        // effectiveMatrix cases
        check(approxEqual(ColorTransformState.effectiveMatrix(warm, null), warm, 1e-6f),
                "CPU fallback (gpuBaked == null) returns target directly");
        check(approxEqual(ColorTransformState.effectiveMatrix(null, warm), id, 1e-6f),
                "null target (before IDCX arrives on reattach) keeps SurfaceFlinger neutral");
        check(approxEqual(ColorTransformState.effectiveMatrix(warm, warm), id, 1e-6f),
                "matching target and gpuBaked yields identity");
        check(approxEqual(ColorTransformState.effectiveMatrix(calib, id), id, 1e-6f),
                "calibration target against identity baked yields identity");
        check(approxEqual(ColorTransformState.effectiveMatrix(warm, id), warm, 1e-6f),
                "warm target against identity baked yields warm");

        float[] undoWarm = ColorTransformState.effectiveMatrix(id, warm);
        check(approxEqual(ColorTransformState.mul3x3(undoWarm, warm), id, 1e-5f),
                "undoWarm * warm == I (Night Shift ON -> OFF on static screen)");

        float[] warm2 = {1.0f, 0, 0, 0, 0.78f, 0, 0, 0, 0.50f};
        float[] delta = ColorTransformState.effectiveMatrix(warm2, warm);
        check(approxEqual(ColorTransformState.mul3x3(delta, warm), warm2, 1e-5f),
                "delta * warm == warm2 (relative update)");

        check(approxEqual(ColorTransformState.effectiveMatrix(warm, singular), id, 1e-6f),
                "singular baked matrix stays neutral instead of producing NaN/Inf");
    }

    private static void testActive120HzStaysOnHwc() {
        float[] id = ColorTransformState.IDENTITY;
        float[] m1 = {1.0f, 0, 0, 0, 0.92f, 0, 0, 0, 0.80f};
        float[] m2 = {1.0f, 0, 0, 0, 0.88f, 0, 0, 0, 0.72f};

        ColorTransformState s = new ColorTransformState();
        s.onTargetViewChanged(true, true);
        ColorTransformState.Action init = s.setGpuBaked(id);
        check(init.applyNow && init.neutral, "initial GPU identity frame keeps SF neutral");
        s.confirmApplied(false);

        // CoreBrightness sends M1 during active 120 Hz animation: defer SF fallback by 50 ms.
        ColorTransformState.Action a1 = s.setTarget(m1);
        check(!a1.applyNow && a1.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS,
                "active 120Hz target update defers SF fallback instead of breaking HWC");
        check(s.isIdlePending(), "idle timer armed");

        // 8.3 ms later GPU frame arrives with M1 baked: cancels debounce immediately, stays HWC.
        ColorTransformState.Action catchUp = s.setGpuBaked(m1);
        check(catchUp.applyNow && catchUp.neutral && catchUp.cancelPending && !s.isIdlePending(),
                "matching GPU frame cancels debounce and keeps SF neutral");
        s.confirmApplied(false);

        // Stale timer callback from the cancelled token must be a no-op.
        ColorTransformState.Action stale = s.onIdleTimeout(a1.token);
        check(!stale.applyNow && stale.scheduleDelayMs < 0, "stale timer token is ignored");

        // 1-frame-lagged continuous ramp: target M2 arrives, then target M3, then GPU progresses M1->M2.
        float[] m3 = {1.0f, 0, 0, 0, 0.84f, 0, 0, 0, 0.64f};
        ColorTransformState.Action r1 = s.setTarget(m2);
        check(!r1.applyNow && r1.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS,
                "ramp step 1 arms debounce");
        ColorTransformState.Action r2 = s.setTarget(m3);
        check(!r2.applyNow && r2.scheduleDelayMs < 0,
                "subsequent target step without GPU progress does not reset debounce deadline");
        ColorTransformState.Action prog = s.setGpuBaked(m2);
        check(!prog.applyNow && prog.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS
                && prog.cancelPending && prog.token != r1.token,
                "GPU baked matrix progress refreshes debounce timer while animation runs");
        ColorTransformState.Action done = s.setGpuBaked(m3);
        check(done.applyNow && done.neutral && done.cancelPending,
                "GPU catching up to final ramp step cancels debounce");
    }

    private static void testStaticScreenIdleFallbackAndRecovery() {
        float[] id = ColorTransformState.IDENTITY;
        float[] m1 = {1.0f, 0, 0, 0, 0.90f, 0, 0, 0, 0.75f};
        float[] m2 = {1.0f, 0, 0, 0, 0.82f, 0, 0, 0, 0.60f};
        float[] m3 = {1.0f, 0, 0, 0, 0.76f, 0, 0, 0, 0.50f};

        ColorTransformState s = new ColorTransformState();
        s.onTargetViewChanged(true, true);
        s.setGpuBaked(id);
        s.confirmApplied(false);

        // Night Shift ramps on a static screen (no GPU frames arrive).
        ColorTransformState.Action t1 = s.setTarget(m1);
        check(!t1.applyNow && t1.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS,
                "static ramp step 1 schedules idle fallback");
        ColorTransformState.Action t2 = s.setTarget(m2);
        check(!t2.applyNow && t2.scheduleDelayMs < 0,
                "static ramp step 2 keeps original 50 ms deadline (no starvation)");

        // 50 ms elapses: idle timeout applies latest target M2 immediately.
        ColorTransformState.Action fired = s.onIdleTimeout(t1.token);
        check(fired.applyNow && !fired.neutral
                && approxEqual(fromColumns(fired.columns), m2, 1e-5f),
                "idle timeout applies latest target M2 to SurfaceFlinger");
        s.confirmApplied(true);

        // Next ramp step M3 applies immediately (no extra 50 ms wait while already in idle fallback).
        ColorTransformState.Action t3 = s.setTarget(m3);
        check(t3.applyNow && !t3.neutral
                && approxEqual(fromColumns(t3.columns), m3, 1e-5f),
                "subsequent static ramp step applies immediately while in idle fallback");
        s.confirmApplied(true);

        // User touches screen: GPU renders a frame with M3 baked in -> immediately returns to HWC.
        ColorTransformState.Action wake = s.setGpuBaked(m3);
        check(wake.applyNow && wake.neutral, "next GPU frame with M3 baked immediately clears SF to HWC");
        s.confirmApplied(false);

        // Now toggle Night Shift OFF while static (gpuBaked = M3, target = ID).
        ColorTransformState.Action off = s.setTarget(id);
        check(!off.applyNow && off.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS,
                "Night Shift OFF while static schedules idle debounce");
        ColorTransformState.Action offFired = s.onIdleTimeout(off.token);
        check(offFired.applyNow && !offFired.neutral
                && approxEqual(ColorTransformState.mul3x3(fromColumns(offFired.columns), m3), id, 1e-5f),
                "idle timeout applies M3^-1 to recover neutral white on static warm frame");
        s.confirmApplied(true);

        // Next GPU frame renders neutral white (ID) -> immediately clears SF back to HWC.
        ColorTransformState.Action backHwc = s.setGpuBaked(id);
        check(backHwc.applyNow && backHwc.neutral,
                "neutral GPU frame clears M3^-1 immediately and returns to HWC");
        s.confirmApplied(false);
    }

    private static void testCpuFallbackAndSurfaceLifecycle() {
        float[] m1 = {1.0f, 0, 0, 0, 0.85f, 0, 0, 0, 0.65f};
        float[] m2 = {1.0f, 0, 0, 0, 0.78f, 0, 0, 0, 0.52f};

        ColorTransformState s = new ColorTransformState();
        s.onTargetViewChanged(true, true);

        // CPU fallback (gpuBaked == null): applies immediately with no debounce.
        ColorTransformState.Action cpu = s.setTarget(m2);
        check(cpu.applyNow && !cpu.neutral && approxEqual(fromColumns(cpu.columns), m2, 1e-5f),
                "CPU fallback applies target immediately without debounce");
        s.confirmApplied(true);

        // First GPU frame arrives carrying older M1 while SF currently has M2 applied:
        // must immediately replace M2 with M2 * M1^-1 to prevent double-tinting!
        ColorTransformState.Action takeover = s.setGpuBaked(m1);
        check(takeover.applyNow && !takeover.neutral
                && approxEqual(ColorTransformState.mul3x3(fromColumns(takeover.columns), m1), m2, 1e-5f),
                "GPU takeover with older baked matrix immediately replaces SF with relative delta");
        s.confirmApplied(true);

        // GPU drops back to CPU fallback (gpuBaked = null): restores full M2 immediately.
        ColorTransformState.Action backCpu = s.setGpuBaked(null);
        check(backCpu.applyNow && !backCpu.neutral && approxEqual(fromColumns(backCpu.columns), m2, 1e-5f),
                "returning to CPU fallback immediately restores full target matrix");
        s.confirmApplied(true);

        // Surface detach cancels any pending idle timer; switching to a new view resets it neutral.
        s.setGpuBaked(m2);
        s.confirmApplied(false);
        ColorTransformState.Action pending = s.setTarget(m1);
        check(pending.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS, "timer armed before detach");
        ColorTransformState.Action detach = s.onTargetViewChanged(false, true);
        check(detach.cancelPending && !s.isIdlePending(), "surface detach cancels pending idle timer");

        ColorTransformState.Action attach = s.onTargetViewChanged(true, true);
        check(attach.applyNow && attach.neutral && attach.scheduleDelayMs == ColorTransformState.IDLE_DEBOUNCE_MS,
                "attaching new view clears stale surface state to neutral and arms idle debounce");
    }

    private static void testAtomicIdleRecoveryWithDelayedGpuFrame() {
        float[] id = ColorTransformState.IDENTITY;
        float[] warm = {1.0f, 0, 0, 0, 0.85f, 0, 0, 0, 0.65f};

        ColorTransformState s = new ColorTransformState();
        s.onTargetViewChanged(true, true);
        s.setGpuBaked(id);
        s.confirmApplied(false);

        // Enter idle correction on a static screen: SurfaceFlinger applies warm.
        ColorTransformState.Action armed = s.setTarget(warm);
        ColorTransformState.Action idle = s.onIdleTimeout(armed.token);
        check(idle.applyNow && !idle.neutral && approxEqual(fromColumns(idle.columns), warm, 1e-5f),
                "idle fallback applies warm transform");
        s.confirmApplied(true);

        // Delayed first GPU frame carrying warm arrives for atomic commit:
        // ColorTransformState returns IDENTITY for the shared transaction while keeping
        // appliedNonNeutral=true until the atomic buffer+colour transaction actually commits.
        ColorTransformState.Action recover = s.setGpuBaked(warm);
        check(recover.applyNow && recover.neutral && s.isAppliedNonNeutral(),
                "before atomic commit finishes, idle correction is not yet marked cleared");

        // If the atomic commit fails (e.g. transaction rejected before apply), state stays non-neutral.
        // Once the atomic buffer+colour transaction commits, confirmApplied(false) clears it.
        s.confirmApplied(!recover.neutral);
        check(!s.isAppliedNonNeutral(),
                "after atomic commit succeeds, idle correction clears cleanly back to HWC");

        // Atomic hide / CPU fallback (gpuBaked -> null) stages warm transform with the hide transaction.
        ColorTransformState.Action hide = s.setGpuBaked(null);
        check(hide.applyNow && !hide.neutral && approxEqual(fromColumns(hide.columns), warm, 1e-5f)
                && !s.isAppliedNonNeutral(),
                "atomic hide stages full target transform without prematurely marking it applied");
        s.confirmApplied(!hide.neutral);
        check(s.isAppliedNonNeutral(), "after atomic hide commits, CPU fallback transform is active");
    }

    public static void main(String[] args) {
        testMatrixMath();
        testActive120HzStaysOnHwc();
        testStaticScreenIdleFallbackAndRecovery();
        testCpuFallbackAndSurfaceLifecycle();
        testAtomicIdleRecoveryWithDelayedGpuFrame();
        if (failures != 0) {
            System.err.println(failures + " ColorTransformStateTest failure(s)");
            System.exit(1);
        }
        System.out.println("ColorTransformStateTest: ok");
    }
}
