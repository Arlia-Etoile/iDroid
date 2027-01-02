// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class TouchpadScrollTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void checkNear(float actual, float expected, String msg) {
        if (Float.isNaN(actual) || Math.abs(actual - expected) > 1e-6f) {
            throw new AssertionError(msg + ": expected " + expected + " got " + actual);
        }
    }

    public static void main(String[] args) {
        // 40 pixels a wheel unit, as kernel/iokit.cpp scrolls the screen used as a trackpad.
        checkNear(TouchpadScroll.wheel(40f), 1f, "40 px is one unit");
        checkNear(TouchpadScroll.wheel(10f), 0.25f, "fractions stay: the Mac scrolls smoothly");
        // Positive distance advances the document down/right, as the wheel packet does.
        checkNear(TouchpadScroll.wheel(-80f), -2f, "a negative distance scrolls back");
        checkNear(TouchpadScroll.wheel(0f), 0f, "no distance, no wheel");
        checkNear(TouchpadScroll.wheel(Float.NaN), 0f, "NaN is no scroll");
        checkNear(TouchpadScroll.wheel(Float.POSITIVE_INFINITY), 0f, "infinity is no scroll");

        // A batched move: every historical sample is a distance of its own, as is the current one.
        float sum = 0f;
        for (float sample : new float[] {3f, -1f, 2.5f, 4f}) sum = TouchpadScroll.add(sum, sample);
        checkNear(sum, 8.5f, "history and current add up");
        checkNear(TouchpadScroll.add(2f, Float.NaN), 2f, "a sample that is no number adds nothing");
        checkNear(TouchpadScroll.add(2f, Float.NEGATIVE_INFINITY), 2f, "nor does an infinite one");
        checkNear(TouchpadScroll.wheel(sum), 8.5f / 40f, "the batch is one wheel packet");

        // Tracker with standard Android 14 gesture scroll axes: uses axes only, never falls back.
        {
            TouchpadScroll.Tracker t = new TouchpadScroll.Tracker();
            t.begin(1000f, 1000f);
            check(t.move(20f, 40f, 980f, 960f), "axis move emits");
            checkNear(t.wheelY(), 1f, "axis dy used directly");
            checkNear(t.wheelX(), 0.5f, "axis dx used directly");
            // Subsequent zero-axis sample during the same gesture must not fall back to (x, y).
            check(!t.move(0f, 0f, 900f, 800f), "once axis is seen, zero-axis move does not fall back");
            check(!t.finish(850f, 750f), "finish after axis gesture emits nothing");
        }

        // First MOVE batch whose non-zero historical and current axis samples cancel to 0 still
        // latches axis mode and never falls back to (x, y).
        {
            TouchpadScroll.Tracker t = new TouchpadScroll.Tracker();
            t.begin(1000f, 1000f, 3f);
            boolean axisReported = TouchpadScroll.hasSample(20f) || TouchpadScroll.hasSample(-20f);
            float sumY = TouchpadScroll.add(TouchpadScroll.add(0f, 20f), -20f);
            check(!t.move(axisReported, 0f, sumY, 1000f, 700f),
                    "canceling axis batch emits no wheel and no coordinate fallback");
            check(!t.move(false, 0f, 0f, 1000f, 500f),
                    "later zero-axis batch after canceling batch still stays in axis mode");
            check(!t.finish(1000f, 400f), "finish after canceling axis batch emits nothing");
        }
        check(!TouchpadScroll.hasSample(0f), "zero is not an axis sample");
        check(!TouchpadScroll.hasSample(Float.NaN), "NaN is not an axis sample");
        check(!TouchpadScroll.hasSample(Float.POSITIVE_INFINITY), "Inf is not an axis sample");
        check(TouchpadScroll.hasSample(-0.5f), "non-zero finite value is an axis sample");

        // Tracker with OEM pointer-mode two-finger swipe (cls=3, gesture scroll axes == 0):
        // falls back to density-normalized negated (x, y) deltas (including out-of-bounds y).
        {
            TouchpadScroll.Tracker t = new TouchpadScroll.Tracker();
            t.begin(1318f, 1056f, 3f);  // 480 dpi tablet -> 180 px per wheel unit
            // Fingers drag down (+180 px Y): negative wheel (-1.0).
            check(t.move(0f, 0f, 1318f, 1236f), "downward coordinate delta emits");
            checkNear(t.wheelY(), -1f, "downward drag -> -1.0 wheel at 3x density");
            checkNear(t.wheelX(), 0f, "no X delta");
            // Fingers drag up past y = 0 (1236 -> -24 = -1260 px) and right (+90 px).
            check(t.move(0f, 0f, 1408f, -24f), "upward out-of-bounds coordinate delta emits");
            checkNear(t.wheelY(), 7f, "upward drag -> +7.0 wheel");
            checkNear(t.wheelX(), -0.5f, "rightward drag -> -0.5 wheel");
            // Trailing delta on ACTION_UP is emitted too.
            check(t.finish(1318f, -114f), "finish emits trailing delta");
            checkNear(t.wheelY(), 0.5f, "trailing upward delta");
            checkNear(t.wheelX(), 0.5f, "trailing leftward delta");
            check(!t.move(0f, 0f, 1000f, 1000f), "inactive after finish");
        }

        // Low/invalid density clamps to 1x (60 px per wheel unit) so scroll is never amplified.
        checkNear(TouchpadScroll.fallbackWheel(60f, 1f), 1f, "1x fallback scale");
        checkNear(TouchpadScroll.fallbackWheel(60f, 0f), 1f, "zero density clamps to 1x");
        checkNear(TouchpadScroll.fallbackWheel(60f, Float.NaN), 1f, "NaN density clamps to 1x");
        checkNear(TouchpadScroll.fallbackWheel(180f, 3f), 1f, "3x fallback scale");

        System.out.println("TouchpadScrollTest: all ok");
    }
}
