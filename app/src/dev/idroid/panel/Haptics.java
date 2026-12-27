// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.media.AudioAttributes;
import android.os.Build;
import android.os.SystemClock;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.util.Log;
import android.view.HapticFeedbackConstants;
import android.view.View;

import java.lang.ref.WeakReference;

/**
 * Plays iOS's haptic events on this device's motor. A tap is a primitive of its strength where
 * the motor has those (the light one only for a light and sharp tap). Where the motor can vary
 * its amplitude, prefer its optimized predefined effect to a short pulse of that strength:
 * a 12 ms pulse on a Xiaomi 14 Pro rang for 39 ms, while its predefined click lasted 15 ms.
 */
@SuppressWarnings("deprecation")  // the calls that every Android from 8 on has
class Haptics implements HapticDetector.Sink {
    static final String TAG = "iDroidHaptic";
    /** iOS's taps up to here are dull ones, above sharp: the middle of its 80 to 300 Hz. */
    private static final float SHARP_HZ = 180;
    private static final int[] TAP_EFFECTS = {
        VibrationEffect.EFFECT_TICK, VibrationEffect.EFFECT_CLICK, VibrationEffect.EFFECT_HEAVY_CLICK
    };
    private static final int LONG_MS = 10_000;  // a vibration's pulse, renewed before it ends
    // Not touch feedback, which Android's own setting turns off: iOS has its settings.
    private static final AudioAttributes ATTRIBUTES = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_GAME)
            .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build();

    private final Vibrator vibrator;
    private final WeakReference<View> hostView;
    private final boolean amplitude;
    private long until;      // when the vibration under way ends by itself; 0: none
    private int amplitudeNow;

    /** Uses Android's built-in per-scenario system haptic feedback so OEM motors work natively. */
    static Haptics of(Context c) {
        return of(c, null);
    }

    static Haptics of(Context c, View hostView) {
        Haptics h = new Haptics(c, hostView);
        Log.i(TAG, "played by " + h.getClass().getSimpleName() + (hostView != null ? " (system-view)" : " (system-effect)"));
        return h;
    }

    Haptics(Context c) {
        this(c, null);
    }

    Haptics(Context c, View hostView) {
        this.hostView = hostView != null ? new WeakReference<>(hostView) : null;
        vibrator = (Vibrator) c.getSystemService(Context.VIBRATOR_SERVICE);
        amplitude = vibrator != null && vibrator.hasAmplitudeControl();
    }

    private void play(VibrationEffect e) {
        try {
            vibrator.vibrate(e, ATTRIBUTES);
        } catch (RuntimeException x) {
            Log.w(TAG, "vibrate", x);
        }
    }

    private static int amplitude(float strength) {
        return Math.max(1, Math.min(255, Math.round(255 * felt(strength))));
    }

    /**
     * The strength played for one iOS asks for. iOS's light taps (the keyboard's, a switch's) come
     * out of the detector at a few percent of full scale, which a Galaxy S24 Ultra's motor plays
     * below what a hand feels (logcat: TICK at scale 0.05, finished, not felt). A floor of 0.3
     * and a square root keep the order of strengths and make the lightest one felt.
     */
    static float felt(float strength) {
        float s = Math.max(0, Math.min(1, strength));
        return 0.3f + 0.7f * (float) Math.sqrt(s);
    }

    /** Maps an iOS tap (strength, frequency) to Android's corresponding system scenario constant. */
    static int feedbackConstant(float strength, float hz) {
        boolean sharp = hz >= SHARP_HZ;
        if (strength < 0.45f) {
            return sharp ? HapticFeedbackConstants.KEYBOARD_TAP : HapticFeedbackConstants.CLOCK_TICK;
        }
        if (strength < 0.85f) {
            if (!sharp && Build.VERSION.SDK_INT >= 30) return HapticFeedbackConstants.CONFIRM;
            return HapticFeedbackConstants.VIRTUAL_KEY;
        }
        if (sharp && Build.VERSION.SDK_INT >= 30) return HapticFeedbackConstants.REJECT;
        return HapticFeedbackConstants.LONG_PRESS;
    }

    @Override
    public void tap(float strength, float hz) {
        View view = hostView != null ? hostView.get() : null;
        if (view != null && view.isAttachedToWindow()) {
            int constant = feedbackConstant(strength, hz);
            view.post(() -> {
                if (view.isAttachedToWindow()) {
                    view.performHapticFeedback(constant, HapticFeedbackConstants.FLAG_IGNORE_VIEW_SETTING);
                }
            });
            return;
        }
        if (vibrator == null || !vibrator.hasVibrator()) return;
        if (Build.VERSION.SDK_INT >= 29) {
            int tap = strength < 0.45f ? 0 : strength < 0.85f ? 1 : 2;
            play(VibrationEffect.createPredefined(TAP_EFFECTS[tap]));
            return;
        }
        if (amplitude) {
            play(VibrationEffect.createOneShot(hz >= SHARP_HZ ? 8 : 12, amplitude(strength)));
        } else {
            play(VibrationEffect.createOneShot(Math.round(8 + 14 * strength), VibrationEffect.DEFAULT_AMPLITUDE));
        }
    }

    @Override
    public void sustain(float strength, float hz) {
        long now = SystemClock.uptimeMillis();
        int a = amplitude ? amplitude(strength) : VibrationEffect.DEFAULT_AMPLITUDE;
        // What plays already, and until after the detector's next word, is left alone: each pulse
        // starts the motor anew.
        if (a == amplitudeNow && until - now > 2 * HapticDetector.AGAIN_MS) return;
        play(VibrationEffect.createOneShot(LONG_MS, a));
        amplitudeNow = a;
        until = now + LONG_MS;
    }

    @Override
    public void sustainEnd() {
        if (until != 0) vibrator.cancel();
        until = 0;
    }
}
