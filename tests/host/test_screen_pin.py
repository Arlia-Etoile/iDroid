# SPDX-License-Identifier: GPL-3.0-or-later
"""Run MainActivity's screen pinning methods against an Android that refuses to pin."""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "app/src/dev/idroid/panel/MainActivity.java").read_text()


def method(signature: str) -> str:
    start = SOURCE.index(signature)
    depth = 0
    for i in range(SOURCE.index("{", start), len(SOURCE)):
        depth += {"{": 1, "}": -1}.get(SOURCE[i], 0)
        if depth == 0:
            return SOURCE[start:i + 1]
    raise AssertionError(signature)


HARNESS = """
public class Pin {
    static final int LOCK_TASK_MODE_NONE = 0;
    boolean resumed = true, pinAttemptedThisVisit;
    int asked, toasts;
    RuntimeException refusal;
    boolean hasWindowFocus() { return true; }
    boolean isFinishing() { return false; }
    boolean isInPictureInPictureMode() { return false; }
    boolean wantsScreenPin() { return true; }
    boolean isScreenPinned() { return false; }
    void unpinIfPinned() {}
    void startLockTask() { ++asked; if (refusal != null) throw refusal; }
    static void log(String text, Throwable e) {}
    void toast() { ++toasts; }
    METHODS
    static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); }
    public static void main(String[] args) {
        // The first is AOSP's (ActivityTaskManagerService), the second a Samsung phone's (#4624).
        RuntimeException[] refusals = {
            new IllegalArgumentException("Invalid task, not in foreground"),
            new IllegalArgumentException("startLockTaskMode: Can't lock due to auth"),
            new IllegalStateException(), new SecurityException(),
        };
        for (RuntimeException e : refusals) {
            Pin p = new Pin();
            p.refusal = e;
            p.maybePinScreen();
            check(p.asked == 1, "asked at focus");
            p.maybePinScreen();
            check(p.asked == 1, "asked once a visit");
            p.toggleScreenPin();
            check(p.asked == 2 && p.toasts == 1, "the button says it cannot");
        }
    }
}
"""


class ScreenPin(unittest.TestCase):
    def test_refusal_does_not_end_the_app(self) -> None:
        body = method("private void maybePinScreen()") + "\n" + method("void toggleScreenPin()")
        body = body.replace("android.util.Log.w(\"iDroid\", ", "log(")
        body, shown = re.subn(r"android\.widget\.Toast\.makeText\(.*?\)\.show\(\);", "toast();", body,
                              flags=re.S)
        self.assertEqual(shown, 1)
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "Pin.java"
            source.write_text(HARNESS.replace("METHODS", body))
            subprocess.run(["javac", "-d", folder, source], check=True)
            run = subprocess.run(["java", "-cp", folder, "Pin"], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
