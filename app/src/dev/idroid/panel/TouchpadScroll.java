// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * A touchpad's two-finger scroll as the Mac's wheel. From Android 14, a two-finger swipe on a
 * touchpad reaches the app as one fake finger whose events are classified
 * {@code MotionEvent.CLASSIFICATION_TWO_FINGER_SWIPE}; each move carries the distance to scroll
 * in display pixels ({@code AXIS_GESTURE_SCROLL_X_DISTANCE} and {@code _Y_DISTANCE}), positive
 * moving the document right and down as {@code View.scrollBy} does, with the touchpad's
 * scrolling direction setting already applied (inputflinger's GestureConverter::handleScroll).
 * The fake finger is no pointer: it starts where the cursor is and moves with the fingers.
 *
 * <p>Some OEM pointer-mode touchpads (such as vivo's {@code pogo_touchpad}) set
 * {@code CLASSIFICATION_TWO_FINGER_SWIPE} and displace the fake finger's {@code (x, y)} position
 * while leaving {@code AXIS_GESTURE_SCROLL_*} at zero. {@link Tracker} uses the dedicated scroll
 * axes whenever the gesture reports them and falls back to negated {@code (x, y)} deltas when it
 * does not.
 *
 * <p>The Mac's wheel packet ({@link PanelLink#wheel(float, float)}) is in wheel units, positive
 * advancing the document down and right. kernel/iokit.cpp scrolls 40 pixels a unit for the
 * screen used as a trackpad, and this uses the same scale.
 */
final class TouchpadScroll {
    /** Display pixels of scroll distance in one Mac wheel unit (kernel/iokit.cpp kWheelPerPixel). */
    static final float PIXELS_PER_WHEEL = 40f;

    /**
     * Density-independent pixels of pointer-mode fake-finger travel per Mac wheel unit when the
     * touchpad leaves {@code AXIS_GESTURE_SCROLL_*} at zero. Pointer-mode {@code TouchInputMapper}
     * scales raw touchpad motion across the full display in physical pixels (scaling with display
     * density), and macOS adds mouse-wheel acceleration on top of the 40-pt base wheel unit;
     * normalizing by display density at 60 dp/unit keeps scroll distance consistent across
     * 1x-3x displays.
     */
    static final float FALLBACK_DP_PER_WHEEL = 60f;

    private TouchpadScroll() {}

    /** Wheel units for a scroll distance in display pixels; 0 for a value that is no number. */
    static float wheel(float pixels) {
        return finite(pixels) / PIXELS_PER_WHEEL;
    }

    /** Wheel units for a pointer-mode coordinate fallback delta in display pixels. */
    static float fallbackWheel(float pixels, float density) {
        float scale = Float.isFinite(density) && density > 1f ? density : 1f;
        return finite(pixels) / (FALLBACK_DP_PER_WHEEL * scale);
    }

    /** Whether one gesture scroll axis sample is finite and non-zero. */
    static boolean hasSample(float sample) {
        return Float.isFinite(sample) && sample != 0f;
    }

    /**
     * {@code sum} with one more sample of a batched move, each a relative distance of its own
     * (the historical samples and the current one); a sample that is no number adds nothing.
     */
    static float add(float sum, float sample) {
        return sum + finite(sample);
    }

    /** Per-gesture state for {@code CLASSIFICATION_TWO_FINGER_SWIPE} with coordinate fallback. */
    static final class Tracker {
        private boolean active, sawAxis;
        private float density = 1f;
        private float lastX, lastY;
        private float wheelY, wheelX;

        void reset() {
            active = false;
            sawAxis = false;
            density = 1f;
            wheelY = 0f;
            wheelX = 0f;
        }

        void begin(float x, float y) {
            begin(x, y, 1f);
        }

        void begin(float x, float y, float displayDensity) {
            sawAxis = false;
            density = Float.isFinite(displayDensity) && displayDensity > 1f ? displayDensity : 1f;
            wheelY = 0f;
            wheelX = 0f;
            if (Float.isFinite(x) && Float.isFinite(y)) {
                active = true;
                lastX = x;
                lastY = y;
            } else {
                active = false;
            }
        }

        /**
         * Processes one {@code ACTION_MOVE} batch. Returns true when {@link #wheelY()} or
         * {@link #wheelX()} is non-zero and should be emitted.
         */
        boolean move(float axisDx, float axisDy, float x, float y) {
            return move(hasSample(axisDx) || hasSample(axisDy), axisDx, axisDy, x, y);
        }

        /**
         * Processes one {@code ACTION_MOVE} batch where {@code axisReported} indicates that at
         * least one finite non-zero gesture scroll axis sample was present in the batch (even if
         * historical and current samples summed to zero).
         */
        boolean move(boolean axisReported, float axisDx, float axisDy, float x, float y) {
            float adx = finite(axisDx);
            float ady = finite(axisDy);
            boolean finitePos = Float.isFinite(x) && Float.isFinite(y);
            if (axisReported || adx != 0f || ady != 0f) {
                sawAxis = true;
                if (finitePos) {
                    lastX = x;
                    lastY = y;
                }
                wheelY = wheel(ady);
                wheelX = wheel(adx);
                return wheelY != 0f || wheelX != 0f;
            }
            if (!sawAxis && active && finitePos) {
                float dx = x - lastX;
                float dy = y - lastY;
                lastX = x;
                lastY = y;
                // Pointer-mode fake finger coordinates move with the fingers, opposite View.scrollBy.
                wheelY = fallbackWheel(-dy, density);
                wheelX = fallbackWheel(-dx, density);
                return wheelY != 0f || wheelX != 0f;
            }
            if (finitePos) {
                lastX = x;
                lastY = y;
            }
            wheelY = 0f;
            wheelX = 0f;
            return false;
        }

        /** Finishes the gesture on {@code ACTION_UP}, emitting any trailing coordinate delta. */
        boolean finish(float x, float y) {
            boolean emit = false;
            if (!sawAxis && active && Float.isFinite(x) && Float.isFinite(y)) {
                wheelY = fallbackWheel(-(y - lastY), density);
                wheelX = fallbackWheel(-(x - lastX), density);
                emit = wheelY != 0f || wheelX != 0f;
            } else {
                wheelY = 0f;
                wheelX = 0f;
            }
            active = false;
            sawAxis = false;
            return emit;
        }

        float wheelY() { return wheelY; }
        float wheelX() { return wheelX; }
    }

    private static float finite(float v) {
        return Float.isNaN(v) || Float.isInfinite(v) ? 0f : v;
    }
}
