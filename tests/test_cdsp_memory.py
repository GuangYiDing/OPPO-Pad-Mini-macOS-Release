# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the board no-map ranges without modifying the ADT."""
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tests"))
from npu_payload import verify_reservations, route, REGIONS
from pack_bootimg import clone_or_copy


class CdspMemoryTest(unittest.TestCase):
    def test_outside_kept(self):
        payload = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())["payload"]
        self.assertNotIn("opd-npu=1", payload["kernel_args"])
        self.assertNotIn("opd-ane=1", payload["kernel_args"])
        self.assertGreater(payload["adt"]["owned_memory_outside_ranges"], 0)
        kept = [tuple(int(v, 0) for v in item.split(":"))
                for item in payload["adt"]["owned_memory_outside_reserved"]]
        self.assertIn((0x9D000000, 0x02080000), kept)

        def prop(ranges):
            return struct.pack("<32sI", b"darwinboot-memory-outside-kept", len(ranges) * 16) + b"".join(
                struct.pack("<QQ", *r) for r in ranges)

        original = prop(kept)
        verify_reservations(original + b"tail")
        # Android 16.0.8.310 no-map ranges and the 17.0.0.104 vendor_boot layout agree.
        from test_firmware_memory import FIRMWARE
        stock = [FIRMWARE[name] for name in ("cdsp_region", "q6_cdsp_dtb_region")]
        self.assertEqual(tuple((a, b - a) for a, b in stock), REGIONS)
        verify_reservations(prop([(0x9D700000, 0x01900000), (0x9F000000, 0x80000)]))
        for unsafe in [original[:-1], original * 2, prop([(0x9D000000, 0x0207FFFF)]),
                       prop([(0x9D700001, 0x01980000)]), prop([(0x9D000000, (1 << 64) - 1)])]:
            with self.assertRaises(ValueError):
                verify_reservations(unsafe)

    def test_private_payload_cannot_replace_source(self):
        with tempfile.TemporaryDirectory() as tmp:
            original = Path(tmp) / "original"
            original.write_bytes(b"original payload")
            with self.assertRaises(ValueError):
                clone_or_copy(original, original)
            self.assertEqual(original.read_bytes(), b"original payload")

    def test_output_aliases(self):
        import pack_bootimg
        from unittest import mock
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "base"
            src.write_bytes(b"original")
            alias = Path(tmp) / "alias"
            alias.hardlink_to(src)
            patched = Path(tmp) / "patched"
            # Once the private copy exists, the filesystem may expose two
            # spellings of it (e.g. case-insensitive APFS). No write may start.
            with self.assertRaisesRegex(ValueError, "ramdisk"):
                pack_bootimg.pack_and_verify(Path(tmp) / "stub", src, alias, 0, 0, 0, 0, "")
            for output in (src, alias, patched):
                argv = ["pack", "--payload", str(src), "--output", str(output),
                        "--patched-payload", str(patched), "--npu",
                        "--unixnu-efi", "stub", "--darwinboot-efi", "stub"]
                with self.subTest(output=output), mock.patch.object(sys, "argv", argv), self.assertRaises(SystemExit):
                    pack_bootimg.main()
                self.assertEqual(src.read_bytes(), b"original")
                self.assertFalse(patched.exists())

    def test_boot_args(self):
        config = '[[entry]]\npath="Payloads/kernel.macho"\nargs = "opd-dog=1 agx-nmv2=/"\n'
        args = tomllib.loads(route(config))["entry"][0]["args"].split()
        self.assertCountEqual(args, ["opd-dog=1", "agx-nmv2=/", "opd-npu=1"])
        with_ane = tomllib.loads(route(config, ane=True))["entry"][0]["args"].split()
        self.assertCountEqual(with_ane, args + ["opd-ane=1"])
        # A control image must not inherit the experimental provider.
        reused = route(config, ane=True)
        self.assertEqual(tomllib.loads(route(reused))["entry"][0]["args"].split(), args)
        # NPU alone fits; ANE would cross the 1020-byte safe limit.
        long_config = config.replace("opd-dog=1 agx-nmv2=/", "a" * 1005)
        route(long_config)
        with self.assertRaises(ValueError):
            route(long_config, ane=True)
        for bad in [config * 2, config.replace("opd-dog=1", "a" * 1016)]:
            with self.assertRaises(ValueError):
                route(bad)


if __name__ == "__main__":
    unittest.main()
