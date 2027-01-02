# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify PackageDownload.reap waits out bounded shutdown across interrupts."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "dev.idroid.panel.Pin": """
        static String[] wrap(String... cmd) { return cmd; }
    """,
    "dev.idroid.panel.PackageBootstrap": """
        interface Archive { java.io.InputStream open() throws java.io.IOException; }
    """,
}

TEST_SRC = """// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.util.concurrent.TimeUnit;

public final class PackageDownloadReapTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static final class FakeProcess extends Process {
        volatile boolean alive = true;
        int destroyCalls;
        int destroyForciblyCalls;
        int waitCalls;
        boolean throwOnFirstWait;
        boolean exitOnDestroy;
        boolean exitOnForcibly;
        int exitsAfterWait = Integer.MAX_VALUE;

        @Override public OutputStream getOutputStream() { return new ByteArrayOutputStream(); }
        @Override public InputStream getInputStream() { return new ByteArrayInputStream(new byte[0]); }
        @Override public InputStream getErrorStream() { return new ByteArrayInputStream(new byte[0]); }
        @Override public int waitFor() { alive = false; return 0; }
        @Override public int exitValue() {
            if (alive) throw new IllegalThreadStateException("still alive");
            return 0;
        }
        @Override public boolean isAlive() { return alive; }
        @Override public void destroy() {
            destroyCalls++;
            if (exitOnDestroy) alive = false;
        }
        @Override public Process destroyForcibly() {
            destroyForciblyCalls++;
            if (exitOnForcibly) alive = false;
            return this;
        }
        @Override public boolean waitFor(long timeout, TimeUnit unit) throws InterruptedException {
            waitCalls++;
            if (Thread.interrupted()) throw new InterruptedException("pre-interrupted");
            if (throwOnFirstWait && waitCalls == 1) throw new InterruptedException("injected");
            if (waitCalls >= exitsAfterWait || !alive) {
                alive = false;
                return true;
            }
            return false;
        }
    }

    private static void invokeReap(Process p) throws Exception {
        Method m = PackageDownload.class.getDeclaredMethod("reap", Process.class);
        m.setAccessible(true);
        m.invoke(null, p);
    }

    private static void testPreInterruptedStillReapsAndRestoresFlag() throws Exception {
        FakeProcess p = new FakeProcess();
        p.exitsAfterWait = 2; // 1: graceful wait returns false, 2: forcible wait exits
        Thread.currentThread().interrupt();
        try {
            invokeReap(p);
            check(!p.alive, "expected process to be reaped despite pre-set interrupt");
            check(p.destroyCalls == 1, "expected destroy() once, got " + p.destroyCalls);
            check(p.destroyForciblyCalls == 1, "expected destroyForcibly() once, got " + p.destroyForciblyCalls);
            check(p.waitCalls == 2, "expected graceful and forcible waits, got " + p.waitCalls);
            check(Thread.currentThread().isInterrupted(), "expected interrupt flag restored");
        } finally {
            Thread.interrupted();
        }
    }

    private static void testInterruptDuringDestroyWaitsAfterForcibly() throws Exception {
        FakeProcess p = new FakeProcess();
        p.throwOnFirstWait = true;
        p.exitsAfterWait = 3; // 1: throws, 2: graceful wait times out, 3: forcible wait exits
        try {
            invokeReap(p);
            check(!p.alive, "expected process to be reaped after interrupt during graceful wait");
            check(p.destroyCalls == 1, "expected destroy() once, got " + p.destroyCalls);
            check(p.destroyForciblyCalls == 1, "expected destroyForcibly() once, got " + p.destroyForciblyCalls);
            check(p.waitCalls == 3, "expected wait after destroyForcibly(), got " + p.waitCalls);
            check(Thread.currentThread().isInterrupted(), "expected interrupt flag restored");
        } finally {
            Thread.interrupted();
        }
    }

    private static void testAlreadyExitedDoesNotTouchInterruptFlag() throws Exception {
        FakeProcess p = new FakeProcess();
        p.alive = false;
        invokeReap(p);
        check(p.destroyCalls == 0 && p.destroyForciblyCalls == 0 && p.waitCalls == 0,
                "already-exited process should not be touched");
        check(!Thread.currentThread().isInterrupted(), "interrupt flag should stay clear");
    }

    public static void main(String[] args) throws Exception {
        testPreInterruptedStillReapsAndRestoresFlag();
        testInterruptDuringDestroyWaitsAfterForcibly();
        testAlreadyExitedDoesNotTouchInterruptFlag();
        System.out.println("PackageDownloadReapTest: ok");
    }
}
"""


class PackageDownloadReapTest(unittest.TestCase):
    def test_reap_across_interrupts(self) -> None:
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("javac/java unavailable")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sources = []
            for fqn, body in STUBS.items():
                pkg, name = fqn.rsplit(".", 1)
                p = root / pkg.replace(".", "/") / f"{name}.java"
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(f"package {pkg};\nfinal class {name} {{\n{body}\n}}\n", encoding="utf-8")
                sources.append(str(p))
            test_file = root / "dev/idroid/panel/PackageDownloadReapTest.java"
            test_file.parent.mkdir(parents=True, exist_ok=True)
            test_file.write_text(TEST_SRC, encoding="utf-8")
            sources.append(str(test_file))
            sources.append(str(PANEL / "PackageDownload.java"))
            out = root / "out"
            out.mkdir()
            comp = subprocess.run(
                [javac, "--release", "8", "-d", str(out), *sources],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                [java, "-cp", str(out), "dev.idroid.panel.PackageDownloadReapTest"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
