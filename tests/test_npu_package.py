# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ELF32 gABI program-header vectors (EM_HEXAGON=164, PT_LOAD=1, PF_X=1)."""
import platform
import struct
import tempfile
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

    def test_worker_slice_cleanup(self):
        profile = Path(__file__).resolve().parents[1] / "tools/tablet/OPDNativeNPU/ane/service-profile.sh"
        with tempfile.TemporaryDirectory() as td:
            owned = Path(td) / "slices/opd-ane.ABC123"
            owned.mkdir(parents=True)
            source = Path(td) / "original.weights"
            source.write_bytes(b"keep")
            (owned / "file.weights").symlink_to(source)
            (owned / "sub.espresso.net").write_bytes(b"partial")
            subprocess.run(["bash", "-ec", 'source "$1"; remove_slices "$2"', "test", profile, td], check=True)
            self.assertFalse(owned.parent.exists())
            self.assertEqual(source.read_bytes(), b"keep")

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

    @unittest.skipUnless(sys.platform == "darwin" and platform.machine() == "arm64", "Apple Silicon simulator")
    def test_plan_replay(self):
        root = Path(__file__).resolve().parents[1]
        dsp = root / "tools/tablet/OPDNativeNPU/dsp"
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            subprocess.run(["bash", dsp / "build-host.sh", tmp], check=True)
            replay = [sys.executable, dsp / "profile-plans.py", tmp / "libopd_npu_host.dylib", tmp, tmp]
            # ReLU([-2, 3]), with an unused scratch slot before the real output.
            hdr = struct.pack("<8I", 0x58314752, 1, 2, 1, 0, 0, 0, 0)
            tensors = b"".join(struct.pack("<HH7I", 0, 0, i, 0, 4, 1, 1, 1, 2) for i in (1, 3))
            op = struct.pack("<10H12I", 6, 0, 1, 1, 0, 0, 0, 0, 1, 0, *([0] * 12))
            for name in ("gold", "missing"):
                (tmp / (name + ".plan")).write_bytes(hdr + tensors + op)
                (tmp / (name + ".spans")).write_text("1 0 4\n8 128 128\n2 256 4\n")
                (tmp / (name + ".1.bin")).write_bytes(struct.pack("<ee", -2, 3))
            gold = tmp / "gold.3.ref"
            gold.write_bytes(b"keep")
            result = subprocess.run(replay, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("unavailable", result.stdout)
            self.assertEqual(gold.read_bytes(), b"keep")
            self.assertEqual((tmp / "missing.3.ref").read_bytes(), struct.pack("<ee", 0, 3))
            self.assertFalse((tmp / "missing.2.ref").exists())
            # Check the tablet loader retains the same visible output number,
            # remaps it to argument 2 and drops only the unused scratch span.
            loader = tmp / "loader"
            subprocess.run(["xcrun", "clang++", "-std=c++17", "-I", root / "board/opd2515/package",
                            "-I", dsp, "-x", "c++", "-", "-o", loader], input="""
#include "plan_bench.h"
#include <cassert>
int main(int, char **argv) {
    opd_plans::Plan plan;
    std::vector<uint8_t> arena(opd_plans::region + 384);
    assert(plan.load(argv[1], arena.data(), false));
    assert(plan.outputs.size() == 1 && plan.outputs.front().span == 3);
    assert(plan.tensors[1].ext_idx == 2 && !plan.scratch);
}
""", text=True, check=True)
            subprocess.run([loader, tmp / "missing"], check=True)
            for i, (scale, nearest, align, hint) in enumerate([
                    (2, 0, 0, 0), (2, 1, 0, 0), (3, 0, 0, 0xc002), (2, 0, 1, 0xc003)]):
                name = f"resize{i}"
                size = 4 * scale * scale
                output = struct.pack("<HH7I", 0, 0, 2, 0, size, 1, 1, scale, 2 * scale)
                resize = struct.pack("<10H12I", 10, 0, 0, 1, 0, 0, 0, 0, 1, hint,
                                     nearest, 1, 1, 1, 2, scale, 2 * scale, align, 0, 0, 0, 0)
                (tmp / (name + ".plan")).write_bytes(hdr + tensors[:32] + output + resize)
                (tmp / (name + ".spans")).write_text(f"1 0 4\n2 128 {size}\n")
                (tmp / (name + ".1.bin")).write_bytes(struct.pack("<ee", -2, 3))
            result = subprocess.run(replay, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertRegex(result.stdout, r"TOTAL resize +ops=4 .*estimate unavailable")
            measured = [line.split() for line in result.stdout.splitlines() if line.split()[:2] == ["0", "resize"]]
            self.assertEqual(len(measured), 4)
            self.assertEqual(sum(row[-1] == "unavailable" for row in measured), 3)
            (tmp / "invalid.plan").write_bytes(hdr + tensors + bytes(len(op)))
            (tmp / "invalid.spans").write_bytes((tmp / "gold.spans").read_bytes())
            (tmp / "invalid.1.bin").write_bytes((tmp / "gold.1.bin").read_bytes())
            self.assertNotEqual(subprocess.run(replay, capture_output=True).returncode, 0)
            self.assertFalse((tmp / "invalid.3.ref").exists())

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
