// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** The last actuator record may be followed by silence or by the stream going idle. */
public final class HapticDetectorTest implements HapticDetector.Sink {
    private int taps, updates, ends;
    private float strength, pitch;
    private boolean separate;

    @Override public boolean separateAttacks() { return separate; }

    @Override public void tap(float strength, float hz) {
        taps++;
        this.strength = strength;
        pitch = hz;
    }

    @Override public void sustain(float strength, float hz) { updates++; }
    @Override public void sustainEnd() { ends++; }

    private static HapticDetectorTest run(int amplitude, int cycles, boolean silence) {
        HapticDetectorTest sink = new HapticDetectorTest();
        HapticDetector detector = new HapticDetector(48000, sink);
        byte[] record = new byte[512]; // one 187.5 Hz cycle
        for (int i = 0; i < 256; i++) {
            int value = (int) (amplitude * Math.sin(2 * Math.PI * i / 256));
            record[2 * i] = (byte) value;
            record[2 * i + 1] = (byte) (value >> 8);
        }
        for (int i = 0; i < cycles; i++) detector.feed(record, record.length);
        if (silence) detector.feed(new byte[1024], 1024);
        detector.end();
        detector.end();
        if (detector.active()) throw new AssertionError();
        return sink;
    }

    private static void risingAttack(int cycles, boolean silence) {
        HapticDetectorTest sink = new HapticDetectorTest();
        sink.separate = true;
        HapticDetector detector = new HapticDetector(48000, sink);
        byte[] record = new byte[512];
        for (int cycle = 0; cycle < cycles; cycle++) {
            int amplitude = cycle == 0 ? 3000 : 18000;
            for (int i = 0; i < 256; i++) {
                int v = (int) (amplitude * Math.sin(2 * Math.PI * i / 256));
                record[2 * i] = (byte) v;
                record[2 * i + 1] = (byte) (v >> 8);
            }
            detector.feed(record, record.length);
        }
        if (silence) detector.feed(new byte[1024], 1024);
        detector.end();
        if (cycles == 2) {
            if (sink.taps != 1 || sink.strength != 0.75f || sink.updates != 0 || sink.ends != 0)
                throw new AssertionError("rising tap");
        } else if (sink.taps != 0 || sink.updates != 1 || sink.ends != 1) {
            throw new AssertionError("sustained attack");
        }
    }

    /** 倒影's thud: two cycles at 93 Hz, 24 ms, then silence. A tap, not a vibration. */
    private static void shortBurst() {
        HapticDetectorTest sink = new HapticDetectorTest();
        sink.separate = true;
        HapticDetector detector = new HapticDetector(48000, sink);
        int samples = 48000 * 2 / 93;
        byte[] record = new byte[2 * samples];
        for (int i = 0; i < samples; i++) {
            int v = (int) (16000 * Math.sin(2 * Math.PI * 93 * i / 48000));
            record[2 * i] = (byte) v;
            record[2 * i + 1] = (byte) (v >> 8);
        }
        detector.feed(record, record.length);
        detector.feed(new byte[1024], 1024);
        detector.end();
        if (sink.taps != 1 || sink.updates != 0 || sink.ends != 0) throw new AssertionError("short burst");
    }

