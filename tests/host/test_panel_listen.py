# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the duration and samples written by the host's panel listen command."""
import io
import socket
import struct
import sys
import tempfile
import unittest
import wave
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import Mock, call, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import panel


class PanelListenTest(unittest.TestCase):
    def capture(self, samples, bits=16):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "clip.wav"
            client, source = socket.socketpair()
            with client, source:
                source.sendall(struct.pack("<4I", panel.AUDIO, 1000, 1, bits) + samples)
                source.shutdown(socket.SHUT_WR)
                output = io.StringIO()
                with patch.object(panel.socket, "create_connection", return_value=client), \
                        patch.object(panel.time, "monotonic", return_value=100), redirect_stdout(output):
                    panel.main(["listen", str(path), "0.02"])
                self.assertEqual(client.fileno(), -1)
            with wave.open(str(path), "rb") as clip:
                self.assertEqual(clip.getsampwidth(), 2)
                self.assertEqual(clip.getnframes(), 20)
                return clip.readframes(20), output.getvalue()

    def test_header_fragments_share_one_timeout(self):
        client = Mock(spec=socket.socket)
        with patch.object(panel.socket, "create_connection", return_value=client), \
                patch.object(panel.time, "monotonic", return_value=100) as clock, \
                patch.object(wave, "open") as output:
            def recv(size):
                if size == 16:
                    clock.return_value += 2
                    return b"ID"
                raise socket.timeout

            client.recv.side_effect = recv
            with self.assertRaisesRegex(SystemExit, "timed out waiting for the audio format"):
                panel.main(["listen", "out.wav", "0.02"])
            self.assertEqual(client.settimeout.call_args_list, [call(5), call(3)])
            client.close.assert_called_once()
            output.assert_not_called()

    def test_header_returned_at_deadline_is_too_late(self):
        client = Mock(spec=socket.socket)
        client.recv.return_value = struct.pack("<4I", panel.AUDIO, 1000, 1, 16)
        with patch.object(panel.time, "monotonic", side_effect=[100, 100, 105]):
            with self.assertRaisesRegex(SystemExit, "timed out waiting for the audio format"):
                panel._listen(client, "out.wav", 0.02)

    def test_header_wait_does_not_shorten_capture(self):
        header = struct.pack("<4I", panel.AUDIO, 1000, 1, 16)
        client = Mock(spec=socket.socket)
        with patch.object(panel.socket, "create_connection", return_value=client), \
                patch.object(panel.time, "monotonic", return_value=100) as clock, \
                patch.object(wave, "open") as output, redirect_stdout(io.StringIO()):
            def recv(size):
                if size == 16:
                    clock.return_value += 1
                    return header
                return b"\x01\x02" * 20

            client.recv.side_effect = recv
            panel.main(["listen", "out.wav", "0.02"])
            output.return_value.__enter__.return_value.writeframes.assert_called_once_with(b"\x01\x02" * 20)

    def test_final_chunk_straddles_end(self):
        samples = bytes(range(60))
        pcm, report = self.capture(samples)
        self.assertEqual(pcm, samples[:40])
        self.assertIn("0.02 s of sound", report)

    def test_short_capture_pads_with_silence(self):
        samples = bytes(range(20))
        pcm, report = self.capture(samples)
        self.assertEqual(pcm, samples + bytes(20))
        self.assertIn("0.01 s of sound", report)

    def test_float32_written_as_pcm16(self):
        values = [0.0, 0.5, -0.5, 1.0, -1.0, 2.0, -2.0, float("nan"), float("inf"), float("-inf")]
        samples = struct.pack(f"<{len(values)}f", *values)
        pcm, report = self.capture(samples, bits=32)
        expected = [0, 16384, -16384, 32767, -32768, 32767, -32768, 0, 0, 0] + [0] * 10
        self.assertEqual(list(struct.unpack("<20h", pcm)), expected)
        self.assertIn("Float32 input, PCM16 WAV", report)
        self.assertIn("0.01 s of sound", report)

    def test_audio_received_after_deadline_is_excluded(self):
        rate, channels, bits = 48000, 2, 16
        before = struct.pack("<hh", 100, -100) * 240
        after = struct.pack("<hh", 200, -200) * 240
        arrivals = iter([
            (0.0, struct.pack("<4I", panel.AUDIO, rate, channels, bits)),
            (0.03125, before),
            (0.078125, after),  # recv returned after the capture deadline
        ])
        now = 0.0

        def recv(_size):
            nonlocal now
            now, data = next(arrivals)
            return data

        def clock():
            return now

        client = Mock(spec=socket.socket)
        client.recv.side_effect = recv
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "clip.wav"
            with patch.object(panel.socket, "create_connection", return_value=client), \
                    patch.object(panel.time, "monotonic", clock), redirect_stdout(io.StringIO()):
                panel.main(["listen", str(path), "0.0625"])
            with wave.open(str(path), "rb") as clip:
                self.assertEqual(clip.getnframes(), 3000)
                self.assertEqual(clip.readframes(1500), bytes(1500 * 4))
                self.assertEqual(clip.readframes(240), before)
                self.assertEqual(clip.readframes(1260), bytes(1260 * 4))
        client.settimeout.assert_called_with(0.03125)
