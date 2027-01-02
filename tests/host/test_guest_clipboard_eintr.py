# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify GuestClipboard retries EINTR on FIFO wake(), write(), and read()."""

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
        public static long nowMs;
        public static long elapsedRealtime() { return nowMs; }
        public static void sleep(long ms) { nowMs += ms; }
    """,
    "android.system.ErrnoException": """
        extends Exception
        private static final long serialVersionUID = 1L;
        public final int errno;
        public ErrnoException(String fn, int errno) { super(fn + ":" + errno); this.errno = errno; }
    """,
    "android.system.Os": """
        public static final java.io.FileDescriptor WAKE_FD = new java.io.FileDescriptor();
        public static final java.io.FileDescriptor IN_FD = new java.io.FileDescriptor();
        public static final java.io.FileDescriptor OUT_FD = new java.io.FileDescriptor();
        public static int wakeWriteEintrs, outWriteEintrs, inReadEintrs, inReadEagains;
        public static int wakeWriteCalls, outWriteCalls, inReadCalls;
        public static boolean splitFirstWrite;
        public static int nonEintrReadErrno;
        public static int nonEintrWriteErrno;
        public static java.io.ByteArrayOutputStream written = new java.io.ByteArrayOutputStream();
        public static void reset() {
            wakeWriteEintrs = outWriteEintrs = inReadEintrs = inReadEagains = 0;
            wakeWriteCalls = outWriteCalls = inReadCalls = 0;
            splitFirstWrite = false;
            nonEintrReadErrno = nonEintrWriteErrno = 0;
            written.reset();
        }
        public static java.io.FileDescriptor open(String p, int flags, int mode) throws ErrnoException {
            if (p.endsWith(".wake")) return WAKE_FD;
            if (p.endsWith("idroid-clip-in")) return OUT_FD;
            if (p.endsWith("idroid-clip-out")) return IN_FD;
            throw new ErrnoException("open", OsConstants.ENOENT);
        }
        public static StructStat fstat(java.io.FileDescriptor fd) throws ErrnoException {
            StructStat st = new StructStat();
            st.st_mode = OsConstants.S_IFIFO;
            return st;
        }
        public static int write(java.io.FileDescriptor fd, byte[] b, int off, int len)
                throws ErrnoException, java.io.InterruptedIOException {
            if (nonEintrWriteErrno != 0) throw new ErrnoException("write", nonEintrWriteErrno);
            if (fd == WAKE_FD) {
                wakeWriteCalls++;
                if (wakeWriteEintrs > 0) {
                    wakeWriteEintrs--;
                    throw new ErrnoException("write", OsConstants.EINTR);
                }
                written.write(b, off, len);
                return len;
            }
            if (fd == OUT_FD) {
                outWriteCalls++;
                if (outWriteEintrs > 0) {
                    outWriteEintrs--;
                    throw new ErrnoException("write", OsConstants.EINTR);
                }
                int n = splitFirstWrite && len > 4 ? 4 : len;
                splitFirstWrite = false;
                written.write(b, off, n);
                return n;
            }
            return len;
        }
        public static int read(java.io.FileDescriptor fd, byte[] b, int off, int len) throws ErrnoException {
            inReadCalls++;
            if (nonEintrReadErrno != 0) throw new ErrnoException("read", nonEintrReadErrno);
            if (inReadEintrs > 0) {
                inReadEintrs--;
                throw new ErrnoException("read", OsConstants.EINTR);
            }
            if (inReadEagains > 0) {
                inReadEagains--;
                throw new ErrnoException("read", OsConstants.EAGAIN);
            }
            byte[] packet = written.toByteArray();
            if (packet.length < 9) return 0;
            b[off] = 1;
            System.arraycopy(packet, 1, b, off + 1, 8);
            b[off + 9] = 'o';
            b[off + 10] = 'k';
            return 11;
        }
        public static void close(java.io.FileDescriptor fd) throws ErrnoException {}
    """,
    "android.system.OsConstants": """
        public static final int O_RDONLY = 0, O_WRONLY = 1, O_NONBLOCK = 2, O_NOFOLLOW = 4, O_CLOEXEC = 8;
        public static final int EINTR = 4, EAGAIN = 11, EIO = 5, ENXIO = 6, ENOENT = 2;
        public static final int S_IFIFO = 0010000;
        public static boolean S_ISFIFO(int mode) { return (mode & S_IFIFO) == S_IFIFO; }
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
        public InstallJobs(java.io.File home) { this.inbox = home; }
        public static java.io.File clipboardCache(java.io.File apps, java.io.File selected) { return null; }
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

