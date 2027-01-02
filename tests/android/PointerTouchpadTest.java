// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class PointerTouchpadTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void checkNear(float actual, float expected, String msg) {
        if (Float.isNaN(actual) || Math.abs(actual - expected) > 1e-5f) {
            throw new AssertionError(msg + ": expected " + expected + " got " + actual);
        }
    }

    public static void main(String[] args) {
        // 1. Short buttonless tap within slop synthesizes a left click at down coordinates.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 300f, 3f);
            check(pad.active(), "active after down");
            pad.sample(504f, 305f);
            check(!pad.flushScroll(), "tap emits no scroll");
            check(pad.finish(140, false), "short tap emits click");
            check(!pad.active(), "idle after finish");
            checkNear(pad.clickX(), 500f, "click x");
            checkNear(pad.clickY(), 300f, "click y");
        }

        // 2. Stationary press longer than TAP_MAX_MS does not emit a click.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 300f);
            check(!pad.finish(100 + PointerTouchpad.TAP_MAX_MS + 1, false),
                    "long stationary press emits no click");
            check(!pad.active(), "idle after long press");
        }

        // 3. Canceled tap emits neither click nor scroll.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 300f);
            check(!pad.finish(120, true), "canceled tap emits no click");
            check(!pad.active(), "idle after cancel");
        }

        // 4. Single-pointer pointer-mode swipe (legacy TouchInputMapper SWIPE) scrolls naturally
        //    with density normalization and suppresses tap-to-click on lift.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 500f, 1f);
            pad.sample(500f, 492f);  // within slop
            check(!pad.flushScroll(), "sub-slop move does not scroll");
            // Batched upward finger swipe (dy = -60 px at 1x) -> positive Mac wheel (+1.0).
            pad.sample(500f, 470f);
            pad.sample(500f, 440f);
            check(pad.flushScroll(), "batched move flushes wheel delta");
            checkNear(pad.wheelY(), 1.0f, "upward swipe advances document down");
            checkNear(pad.wheelX(), 0.0f, "no horizontal wheel");
            check(!pad.flushScroll(), "second flush without motion emits nothing");
            // Horizontal right swipe (dx = +30 px at 1x) -> negative horizontal wheel (-0.5).
            pad.sample(530f, 440f);
            check(pad.flushScroll(), "horizontal move flushes wheel delta");
            checkNear(pad.wheelY(), 0.0f, "vertical zero");
            checkNear(pad.wheelX(), -0.5f, "rightward finger drag scrolls left");
            check(!pad.finish(180, false), "scroll never synthesizes click on up");
        }

        // 5. High-DPI pointer-mode swipe scales with display density (e.g. 3x -> 180 px/unit).
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 500f, 3f);
            pad.sample(500f, 320f);  // dy = -180 px -> +1.0 wheel unit
            check(pad.flushScroll(), "3x upward swipe emits wheel");
            checkNear(pad.wheelY(), 1.0f, "180 px at 3x = +1.0 wheel unit");
            checkNear(pad.wheelX(), 0.0f, "no horizontal wheel");
            check(!pad.finish(160, false), "no stray click");
        }

        // 6. Per-gesture slop and density override (e.g. 1x external display vs 3x phone).
        {
            PointerTouchpad pad = new PointerTouchpad(24f);  // 3x phone default slop
            pad.down(100, 500f, 500f, 1f, 8f);               // 1x external display slop = 8 px
            pad.sample(500f, 490f);                          // 10 px exceeds 8 px external slop
            check(pad.flushScroll(), "external slop transitions to scroll at 10 px");
            checkNear(pad.wheelY(), 10f / 60f, "1x external density scales at 60 px/wheel");
            check(!pad.finish(150, false), "scroll suppresses click");
            // Next gesture on built-in display restores default phone slop (24 px).
            pad.down(200, 500f, 500f, 3f);
            pad.sample(500f, 490f);                          // 10 px stays inside 24 px phone slop
            check(!pad.flushScroll(), "phone slop keeps 10 px jitter as a tap");
            check(pad.finish(240, false), "short tap within phone slop clicks");
        }

        // 7. Physical button press or cancel mid-gesture clears pending tap cleanly.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, 500f, 300f);
            pad.cancel();
            check(!pad.active(), "inactive after cancel");
            check(!pad.finish(120, false), "no stray click after cancel");
        }

        // 8. Non-finite coordinates are rejected safely.
        {
            PointerTouchpad pad = new PointerTouchpad(12f);
            pad.down(100, Float.NaN, 300f);
            check(!pad.active(), "NaN down ignored");
            pad.down(100, 500f, 300f);
            pad.sample(Float.POSITIVE_INFINITY, 300f);
            check(!pad.flushScroll(), "Inf move ignored");
        }

        System.out.println("PointerTouchpadTest: all ok");
    }
}
