# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ELF32 gABI program-header vectors (EM_HEXAGON=164, PT_LOAD=1, PF_X=1)."""
import struct
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from build_native_npu import check_elf


class NativeNpuPackageTest(unittest.TestCase):
    def setUp(self):
        self.elf = bytearray(128)
        struct.pack_into("<16sHHIIIIIHHH", self.elf, 0, b"\x7fELF\1\1\1", 3, 164, 1,
                         0, 52, 0, 0, 52, 32, 1)
        struct.pack_into("<8I", self.elf, 52, 1, 0, 0, 0, 128, 128, 5, 4096)

    def test_ane_build_ids(self):
        profile = Path(__file__).resolve().parents[1] / "tools/tablet/OPDNativeNPU/ane/service-profile.sh"
        for value, valid in [("55fb0749-clean", True), ("0e1617b5-6f2bf6cc", True),
                             ("unknown", False), ("55fb0749-dirty", False), ("55fb0749-clean extra", False)]:
            with self.subTest(value=value):
                result = subprocess.run(["bash", "-c", 'source "$1" && ane_build_id_valid "$2"',
                                         "check", str(profile), value])
                self.assertEqual(result.returncode, 0 if valid else 1)

    def test_wait_for_job_removal(self):
        profile = Path(__file__).resolve().parents[1] / "tools/tablet/OPDNativeNPU/ane/service-profile.sh"
        subprocess.run(["bash", "-c", """
            source "$1" || exit 1
            sleep() { :; }
            polls=0
            loaded() { (( ++polls < 3 )); }
            wait_unloaded example && [[ $polls == 3 ]] || exit 1
            loaded() { return 0; }
            if wait_unloaded example; then exit 1; fi
            if restore_ane_job example example; then exit 1; fi
            polls=0
            restored=0
            loaded() { (( restored || ++polls < 3 )); }
            launchctl() { [[ $1 == bootstrap ]] && restored=1; }
            restore_ane_job example example && [[ $restored == 1 ]]
        """, "check", str(profile)], check=True)

    def test_shell_and_module(self):
        check_elf(self.elf, shell=False)
        self.elf[16] = 2
        check_elf(self.elf, shell=True)
        with self.assertRaises(ValueError):
            check_elf(self.elf, shell=False)

    def test_reject_wrong_machine_truncation_and_non_code(self):
        for offset, value in [(4, 2), (18, 183), (44, 20), (52, 2), (68, 129), (72, 127), (76, 4)]:
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                data = self.elf.copy()
                data[offset] = value
                check_elf(data, shell=True)
        with self.assertRaises(ValueError):
            check_elf(self.elf[:-1], shell=True)


if __name__ == "__main__":
    unittest.main()
