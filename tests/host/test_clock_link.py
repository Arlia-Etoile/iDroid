# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify ClockLink synchronizes stop() with socket publication in link()."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.content.Context": "",
    "dev.idroid.panel.Device": """
        public enum Device {
            PHONE, WATCH;
            static java.io.File phoneHome, watchHome;
            java.io.File home(android.content.Context c) {
                return this == PHONE ? phoneHome : watchHome;
            }
        }
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public static volatile Runnable onConnect;
        public static final java.util.List<HostSocket> created =
                java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        public volatile int closeCount;
        public volatile int timeoutMs;
        public static HostSocket connect(java.io.File path) throws java.io.IOException {
            HostSocket s = new HostSocket();
            created.add(s);
            Runnable hook = onConnect;
            if (hook != null) {
                onConnect = null;
                hook.run();
            }
            return s;
        }
        public java.io.InputStream getInputStream() { return null; }
        public void setSoTimeout(int ms) { timeoutMs = ms; }
        public void close() throws java.io.IOException { ++closeCount; }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.content.Context;
import java.io.File;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

public class ClockLinkStopTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
        Device.phoneHome = new File(args[0], "phone");
        Device.watchHome = new File(args[0], "watch");
        Device.phoneHome.mkdirs();
        Device.watchHome.mkdirs();
        new File(Device.phoneHome, "clock.sock").createNewFile();
        new File(Device.watchHome, "clock.sock").createNewFile();

        // 1. stop() racing during HostSocket.connect() prevents sync() from running
        //    and closes both connected sockets via try-with-resources.
        HostSocket.created.clear();
        AtomicBoolean syncCalled = new AtomicBoolean();
        final ClockLink[] holder = new ClockLink[1];
        ClockLink link1 = new ClockLink(new Context(), "clock.sock") {
            @Override void sync(HostSocket p, HostSocket w) {
                syncCalled.set(true);
            }
        };
        holder[0] = link1;
        HostSocket.onConnect = () -> holder[0].stop();
        Thread t1 = new Thread(link1, "clock-link-1");
        t1.start();
        t1.join(3000);
        check(!t1.isAlive(), "clock-link-1 exited after stop()");
        check(!syncCalled.get(), "sync() must not run after stop() during connect");
        check(HostSocket.created.size() == 2, "expected 2 connected sockets, got " + HostSocket.created.size());
        for (HostSocket s : HostSocket.created) {
            check(s.closeCount >= 1, "connected socket must be closed");
        }

        // 2. stop() while sync() is active closes both live sockets immediately.
        HostSocket.created.clear();
        CountDownLatch inSync = new CountDownLatch(1);
        CountDownLatch releaseSync = new CountDownLatch(1);
        ClockLink link2 = new ClockLink(new Context(), "clock.sock") {
            @Override void sync(HostSocket p, HostSocket w) throws InterruptedException {
                inSync.countDown();
                releaseSync.await();
            }
        };
        Thread t2 = new Thread(link2, "clock-link-2");
        t2.start();
        check(inSync.await(2, TimeUnit.SECONDS), "link2 entered sync()");
        link2.stop();
        check(HostSocket.created.size() == 2, "expected 2 live sockets");
        for (HostSocket s : HostSocket.created) {
            check(s.closeCount == 1, "active socket closed once by stop(), got " + s.closeCount);
        }
        releaseSync.countDown();
        t2.join(3000);
        check(!t2.isAlive(), "clock-link-2 exited after stop()");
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


class ClockLinkStopTest(unittest.TestCase):
    def test_stop_synchronization(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/ClockLinkStopTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.append(str(PANEL / "ClockLink.java"))
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.ClockLinkStopTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
