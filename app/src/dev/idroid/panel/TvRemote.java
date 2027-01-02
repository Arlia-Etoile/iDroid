// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * Siri Remote surface and button mapping for tvOS.
 *
 * Continuous single-finger touches stream normalized [0, 1] coordinates relative to the touch-down
 * anchor (0.5, 0.5) across a virtual Siri Remote clickpad span so tvOS's Focus Engine drives
 * native 3D parallax, smooth focus movement, and inertial scrolling. Short single-finger taps
 * pulse Select (held briefly so tvOS renders its press-down animation); holding one finger still
 * engages a continuous Select press for native long-press actions (edit mode, context menus);
 * two-finger taps send Back; two-finger holds (and three- or four-finger taps/holds where the
 * host OS does not intercept them) send Home / Control Center; hardware D-pad / keyboard keys
 * send discrete HID keys.
 */
final class TvRemote {
    // Consumer Menu Pick (0x0C/0x41) routes through the paired Siri Remote service as
    // UIPressTypeSelect without triggering hardware-keyboard Return submission on tvOS keyboards.
    static final int BACK = 0x70029, HOME = 0xc0060, SELECT = 0xc0041;
    private static final int RIGHT = 0x7004f, LEFT = 0x70050,
            DOWN = 0x70051, UP = 0x70052, PLAY_PAUSE = 0xc00cd;
    /** Touch phases matching PanelLink.DOWN/MOVE/UP/CANCEL. */
    static final int DOWN_PHASE = 0, MOVE_PHASE = 1, UP_PHASE = 2, CANCEL_PHASE = 3;
    /** Virtual Siri Remote touch surface width/height in dp (full normalized 0..1 span). */
    static final float SURFACE_DP = 360f;
    /** Stationary hold delay before engaging a continuous Select press (1 finger). */
    static final long HOLD_PRESS_MS = 250;
    /** Stationary two-finger hold delay before arming a Home tap (1st haptic tick). */
    static final long TWO_FINGER_HOME_MS = 350;
    /** Extra two-finger hold after arming Home before engaging continuous Home (Control Center). */
    static final long HOME_LONG_HOLD_MS = 650;
    /** Stationary 3-4 finger hold delay before engaging continuous Home (Control Center). */
    static final long MULTI_HOME_LONG_MS = 900;
    /** Hold stages for scheduling timers in PanelView. */
    static final int HOLD_NONE = 0, HOLD_SELECT = 1, HOLD_ARM_HOME = 2, HOLD_LONG_HOME = 3;
    /** Pulse duration for tap-triggered keys so tvOS renders its press-down animation. */
    static final long TAP_PRESS_MS = 80;
    private static final int MAX_TRACKED = 4;

    interface TouchSink {
        void onTouch(long timeNs, int phase, float x, float y);
    }

    interface KeySink {
        void onKey(int key, boolean down);
    }

    /**
     * Tracks physical keyboard / D-pad / controller TV keys by (deviceId, keyCode) so held
     * usages are always released on window focus loss, pause, input device removal, or late
     * key-up after the panel stops showing tvOS.
     */
    static final class PhysicalKeys {
        private final Map<Long, Integer> held = new HashMap<>();

        private static long id(int deviceId, int keyCode) {
            return (((long) deviceId) << 32) | (keyCode & 0xffffffffL);
        }

        private int usageCount(int usage) {
            int n = 0;
            for (int v : held.values()) if (v == usage) n++;
            return n;
        }

        boolean onKey(int deviceId, int keyCode, int action, int repeatCount,
                      boolean visible, KeySink sink) {
            int usage = key(keyCode);
            if (usage == 0) return false;
            long k = id(deviceId, keyCode);
            if (action == KeyEvent.ACTION_DOWN) {
                if (!visible) return false;
                if (repeatCount == 0 && !held.containsKey(k)) {
                    boolean first = usageCount(usage) == 0;
                    held.put(k, usage);
                    if (first && sink != null) sink.onKey(usage, true);
                }
                return true;
            }
            if (action == KeyEvent.ACTION_UP) {
                Integer tracked = held.remove(k);
                if (tracked != null) {
                    if (usageCount(tracked) == 0 && sink != null) sink.onKey(tracked, false);
                    return true;
                }
                return visible;
            }
            return visible;
        }

        void releaseDevice(int deviceId, KeySink sink) {
            if (held.isEmpty()) return;
            List<Integer> removed = new ArrayList<>();
            for (Iterator<Map.Entry<Long, Integer>> it = held.entrySet().iterator(); it.hasNext(); ) {
                Map.Entry<Long, Integer> e = it.next();
                if ((int) (e.getKey() >>> 32) == deviceId) {
                    int usage = e.getValue();
                    if (!removed.contains(usage)) removed.add(usage);
                    it.remove();
                }
            }
            for (int usage : removed) {
                if (usageCount(usage) == 0 && sink != null) sink.onKey(usage, false);
            }
        }

