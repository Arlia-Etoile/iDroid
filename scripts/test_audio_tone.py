# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the WAV check in test-audio.sh without booting a device."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import wave


class ToneTest(unittest.TestCase):
    def check_tone(self, samples):
        script = Path(__file__).with_name("test-audio.sh").read_text(encoding="utf-8")
        check = script.split("""python3 - "$T/tone.wav" <<'EOF'""", 1)[1].split("\nEOF", 1)[0]
        with tempfile.TemporaryDirectory() as tmp:
            path = str(Path(tmp) / "tone.wav")
            with wave.open(path, "wb") as wav:
                wav.setparams((1, 2, 8800, 0, "NONE", "not compressed"))
                wav.writeframes(struct.pack(f"<{len(samples)}h", *samples))
            return subprocess.run([sys.executable, "-", path], input=check, text=True,
                                  capture_output=True, timeout=10)

    def test_too_few_rising_crossings(self):
        for samples in ([500] * 20, [-500] * 10 + [500] * 10):
            with self.subTest(samples=samples):
                result = self.check_tone(samples)
                self.assertEqual(result.returncode, 1)
                self.assertEqual(result.stderr.strip(), "FAILED  tone: too few rising zero crossings")

    def test_silence(self):
        result = self.check_tone([0] * 20)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr.strip(), "FAILED  tone: silence")

    def test_four_seconds_at_440_hz(self):
        result = self.check_tone(([-500] * 10 + [500] * 10) * (440 * 4))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("440.0 Hz, 0 breaks", result.stdout)
