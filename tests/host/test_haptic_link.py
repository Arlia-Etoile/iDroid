# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify HapticLink cleans up sockets on startup failure and closes cleanly on close()."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

PURE_SOURCES = [
    "HapticDetector.java",
    "HapticLink.java",
]

STUBS = {
    "android.content.Context": "public Context getApplicationContext() { return this; }",
    "android.net.Credentials": "public int getUid() { return 1000; }",
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM }
        public final String name;
        public LocalSocketAddress(String name, Namespace ns) { this.name = name; }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public static final int SOCKET_SEQPACKET = 5;
        public static volatile RuntimeException failBind;
        public static volatile LocalSocket lastCreated;
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public LocalSocket(int type) { lastCreated = this; }
        public void bind(LocalSocketAddress addr) throws java.io.IOException {
            if (failBind != null) throw failBind;
            java.io.File f = new java.io.File(addr.name);
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
                out.write(1);
            }
        }
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public Credentials getPeerCredentials() throws java.io.IOException { return new Credentials(); }
        public void close() throws java.io.IOException {
            ++closeCount;
            closedLatch.countDown();
        }
    """,
    "android.net.LocalServerSocket": """
        public static volatile RuntimeException failConstruct;
        public static volatile LocalServerSocket lastCreated;
        public static final java.util.Map<java.io.FileDescriptor, LocalServerSocket> byFd =
                new java.util.concurrent.ConcurrentHashMap<>();
        public final java.io.FileDescriptor fd;
        public final java.util.concurrent.CountDownLatch inAccept =
                new java.util.concurrent.CountDownLatch(1);
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        private boolean woken;
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
            if (failConstruct != null) throw failConstruct;
            this.fd = fd;
            byFd.put(fd, this);
            lastCreated = this;
        }
        public void wake() {
            synchronized (this) {
                woken = true;
                notifyAll();
            }
        }
        public LocalSocket accept() throws java.io.IOException {
            inAccept.countDown();
            synchronized (this) {
                while (!woken) {
                    try { wait(); }
                    catch (InterruptedException e) { throw new java.io.IOException("interrupted", e); }
                }
            }
            throw new java.io.IOException("shutdown");
        }
        public void close() throws java.io.IOException {
            ++closeCount;
            byFd.remove(fd, this);
            closedLatch.countDown();
        }
    """,
    "android.os.Looper": "",
    "android.os.Handler": """
        public Handler(Looper l) {}
        public boolean post(Runnable r) { r.run(); return true; }
        public boolean postAtTime(Runnable r, long t) { return true; }
    """,
    "android.os.HandlerThread": """
        public static volatile boolean failStart;
        public static volatile int quitCount;
        public HandlerThread(String name) {}
        public void start() { if (failStart) throw new RuntimeException("haptic-sync failed"); }
        public Looper getLooper() { return new Looper(); }
        public boolean quit() { ++quitCount; return true; }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.os.SystemClock": "public static long uptimeMillis() { return 0L; }",
    "android.system.OsConstants": "public static final int SHUT_RDWR = 2, POLLIN = 1;",
    "android.system.ErrnoException": "extends Exception",
    "android.system.StructPollfd": "public java.io.FileDescriptor fd; public short events, revents;",
    "android.system.Os": """
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
            android.net.LocalServerSocket srv = android.net.LocalServerSocket.byFd.get(fd);
            if (srv != null) srv.wake();
        }
        public static int poll(StructPollfd[] fds, int timeout) throws ErrnoException { return 0; }
        public static int read(java.io.FileDescriptor fd, byte[] b, int o, int l) throws ErrnoException, java.io.InterruptedIOException { return 0; }
    """,
    "android.util.Log": """
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
    """,
    "dev.idroid.panel.Device": """
        public enum Device {
            PHONE, MAC;
            static java.io.File homeDir;
            java.io.File home(android.content.Context c) { return homeDir; }
            static Device current(android.content.Context c) { return PHONE; }
        }
    """,
    "dev.idroid.panel.Haptics": """
        static HapticDetector.Sink of(android.content.Context c) { return null; }
    """,
    "dev.idroid.panel.HomeReady": """
        static boolean isSince(android.content.Context c, long ms) { return false; }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.HandlerThread;
import java.io.File;
import java.util.concurrent.TimeUnit;

public class HapticLinkLifecycleTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
        Device.homeDir = new File(args[0]);
        Context ctx = new Context();

        // 1. RuntimeException from bind() closes the bound socket instead of leaking it.
        LocalSocket.failBind = new SecurityException("denied");
        LocalSocket.lastCreated = null;
        boolean threw = false;
        try {
            HapticLink.open(ctx, () -> 0);
        } catch (SecurityException expected) {
            threw = true;
        }
        check(threw, "bind RuntimeException propagated");
        check(LocalSocket.lastCreated != null && LocalSocket.lastCreated.closeCount == 1,
                "bind failure closed bound socket");

        // 2. RuntimeException from DelayedSink startup closes both server and bound sockets.
        LocalSocket.failBind = null;
        LocalServerSocket.lastCreated = null;
        HandlerThread.failStart = true;
        threw = false;
        try {
            HapticLink.open(ctx, () -> 0);
        } catch (RuntimeException expected) {
            threw = true;
        }
        check(threw, "DelayedSink startup failure propagated");
        check(LocalServerSocket.lastCreated != null && LocalServerSocket.lastCreated.closeCount == 1,
                "DelayedSink failure closed server socket");
        check(LocalSocket.lastCreated != null && LocalSocket.lastCreated.closeCount == 1,
                "DelayedSink failure closed bound socket");

        // 3. Normal open/close wakes accept() and closes both handles once.
        HandlerThread.failStart = false;
        HandlerThread.quitCount = 0;
        HapticLink link = HapticLink.open(ctx, () -> 0);
        check(link != null, "HapticLink opened");
        LocalServerSocket srv = LocalServerSocket.lastCreated;
        LocalSocket bound = LocalSocket.lastCreated;
        check(srv.inAccept.await(2, TimeUnit.SECONDS), "entered accept()");
        link.close();
        check(srv.closedLatch.await(2, TimeUnit.SECONDS), "server closed");
        check(bound.closedLatch.await(2, TimeUnit.SECONDS), "bound closed");
        check(srv.closeCount == 1 && bound.closeCount == 1, "both sockets closed once");
        check(HandlerThread.quitCount == 1, "haptic-sync HandlerThread quit once");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    if stripped.startswith(f"public enum {cls}"):
        out = root / Path(*parts[:-1]) / f"{cls}.java"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(f"package {pkg};\n{stripped}\n", encoding="utf-8")
        return
    header = f"public class {cls}"
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class HapticLinkLifecycleTest(unittest.TestCase):
    def test_startup_cleanup_and_close(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/HapticLinkLifecycleTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.extend(str(PANEL / name) for name in PURE_SOURCES)
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.HapticLinkLifecycleTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
