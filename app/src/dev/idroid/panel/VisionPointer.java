// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.util.ArrayDeque;

/**
 * A single synthetic digitizer for RealitySimulation. A stationary sample
 * establishes the aim before contact. Time is counted from actual dispatch
 * so a busy Android UI thread cannot collapse a short press into one frame.
 * Calls, including the scheduler, run on the panel UI thread.
 */
final class VisionPointer {
    interface Output {
        void send(int phase, float x, float y);
        void after(long ms, Runnable action);
    }

    // IDTC phases from kernel/hostlink.h.
    static final int DOWN = 0, MOVE = 1, UP = 2, CANCEL = 3, HOVER = 4;

    // On 24N124 the virtual keyboard can lose a character if the next aim
    // interrupts the previous pinch, even when both taps hit the key centers.
    private static final int SAMPLE_MS = 50, REPEAT_SAMPLE_MS = 130;
    private static final int HOLD_MS = 235, RELEASE_MS = 200;
    private static final int QUEUE_LIMIT = 4; // limit delayed actions after a burst
    private static final int DRAG_STEPS = 11;

    // The mono ray is aligned to the main window. On N301AP the ring sits
    // 2 px left of that ray on Settings but 16–17 px right on the nearer
    // keyboard, which comes up in the lower third of the 1920 x 1080 view.
    // IDTC has no depth. Blend toward the near plane below the text preview
    // and keep one offset for the entire contact so a vertical drag stays vertical.
    private static float parallax(float y) {
        return unit((y - 2f / 3f) * 4f) * (16f / 1920f);
    }

    private static final class Stroke {
        final float startX, startY, offset;
        float x, y;
        boolean lifted;

        Stroke(float u, float v) {
            offset = parallax(v);
            startX = x = unit(u - offset);
            startY = y = unit(v);
        }
    }

    private final Output output;
    private final ArrayDeque<Stroke> queue = new ArrayDeque<>();
    // finger tracks Android contact. current is the pinch being sent to the guest.
    private Stroke finger, current;
    private long generation;
    private boolean pressed, canLift, settling, repeat, scrolling, catchingUp;
    private float sentX, sentY;
    private int steps;

    VisionPointer(Output output) {
        this.output = output;
    }

    private static float unit(float n) {
        return Math.max(0, Math.min(1, n));
    }

    private void after(long delay, Runnable action) {
        long ticket = generation;
        output.after(delay, () -> {
            if (ticket == generation) action.run();
        });
    }

    void hover(float u, float v) {
        if (current == null && !settling) output.send(HOVER, unit(u - parallax(v)), unit(v));
    }

    void down(float u, float v) {
        if (finger != null || queue.size() >= QUEUE_LIMIT) return;
        if (scrolling) cancel();
        finger = new Stroke(u, v);
        if (current == null && !settling) start(finger);
        else queue.addLast(finger);
    }

    private void start(Stroke next) {
        current = next;
        aim(3, repeat && !scrolling ? REPEAT_SAMPLE_MS : SAMPLE_MS);
    }

    private void aim(int samples, int interval) {
        output.send(HOVER, current.startX, current.startY);
        if (samples > 1) after(interval, () -> aim(samples - 1, interval));
        else after(interval, this::press);
    }

    private void press() {
        pressed = catchingUp = true;
        sentX = current.startX;
        sentY = current.startY;
        output.send(DOWN, sentX, sentY);
        // The simulated pinch needs time to acquire a scroll view. A short
        // swipe may be over by now. Replay that distance over several frames.
        after(34, () -> {
            if (!scrolling && sentX == current.x && sentY == current.y) catchingUp = false;
            else {
                steps = DRAG_STEPS;
                dragStep();
            }
        });
        if (scrolling) return;
        after(HOLD_MS, () -> {
            canLift = true;
            if (current.lifted && !catchingUp) lift();
        });
    }

    void move(float u, float v) {
        if (finger == null) return;
        finger.x = unit(u - finger.offset);
        finger.y = unit(v);
        if (finger == current && pressed && !catchingUp) output.send(MOVE, finger.x, finger.y);
    }

    void up(float u, float v) {
        if (finger == null) return;
        if (finger.x != unit(u - finger.offset) || finger.y != unit(v)) move(u, v);
        boolean sending = finger == current;
        finger.lifted = true;
        finger = null;
        if (sending && canLift && !catchingUp) lift();
    }

    // Use a short drag over the pointed view. Positive AXIS_VSCROLL
    // moves content down. Coalesce detents into the drag in progress.
    void wheel(float u, float v, float delta) {
        if (!Float.isFinite(delta) || delta == 0 || settling || (current != null && !scrolling)) return;
        float target = unit((scrolling ? current.y : v) + Math.max(-3, Math.min(3, delta)) * 0.085f);
        if (!scrolling) {
            if (target == v) return;
            scrolling = true;
            start(new Stroke(u, v));
        } else if (target == current.y) return;
        current.y = target;
        steps = DRAG_STEPS;
    }

    private void dragStep() {
        if (steps == 0) {
            catchingUp = false;
            if (sentX != current.x || sentY != current.y) output.send(MOVE, current.x, current.y);
            if (scrolling) finish(UP);
            else if (current.lifted && canLift) lift();
            return;
        }
        sentX += (current.x - sentX) / steps;
        sentY += (current.y - sentY) / steps;
        --steps;
        output.send(MOVE, sentX, sentY);
        after(17, this::dragStep);
    }

    void cancel() {
        queue.clear();
        finger = null;
        finish(CANCEL);
    }

    private void lift() {
        finish(UP);
        // Keep isolated taps responsive. When the next tap is already
        // coming, give the simulated focus longer to move between keys.
        settling = repeat = true;
        after(700, () -> repeat = false);
        after(RELEASE_MS, () -> {
            settling = false;
            if (!queue.isEmpty()) start(queue.removeFirst());
        });
    }

    private void finish(int phase) {
        ++generation;
        if (pressed) output.send(phase, current.x, current.y);
        current = null;
        pressed = canLift = settling = repeat = scrolling = catchingUp = false;
    }
}