DRIVER = """
package dev.idroid.panel;

import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import java.io.File;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

public class GuestClipboardEintrTest {
    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        Method wake = GuestClipboard.class.getDeclaredMethod("wake", File.class, byte.class);
        wake.setAccessible(true);
        Method exchange = GuestClipboard.class.getDeclaredMethod("exchange", File.class, String.class, byte[].class);
        exchange.setAccessible(true);

        // 1. wake() retries EINTR and writes the command byte intact.
        Os.reset();
        Os.wakeWriteEintrs = 2;
        wake.invoke(null, new File("."), (byte) 'C');
        check(Os.wakeWriteCalls == 3, "wake calls=" + Os.wakeWriteCalls);
        byte[] w = Os.written.toByteArray();
        check(w.length == 1 && w[0] == 'C', "wake wrote wrong bytes: len=" + w.length);

        // 2. exchange() retries EINTR on write, finishes a partial write, and retries EINTR/EAGAIN on read.
        Os.reset();
        SystemClock.nowMs = 0;
        Os.outWriteEintrs = 2;
        Os.splitFirstWrite = true;
        Os.inReadEintrs = 2;
        Os.inReadEagains = 1;
        byte[] reply = new byte[4096];
        int n = (Integer) exchange.invoke(null, new File("."), "hi", reply);
        check(n == 11, "exchange reply len=" + n);
        check(reply[9] == 'o' && reply[10] == 'k', "unexpected reply payload");
        check(Os.outWriteCalls == 4, "expected 2 EINTR + 2 partial write calls, got " + Os.outWriteCalls);
        check(Os.inReadCalls == 4, "expected 2 EINTR + 1 EAGAIN + 1 success read calls, got " + Os.inReadCalls);
        byte[] sent = Os.written.toByteArray();
        check(sent.length == 11 && sent[0] == 'W' && sent[9] == 'h' && sent[10] == 'i',
                "corrupted request packet len=" + sent.length);

        // 3. Non-EINTR read errors still throw ErrnoException.
        Os.reset();
        SystemClock.nowMs = 0;
        Os.nonEintrReadErrno = OsConstants.EIO;
        boolean sawEio = false;
        try {
            exchange.invoke(null, new File("."), "hi", reply);
        } catch (InvocationTargetException e) {
            sawEio = e.getCause() instanceof ErrnoException
                    && ((ErrnoException) e.getCause()).errno == OsConstants.EIO;
        }
        check(sawEio, "expected EIO to propagate from exchange read");

        // 4. Non-EINTR write errors still throw ErrnoException.
        Os.reset();
        Os.nonEintrWriteErrno = OsConstants.EIO;
        sawEio = false;
        try {
            wake.invoke(null, new File("."), (byte) 'c');
        } catch (InvocationTargetException e) {
            sawEio = e.getCause() instanceof ErrnoException
                    && ((ErrnoException) e.getCause()).errno == OsConstants.EIO;
        }
        check(sawEio, "expected EIO to propagate from wake write");

        System.out.println("GuestClipboardEintrTest: ok");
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


class GuestClipboardEintrTests(unittest.TestCase):
    def test_fifo_retries_eintr(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stub_dir = root / "stubs"
            out_dir = root / "classes"
            out_dir.mkdir()
            sources = [write_stub(stub_dir, k, v) for k, v in STUBS.items()]
            driver = root / "GuestClipboardEintrTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            sources.extend([PANEL / "GuestClipboard.java", driver])
            cmd = [
                "javac", "--release", "8", "-Xlint:all", "-Xlint:-options",
                "-d", str(out_dir), *[str(s) for s in sources],
            ]
            res = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
            run = subprocess.run(
                ["java", "-cp", str(out_dir), "dev.idroid.panel.GuestClipboardEintrTest"],
                capture_output=True, text=True,
            )
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("GuestClipboardEintrTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
