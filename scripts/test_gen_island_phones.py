# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/gen_island_phones.py."""

import importlib.util
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parent.parent / "tools" / "gen_island_phones.py"
spec = importlib.util.spec_from_file_location("gen_island_phones", SCRIPT)
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)


def write_device_type(root: Path, name: str, *, island: bool, min_ios: str,
                      width_px: int, height_px: int, scale: int,
                      subtype: int, corner: int, wrapped: bool = False):
    res = root / f"{name}.simdevicetype" / "Contents" / "Resources"
    res.mkdir(parents=True, exist_ok=True)
    caps = {
        "DeviceSupportsDynamicIsland": island,
        "ArtworkTraits": {"ArtworkDeviceSubType": subtype},
        "DeviceCornerRadius": corner,
        "ScreenDimensionsCapability": {
            "main-screen-width": width_px,
            "main-screen-height": height_px,
            "main-screen-scale": scale,
        },
    }
    if wrapped:
        caps = {"capabilities": caps}
    (res / "capabilities.plist").write_bytes(plistlib.dumps(caps))
    (res / "profile.plist").write_bytes(plistlib.dumps({"minRuntimeVersion": min_ios}))


class GenIslandPhonesTest(unittest.TestCase):
    def test_version_parses_numeric_tuples(self):
        self.assertEqual(gen.version("27.2.1"), (27, 2, 1))
        self.assertGreater(gen.version("27.10"), gen.version("27.2"))
        self.assertLess(gen.version("18.0"), gen.version("27.0"))

    def test_islands_filters_dedupes_and_converts_points(self):
        with tempfile.TemporaryDirectory() as tmp:
            types = Path(tmp)
            # Eligible models sharing one screen should deduplicate under one key.
            write_device_type(types, "Phone Alpha", island=True, min_ios="16.0",
                              width_px=1179, height_px=2556, scale=3, subtype=2556, corner=55)
            write_device_type(types, "Phone Beta", island=True, min_ios="17.0",
                              width_px=1179, height_px=2556, scale=3, subtype=2556, corner=55,
                              wrapped=True)
            # Eligible distinct screen.
            write_device_type(types, "Phone Max", island=True, min_ios="17.0",
                              width_px=1290, height_px=2796, scale=3, subtype=2796, corner=55)
            # Excluded: no Dynamic Island.
            write_device_type(types, "Phone Notch", island=False, min_ios="15.0",
                              width_px=1170, height_px=2532, scale=3, subtype=2532, corner=47)
            # Excluded: newer than requested iOS version.
            write_device_type(types, "Phone Future", island=True, min_ios="28.0",
                              width_px=1206, height_px=2622, scale=3, subtype=2622, corner=62)
            # Excluded: missing capabilities.plist.
            (types / "Incomplete.simdevicetype" / "Contents" / "Resources").mkdir(parents=True)

            got = gen.islands(types, (27, 2, 1))
            self.assertEqual(got, {
                (393, 852, 2556, 55): ["Phone Alpha", "Phone Beta"],
                (430, 932, 2796, 55): ["Phone Max"],
            })

    def test_cli_rejects_wrong_arg_count(self):
        proc = subprocess.run([sys.executable, str(SCRIPT)], capture_output=True, text=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("usage:", proc.stderr)

    def test_cli_exits_nonzero_when_no_matching_devices(self):
        with tempfile.TemporaryDirectory() as tmp:
            types = Path(tmp)
            write_device_type(types, "Old Phone", island=False, min_ios="15.0",
                              width_px=1170, height_px=2532, scale=3, subtype=2532, corner=47)
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "18.0", str(types)],
                capture_output=True, text=True,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("no iPhone with a Dynamic Island", proc.stderr)

    def test_committed_island_phones_header_is_well_formed(self):
        inc = SCRIPT.parent.parent / "kernel" / "gen" / "island_phones.inc"
        text = inc.read_text(encoding="utf-8")
        self.assertIn("#pragma once", text)
        self.assertIn("namespace idroid::gen", text)
        self.assertIn("kIslandPhones[", text)
        self.assertIn("struct IslandPhone {", text)


if __name__ == "__main__":
    unittest.main()
