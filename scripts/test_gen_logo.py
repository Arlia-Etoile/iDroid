# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/gen_logo.py."""

import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "tools" / "gen_logo.py"
spec = importlib.util.spec_from_file_location("gen_logo", SCRIPT)
gen_logo = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen_logo)


class GenLogoTest(unittest.TestCase):
    def test_logo_svg_is_valid_and_matches_committed_asset(self):
        svg = gen_logo.logo_svg()
        root = ET.fromstring(svg)
        self.assertTrue(root.tag.endswith("svg"))
        committed = (ROOT / "assets" / "idroid-logo.svg").read_text(encoding="utf-8")
        self.assertEqual(svg, committed)

    def test_boot_svg_is_valid_smil_and_matches_committed_asset(self):
        svg = gen_logo.boot_svg()
        root = ET.fromstring(svg)
        self.assertTrue(root.tag.endswith("svg"))
        self.assertNotIn("<script", svg.lower())
        self.assertIn("animate", svg)
        committed = (ROOT / "assets" / "idroid-boot.svg").read_text(encoding="utf-8")
        self.assertEqual(svg, committed)

    def test_main_generates_assets_matching_committed(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_root = Path(tmp)
            fake_script = tmp_root / "tools" / "gen_logo.py"
            fake_script.parent.mkdir(parents=True)
            (tmp_root / "app" / "res" / "drawable").mkdir(parents=True)
            with mock.patch.object(gen_logo, "__file__", str(fake_script)):
                gen_logo.main()
            for rel in (
                "assets/idroid-logo.svg",
                "assets/idroid-boot.svg",
                "app/res/drawable/ic_launcher_foreground.xml",
                "app/res/drawable/ic_launcher_monochrome.xml",
            ):
                generated = (tmp_root / rel).read_text(encoding="utf-8")
                ET.fromstring(generated)
                if rel.endswith("monochrome.xml"):
                    self.assertIn("evenOdd", generated)
                self.assertEqual(generated, (ROOT / rel).read_text(encoding="utf-8"), rel)

    def test_apple_path_returns_nonempty_closed_subpath(self):
        parts = gen_logo.apple()
        self.assertGreater(len(parts), 0)
        self.assertIn("M", parts[0])
        self.assertTrue(any("Z" in p or "z" in p for p in parts))


if __name__ == "__main__":
    unittest.main()