    /** An idle cutoff mid-first-lobe (e.g. one 256-sample 80 Hz cycle) must keep its pitch and tap. */
    private static void unfinishedFirstLobe(boolean separate, int amplitude) {
        HapticDetectorTest sink = new HapticDetectorTest();
        sink.separate = separate;
        HapticDetector detector = new HapticDetector(48000, sink);
        byte[] record = new byte[512]; // 256 samples (5.33 ms): less than one 80 Hz half-wave (6.25 ms)
        for (int i = 0; i < 256; i++) {
            int v = (int) (amplitude * Math.sin(2 * Math.PI * 80 * i / 48000));
            record[2 * i] = (byte) v;
            record[2 * i + 1] = (byte) (v >> 8);
        }
        detector.feed(record, record.length);
        detector.end();
        HapticDetectorTest ref = new HapticDetectorTest();
        ref.separate = separate;
        HapticDetector refDetector = new HapticDetector(48000, ref);
        byte[] terminated = new byte[record.length + 2]; // same waveform followed by one zero sample
        System.arraycopy(record, 0, terminated, 0, record.length);
        refDetector.feed(terminated, terminated.length);
        refDetector.end();
        if (detector.active()) throw new AssertionError("still active after end");
        if (sink.taps != 1 || sink.updates != 0 || sink.ends != 0)
            throw new AssertionError("unfinished first lobe separate=" + separate
                    + " amp=" + amplitude + " taps=" + sink.taps);
        if (sink.pitch != ref.pitch)
            throw new AssertionError("unfinished first lobe pitch=" + sink.pitch
                    + " ref=" + ref.pitch + " separate=" + separate + " amp=" + amplitude);
        if (sink.pitch <= 60f || sink.pitch >= 400f)
            throw new AssertionError("unfinished first lobe pitch pinned=" + sink.pitch
                    + " separate=" + separate + " amp=" + amplitude);
        float expected = Math.min(1f, amplitude / 24000f);
        if (Math.abs(sink.strength - expected) > 0.005f)
            throw new AssertionError("unfinished first lobe strength=" + sink.strength
                    + " expected=" + expected);
    }

    /** A completed first lobe's measured pitch must not be overwritten by a peak-cutoff second lobe. */
    private static void preservesCompletedLobePitch() {
        HapticDetectorTest sink = new HapticDetectorTest();
        sink.separate = true;
        HapticDetector detector = new HapticDetector(48000, sink);
        byte[] first = new byte[256 + 2]; // 128-sample half-wave at 187.5 Hz + 1 zero sample to close it
        for (int i = 0; i < 128; i++) {
            int v = (int) (3000 * Math.sin(Math.PI * i / 128));
            first[2 * i] = (byte) v;
            first[2 * i + 1] = (byte) (v >> 8);
        }
        byte[] second = new byte[130]; // 65 samples: stops at the negative peak of the second lobe
        for (int i = 0; i < 65; i++) {
            int v = (int) (-18000 * Math.sin(Math.PI * i / 128));
            second[2 * i] = (byte) v;
            second[2 * i + 1] = (byte) (v >> 8);
        }
        detector.feed(first, first.length);
        detector.feed(second, second.length);
        detector.end();
        if (sink.taps != 1 || sink.updates != 0 || sink.ends != 0)
            throw new AssertionError("completed+cutoff taps=" + sink.taps);
        if (Math.abs(sink.strength - 0.75f) > 0.005f)
            throw new AssertionError("completed+cutoff strength=" + sink.strength);
        if (sink.pitch < 170f || sink.pitch > 210f)
            throw new AssertionError("completed+cutoff skewed pitch=" + sink.pitch);
    }

    public static void main(String[] args) {
        shortBurst();
        unfinishedFirstLobe(true, 16000);
        unfinishedFirstLobe(false, 16000);
        unfinishedFirstLobe(false, 1100);
        preservesCompletedLobePitch();
        for (int amplitude : new int[]{0, 500, 1100, 12000}) {
            HapticDetectorTest quiet = run(amplitude, 1, true);
            HapticDetectorTest idle = run(amplitude, 1, false);
            int taps = amplitude > 750 ? 1 : 0;
            if (quiet.taps != taps || idle.taps != taps || quiet.strength != idle.strength
                    || quiet.pitch != idle.pitch || idle.updates != 0 || idle.ends != 0)
                throw new AssertionError(amplitude + " silence=" + quiet.taps + " idle=" + idle.taps);
        }
        for (boolean silence : new boolean[]{false, true}) {
            risingAttack(2, silence);
            risingAttack(20, silence);
            HapticDetectorTest buzz = run(12000, 20, silence);
            if (buzz.taps != 1 || buzz.updates == 0 || buzz.ends != 1) throw new AssertionError();
        }
        System.out.println("HapticDetector OK");
    }
}
