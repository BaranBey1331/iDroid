# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/gen_logo.py."""

import importlib.util
from pathlib import Path
import unittest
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

    def test_launcher_drawables_are_valid_xml_and_match_committed(self):
        fg = gen_logo.drawable("in its colours", [
            gen_logo.stroke(gen_logo.GREEN, gen_logo.ANTENNAE),
            gen_logo.fill(gen_logo.GREEN, gen_logo.HEAD),
            gen_logo.fill(gen_logo.WHITE, gen_logo.EYES),
            gen_logo.fill(gen_logo.GREEN, gen_logo.BODY),
            gen_logo.fill(gen_logo.GREEN, gen_logo.ARMS),
            gen_logo.on_belly([
                gen_logo.fill(gen_logo.WHITE, gen_logo.apple()),
                gen_logo.fill(gen_logo.WHITE, gen_logo.STALK),
                gen_logo.fill(gen_logo.WHITE, gen_logo.LEAF),
            ]),
        ])
        mono = gen_logo.drawable("in one colour", [
            gen_logo.stroke(gen_logo.WHITE, gen_logo.ANTENNAE),
            gen_logo.fill(gen_logo.WHITE, gen_logo.HEAD + gen_logo.EYES, True),
            gen_logo.fill(gen_logo.WHITE, gen_logo.ARMS),
            gen_logo.fill(
                gen_logo.WHITE,
                gen_logo.BODY + gen_logo.placed(gen_logo.apple()) +
                gen_logo.placed(gen_logo.STALK) + gen_logo.placed(gen_logo.LEAF),
                True,
            ),
        ])
        ET.fromstring(fg)
        ET.fromstring(mono)
        self.assertIn("evenOdd", mono)
        self.assertEqual(
            fg, (ROOT / "app/res/drawable/ic_launcher_foreground.xml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            mono, (ROOT / "app/res/drawable/ic_launcher_monochrome.xml").read_text(encoding="utf-8")
        )

    def test_apple_path_returns_nonempty_closed_subpath(self):
        parts = gen_logo.apple()
        self.assertGreater(len(parts), 0)
        self.assertIn("M", parts[0])
        self.assertTrue(any("Z" in p or "z" in p for p in parts))


if __name__ == "__main__":
    unittest.main()
