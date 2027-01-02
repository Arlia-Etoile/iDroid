# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestClipboard.exchangeMacStream enforces one shared monotonic deadline."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.app.Activity": """
        extends android.content.Context
        public String getString(int id) { return ""; }
        public boolean isDestroyed() { return false; }
        public boolean isFinishing() { return false; }
        public boolean hasWindowFocus() { return false; }
        public <T> T getSystemService(Class<T> cls) { return null; }
        public void startActivity(android.content.Intent i) {}
    """,
    "android.content.ClipData": """
        public static class Item { public CharSequence getText() { return null; } }
        public int getItemCount() { return 0; }
        public Item getItemAt(int idx) { return null; }
        public static ClipData newPlainText(CharSequence label, CharSequence text) { return new ClipData(); }
    """,
    "android.content.ClipboardManager": """
        public android.content.ClipData getPrimaryClip() { return null; }
        public void setPrimaryClip(android.content.ClipData clip) {}
    """,
    "android.content.DialogInterface": """
        public interface OnClickListener { void onClick(DialogInterface d, int w); }
    """,
    "android.content.Intent": """
        public static final int FLAG_ACTIVITY_NEW_TASK = 1, FLAG_ACTIVITY_CLEAR_TOP = 2, FLAG_ACTIVITY_SINGLE_TOP = 4;
        public Intent(android.content.Context c, Class<?> cls) {}
        public Intent addFlags(int flags) { return this; }
    """,
    "android.content.Context": "",
    "android.os.Handler": """
        public Handler(android.os.Looper looper) {}
        public boolean post(Runnable r) { return true; }
        public boolean postDelayed(Runnable r, long ms) { return true; }
        public void removeCallbacks(Runnable r) {}
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.os.SystemClock": """
        public static long elapsedRealtime() { return 0L; }
        public static void sleep(long ms) {}
    """,
    "android.system.ErrnoException": """
        extends Exception
        private static final long serialVersionUID = 1L;
        public final int errno = 0;
    """,
    "android.system.Os": """
        public static java.io.FileDescriptor open(String p, int flags, int mode) throws ErrnoException { return null; }
        public static StructStat fstat(java.io.FileDescriptor fd) throws ErrnoException { return new StructStat(); }
        public static int read(java.io.FileDescriptor fd, byte[] b, int off, int len) throws ErrnoException { return 0; }
        public static int write(java.io.FileDescriptor fd, byte[] b, int off, int len) throws ErrnoException { return 0; }
        public static void close(java.io.FileDescriptor fd) throws ErrnoException {}
    """,
    "android.system.OsConstants": """
        public static final int O_RDONLY = 0, O_WRONLY = 1, O_NONBLOCK = 2, O_NOFOLLOW = 4, O_CLOEXEC = 8;
        public static final int EINTR = 4, ENXIO = 6, ENOENT = 2, EAGAIN = 11;
        public static boolean S_ISFIFO(int mode) { return false; }
    """,
    "android.system.StructStat": "public int st_mode;",
    "android.widget.Toast": """
        public static final int LENGTH_SHORT = 0;
        public static Toast makeText(android.app.Activity a, int id, int d) { return new Toast(); }
        public void show() {}
    """,
    "dev.idroid.panel.Device": """
        public static final Device MAC = new Device();
        public static Device current(android.app.Activity a) { return MAC; }
        public java.io.File home(android.app.Activity a) { return new java.io.File("."); }
    """,
    "dev.idroid.panel.Dialogs": """
        public static class Builder {
            public Builder setTitle(int id) { return this; }
            public Builder setItems(String[] items, android.content.DialogInterface.OnClickListener l) { return this; }
            public void show() {}
        }
        public static Builder builder(android.app.Activity a) { return new Builder(); }
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public void setSoTimeout(int ms) {}
        public java.io.InputStream getInputStream() { return null; }
        public java.io.OutputStream getOutputStream() { return null; }
        public void close() {}
    """,
    "dev.idroid.panel.InstallJobs": """
        public final java.io.File inbox;
        public InstallJobs(java.io.File home) { inbox = home; }
        public static java.io.File clipboardCache(java.io.File apps, java.io.File sel) { return null; }
    """,
    "dev.idroid.panel.Installer": """
        public static void manageHelper(android.app.Activity a, Device d) {}
    """,
    "dev.idroid.panel.MacInputSource": """
        public static HostSocket connect(java.io.File home) throws java.io.IOException {
            throw new java.io.IOException("stub");
        }
    """,
    "dev.idroid.panel.MainActivity": "extends android.app.Activity",
    "dev.idroid.panel.R": """
        public static final class string {
            public static final int clip_send = 1, clip_get = 2, share_install = 3, clip_title = 4;
            public static final int clip_send_mac = 5, clip_get_mac = 6, clip_failed = 7;
            public static final int clip_ok = 8, clip_long_mac = 9, clip_long = 10;
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public class GuestClipboardDeadlineTest {
    private static final int HEADER = 9;

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static byte[] packet(byte[] payload) {
        byte[] out = new byte[2 + payload.length];
        out[0] = (byte) ((payload.length >>> 8) & 0xff);
        out[1] = (byte) (payload.length & 0xff);
        System.arraycopy(payload, 0, out, 2, payload.length);
        return out;
    }

    private static final class DripInputStream extends InputStream {
        final byte[] data;
        final int fastPrefix;
        final int maxChunk;
        final long stepNs;
        final long[] clock;
        int pos;
        int slowReads;

        DripInputStream(byte[] data, int fastPrefix, int maxChunk, long stepNs, long[] clock) {
            this.data = data;
            this.fastPrefix = fastPrefix;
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
            int n;
            if (pos < fastPrefix) {
                n = Math.min(len, fastPrefix - pos);
            } else {
                ++slowReads;
                clock[0] += stepNs;
                n = Math.min(Math.min(len, maxChunk), data.length - pos);
            }
            System.arraycopy(data, pos, b, off, n);
            pos += n;
            return n;
        }
    }

    private static void testFastGetAndPut() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        byte[] payload = "hello mac".getBytes(StandardCharsets.UTF_8);
        byte[] reply = new byte[HEADER + 64];
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int n = GuestClipboard.exchangeMacStream(
                new DripInputStream(packet(payload), 0, 64, 0L, clock),
                out, new byte[0], reply, timeouts::add, () -> clock[0], 3000);
        check(n == HEADER + payload.length, "expected GET count, got " + n);
        check(Arrays.equals(out.toByteArray(), new byte[]{'G'}), "expected 'G' request");
        check("hello mac".equals(new String(reply, HEADER, n - HEADER, StandardCharsets.UTF_8)),
                "unexpected GET payload");

        timeouts.clear();
        out.reset();
        byte[] ack = {(byte) ((payload.length >>> 8) & 0xff), (byte) (payload.length & 0xff)};
        int ok = GuestClipboard.exchangeMacStream(
                new DripInputStream(ack, 0, 2, 0L, clock),
                out, payload, reply, timeouts::add, () -> clock[0], 3000);
        check(ok == 1, "expected PUT ok=1, got " + ok);
        check(out.size() == 3 + payload.length && out.toByteArray()[0] == 'P', "expected 'P' frame");

        byte[] badAck = {0, 1};
        int mismatch = GuestClipboard.exchangeMacStream(
                new DripInputStream(badAck, 0, 2, 0L, clock),
                new ByteArrayOutputStream(), payload, reply, timeouts::add, () -> clock[0], 3000);
        check(mismatch == 0, "mismatched PUT ack must return 0, got " + mismatch);

        byte[] unavailable = {0, 0};
        check(GuestClipboard.exchangeMacStream(
                new DripInputStream(unavailable, 0, 2, 0L, clock),
                new ByteArrayOutputStream(), new byte[0], reply, timeouts::add, () -> clock[0], 3000) == 0,
                "0 length must return 0");

        byte[] tooLong = {(byte) 0xff, (byte) 0xff};
        check(GuestClipboard.exchangeMacStream(
                new DripInputStream(tooLong, 0, 2, 0L, clock),
                new ByteArrayOutputStream(), new byte[0], reply, timeouts::add, () -> clock[0], 3000) == -1,
                "0xffff length must return -1");
    }

    private static void testSlowHeaderTimesOut() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        // Each 1-byte read takes 1600ms (< 3000ms per-read timeout); shared 3000ms must fail on byte 2.
        DripInputStream in = new DripInputStream(new byte[]{0, 4, 'a', 'b', 'c', 'd'}, 0, 1, 1_600_000_000L, clock);
        try {
            GuestClipboard.exchangeMacStream(in, new ByteArrayOutputStream(), new byte[0],
                    new byte[HEADER + 16], timeouts::add, () -> clock[0], 3000);
            throw new AssertionError("expected SocketTimeoutException on slow header");
        } catch (SocketTimeoutException expected) {
            check(in.slowReads == 2, "expected timeout after 2 header reads, got " + in.slowReads);
            check(Arrays.asList(3000, 3000, 1400).equals(timeouts), "unexpected timeouts=" + timeouts);
        }
    }

    private static void testSlowPayloadShrinksDeadlineAndStops() throws Exception {
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        byte[] payload = new byte[1024];
        Arrays.fill(payload, (byte) 'x');
        // Deliver the 2-byte length header immediately so the slow drip exercises the payload loop.
        DripInputStream in = new DripInputStream(packet(payload), 2, 1, 200_000_000L, clock);
        try {
            GuestClipboard.exchangeMacStream(in, new ByteArrayOutputStream(), new byte[0],
                    new byte[HEADER + payload.length], timeouts::add, () -> clock[0], 3000);
            throw new AssertionError("expected SocketTimeoutException on slow payload");
        } catch (SocketTimeoutException expected) {
            check(in.slowReads == 15, "expected timeout at 15x200ms in payload, got " + in.slowReads);
            check(clock[0] == 3_000_000_000L, "expected stop at 3000ms, clock=" + clock[0]);
            check(timeouts.get(timeouts.size() - 1) == 200,
                    "expected final timeout 200ms, got " + timeouts);
        }
    }

    private static void testLateFinalReadRejected() throws Exception {
        long[] clock = {0L};
        byte[] data = packet(new byte[]{'o', 'k'});
        DripInputStream in = new DripInputStream(data, 2, 2, 3_000_000_000L, clock);
        try {
            GuestClipboard.exchangeMacStream(in, new ByteArrayOutputStream(), new byte[0],
                    new byte[HEADER + 16], ms -> {}, () -> clock[0], 3000);
            throw new AssertionError("expected SocketTimeoutException on late final read");
        } catch (SocketTimeoutException expected) {
            check(in.slowReads == 1, "expected rejection right after late final read");
        }
    }

    private static void testEmptyReadAndEofAndWrap() throws Exception {
        long[] clock = {0L};
        InputStream empty = new InputStream() {
            @Override public int read() { return 0; }
            @Override public int read(byte[] b, int off, int len) { return 0; }
        };
        try {
            GuestClipboard.exchangeMacStream(empty, new ByteArrayOutputStream(), new byte[0],
                    new byte[HEADER + 16], ms -> {}, () -> clock[0], 3000);
            throw new AssertionError("expected IOException on empty read");
        } catch (IOException expected) {
            check(expected.getMessage().contains("Empty"), "unexpected message: " + expected);
        }

        try {
            GuestClipboard.exchangeMacStream(new DripInputStream(new byte[]{0, 4, 'a'}, 0, 3, 0L, clock),
                    new ByteArrayOutputStream(), new byte[0], new byte[HEADER + 16],
                    ms -> {}, () -> clock[0], 3000);
            throw new AssertionError("expected EOFException on truncated payload");
        } catch (EOFException expected) {
        }

        // Verify Long.MAX_VALUE -> Long.MIN_VALUE monotonic clock wraparound.
        long start = Long.MAX_VALUE - 500_000_000L;
        long deadline = GuestClipboard.deadlineAfter(start, 3000);
        check(deadline < 0L, "deadline must wrap past Long.MAX_VALUE");
        long[] wrapClock = {start};
        List<Integer> timeouts = new ArrayList<>();
        DripInputStream in = new DripInputStream(packet(new byte[]{'z'}), 0, 2, 1_000_000_000L, wrapClock);
        int got = GuestClipboard.exchangeMacStream(in, new ByteArrayOutputStream(), new byte[0],
                new byte[HEADER + 16], timeouts::add, () -> wrapClock[0], 3000);
        check(got == HEADER + 1, "wrapped clock GET failed: " + got);
        check(wrapClock[0] < 0L, "clock must have wrapped into negative range");
        check(timeouts.get(0) == 3000 && timeouts.get(timeouts.size() - 1) == 2000,
                "unexpected wrapped timeouts=" + timeouts);
    }

    public static void main(String[] args) throws Exception {
        testFastGetAndPut();
        testSlowHeaderTimesOut();
        testSlowPayloadShrinksDeadlineAndStops();
        testLateFinalReadRejected();
        testEmptyReadAndEofAndWrap();
        System.out.println("GuestClipboardDeadlineTest: ok");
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


class GuestClipboardDeadlineTests(unittest.TestCase):
    def test_shared_monotonic_deadline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stub_dir = root / "stubs"
            out_dir = root / "classes"
            out_dir.mkdir()
            sources = [write_stub(stub_dir, k, v) for k, v in STUBS.items()]
            driver = root / "GuestClipboardDeadlineTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            sources.extend([PANEL / "GuestClipboard.java", driver])
            cmd = [
                "javac", "--release", "8", "-Xlint:all", "-Xlint:-options",
                "-d", str(out_dir), *[str(s) for s in sources],
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            run = subprocess.run(
                ["java", "-cp", str(out_dir), "dev.idroid.panel.GuestClipboardDeadlineTest"],
                capture_output=True, text=True,
            )
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("GuestClipboardDeadlineTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
