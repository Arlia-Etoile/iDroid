// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Translates single-pointer buttonless finger gestures from Android's {@code TouchInputMapper}
 * pointer mode ({@code DeviceType::POINTER}) into Mac left clicks and scroll wheel deltas.
 *
 * <p>Touchpads that Android classifies as pointer-mode touch devices (such as OEM pogo-pin
 * keyboard touchpads exposing {@code SOURCE_MOUSE | SOURCE_TOUCHSCREEN} rather than Android 14's
 * {@code SOURCE_TOUCHPAD}) deliver physical clicks with {@code BUTTON_PRIMARY}/{@code
 * BUTTON_SECONDARY}, cursor movement as {@code ACTION_HOVER_MOVE}, tap-to-click as a short
 * buttonless {@code ACTION_DOWN}/{@code ACTION_UP} with {@code TOOL_TYPE_FINGER}, and legacy
 * pre-API-34 two-finger swipes as a buttonless single-pointer drag ({@code ACTION_DOWN}/{@code
 * ACTION_MOVE}/{@code ACTION_UP} without {@code CLASSIFICATION_TWO_FINGER_SWIPE} or {@code
 * ACTION_SCROLL}). Plain Java so host JVM tests can exercise every transition directly.
 */
final class PointerTouchpad {
    /** A buttonless tap longer than this is a stationary hold, not a click. */
    static final long TAP_MAX_MS = 400L;

    private enum State { IDLE, PENDING, SCROLLING }

    private final float defaultSlopSq;
    private float activeSlopSq;
    private State state = State.IDLE;
    private float density = 1f;
    private long downTimeMs;
    private float downX, downY;
    private float lastX, lastY;
    private float scrollAccumX, scrollAccumY;
    private float wheelY, wheelX;
    private float clickX, clickY;

    PointerTouchpad(float slopPx) {
        float s = Float.isFinite(slopPx) && slopPx > 0f ? slopPx : 0f;
        this.defaultSlopSq = s * s;
        this.activeSlopSq = this.defaultSlopSq;
    }

    boolean active() {
        return state != State.IDLE;
    }

    void cancel() {
        state = State.IDLE;
        density = 1f;
        activeSlopSq = defaultSlopSq;
        scrollAccumX = 0f;
        scrollAccumY = 0f;
        wheelY = 0f;
        wheelX = 0f;
    }

    void down(long timeMs, float x, float y) {
        down(timeMs, x, y, 1f, -1f);
    }

    void down(long timeMs, float x, float y, float displayDensity) {
        down(timeMs, x, y, displayDensity, -1f);
    }

    void down(long timeMs, float x, float y, float displayDensity, float slopPx) {
        if (!isFinite(x, y)) {
            cancel();
            return;
        }
        state = State.PENDING;
        density = Float.isFinite(displayDensity) && displayDensity > 1f ? displayDensity : 1f;
        activeSlopSq = Float.isFinite(slopPx) && slopPx >= 0f ? slopPx * slopPx : defaultSlopSq;
        downTimeMs = timeMs;
        downX = lastX = x;
        downY = lastY = y;
        scrollAccumX = 0f;
        scrollAccumY = 0f;
        wheelY = 0f;
        wheelX = 0f;
    }

    void sample(float x, float y) {
        if (state == State.IDLE || !isFinite(x, y)) return;
        if (state == State.PENDING) {
            float dx = x - downX;
            float dy = y - downY;
            if (dx * dx + dy * dy <= activeSlopSq) return;
            state = State.SCROLLING;
        }
        scrollAccumX += x - lastX;
        scrollAccumY += y - lastY;
        lastX = x;
        lastY = y;
    }

    /** Converts accumulated drag displacement into a Mac wheel delta; returns true if non-zero. */
    boolean flushScroll() {
        if (scrollAccumX == 0f && scrollAccumY == 0f) {
            wheelY = 0f;
            wheelX = 0f;
            return false;
        }
        // Pointer-mode swipe coordinates move with the fingers (same sign as kernel/iokit.cpp
        // kWheelPerPixel): dragging fingers up (dy < 0) advances the document down (> 0).
        wheelY = TouchpadScroll.fallbackWheel(-scrollAccumY, density);
        wheelX = TouchpadScroll.fallbackWheel(-scrollAccumX, density);
        scrollAccumX = 0f;
        scrollAccumY = 0f;
        return wheelY != 0f || wheelX != 0f;
    }

    /**
     * Completes the gesture on {@code ACTION_UP}. Returns true when a short stationary tap should
     * emit a primary left click at ({@link #clickX()}, {@link #clickY()}).
     */
    boolean finish(long timeMs, boolean canceled) {
        if (state == State.IDLE) return false;
        boolean click = !canceled && state == State.PENDING
                && timeMs >= downTimeMs && timeMs - downTimeMs <= TAP_MAX_MS;
        clickX = downX;
        clickY = downY;
        cancel();
        return click;
    }

    float wheelY() { return wheelY; }
    float wheelX() { return wheelX; }
    float clickX() { return clickX; }
    float clickY() { return clickY; }

    private static boolean isFinite(float x, float y) {
        return Float.isFinite(x) && Float.isFinite(y);
    }
}
