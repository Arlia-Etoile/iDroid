# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify ClockLink.readFully enforces one shared monotonic deadline across short reads."""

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
            public java.io.File home(android.content.Context c) { return new java.io.File("."); }
        }
    """,
    "dev.idroid.panel.HostSocket": """
        implements java.io.Closeable
        public static HostSocket connect(java.io.File path) throws java.io.IOException {
            throw new java.io.IOException("stub");
        }
        public java.io.InputStream getInputStream() { return null; }
        public void setSoTimeout(int ms) {}
        public void close() throws java.io.IOException {}
    """,
}

DRIVER = """package dev.idroid.panel;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.net.SocketTimeoutException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public class ClockReadDeadlineTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static final class DripStream extends InputStream {
        final byte[] data;
        final int maxChunk;
        final long stepNs;
        final long[] clock;
        int pos;
        int reads;

        DripStream(byte[] data, int maxChunk, long stepNs, long[] clock) {
            this.data = data;
            this.maxChunk = maxChunk;
            this.stepNs = stepNs;
            this.clock = clock;
        }

        @Override public int read() { return -1; }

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

    public static void main(String[] args) throws Exception {
        // 1. Complete read succeeds and shrinks timeout per chunk.
        long[] clock = {0L};
        List<Integer> timeouts = new ArrayList<>();
        byte[] dst = new byte[12];
        byte[] src = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
        ClockLink.readFully(new DripStream(src, 4, 50_000_000L, clock),
                dst, 0, dst.length, timeouts::add, () -> clock[0], 3000);
        check(Arrays.equals(dst, src), "payload mismatch");
        check(Arrays.asList(3000, 2950, 2900).equals(timeouts), "unexpected timeouts=" + timeouts);

        // 2. Slow-drip reply exceeding shared 3000 ms budget fails even though each read is 200 ms.
        clock[0] = 0L;
        timeouts.clear();
        byte[] big = new byte[1552];  // NativeAlarms reply size
        DripStream slow = new DripStream(big, 16, 200_000_000L, clock);
        try {
            ClockLink.readFully(slow, big, 0, big.length, timeouts::add, () -> clock[0], 3000);
            throw new AssertionError("expected SocketTimeoutException");
        } catch (SocketTimeoutException expected) {
            check(slow.reads == 15, "expected timeout after 15x200ms reads, got " + slow.reads);
            check(timeouts.get(timeouts.size() - 1) == 200,
                    "expected final timeout 200ms, got " + timeouts);
        }

        // 3. Successful final read completing at/past deadline still throws SocketTimeoutException.
        clock[0] = 0L;
        byte[] one = new byte[4];
        try {
            ClockLink.readFully(new DripStream(one, 4, 3_000_000_000L, clock),
                    one, 0, one.length, ms -> {}, () -> clock[0], 3000);
            throw new AssertionError("expected SocketTimeoutException on late final read");
        } catch (SocketTimeoutException expected) {
        }

        // 4. Empty read fails instead of spinning; truncated stream throws EOFException.
        InputStream empty = new InputStream() {
            @Override public int read() { return 0; }
            @Override public int read(byte[] b, int off, int len) { return 0; }
        };
        try {
            ClockLink.readFully(empty, one, 0, one.length, ms -> {}, () -> 0L, 3000);
            throw new AssertionError("expected IOException on empty read");
        } catch (IOException expected) {
            check(expected.getMessage().contains("Empty"), "unexpected message: " + expected);
        }
        try {
            ClockLink.readFully(new DripStream(new byte[]{1, 2}, 2, 0L, clock),
                    one, 0, one.length, ms -> {}, () -> 0L, 3000);
            throw new AssertionError("expected EOFException");
        } catch (EOFException expected) {
        }

        // 5. Monotonic clock wraparound across Long.MAX_VALUE -> Long.MIN_VALUE.
        long start = Long.MAX_VALUE - 500_000_000L;
        long deadline = ClockLink.deadlineAfter(start, 3000);
        check(deadline < 0L, "deadline must wrap past Long.MAX_VALUE");
        long[] wrapClock = {start};
        timeouts.clear();
        ClockLink.readFully(new DripStream(new byte[]{1, 2, 3, 4}, 2, 1_000_000_000L, wrapClock),
                one, 0, one.length, timeouts::add, () -> wrapClock[0], 3000);
        check(wrapClock[0] < 0L, "clock must wrap into negative range");
        check(Arrays.asList(3000, 2000).equals(timeouts), "unexpected wrapped timeouts=" + timeouts);

        System.out.println("ClockReadDeadlineTest: ok");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> Path:
    pkg, name = fqcn.rsplit(".", 1)
    path = root / pkg.replace(".", "/") / f"{name}.java"
    path.parent.mkdir(parents=True, exist_ok=True)
    if body.lstrip().startswith("public enum "):
        path.write_text(f"package {pkg};\n{body}\n", encoding="utf-8")
        return path
    header = f"public class {name}"
    if body.lstrip().startswith("implements "):
        first, rest = body.lstrip().split("\n", 1)
        header = f"{header} {first.strip()}"
        body = rest
    path.write_text(f"package {pkg};\n{header} {{\n{body}\n}}\n", encoding="utf-8")
    return path


class ClockReadDeadlineTests(unittest.TestCase):
    def test_shared_monotonic_deadline(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            stub_dir = root / "stubs"
            out_dir = root / "classes"
            out_dir.mkdir()
            sources = [write_stub(stub_dir, k, v) for k, v in STUBS.items()]
            driver = root / "ClockReadDeadlineTest.java"
            driver.write_text(DRIVER, encoding="utf-8")
            sources.extend([PANEL / "ClockLink.java", driver])
            comp = subprocess.run(
                [
                    "javac", "--release", "8", "-Xlint:all", "-Xlint:-options",
                    "-d", str(out_dir), *[str(s) for s in sources],
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stderr + comp.stdout)
            run = subprocess.run(
                ["java", "-cp", str(out_dir), "dev.idroid.panel.ClockReadDeadlineTest"],
                capture_output=True, text=True,
            )
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout)
            self.assertIn("ClockReadDeadlineTest: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
