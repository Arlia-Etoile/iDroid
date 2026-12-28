# SPDX-License-Identifier: GPL-3.0-or-later
"""Race a reconnect against a ring/silent change without an Android socket."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_panel_fallback_publication import block

ROOT = Path(__file__).resolve().parents[2]

JAVA = r"""
import java.nio.ByteBuffer;

class Ringer {
    boolean running = true;
    Object socket;
    boolean ringer = true, ringerSet;
    static final int KEY = 0x594B4449;
    ByteBuffer wire = ByteBuffer.allocate(40);
    ByteBuffer packet(int magic) { return wire.putInt(magic); }

    __METHODS__

    void check(boolean old) throws Exception {
        ringer(old);
        if (wire.position() != 0) throw new AssertionError("sent before connect");
        socket = new Object();
        Thread reconnect = new Thread(this::sendRinger);
        synchronized (this) {
            reconnect.start();
            // The UI thread owns the outgoing queue. Wait for the reader to
            // contend for it before queuing the new switch position.
            long start = System.nanoTime();
            while (reconnect.getState() != Thread.State.BLOCKED) {
                if (System.nanoTime() - start > 2_000_000_000L) throw new AssertionError("no contention");
                Thread.yield();
            }
            ringer(!old);
            ringer(!old);  // sticky broadcast
        }
        reconnect.join(2000);
        if (reconnect.isAlive() || wire.position() != 40) throw new AssertionError("packet count");
        wire.flip();
        while (wire.hasRemaining()) {
            if (wire.getInt() != KEY || wire.getInt() != 0x0B || wire.getInt() != 0x2E
                    || wire.getInt() != (old ? 0 : 1) || wire.getInt() != 0)
                throw new AssertionError("reconnect undid the new switch position");
        }
    }
    public static void main(String[] args) throws Exception {
        new Ringer().check(false);
        new Ringer().check(true);
    }
}
"""


class PanelRingerTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_reconnect_does_not_undo_change(self):
        src = (ROOT / "app/src/dev/idroid/panel/PanelLink.java").read_text()
        # Include the full declarations, including the actual locking modifiers.
        methods = []
        for name in ("ringer", "sendRinger", "hidKey"):
            start = src.rindex("\n", 0, src.index("void " + name + "("))
            methods.append(block(src, src[start:src.index("{", start)]))
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "Ringer.java"
            path.write_text(JAVA.replace("__METHODS__", "\n".join(methods)))
            subprocess.run(["javac", "--release", "8", str(path)], check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "Ringer"], check=True, timeout=10)
