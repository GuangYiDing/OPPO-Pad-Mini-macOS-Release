# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the OPD2515 RAM-boot-only NativeMetal route."""
import subprocess
import sys
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import nativemetal as nm

ENTRY = '[[entry]]\npath = "Payloads/kernel.macho"\n'


class NativeMetalTests(unittest.TestCase):
    def test_route_replaces_stale_selectors(self):
        # Opd2515AgxAccelerator.cpp: agx_nm_route + agx_nmv2; "/" matches all processes.
        cfg = ENTRY + 'args = "gpuprobe=1 agx-nmone=1 agx-nmv2=Finder autologin=1"\n'
        self.assertEqual(nm.route(cfg), ENTRY + 'args = "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/"\n')

    def test_board_arguments_fit_and_keep_their_order(self):
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
        args = " ".join(board["payload"]["kernel_args"])
        cfg = nm.route(ENTRY + f'args = "{args}"\n')
        self.assertEqual(tomllib.loads(cfg)["entry"][0]["args"], args + " agx-nmone=0 agx-nmv2=/")

    def test_ram_only(self):
        with self.assertRaises(ValueError):
            nm.route((ROOT / "board/opd2515/configs/unixnu.toml.template").read_text())
        with self.assertRaises(ValueError):
            nm.route('[boot]\n')

    def test_l18_byte_limit_includes_selectors(self):
        suffix = " agx-nmone=0 agx-nmv2=/"
        room = 1019 - len(suffix)
        self.assertIn(suffix, nm.route(ENTRY + 'args = "' + 'x' * room + '"'))
        with self.assertRaises(ValueError):
            nm.route(ENTRY + 'args = "' + 'x' * (room - 1) + 'é"')

    def test_reject_non_pack_modes(self):
        for mode in ("--build-only", "--audit-only"):
            result = subprocess.run(["bash", "scripts/build_and_audit.sh", mode,
                                     "--gpu-backend", "nativemetal"], cwd=ROOT,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("requires packing", result.stderr)
