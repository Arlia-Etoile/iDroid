# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify MacMenuBar.readHeight enforces one shared monotonic deadline."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.graphics.RectF": """
        public float left, top, right, bottom;
        public boolean contains(float x, float y) { return false; }
        public float width() { return right - left; }
        public float height() { return bottom - top; }
    """,
    "android.os.Handler": """
        public Handler(Looper l) {}
        public boolean post(Runnable r) { return true; }
        public boolean postDelayed(Runnable r, long ms) { return true; }
        public void removeCallbacks(Runnable r) {}
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.system.ErrnoException": """
        extends Exception
        public final int errno;
        public ErrnoException(String fn, int errno) { super(fn); this.errno = errno; }
    """,
    "android.system.Os": """
        public static int fcntlInt(java.io.FileDescriptor fd, int cmd, int arg) throws ErrnoException { return 0; }
        public static int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException { return 0; }
        public static int read(java.io.FileDescriptor fd, byte[] buf, int off, int len)
                throws ErrnoException, java.io.InterruptedIOException { return 0; }
        public static int write(java.io.FileDescriptor fd, byte[] buf, int off, int len)
                throws ErrnoException, java.io.InterruptedIOException { return 0; }
    """,
    "android.system.OsConstants": """
        public static final int EAGAIN = 11, EINTR = 4, F_GETFL = 3, F_SETFL = 4;
        public static final int O_NONBLOCK = 2048, POLLIN = 1, POLLOUT = 4;
    """,
    "android.system.StructPollfd": """
        public java.io.FileDescriptor fd;
        public short events, revents;
    """,
    "android.view.MotionEvent": """
        public static final int ACTION_CANCEL = 3, ACTION_UP = 1, FLAG_CANCELED = 32;
        public static MotionEvent obtain(MotionEvent e) { return e; }
        public float getX() { return 0; }
        public float getY() { return 0; }
        public int getActionMasked() { return 0; }
        public int getFlags() { return 0; }
        public int getPointerCount() { return 1; }
        public long getEventTime() { return 0; }
        public int getHistorySize() { return 0; }
        public float getHistoricalX(int i) { return 0; }
        public float getHistoricalY(int i) { return 0; }
        public void recycle() {}
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public java.io.FileDescriptor getFileDescriptor() { return new java.io.FileDescriptor(); }
        public void close() {}
    """,
    "dev.idroid.panel.MacInputSource": """
        public static HostSocket connect(java.io.File home) throws java.io.IOException {
            throw new java.io.IOException("stub");
        }
    """,
    "dev.idroid.panel.PanelLink": """
        public static final int POINTER_ABSOLUTE = 1;
        public void pointer(long nanos, int buttons, int flags, float x, float y) {}
    """,
    "dev.idroid.panel.PanelView": """
        public static long timeOf(android.view.MotionEvent e) { return 0; }
    """,
}

DRIVER = """package dev.idroid.panel;

import java.io.EOFException;
import java.io.IOException;
import java.net.SocketTimeoutException;
import java.util.ArrayList;
import java.util.List;

public class MacMenuBarIoTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static final class ScriptedIo implements MacMenuBar.DeadlineIo {
        long nowNs;
        int writeCalls;
        int readCalls;
        final List<Integer> pollWriteTimeouts = new ArrayList<>();
        final List<Integer> pollReadTimeouts = new ArrayList<>();
        final List<Byte> sent = new ArrayList<>();

        interface WriteStep { int run(ScriptedIo io, byte[] buf, int off, int len) throws IOException; }
        interface ReadStep { int run(ScriptedIo io, byte[] buf, int off, int len) throws IOException; }
        interface PollStep { int run(ScriptedIo io, boolean writable, int timeoutMs) throws IOException; }

        WriteStep onWrite = (io, buf, off, len) -> {
            for (int i = 0; i < len; ++i) io.sent.add(buf[off + i]);
            return len;
        };
        ReadStep onRead = (io, buf, off, len) -> -1;
        PollStep onPoll = (io, writable, timeoutMs) -> 0;

