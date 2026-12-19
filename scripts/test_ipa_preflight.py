# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of scripts/ipa-preflight.py's Mach-O fat32/fat64 parsing."""

import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent / "ipa-preflight.py"


def macho_arm64():
    # mach_header_64, ncmds=0, sizeofcmds=0
    return struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 2, 0, 0, 0, 0)


def fat(magic, thin, fat64):
    align = 0x1000
    if fat64:
        header = struct.pack(">II", magic, 1) + struct.pack(">IIQQII", 0x0100000C, 0, align, len(thin), 12, 0)
    else:
        header = struct.pack(">II", magic, 1) + struct.pack(">5I", 0x0100000C, 0, align, len(thin), 12)
    return header + b"\0" * (align - len(header)) + thin


class Preflight(unittest.TestCase):
    def check_ipa(self, executable):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "app.ipa"
            info = {
                "CFBundleIdentifier": "com.example.test",
                "CFBundleExecutable": "Test",
                "CFBundleShortVersionString": "1.0",
                "MinimumOSVersion": "15.0",
            }
            with zipfile.ZipFile(path, "w") as z:
                z.writestr("Payload/Test.app/Info.plist", plistlib.dumps(info))
                z.writestr("Payload/Test.app/Test", executable)
            return subprocess.run([sys.executable, str(SCRIPT), str(path)],
                                  capture_output=True, text=True)

    def test_thin_arm64(self):
        r = self.check_ipa(macho_arm64())
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_fat32_arm64(self):
        r = self.check_ipa(fat(0xCAFEBABE, macho_arm64(), False))
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_fat64_arm64(self):
        r = self.check_ipa(fat(0xCAFEBABF, macho_arm64(), True))
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    unittest.main()
