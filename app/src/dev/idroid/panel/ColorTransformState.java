// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;

/**
 * Pure state machine and 3x3 linear-RGB matrix arithmetic for {@link ColorTransform}.
 *
 * When the GPU host bakes display colour into presented frames (kernel/display_link.h
 * kDisplayColorApplied + kDisplayFrameColor), SurfaceFlinger stays neutral (HWC hardware
 * overlay) whenever the target matrix matches the on-screen GPU frame. If the target matrix
 * changes while the guest screen is static (no new GPU frames for {@link #IDLE_DEBOUNCE_MS}),
 * this computes the relative correction M_delta = M_target * M_baked^-1 for SurfaceFlinger
 * until the next GPU frame arrives with the new matrix baked in.
 */
final class ColorTransformState {
    static final long IDLE_DEBOUNCE_MS = 50L;
    static final float NEUTRAL_EPSILON = 0.01f;
    private static final float DET_EPSILON = 1e-4f;
    static final float[] IDENTITY = {1, 0, 0, 0, 1, 0, 0, 0, 1};

    static final class Action {
        final boolean applyNow;
        final float[] columns;       // 9 floats, column-major for SurfaceFlinger; non-null iff applyNow
        final boolean neutral;       // true iff columns is IDENTITY
        final long scheduleDelayMs;  // >= 0: schedule idle timeout; -1: do not schedule
        final boolean cancelPending; // cancel any previously scheduled idle timeout
        final long token;            // matches pending idle timer when scheduleDelayMs >= 0

        private Action(boolean applyNow, float[] columns, boolean neutral,
                       long scheduleDelayMs, boolean cancelPending, long token) {
            this.applyNow = applyNow;
            this.columns = columns;
            this.neutral = neutral;
            this.scheduleDelayMs = scheduleDelayMs;
            this.cancelPending = cancelPending;
            this.token = token;
        }

        static Action noop() {
            return new Action(false, null, true, -1L, false, 0L);
        }

        static Action cancelOnly() {
            return new Action(false, null, true, -1L, true, 0L);
        }

        static Action apply(float[] columns, boolean neutral, boolean cancelPending) {
            return new Action(true, columns, neutral, -1L, cancelPending, 0L);
        }

        static Action schedule(long delayMs, long token, boolean cancelPending, boolean resetSurfaceNeutral) {
            return new Action(resetSurfaceNeutral, resetSurfaceNeutral ? toColumns(IDENTITY) : null,
                    true, delayMs, cancelPending, token);
        }
    }

    private float[] target;      // row-major, out = m · in; null until this guest gives one
    private float[] gpuBaked;    // row-major matrix baked into current GPU frame, or null on CPU fallback
    private boolean hasTarget;
    private boolean appliedNonNeutral;
    private boolean idlePending;
    private long idleToken;

    static boolean isNeutral(float[] m) {
        if (m == null || m.length != 9) return true;
        for (int i = 0; i < 9; i++) {
            float v = m[i];
            if (!Float.isFinite(v) || Math.abs(v - IDENTITY[i]) >= NEUTRAL_EPSILON) return false;
        }
        return true;
    }

    static float[] toColumns(float[] m) {
        return new float[] {m[0], m[3], m[6], m[1], m[4], m[7], m[2], m[5], m[8]};
    }

    /** Inverts a row-major 3x3 matrix, or returns null when singular / non-finite. */
    static float[] invert3x3(float[] m) {
        if (m == null || m.length != 9) return null;
        float a00 = m[0], a01 = m[1], a02 = m[2];
        float a10 = m[3], a11 = m[4], a12 = m[5];
        float a20 = m[6], a21 = m[7], a22 = m[8];
        float c00 = a11 * a22 - a12 * a21;
        float c01 = a12 * a20 - a10 * a22;
        float c02 = a10 * a21 - a11 * a20;
        float det = a00 * c00 + a01 * c01 + a02 * c02;
        if (!Float.isFinite(det) || Math.abs(det) < DET_EPSILON) return null;
        float invDet = 1.0f / det;
        float[] inv = {
            c00 * invDet,
            (a02 * a21 - a01 * a22) * invDet,
            (a01 * a12 - a02 * a11) * invDet,
            c01 * invDet,
            (a00 * a22 - a02 * a20) * invDet,
            (a02 * a10 - a00 * a12) * invDet,
            c02 * invDet,
            (a01 * a20 - a00 * a21) * invDet,
            (a00 * a11 - a01 * a10) * invDet,
        };
        for (float v : inv) {
            if (!Float.isFinite(v)) return null;
        }
        return inv;
    }