        @Override public long nanoTime() { return nowNs; }
        @Override public int poll(boolean writable, int timeoutMs) throws IOException {
            if (writable) pollWriteTimeouts.add(timeoutMs);
            else pollReadTimeouts.add(timeoutMs);
            return onPoll.run(this, writable, timeoutMs);
        }
        @Override public int write(byte[] buf, int off, int len) throws IOException {
            ++writeCalls;
            return onWrite.run(this, buf, off, len);
        }
        @Override public int read(byte[] buf, int off, int len) throws IOException {
            ++readCalls;
            return onRead.run(this, buf, off, len);
        }
    }

    private static void testUnsignedValues() throws Exception {
        int[][] cases = {
            {0x00, 0x00, 0x0000},
            {0x00, 0xff, 0x00ff},
            {0xff, 0x80, 0xff80},
            {0xff, 0xff, 0xffff},
        };
        for (int[] c : cases) {
            ScriptedIo io = new ScriptedIo();
            io.onRead = (s, buf, off, len) -> {
                buf[off] = (byte) c[0];
                buf[off + 1] = (byte) c[1];
                return 2;
            };
            int got = MacMenuBar.readHeight(io, 250);
            check(got == c[2], "expected " + c[2] + " got " + got);
            check(io.sent.size() == 1 && io.sent.get(0) == (byte) 'M', "expected single 'M' request");
        }
    }

    private static void testSlowDripSharesDeadline() throws Exception {
        ScriptedIo io = new ScriptedIo();
        io.onRead = (s, buf, off, len) -> {
            if (s.readCalls == 1) {
                s.nowNs += 150_000_000L;
                buf[off] = (byte) 0xff;
                return 1;
            }
            return -1; // EAGAIN on byte 2
        };
        io.onPoll = (s, writable, timeoutMs) -> {
            check(!writable, "expected read poll");
            return 0; // timeout
        };
        try {
            MacMenuBar.readHeight(io, 250);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(io.pollReadTimeouts.size() == 1 && io.pollReadTimeouts.get(0) == 100,
                    "expected remaining 100ms poll, got " + io.pollReadTimeouts);
            check(io.readCalls == 2, "expected no extra read after timeout, got " + io.readCalls);
        }
    }

    private static void testStalledWriteTimesOut() throws Exception {
        ScriptedIo io = new ScriptedIo();
        io.onWrite = (s, buf, off, len) -> 0; // EAGAIN
        io.onPoll = (s, writable, timeoutMs) -> {
            check(writable, "expected write poll");
            return 0;
        };
        try {
            MacMenuBar.readHeight(io, 250);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(io.pollWriteTimeouts.size() == 1 && io.pollWriteTimeouts.get(0) == 250,
                    "expected 250ms write poll, got " + io.pollWriteTimeouts);
            check(io.readCalls == 0, "must not read after write timeout");
        }
    }

    private static void testEintrAfterExpiryDoesNotRetry() throws Exception {
        ScriptedIo io = new ScriptedIo();
        io.onRead = (s, buf, off, len) -> -1;
        io.onPoll = (s, writable, timeoutMs) -> {
            s.nowNs += 260_000_000L;
            return -1; // EINTR after deadline elapsed
        };
        try {
            MacMenuBar.readHeight(io, 250);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(io.readCalls == 1, "must not retry read after expiry, got " + io.readCalls);
        }
    }

    private static void testEintrAndShortReadSucceed() throws Exception {
        ScriptedIo io = new ScriptedIo();
        io.onWrite = (s, buf, off, len) -> {
            if (s.writeCalls == 1) return 0;
            s.sent.add(buf[off]);
            return 1;
        };
        io.onPoll = (s, writable, timeoutMs) -> {
            s.nowNs += 40_000_000L;
            return writable ? 1 : -1;
        };
        io.onRead = (s, buf, off, len) -> {
            if (s.readCalls == 1) {
                buf[off] = (byte) 0x01;
                return 1;
            }
            if (s.readCalls == 2) return -1;
            buf[off] = (byte) 0xfe;
            return 1;
        };
        int got = MacMenuBar.readHeight(io, 250);
        check(got == 0x01fe, "expected 0x01fe, got " + got);
        check(io.pollWriteTimeouts.size() == 1 && io.pollWriteTimeouts.get(0) == 250,
                "write poll=" + io.pollWriteTimeouts);
        check(io.pollReadTimeouts.size() == 1 && io.pollReadTimeouts.get(0) == 210,
                "read poll=" + io.pollReadTimeouts);
    }

    private static void testEof() throws Exception {
        ScriptedIo io = new ScriptedIo();
        io.onRead = (s, buf, off, len) -> 0;
        try {
            MacMenuBar.readHeight(io, 250);
            throw new AssertionError("expected EOFException");
        } catch (EOFException expected) {
            // ok
        }
    }

    private static void testClockWrapAroundLongMaxValue() throws Exception {
        long start = Long.MAX_VALUE - 50_000_000L;
        long deadline = MacMenuBar.deadlineAfter(start, 250);
        check(MacMenuBar.remainingMs(deadline, start) == 250, "initial wrap remaining must be 250");
        long wrapped100 = start + 100_000_000L; // negative after Long.MAX_VALUE wrap
        check(wrapped100 < 0L, "test clock must actually cross Long.MAX_VALUE");
        check(MacMenuBar.remainingMs(deadline, wrapped100) == 150, "wrapped remaining must be 150");
        long wrappedExpired = start + 250_000_000L;
        check(MacMenuBar.remainingMs(deadline, wrappedExpired) == 0, "expired wrap remaining must be 0");

        ScriptedIo io = new ScriptedIo();
        io.nowNs = start;
        io.onRead = (s, buf, off, len) -> {
            if (s.readCalls == 1) {
                s.nowNs = wrapped100;
                buf[off] = (byte) 0xab;
                return 1;
            }
            buf[off] = (byte) 0xff;
            return 1;
        };
        check(MacMenuBar.readHeight(io, 250) == 0xabff, "wrapped clock read must succeed with 0xabff");
    }

    public static void main(String[] args) throws Exception {
        testUnsignedValues();
        testSlowDripSharesDeadline();
        testStalledWriteTimesOut();
        testEintrAfterExpiryDoesNotRetry();
        testEintrAndShortReadSucceed();
        testEof();
        testClockWrapAroundLongMaxValue();
        System.out.println("MacMenuBarIoTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> Path:
    pkg, name = fqcn.rsplit(".", 1)
    path = root / pkg.replace(".", "/") / f"{name}.java"
    path.parent.mkdir(parents=True, exist_ok=True)
    header = f"public class {name}"
    if body.lstrip().startswith("extends ") or body.lstrip().startswith("implements "):
        first, rest = body.lstrip().split("\n", 1)
        header = f"{header} {first.strip()}"
        body = rest
    path.write_text(f"package {pkg};\n{header} {{\n{body}\n}}\n", encoding="utf-8")
    return path


class MacMenuBarIoTests(unittest.TestCase):
    def test_shared_monotonic_deadline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stub_dir = root / "stubs"
            out_dir = root / "classes"
            out_dir.mkdir()
            sources = [write_stub(stub_dir, k, v) for k, v in STUBS.items()]
            driver = root / "MacMenuBarIoTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            sources.extend([PANEL / "MacMenuBar.java", driver])
            cmd = [
                "javac", "--release", "8", "-Xlint:all", "-Xlint:-options",
                "-d", str(out_dir), *[str(s) for s in sources],
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            run = subprocess.run(
                ["java", "-cp", str(out_dir), "dev.idroid.panel.MacMenuBarIoTest"],
                capture_output=True, text=True,
            )
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("MacMenuBarIoTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
