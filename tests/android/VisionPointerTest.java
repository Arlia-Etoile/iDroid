// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.util.ArrayList;
import java.util.List;
import java.util.TreeMap;

/** Run on a JVM with VisionPointer.java, without Android or a real-time clock. */
public final class VisionPointerTest implements VisionPointer.Output {
    private final TreeMap<Long, List<Runnable>> pending = new TreeMap<>();
    private final List<Integer> events = new ArrayList<>();
    private final List<Float> contacts = new ArrayList<>();
    private final VisionPointer input = new VisionPointer(this);
    private long now, lastPress, lastLift = -1000;
    private float lastX, lastY;
    private boolean pressed;

    @Override public void send(int phase, float x, float y) {
        if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) throw new AssertionError("coordinate range");
        switch (phase) {
            case VisionPointer.HOVER:
                if (pressed) throw new AssertionError("hover during pinch");
                break;
            case VisionPointer.DOWN:
                if (pressed || now - lastLift < 200) throw new AssertionError("overlapping pinch");
                lastPress = now;
                pressed = true;
                contacts.add(x);
                break;
            case VisionPointer.MOVE:
                if (!pressed) throw new AssertionError("unpaired move");
                break;
            case VisionPointer.UP:
            case VisionPointer.CANCEL:
                if (!pressed) throw new AssertionError("unpaired release");
                if (phase == VisionPointer.UP) {
                    if (now - lastPress < 125) throw new AssertionError("short press");
                    lastLift = now;
                }
                pressed = false;
                break;
            default:
                throw new AssertionError("unexpected phase " + phase);
        }
        events.add(phase);
        lastX = x;
        lastY = y;
    }

    @Override public void after(long delay, Runnable r) {
        pending.computeIfAbsent(now + delay, t -> new ArrayList<>()).add(r);
    }

    private void advance(long ms) {
        long end = now + ms;
        while (!pending.isEmpty() && pending.firstKey() <= end) {
            now = pending.firstKey();
            for (Runnable r : pending.remove(now)) r.run();
        }
        now = end;
    }

    private void check(Integer... phases) {
        if (!events.equals(java.util.Arrays.asList(phases))) throw new AssertionError("got " + events);
        events.clear();
    }

    private void tap(float x) {
        input.down(x, .2f);
        input.up(x, .2f);
    }

    private void burst() {
        for (int i = 1; i <= 5; i++) {
            tap(i / 10f);
            advance(140);
        }
        advance(4000);
        if (!contacts.equals(java.util.Arrays.asList(.1f, .2f, .3f, .4f, .5f)) || pressed)
            throw new AssertionError("lost key or reordered burst " + contacts);
        if (!pending.isEmpty()) throw new AssertionError("timer left behind");
        contacts.clear();
        for (int i = 0; i < 10; i++) tap(.5f);
        advance(4500);
        if (contacts.size() != 5 || pressed) throw new AssertionError("unbounded backlog " + contacts);
    }

    private void drag() {
        input.down(.1f, .2f);
        input.down(.6f, .7f);
        input.move(1.4f, -.1f);
        advance(200);
        check(4, 4, 4, 0, 1);
        if (contacts.get(0) != .1f || lastX <= .1f || lastX >= 1) throw new AssertionError("drag jumped");
        input.hover(.5f, .5f);
        input.wheel(.5f, .5f, 1);
        advance(300);
        if (!pressed || lastX != 1 || lastY != 0) throw new AssertionError("drag edge");
        events.clear();
        input.up(.7f, .8f);
        check(1, 2);
        if (lastX != .7f || lastY != .8f) throw new AssertionError("final drag point");

        advance(220); // hover is suppressed while the last pinch settles
        input.hover(.4f, .8f);
        float near = lastX;
        if (near >= .4f || (.4f - near) * 1920 > 16) throw new AssertionError("near projection");
        input.down(.4f, .8f);
        advance(75);
        input.up(.4f, .3f);
        advance(900);
        if (pressed || lastX != near || lastY != .3f || events.stream().filter(e -> e == 1).count() < 8)
            throw new AssertionError("lost short swipe during aim");
    }

    private void reconnect() {
        tap(.5f);
        advance(10);
        input.cancel();
        tap(.6f);
        advance(180);
        tap(.4f);
        input.cancel();
        advance(1200);
        check(4, 4, 4, 4, 0, 3);

        tap(.7f);
        advance(400);
        tap(.1f);
        input.cancel();
        input.hover(.3f, .5f);
        advance(600);
        check(4, 4, 4, 0, 2, 4);
        if (lastX != .3f) throw new AssertionError("stale tap after cancel");
    }

    private void wheel() {
        input.wheel(.5f, .55f, -1);
        advance(210);
        input.wheel(.5f, .55f, -1);
        advance(160);
        if (events.size() < 10 || !pressed) throw new AssertionError("early wheel release");
        advance(120);
        if (pressed || events.get(events.size() - 1) != 2) throw new AssertionError("wheel still pressed");
        events.clear();
        if (Math.abs(lastY - .38f) > .0001f) throw new AssertionError("coalesced wheel");
        input.wheel(.5f, 0, -1);
        input.wheel(.5f, .5f, Float.NaN);
        check();
        input.wheel(.5f, .4f, 1);
        advance(165);
        tap(.2f);
        advance(500);
        check(4, 4, 4, 0, 3, 4, 4, 4, 0, 2);
    }

    public static void main(String[] args) {
        new VisionPointerTest().burst();
        new VisionPointerTest().drag();
        new VisionPointerTest().reconnect();
        new VisionPointerTest().wheel();
        System.out.println("VisionPointer: taps, burst, drag, cancellation, reconnect and wheel passed");
    }
}
