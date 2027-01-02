# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify CompanionRemote.exchange enforces one shared monotonic deadline."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.R": "public static final class string { public static final int cancel = 1; }",
    "android.content.Context": "public CharSequence getText(int id) { return \"\"; } public String getString(int id, Object... args) { return \"\"; }",
    "android.content.DialogInterface": """
        public static final int BUTTON_POSITIVE = -1, BUTTON_NEUTRAL = -3;
        public interface OnClickListener { void onClick(DialogInterface d, int w); }
    """,
    "android.view.View": "public interface OnClickListener { void onClick(View v); }",
    "android.widget.Button": """
        public void setOnClickListener(android.view.View.OnClickListener l) {}
        public void setEnabled(boolean enabled) {}
        public boolean post(Runnable r) { return true; }
    """,
    "dev.idroid.panel.Device": """
        public static final Device WATCH = new Device();
        public java.io.File home(android.content.Context c) { return new java.io.File("."); }
    """,
    "dev.idroid.panel.Dialogs": """
        public static class Modal {
            public android.widget.Button getButton(int which) { return new android.widget.Button(); }
            public void setMessage(CharSequence msg) {}
            public android.content.Context getContext() { return new android.content.Context(); }
            public boolean isShowing() { return false; }
        }
        public static class Builder {
            public Builder setTitle(CharSequence t) { return this; }
            public Builder setMessage(int m) { return this; }
            public Builder setPositiveButton(int t, android.content.DialogInterface.OnClickListener l) { return this; }
            public Builder setNeutralButton(int t, android.content.DialogInterface.OnClickListener l) { return this; }
            public Builder setNegativeButton(int t, android.content.DialogInterface.OnClickListener l) { return this; }
            public Modal show() { return new Modal(); }
        }
        public static Builder builder(android.content.Context c) { return new Builder(); }
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public static HostSocket connect(java.io.File path) throws java.io.IOException {
            throw new java.io.IOException("stub");
        }
        public void setSoTimeout(int ms) {}
        public java.io.InputStream getInputStream() { return null; }
        public java.io.OutputStream getOutputStream() { return null; }
        public void close() {}
    """,
    "dev.idroid.panel.MainActivity": "extends android.content.Context",
    "dev.idroid.panel.PanelLink": """
        public static final int FRAME = 0x42464449, POWER = 0x57504449;
        public static final int KEY = 0x594B4449, NO_PICTURES = 0x504E4449;
        public static final int PAGE_CONSUMER = 0x0C, USAGE_HOME = 0x40;
        public static boolean linkMagic(int magic) { return false; }
    """,
    "dev.idroid.panel.R": """
        public static final class string {
            public static final int companion_connecting = 1, companion_crown = 2, companion_home = 3;
            public static final int companion_refresh = 4, companion_sending = 5, companion_off = 6;
            public static final int companion_on = 7, companion_unavailable = 8;
            public static final int companion_unconfirmed = 9, companion_received = 10;
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

public class CompanionRemoteDeadlineTest {
    private static final int TIME_SAMPLE = 0x53544449;

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static byte[] powerRecord(int state) {
        return ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(PanelLink.POWER).putInt(state).putLong(0).array();
    }

    private static byte[] idtsRecord(long sample) {
        return ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(TIME_SAMPLE).putLong(sample).putInt(0).array();
    }

    private static byte[] frameRecord(int w, int h, byte fill) {
        ByteBuffer buf = ByteBuffer.allocate(16 + w * h * 4).order(ByteOrder.LITTLE_ENDIAN);
        buf.putInt(PanelLink.FRAME).putInt(w).putInt(h).putInt(0);
        for (int i = 0; i < w * h * 4; ++i) buf.put(fill);
        return buf.array();
    }

    private static byte[] concat(byte[]... parts) {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        for (byte[] p : parts) out.write(p, 0, p.length);
        return out.toByteArray();
    }

    private static final class DripInputStream extends InputStream {
        final byte[] data;
        final int maxChunk;
        final long stepNs;
        long[] clock;
        int pos;
        int reads;

        DripInputStream(byte[] data, int maxChunk, long stepNs, long[] clock) {
            this.data = data;
            this.maxChunk = maxChunk;
            this.stepNs = stepNs;
            this.clock = clock;
        }

        @Override public int read() throws IOException {
            byte[] one = new byte[1];
            int n = read(one, 0, 1);
            return n < 0 ? -1 : (one[0] & 0xff);
        }

        @Override public int read(byte[] b, int off, int len) {
            if (pos >= data.length) return -1;
            ++reads;
            clock[0] += stepNs;
            int n = Math.min(Math.min(len, maxChunk), data.length - pos);
            System.arraycopy(data, pos, b, off, n);
            pos += n;
            return n;
        }
    }

    private static void testRefreshFast() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        DripInputStream in = new DripInputStream(powerRecord(1), 16, 0L, clock);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int power = CompanionRemote.exchange(in, out, 0, timeouts::add, () -> clock[0], 1500);
        check(power == 1, "expected power=1, got " + power);
        check(out.size() == 20, "expected 20-byte IDNP, got " + out.size());
        check(timeouts.size() == 2 && timeouts.get(0) == 1500 && timeouts.get(1) == 1500,
                "unexpected timeouts=" + timeouts);
    }

    private static void testInitialPowerSlowDripTimesOutBeforeKeySend() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        // 16 bytes at 110ms per 1-byte read would take 1760ms without a shared deadline.
        DripInputStream in = new DripInputStream(powerRecord(1), 1, 110_000_000L, clock);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try {
            CompanionRemote.exchange(in, out, PanelLink.USAGE_HOME, timeouts::add, () -> clock[0], 1500);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(out.size() == 20, "must not send 60-byte key after initial timeout, out=" + out.size());
            check(in.reads == 14, "expected stop at 14 reads (1540ms), got " + in.reads);
            check(timeouts.get(0) == 1500 && timeouts.get(timeouts.size() - 1) == 70,
                    "expected shrinking timeouts ending at 70ms, got " + timeouts);
        }
    }

    private static void testFramePayloadSlowDripShrinksDeadline() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        final int headerBytes = 16 + 16;  // initial POWER + FRAME header
        final int[] payloadReads = {0};
        byte[] stream = concat(powerRecord(0), frameRecord(16, 16, (byte) 0x7f), idtsRecord(42), powerRecord(1));
        InputStream in = new InputStream() {
            int pos;

            @Override public int read() throws IOException {
                byte[] one = new byte[1];
                int n = read(one, 0, 1);
                return n < 0 ? -1 : (one[0] & 0xff);
            }

            @Override public int read(byte[] b, int off, int len) {
                if (pos >= stream.length) return -1;
                int n;
                if (pos < headerBytes) {
                    // Deliver initial POWER and FRAME header immediately so the slow drip
                    // happens inside the FRAME payload drain loop rather than during handshake.
                    int untilPayload = headerBytes - pos;
                    n = Math.min(Math.min(len, 16), untilPayload);
                } else {
                    ++payloadReads[0];
                    clock[0] += 100_000_000L;
                    n = Math.min(Math.min(len, 1), stream.length - pos);
                }
                System.arraycopy(stream, pos, b, off, n);
                pos += n;
                return n;
            }
        };
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        try {
            CompanionRemote.exchange(in, out, PanelLink.USAGE_HOME, timeouts::add, () -> clock[0], 1500);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(out.size() == 80, "expected IDNP(20)+KEY/IDTS(60) before frame timeout, out=" + out.size());
            check(payloadReads[0] == 15, "expected 15 reads inside frame payload, got " + payloadReads[0]);
            check(clock[0] == 1_500_000_000L, "expected timeout at 1500ms in frame payload, clock=" + clock[0]);
            check(timeouts.get(timeouts.size() - 1) == 100,
                    "expected final timeout 100ms, got " + timeouts);
        }
    }

    private static void testFrameThenAckThenWakeSucceeds() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        byte[] stream = concat(powerRecord(0), frameRecord(16, 16, (byte) 0xaa), idtsRecord(99), powerRecord(1));
        DripInputStream in = new DripInputStream(stream, 64, 5_000_000L, clock);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int power = CompanionRemote.exchange(in, out, PanelLink.USAGE_HOME, timeouts::add, () -> clock[0], 1500);
        check(power == 1, "expected wake power=1, got " + power);
        check(out.size() == 80, "expected IDNP(20)+KEY/IDTS(60), got " + out.size());
    }

    private static void testTimeoutAfterIdtsPreservesAck() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        byte[] stream = concat(powerRecord(0), idtsRecord(77));
        InputStream in = new InputStream() {
            int pos;
            @Override public int read() throws IOException {
                byte[] b = new byte[1];
                int n = read(b, 0, 1);
                return n < 0 ? -1 : (b[0] & 0xff);
            }
            @Override public int read(byte[] b, int off, int len) throws IOException {
                if (pos >= stream.length) throw new SocketTimeoutException();
                int n = Math.min(len, stream.length - pos);
                System.arraycopy(stream, pos, b, off, n);
                pos += n;
                return n;
            }
        };
        int power = CompanionRemote.exchange(in, new ByteArrayOutputStream(),
                PanelLink.USAGE_HOME, timeouts::add, () -> clock[0], 1500);
        check(power == 0, "timeout after IDTS must preserve acknowledged power=0, got " + power);
    }

    private static void testEmptyReadFailsInsteadOfSpinning() throws Exception {
        long[] clock = {0L};
        InputStream in = new InputStream() {
            @Override public int read() { return 0; }
            @Override public int read(byte[] b, int off, int len) { return 0; }
        };
        try {
            CompanionRemote.exchange(in, new ByteArrayOutputStream(), 0, ms -> {}, () -> clock[0], 1500);
            throw new AssertionError("expected IOException on empty read");
        } catch (IOException expected) {
            check(expected.getMessage().contains("Empty"), "unexpected message: " + expected);
        }
    }

    private static void testClockWrapAroundLongMaxValue() throws Exception {
        long start = Long.MAX_VALUE - 200_000_000L;
        long deadline = CompanionRemote.deadlineAfter(start, 1500);
        check(CompanionRemote.remainingMs(deadline, start) == 1500, "initial wrap remaining must be 1500");
        long wrapped = start + 500_000_000L;
        check(wrapped < 0L, "test clock must cross Long.MAX_VALUE");
        check(CompanionRemote.remainingMs(deadline, wrapped) == 1000, "wrapped remaining must be 1000");
        check(CompanionRemote.remainingMs(deadline, start + 1_500_000_000L) == 0, "expired wrap must be 0");

        long[] clock = {start};
        List<Integer> timeouts = new ArrayList<>();
        DripInputStream in = new DripInputStream(powerRecord(1), 8, 500_000_000L, clock);
        int power = CompanionRemote.exchange(in, new ByteArrayOutputStream(),
                0, timeouts::add, () -> clock[0], 1500);
        check(power == 1, "expected wrapped clock refresh power=1, got " + power);
        check(timeouts.get(0) == 1500 && timeouts.get(timeouts.size() - 1) == 1000,
                "unexpected wrap timeouts=" + timeouts);
    }

    public static void main(String[] args) throws Exception {
        testRefreshFast();
        testInitialPowerSlowDripTimesOutBeforeKeySend();
        testFramePayloadSlowDripShrinksDeadline();
        testFrameThenAckThenWakeSucceeds();
        testTimeoutAfterIdtsPreservesAck();
        testEmptyReadFailsInsteadOfSpinning();
        testClockWrapAroundLongMaxValue();
        System.out.println("CompanionRemoteDeadlineTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> Path:
    pkg, name = fqcn.rsplit(".", 1)
    path = root / pkg.replace(".", "/") / f"{name}.java"
    path.parent.mkdir(parents=True, exist_ok=True)
    header = f"public class {name}"
    if body.lstrip().startswith("extends ") or body.lstrip().startswith("implements "):
        parts = body.lstrip().split("\n", 1)
        first = parts[0]
        rest = parts[1] if len(parts) > 1 else ""
        header = f"{header} {first.strip()}"
        body = rest
    path.write_text(f"package {pkg};\n{header} {{\n{body}\n}}\n", encoding="utf-8")
    return path


class CompanionRemoteDeadlineTests(unittest.TestCase):
    def test_shared_monotonic_deadline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stub_dir = root / "stubs"
            out_dir = root / "classes"
            out_dir.mkdir()
            sources = [write_stub(stub_dir, k, v) for k, v in STUBS.items()]
            driver = root / "CompanionRemoteDeadlineTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            sources.extend([PANEL / "CompanionRemote.java", driver])
            cmd = [
                "javac", "--release", "8", "-Xlint:all", "-Xlint:-options",
                "-d", str(out_dir), *[str(s) for s in sources],
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            run = subprocess.run(
                ["java", "-cp", str(out_dir), "dev.idroid.panel.CompanionRemoteDeadlineTest"],
                capture_output=True, text=True,
            )
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("CompanionRemoteDeadlineTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
