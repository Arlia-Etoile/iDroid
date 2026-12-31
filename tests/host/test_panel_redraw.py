# SPDX-License-Identifier: GPL-3.0-or-later
"""Drive the panel's post-resize callbacks with no incoming CPU frames."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_panel_fallback_publication import block

ROOT = Path(__file__).resolve().parents[2]

JAVA = r"""
class Resize {
    final Object lock = new Object();
    final Object vision = null;
    void cancelVisionInput() { throw new AssertionError("no vision input in this fixture"); }
    boolean surfaceReady = true, surfaceCleared, trackpadDrawn, failed, watch, mac;
    boolean settleRetried;
    int surfaceWidth, surfaceHeight, settleFrames, splashStart;
    final int SETTLE_FRAMES;
    Object frame;
    interface SurfaceHolder {}
    SurfaceHolder externalHolder;
    final Runnable settle = this::settleSurface;
    Runnable pending;
    int draws, succeedsAt;

    Resize(int frames) { SETTLE_FRAMES = frames; }
    int getWidth() { return 2400; }
    int getHeight() { return 1080; }
    void layoutScreen(int w, int h) {}
    void removeCallbacks(Runnable r) { if (pending == r) pending = null; }
    void postOnAnimation(Runnable r) {
        if (pending != null) throw new AssertionError("duplicate callback");
        pending = r;
    }
    void draw() {
        // Only a successful, correctly sized final post clears an idle canvas.
        surfaceCleared = ++draws >= succeedsAt && settleFrames == 0;
    }

    __METHODS__

    void check(int firstSuccess, int expected, boolean destroy) {
        draws = 0;
        succeedsAt = firstSuccess;
        surfaceChanged(null, 0, 2400, 1080);
        if (destroy) surfaceReady = false;
        while (pending != null) {
            Runnable r = pending;
            pending = null;
            r.run();
            if (draws > expected) throw new AssertionError("excess draw");
        }
        if (draws != expected || surfaceCleared != (expected >= firstSuccess))
            throw new AssertionError("stale panel after " + draws + " draws");
    }
    public static void main(String[] args) {
        for (int frames : new int[]{1, 2}) {
            Resize panel = new Resize(frames);
            panel.check(1, frames + 1, false);                   // normal path unchanged
            panel.check(frames + 2, frames + 2, false);         // failed final post
            panel.check(frames + 2, frames + 2, false);         // rotate back
            panel.check(Integer.MAX_VALUE, frames + 2, false);  // bounded on permanent failure
            panel.check(Integer.MAX_VALUE, 1, true);            // surface gone
        }
    }
}
"""


class PanelRedrawTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_idle_panel_retries_a_failed_final_clear_once(self):
        src = (ROOT / "app/src/dev/idroid/panel/PanelView.java").read_text()
        methods = block(src, "public void surfaceChanged(") + "\n" + block(src, "private void settleSurface(")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "Resize.java"
            path.write_text(JAVA.replace("__METHODS__", methods))
            subprocess.run(["javac", "--release", "8", str(path)], check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "Resize"], check=True, timeout=10)
