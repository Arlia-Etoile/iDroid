// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Handler;
import android.os.SystemClock;
import android.util.Log;

/**
 * This phone's ambient light as the iPhone's colour light sensor (kernel/hostlink.h kAmbientLight):
 * the light's CIE XYZ, Y in lux, on while iOS wants its samples. Android's light sensor gives the
 * lux; the colour temperature comes from the phone's own colour sensor where it has one Android
 * names (Xiaomi's front one), and is daylight's otherwise, which True Tone leaves as it is.
 */
final class AmbientLight implements SensorEventListener {
    private static final String TAG = "iDroidLight";
    private static final int FASTEST_US = 50_000;
    private static final int MAX_CCT_BATCH_US = 400_000;
    private static final float DAYLIGHT_K = 6504;
    private static final float CCT_DEADBAND_K = 25f;
    private static final float LUX_DEADBAND_MIN = 0.5f;
    private static final float LUX_DEADBAND_REL = 0.01f;
    // Colour sensors by their vendor's type names, the first the phone has. Xiaomi's stream
    // reports every 100 ms; its on-change twin can stay silent for minutes while the light moves.
    private static final String[] CCT_TYPES = {"xiaomi.sensor.front_cct_strm", "xiaomi.sensor.front_cct"};

    interface Sink {
        void sensor(long nanos, int sensor, float x, float y, float z);
    }

    interface SensorPort {
        boolean register(SensorEventListener listener, Sensor sensor, int periodUs, Handler handler);
        default boolean register(SensorEventListener listener, Sensor sensor, int periodUs,
                                 int maxReportLatencyUs, Handler handler) {
            return register(listener, sensor, periodUs, handler);
        }
        void unregister(SensorEventListener listener);
    }

    private final SensorPort sensors;
    private final Sink sink;
    private final Handler handler;
    private final Sensor lux, cct;
    private final boolean continuousCct;
    private int micros;  // what it is on at; 0: off (guarded by this)
    private float lastLux = -1, lastKelvin = DAYLIGHT_K;  // guarded by this
    private boolean hasSent, sentWithCct;  // guarded by this
    private float lastSentLux = -1, lastSentKelvin = DAYLIGHT_K;  // guarded by this
    private long lastSentNs = -1;  // guarded by this

    AmbientLight(SensorManager manager, PanelLink link, Handler handler) {
        this(manager, link::sensor, handler);
    }

    AmbientLight(SensorManager manager, Sink sink, Handler handler) {
        this(new SensorPort() {
            @Override
            public boolean register(SensorEventListener listener, Sensor sensor, int periodUs, Handler target) {
                return manager.registerListener(listener, sensor, periodUs, target);
            }

            @Override
            public boolean register(SensorEventListener listener, Sensor sensor, int periodUs,
                                    int maxReportLatencyUs, Handler target) {
                return manager.registerListener(listener, sensor, periodUs, maxReportLatencyUs, target);
            }

            @Override
            public void unregister(SensorEventListener listener) {
                manager.unregisterListener(listener);
            }
        }, findLux(manager), findCct(manager), sink, handler);
        Log.i(TAG, "light " + (lux != null ? lux.getName() : "none") + ", colour "
                + (cct != null ? cct.getName() + " (" + cct.getStringType() + ")" : "none"));
    }

    AmbientLight(SensorPort sensors, Sensor lux, Sensor cct, Sink sink, Handler handler) {
        this(sensors, lux, cct, isContinuous(cct), sink, handler);
    }

    AmbientLight(SensorPort sensors, Sensor lux, Sensor cct, boolean continuousCct,
                 Sink sink, Handler handler) {
        this.sensors = sensors;
        this.lux = lux;
        this.cct = cct;
        this.continuousCct = continuousCct;
        this.sink = sink;
        this.handler = handler;
    }

    private static boolean isContinuous(Sensor sensor) {
        return sensor != null && sensor.getReportingMode() == Sensor.REPORTING_MODE_CONTINUOUS;
    }

    private static Sensor findLux(SensorManager manager) {
        return manager.getDefaultSensor(Sensor.TYPE_LIGHT);
    }

    private static Sensor findCct(SensorManager manager) {
        for (String type : CCT_TYPES) {
            for (Sensor s : manager.getSensorList(Sensor.TYPE_ALL)) {
                if (type.equals(s.getStringType()) && !s.isWakeUpSensor()) {
                    return s;
                }
            }
        }
        return null;
    }