    /** Multiplies two row-major 3x3 matrices (a · b), or returns null if any element is non-finite. */
    static float[] mul3x3(float[] a, float[] b) {
        if (a == null || b == null || a.length != 9 || b.length != 9) return null;
        float[] out = new float[9];
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 3; c++) {
                float v = a[r * 3] * b[c] + a[r * 3 + 1] * b[3 + c] + a[r * 3 + 2] * b[6 + c];
                if (!Float.isFinite(v)) return null;
                out[r * 3 + c] = v;
            }
        }
        return out;
    }

    /**
     * Row-major matrix SurfaceFlinger must apply on top of the current frame so that the
     * combined linear-RGB output matches {@code target}.
     */
    static float[] effectiveMatrix(float[] target, float[] gpuBaked) {
        if (target == null || target.length != 9) return IDENTITY;
        float[] effTarget = isNeutral(target) ? IDENTITY : target;
        if (gpuBaked == null || gpuBaked.length != 9) return effTarget;
        float[] effBaked = isNeutral(gpuBaked) ? IDENTITY : gpuBaked;
        if (effBaked == IDENTITY) return effTarget;
        float[] inv = invert3x3(effBaked);
        if (inv == null) return IDENTITY;
        float[] delta = mul3x3(effTarget, inv);
        if (delta == null || isNeutral(delta)) return IDENTITY;
        return delta;
    }

    private static float[] copyMatrix(float[] m) {
        return (m != null && m.length == 9) ? Arrays.copyOf(m, 9) : null;
    }

    Action setTarget(float[] m) {
        target = copyMatrix(m);
        return evaluate(false, false, false, false);
    }

    Action setGpuBaked(float[] baked) {
        float[] next = copyMatrix(baked);
        boolean progressed = next != null && !Arrays.equals(gpuBaked, next);
        gpuBaked = next;
        return evaluate(progressed, false, false, false);
    }

    Action onTargetViewChanged(boolean attached, boolean changed) {
        if (!attached) {
            hasTarget = false;
            appliedNonNeutral = false;
            if (idlePending) {
                idlePending = false;
                ++idleToken;
                return Action.cancelOnly();
            }
            return Action.noop();
        }
        hasTarget = true;
        boolean cancelPrev = false;
        if (changed) {
            appliedNonNeutral = false;
            if (idlePending) {
                idlePending = false;
                ++idleToken;
                cancelPrev = true;
            }
        }
        return evaluate(false, false, cancelPrev, changed);
    }

    Action onIdleTimeout(long token) {
        if (!idlePending || token != idleToken) return Action.noop();
        idlePending = false;
        return evaluate(false, true, false, false);
    }

    void confirmApplied(boolean nonNeutral) {
        appliedNonNeutral = nonNeutral;
    }

    boolean isIdlePending() {
        return idlePending;
    }

    boolean isAppliedNonNeutral() {
        return appliedNonNeutral;
    }

    private Action evaluate(boolean gpuProgressed, boolean fromTimer,
                            boolean forceCancel, boolean resetSurfaceNeutral) {
        if (!hasTarget) return forceCancel ? Action.cancelOnly() : Action.noop();
        float[] eff = effectiveMatrix(target, gpuBaked);
        boolean neutral = isNeutral(eff);
        if (neutral) {
            boolean cancel = forceCancel || idlePending;
            if (idlePending) {
                idlePending = false;
                ++idleToken;
            }
            return Action.apply(toColumns(IDENTITY), true, cancel);
        }
        if (gpuBaked == null || appliedNonNeutral || fromTimer) {
            boolean cancel = forceCancel || idlePending;
            if (idlePending) {
                idlePending = false;
                ++idleToken;
            }
            return Action.apply(toColumns(eff), false, cancel);
        }
        // GPU owns colour and SurfaceFlinger is currently neutral (HWC DEVICE).
        // Defer fallback briefly so active 120 Hz frames never trigger an HWC bounce.
        if (!idlePending || gpuProgressed) {
            boolean cancel = forceCancel || idlePending;
            idlePending = true;
            long token = ++idleToken;
            return Action.schedule(IDLE_DEBOUNCE_MS, token, cancel, resetSurfaceNeutral);
        }
        // Keep the original idle deadline so continuous static ramps do not starve fallback.
        return forceCancel ? Action.cancelOnly() : Action.noop();
    }
}
