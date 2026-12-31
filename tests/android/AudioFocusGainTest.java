// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Verifies AudioLink.applyFocusGain() keeps focusGain, appliedGain, and sequence tracking
 * consistent under concurrent focus transitions on a real Android AudioTrack.
 */
public final class AudioFocusGainTest {
    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError("FAIL: " + label);
        System.out.println("ok: " + label);
    }

    private static AudioTrack newTrack() {
        int rate = 48000;
        int minBytes = AudioTrack.getMinBufferSize(
                rate, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
        return new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(new AudioFormat.Builder()
                        .setSampleRate(rate)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(Math.max(minBytes, rate * 2 * 2 / 20))
                .setTransferMode(AudioTrack.MODE_STREAM)
                .build();
    }

    public static void main(String[] args) throws Exception {
        AudioLink link = new AudioLink();
        Field focusGainField = AudioLink.class.getDeclaredField("focusGain");
        Field appliedGainField = AudioLink.class.getDeclaredField("appliedGain");
        Field focusGainSeqField = AudioLink.class.getDeclaredField("focusGainSeq");
        Field appliedGainSeqField = AudioLink.class.getDeclaredField("appliedGainSeq");
        Field activeField = AudioLink.class.getDeclaredField("active");
        Method setGain = AudioLink.class.getDeclaredMethod("setFocusGainLocked", float.class);
        Method release = AudioLink.class.getDeclaredMethod("releaseClaimLocked");
        focusGainField.setAccessible(true);
        appliedGainField.setAccessible(true);
        focusGainSeqField.setAccessible(true);
        appliedGainSeqField.setAccessible(true);
        activeField.setAccessible(true);
        setGain.setAccessible(true);
        release.setAccessible(true);

        AudioTrack track = newTrack();
        try {
            synchronized (link) {
                activeField.set(link, track);
                setGain.invoke(link, 1f);
            }
            check(link.applyFocusGain(track), "applyFocusGain(1f) succeeds on live AudioTrack");
            synchronized (link) {
                check(appliedGainField.getFloat(link) == 1f, "appliedGain updated to 1f");
            }

            // Simulate a focus loss: releaseClaimLocked() must invalidate appliedGain and bump seq.
            synchronized (link) {
                release.invoke(link);
                check(focusGainField.getFloat(link) == 0f, "focusGain cleared to 0f on loss");
                check(appliedGainField.getFloat(link) == -1f, "appliedGain invalidated on loss");
            }
            check(link.applyFocusGain(track), "applyFocusGain(0f) succeeds after loss");
            synchronized (link) {
                check(appliedGainField.getFloat(link) == 0f, "appliedGain updated to 0f after loss");
            }

            // Same gain value with a new focus generation still reapplies cleanly.
            synchronized (link) {
                setGain.invoke(link, 0f);
                appliedGainField.setFloat(link, 0f);
                check(focusGainSeqField.getInt(link) != appliedGainSeqField.getInt(link),
                        "focusGainSeq differs from appliedGainSeq after same-gain update");
            }
            check(link.applyFocusGain(track), "applyFocusGain reapplies after seq bump");
            synchronized (link) {
                check(appliedGainSeqField.getInt(link) == focusGainSeqField.getInt(link),
                        "appliedGainSeq matches focusGainSeq after reapply");
            }

            // Concurrent grant/loss vs applyFocusGain must never leave appliedGain == 1f when focusGain == 0f.
            int iterations = 2000;
            CountDownLatch start = new CountDownLatch(1);
            AtomicReference<Throwable> error = new AtomicReference<>();
            Thread focusThread = new Thread(() -> {
                try {
                    start.await();
                    for (int i = 0; i < iterations; i++) {
                        synchronized (link) {
                            setGain.invoke(link, 1f);
                        }
                        synchronized (link) {
                            release.invoke(link);
                            if (focusGainField.getFloat(link) != 0f
                                    || appliedGainField.getFloat(link) == 1f) {
                                throw new AssertionError("stale appliedGain after loss at " + i);
                            }
                        }
                    }
                } catch (Throwable t) {
                    error.compareAndSet(null, t);
                }
            }, "focus-thread");
            Thread workerThread = new Thread(() -> {
                try {
                    start.await();
                    for (int i = 0; i < iterations; i++) {
                        if (!link.applyFocusGain(track)) {
                            throw new AssertionError("applyFocusGain returned false at " + i);
                        }
                        synchronized (link) {
                            float fg = focusGainField.getFloat(link);
                            float ag = appliedGainField.getFloat(link);
                            if (ag == 1f && fg == 0f) {
                                throw new AssertionError("appliedGain=1f while focusGain=0f at " + i);
                            }
                        }
                    }
                } catch (Throwable t) {
                    error.compareAndSet(null, t);
                }
            }, "worker-thread");
            focusThread.start();
            workerThread.start();
            start.countDown();
            focusThread.join();
            workerThread.join();
            if (error.get() != null) throw new AssertionError(error.get());
            check(true, iterations + " concurrent grant/loss vs applyFocusGain iterations stayed consistent");

            synchronized (link) {
                activeField.set(link, null);
            }
        } finally {
            track.release();
        }
        synchronized (link) {
            // Queue a fresh gain generation so the released-track call deterministically invokes setVolume.
            setGain.invoke(link, 0f);
            check(focusGainSeqField.getInt(link) != appliedGainSeqField.getInt(link),
                    "pending gain update queued for released-track check");
        }
        check(!link.applyFocusGain(track), "applyFocusGain returns false for released AudioTrack");
        System.out.println("AudioFocusGainTest passed");
    }
}