    /** iOS wants a sample every `us` microseconds; 0 (or negative): none. */
    synchronized void rate(int us) {
        if (lux == null) return;
        int next = us <= 0 ? 0 : us;
        if (micros == next) return;
        if (micros != 0) sensors.unregister(this);
        if (next == 0) {
            resetState();
            return;
        }
        int at = Math.max(next, FASTEST_US);
        if (!sensors.register(this, lux, at, handler)) {
            Log.w(TAG, "light sensor registration declined");
            resetState();
            return;
        }
        micros = next;
        if (cct != null) {
            int batchUs = continuousCct && cct.getFifoMaxEventCount() > 1
                    ? Math.min(at, MAX_CCT_BATCH_US) : 0;
            sensors.register(this, cct, at, batchUs, handler);
        }
    }

    synchronized void off() {
        sensors.unregister(this);
        resetState();
    }

    private void resetState() {
        micros = 0;
        lastLux = -1;
        lastKelvin = DAYLIGHT_K;
        hasSent = false;
        sentWithCct = false;
        lastSentLux = -1;
        lastSentKelvin = DAYLIGHT_K;
        lastSentNs = -1;
    }

    @Override
    public void onSensorChanged(SensorEvent e) {
        if (e == null || e.values == null || e.values.length == 0) return;
        float[] xyz = acceptEvent(cct != null && e.sensor == cct, e.timestamp, e.values[0]);
        if (xyz == null) return;
        long nanos = e.timestamp - (SystemClock.elapsedRealtimeNanos() - System.nanoTime());
        sink.sensor(nanos, MotionSensors.AMBIENT_LIGHT, xyz[0], xyz[1], xyz[2]);
    }

    // Rate-gates and deadbands continuous CCT streams (e.g. Xiaomi's 10 Hz front_cct_strm)
    // while delivering on-change lux events immediately.
    synchronized float[] acceptEvent(boolean isCct, long timestampNs, float value) {
        float[] xyz = updateSample(isCct, value);
        if (xyz == null) return null;
        if (!isCct) {
            hasSent = true;
            lastSentLux = lastLux;
            lastSentKelvin = lastKelvin;
            lastSentNs = timestampNs;
            return xyz;
        }
        boolean validCct = value >= 1000 && value <= 25000;
        if (!validCct) return null;
        if (continuousCct && hasSent && sentWithCct) {
            long minPeriodNs = (long) micros * 1000L;
            if (timestampNs >= lastSentNs && (timestampNs - lastSentNs) < minPeriodNs) return null;
            float luxTol = Math.max(LUX_DEADBAND_MIN, lastSentLux * LUX_DEADBAND_REL);
            if (Math.abs(lastKelvin - lastSentKelvin) < CCT_DEADBAND_K
                    && Math.abs(lastLux - lastSentLux) < luxTol)
                return null;
        }
        hasSent = true;
        sentWithCct = true;
        lastSentLux = lastLux;
        lastSentKelvin = lastKelvin;
        lastSentNs = timestampNs;
        return xyz;
    }

    synchronized float[] updateSample(boolean isCct, float value) {
        if (micros == 0) return null;
        if (isCct) {
            // Xiaomi's front sensor: the temperature in kelvin first (then its raw channels).
            if (value >= 1000 && value <= 25000) lastKelvin = value;
            if (lastLux < 0) return null;
        } else {
            if (!Float.isFinite(value)) return null;
            lastLux = Math.max(0, value);
        }
        float[] xy = chromaticity(lastKelvin);
        float y = lastLux;
        return new float[] {xy[0] / xy[1] * y, y, (1 - xy[0] - xy[1]) / xy[1] * y};
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
    }

    /**
     * CIE 1931 xy of light at `kelvin`: a black body's below 4000 K (Kim et al.'s cubic fit),
     * daylight's above (CIE's daylight locus), where daylight and white LEDs lie. The black
     * body's line there is on the magenta side of them, and True Tone took green out of the
     * screen to make up for it.
     */
    static float[] chromaticity(float kelvin) {
        double t = Math.max(1667, Math.min(25000, kelvin));
        double t2 = t * t, t3 = t2 * t;
        double x, y;
        if (t < 4000) {
            x = -0.2661239e9 / t3 - 0.2343589e6 / t2 + 0.8776956e3 / t + 0.179910;
            double x2 = x * x, x3 = x2 * x;
            y = t <= 2222 ? -1.1063814 * x3 - 1.34811020 * x2 + 2.18555832 * x - 0.20219683
                    : -0.9549476 * x3 - 1.37418593 * x2 + 2.09137015 * x - 0.16748867;
        } else {
            x = t <= 7000 ? -4.6070e9 / t3 + 2.9678e6 / t2 + 0.09911e3 / t + 0.244063
                    : -2.0064e9 / t3 + 1.9018e6 / t2 + 0.24748e3 / t + 0.237040;
            y = -3.000 * x * x + 2.870 * x - 0.275;
        }
        return new float[] {(float) x, (float) y};
    }
}