        void releaseAll(KeySink sink) {
            if (held.isEmpty()) return;
            List<Integer> usages = new ArrayList<>();
            for (int usage : held.values()) {
                if (!usages.contains(usage)) usages.add(usage);
            }
            held.clear();
            if (sink != null) {
                for (int usage : usages) sink.onKey(usage, false);
            }
        }

        void clear() {
            held.clear();
        }
    }

    /**
     * Arbitrates TV two-finger panel zoom/pan against Siri Remote multi-finger taps and holds.
     * Enters pending state on the initial two-finger POINTER_DOWN (preserving the initial span
     * and midpoint for the first MOVE), cancels pending tracking only on subsequent pointer
     * transitions before activation (2-finger Back lifts or 3-/4-finger Home gestures), and once
     * movement crosses {@link #shouldStartZoom} activates exclusive zoom/pan and suppresses the
     * remote gesture until all fingers lift.
     */
    static final class ZoomArbitrator {
        static final int IGNORED = 0, PENDING = 1, ACTIVE = 2, RESET_SPAN = 3;
        boolean tracking;
        boolean active;
        float downSpan;
        float downMx;
        float downMy;

        void reset() {
            tracking = false;
            active = false;
            downSpan = 0f;
        }

        int onTouch(int action, int pointerCount, float x0, float y0, float x1, float y1,
                    long timeNs, TvRemote remote, TouchSink touchSink, KeySink keySink) {
            if (!tracking) {
                if (action != MotionEvent.ACTION_POINTER_DOWN || pointerCount != 2) return IGNORED;
                tracking = true;
                active = false;
                downSpan = Math.max(1f, (float) Math.hypot(x1 - x0, y1 - y0));
                downMx = (x0 + x1) / 2f;
                downMy = (y0 + y1) / 2f;
                return PENDING;
            }
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                tracking = false;
                active = false;
                return ACTIVE;
            }
            if (action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_POINTER_DOWN) {
                if (!active) {
                    // Subsequent pointer transition before zoom took over belongs to 2-finger tap
                    // or 3-/4-finger remote gestures.
                    tracking = false;
                    return IGNORED;
                }
                return RESET_SPAN;
            }
            if (action != MotionEvent.ACTION_MOVE || pointerCount != 2) {
                return active ? ACTIVE : PENDING;
            }
            float span = (float) Math.hypot(x1 - x0, y1 - y0);
            float mx = (x0 + x1) / 2f, my = (y0 + y1) / 2f;
            if (!active) {
                if (!remote.shouldStartZoom(downSpan, downMx, downMy, span, mx, my)) return PENDING;
                active = true;
                remote.suppressGesture(timeNs, touchSink, keySink);
            }
            return ACTIVE;
        }
    }

    private final int slop;
    private final int twoFingerSlop;
    private final int homeFingerSlop;
    private final float spanPx;
    private float downX, downY;
    private float curX = 0.5f, curY = 0.5f;
    private boolean tracking, moved;
    private int maxPointers;
    private float maxMultiTravel;
    private boolean multiExceeded;
    private boolean multiLifting;
    private boolean suppressed;
    private boolean homeArmed;
    private int heldKey;
    private final int[] downIds = new int[MAX_TRACKED];
    private final float[] downXs = new float[MAX_TRACKED];
    private final float[] downYs = new float[MAX_TRACKED];
    private int downCount;

    TvRemote(int slop, float spanPx) {
        this.slop = slop;
        this.twoFingerSlop = Math.max(slop * 3, slop);
        this.homeFingerSlop = Math.max(slop * 5, slop);
        this.spanPx = Math.max(spanPx, 1f);
    }

    static int key(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_DPAD_UP: return UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return RIGHT;
            case KeyEvent.KEYCODE_DPAD_CENTER:
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER: return SELECT;
            case KeyEvent.KEYCODE_ESCAPE: return BACK;
            case KeyEvent.KEYCODE_MOVE_HOME: return HOME;
            case KeyEvent.KEYCODE_SPACE:
            case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE: return PLAY_PAUSE;
            default: return 0;
        }
    }

    /** Returns the next hold stage to schedule, or HOLD_NONE when no timer should run. */
    int holdStage() {
        if (heldKey != 0 || suppressed) return HOLD_NONE;
        if (tracking && !moved && maxPointers == 1) return HOLD_SELECT;
        if (multiLifting) return HOLD_NONE;
        if (homeArmed) return HOLD_LONG_HOME;
        if (maxPointers == 2 && !multiMovedFor(2)) return HOLD_ARM_HOME;
        if ((maxPointers == 3 || maxPointers == 4) && !multiMovedFor(maxPointers)) return HOLD_LONG_HOME;
        return HOLD_NONE;
    }

    /** Delay in ms before {@link #onHoldTimeout} should fire for the current {@link #holdStage()}. */
    long holdDelayMs() {
        switch (holdStage()) {
            case HOLD_SELECT: return HOLD_PRESS_MS;
            case HOLD_ARM_HOME: return TWO_FINGER_HOME_MS;
            case HOLD_LONG_HOME: return homeArmed ? HOME_LONG_HOLD_MS : MULTI_HOME_LONG_MS;
            default: return 0;
        }
    }

    /** Whether a touch-hold key or armed Home hold has taken over this gesture (suppress zoom). */
    boolean isHoldingKey() {
        return heldKey != 0 || homeArmed;
    }

    /**
     * Shared movement threshold for transitioning a two-finger touch into panel zoom/pan.
     * Once crossed, {@link PanelView} takes exclusive ownership of the gesture and calls
     * {@link #suppressGesture} so the remote neither fires Back/Home nor arms holds.
     */
    boolean shouldStartZoom(float downSpan, float downMx, float downMy,
                            float curSpan, float curMx, float curMy) {
        return Math.abs(curSpan - downSpan) > slop
                || Math.hypot(curMx - downMx, curMy - downMy) > slop;
    }

    /** Hands exclusive ownership of the current gesture to view zoom until all fingers lift. */
    void suppressGesture(long timeNs, TouchSink touchSink, KeySink keySink) {
        cancel(timeNs, touchSink, keySink);
        suppressed = true;
    }

    /** Advances the current hold stage when its timer fires; returns the stage triggered or HOLD_NONE. */
    int onHoldTimeout(long timeNs, TouchSink touchSink, KeySink keySink) {
        int stage = holdStage();
        if (stage == HOLD_NONE) return HOLD_NONE;
        if (stage == HOLD_ARM_HOME) {
            homeArmed = true;
            return HOLD_ARM_HOME;
        }
        int key = stage == HOLD_SELECT ? SELECT : HOME;
        if (key == SELECT) cancelTouch(timeNs, touchSink);
        homeArmed = false;
        multiLifting = false;
        heldKey = key;
        if (keySink != null) keySink.onKey(key, true);
        return stage;
    }

    int touch(int action, long timeNs, int pointerId, int pointerCount, float px, float py,
              long elapsed, int longPress, TouchSink touchSink, KeySink keySink) {
        if (suppressed && action != MotionEvent.ACTION_DOWN) {
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                suppressed = false;
            }
            return 0;
        }
        switch (action) {
            case MotionEvent.ACTION_DOWN:
                if (heldKey != 0) {
                    int prev = heldKey;
                    heldKey = 0;
                    if (keySink != null) keySink.onKey(prev, false);
                }
                tracking = true;
                moved = false;
                maxPointers = 1;
                maxMultiTravel = 0f;
                multiExceeded = false;
                multiLifting = false;
                suppressed = false;
                homeArmed = false;
                downCount = 0;
                recordDown(pointerId, px, py);
                downX = px;
                downY = py;
                curX = 0.5f;
                curY = 0.5f;
                if (touchSink != null) touchSink.onTouch(timeNs, DOWN_PHASE, curX, curY);
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
                if (heldKey != 0 || homeArmed) break;
                if (moved) multiExceeded = true;
                cancelTouch(timeNs, touchSink);
                if (maxPointers > 0) {
                    recordDown(pointerId, px, py);
                    if (pointerCount > maxPointers) maxPointers = pointerCount;
                    if (maxPointers > 4) multiExceeded = true;
                }
                break;
            case MotionEvent.ACTION_MOVE:
                if (heldKey != 0 || homeArmed) break;
                if (tracking) {
                    if (updatePosition(px, py) && touchSink != null) {
                        touchSink.onTouch(timeNs, MOVE_PHASE, curX, curY);
                    }
                } else if (maxPointers >= 2) {
                    checkMultiMove(pointerId, px, py);
                }
                break;
            case MotionEvent.ACTION_POINTER_UP:
                if (heldKey != 0) break;
                multiLifting = true;
                if (homeArmed) break;
                if (maxPointers >= 2) checkMultiMove(pointerId, px, py);
                break;
            case MotionEvent.ACTION_CANCEL:
                cancel(timeNs, touchSink, keySink);
                break;
            case MotionEvent.ACTION_UP:
                if (heldKey != 0) {
                    int key = heldKey;
                    heldKey = 0;
                    tracking = false;
                    moved = false;
                    maxPointers = 0;
                    maxMultiTravel = 0f;
                    multiExceeded = false;
                    multiLifting = false;
                    homeArmed = false;
                    downCount = 0;
                    if (keySink != null) keySink.onKey(key, false);
                    break;
                }
                if (homeArmed) {
                    tracking = false;
                    moved = false;
                    maxPointers = 0;
                    maxMultiTravel = 0f;
                    multiExceeded = false;
                    multiLifting = false;
                    homeArmed = false;
                    downCount = 0;
                    return HOME;
                }
                if (tracking) {
                    tracking = false;
                    maxPointers = 0;
                    multiLifting = false;
                    downCount = 0;
                    if (!moved) {
                        // Only treat as a swipe/flick if the lift itself crossed slop; otherwise
                        // cancel the stationary contact at (0.5, 0.5) so fingertip peel-off
                        // jitter on lift never imparts upward flick velocity before Select.
                        if (updatePosition(px, py)) {
                            if (touchSink != null) touchSink.onTouch(timeNs, UP_PHASE, curX, curY);
                        } else {
                            if (touchSink != null) touchSink.onTouch(timeNs, CANCEL_PHASE, 0.5f, 0.5f);
                            return SELECT;
                        }
                    } else {
                        // Release at the last MOVE position to ignore capacitive peel-off spikes on UP.
                        if (touchSink != null) touchSink.onTouch(timeNs, UP_PHASE, curX, curY);
                    }
                } else if (maxPointers >= 2) {
                    checkMultiMove(pointerId, px, py);
                    int fingers = maxPointers;
                    boolean stayed = !multiMovedFor(fingers);
                    maxPointers = 0;
                    maxMultiTravel = 0f;
                    multiExceeded = false;
                    multiLifting = false;
                    downCount = 0;
                    if (stayed && elapsed < longPress) {
                        if (fingers == 2) return BACK;
                        if (fingers == 3 || fingers == 4) return HOME;
                    }
                }
                break;
        }
        return 0;
    }

    /** Tracks movement of any active pointer during a multi-finger gesture (e.g. pinch/pan). */
    void trackPointer(int pointerId, float px, float py) {
        if (!suppressed && heldKey == 0 && !homeArmed && maxPointers >= 2) checkMultiMove(pointerId, px, py);
    }

    /** Ends only the active indirect touchpad contact, preserving multi-finger tap/hold state. */
    void cancelTouch(long timeNs, TouchSink touchSink) {
        if (!tracking) return;
        tracking = false;
        moved = false;
        if (touchSink != null) touchSink.onTouch(timeNs, CANCEL_PHASE, curX, curY);
    }

    /** Aborts the active indirect touchpad contact, any held key, and multi-finger state. */
    void cancel(long timeNs, TouchSink touchSink, KeySink keySink) {
        cancelTouch(timeNs, touchSink);
        if (heldKey != 0) {
            int key = heldKey;
            heldKey = 0;
            if (keySink != null) keySink.onKey(key, false);
        }
        maxPointers = 0;
        maxMultiTravel = 0f;
        multiExceeded = false;
        multiLifting = false;
        suppressed = false;
        homeArmed = false;
        downCount = 0;
    }

    private boolean multiMovedFor(int fingers) {
        if (multiExceeded) return true;
        int limit = fingers >= 3 ? homeFingerSlop : twoFingerSlop;
        return maxMultiTravel > limit;
    }

    private void recordDown(int id, float px, float py) {
        for (int i = 0; i < downCount; i++) {
            if (downIds[i] == id) {
                downXs[i] = px;
                downYs[i] = py;
                return;
            }
        }
        if (downCount < MAX_TRACKED) {
            downIds[downCount] = id;
            downXs[downCount] = px;
            downYs[downCount] = py;
            downCount++;
        }
    }

    private void checkMultiMove(int id, float px, float py) {
        for (int i = 0; i < downCount; i++) {
            if (downIds[i] == id) {
                float d = Math.max(Math.abs(px - downXs[i]), Math.abs(py - downYs[i]));
                if (d > maxMultiTravel) maxMultiTravel = d;
                return;
            }
        }
    }

    /** Updates position once movement exceeds touch slop; returns true once dragging is active. */
    private boolean updatePosition(float px, float py) {
        float dx = px - downX, dy = py - downY;
        if (!moved) {
            if (Math.max(Math.abs(dx), Math.abs(dy)) <= slop) return false;
            moved = true;
        }
        curX = clamp(0.5f + dx / spanPx);
        curY = clamp(0.5f + dy / spanPx);
        return true;
    }

    private static float clamp(float v) {
        return v < 0f ? 0f : v > 1f ? 1f : v;
    }
}
