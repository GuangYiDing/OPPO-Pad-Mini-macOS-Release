# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import prepare_android_picker_300 as picker


class AndroidPickerTests(unittest.TestCase):
    menu = (ROOT / "board/opd2515/configs/unixnu.toml.template").read_bytes()

    def test_verified_menu_delta(self):
        for nl in (b"\n", b"\r\n"):
            original = self.menu.replace(b"\n", nl)
            result = picker.render(original)
            self.assertEqual(len(result), len(original))
            lines = [(a, b) for a, b in zip(original.splitlines(), result.splitlines()) if a != b]
            self.assertEqual(lines, [(b'type = "action"', b'type = "efi"'),
                                     (b'action = "android"', b'path = "ABL_0300.EFI"')])
            with self.assertRaises(ValueError):
                picker.render(result)

    def test_ambiguous_or_incompatible(self):
        for change in (self.menu.replace(b'version = 1', b'version = true'),
                       self.menu.replace(b'version = 1', b'version = 1.0'),
                       self.menu.replace(b'id = "android"', b'id = "reset"'),
                       self.menu.replace(b'id = "android"', b'id = "other"'),
                       self.menu.replace(b'fallback = "macos-stable"', b'fallback = "android"'),
                       self.menu.replace(b'action = "android"', b'action = "reset"'),
                       self.menu + b'\n[[entry]]\nid = "other"\ntype = "action"\naction = "android"\n'):
            with self.assertRaises(ValueError):
                picker.render(change)

    def test_staging_never_replaces_inputs(self):
        with tempfile.TemporaryDirectory() as path:
            folder = Path(path)
            original, normal = folder / "unixnu.toml", folder / "ABL_normal.efi"
            original.write_bytes(self.menu)
            normal.write_bytes(b"invalid")
            with self.assertRaises(ValueError):
                picker.stage(original, normal, folder)
            self.assertEqual(len(list(folder.iterdir())), 2)
            with patch.object(picker, "NORMAL_SHA256", hashlib.sha256(b"invalid").hexdigest()):
                first = picker.stage(original, normal, folder)
                second = picker.stage(original, normal, folder)
            self.assertNotEqual(first, second)
            self.assertEqual(original.read_bytes(), self.menu)
            self.assertEqual((first / "ABL_0300.EFI").read_bytes(), b"invalid")
            self.assertIn(b'path = "ABL_0300.EFI"', (first / "unixnu.toml").read_bytes())


if __name__ == "__main__":
    unittest.main()
