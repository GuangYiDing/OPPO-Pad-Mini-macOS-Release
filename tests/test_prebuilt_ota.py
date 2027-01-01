#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-only Gate C tests for compliant unlinked prebuilt OTA packaging, auditing, and linking."""
from __future__ import annotations

import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import build_ota_manifest as bom
import ota_local_build as olb
import prebuilt_release as prb


def _make_ar_archive(members: list[tuple[str, bytes]]) -> bytes:
    """Build a standard BSD ar archive (`!<arch>\\n`), using `#1/<len>` for names > 16 chars."""
    out = bytearray(b"!<arch>\n")
    for name, payload in members:
        name_bytes = name.encode("utf-8")
        if len(name_bytes) > 16 or " " in name:
            pad_len = (len(name_bytes) + 3) & ~3
            padded_name = name_bytes.ljust(pad_len, b"\0")
            field_name = f"#1/{pad_len}"
            body = padded_name + payload
        else:
            field_name = name
            body = payload
        hdr = (
            f"{field_name:<16}"
            f"{'0':<12}"
            f"{'0':<6}"
            f"{'0':<6}"
            f"{'100644':<8}"
            f"{len(body):<10}"
            "`\n"
        ).encode("ascii")
        assert len(hdr) == 60
        out.extend(hdr)
        out.extend(body)
        if len(body) & 1:
            out.append(0x0A)
    return bytes(out)


class PrebuiltComplianceTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self._git("init", "-q")
        self._git("config", "user.name", "Synthetic")
        self._git("config", "user.email", "test@example.invalid")
        self._write("LICENSE", "BSD-2-Clause-Patent\n")
        self._write("NOTICE", "OPD2515 Notice\n")
        self._write("THIRD_PARTY_NOTICES.md", "Third party\n")
        self._write("scripts/setup_build.sh", 'UNIXNU_COMMIT="deabd0d"\n')
        self._write("board/opd2515/board.toml", "schema_version = 2\n")
        self._write("board/opd2515/dts/opd2515.dts", "/dts-v1/;\n")
        self._write("board/opd2515/patches/xnu/0001-test.patch", "--- a\n+++ b\n")
        self._write("board/opd2515/package/Opd2515Stage6.cpp", "// clean driver\n")
        self._write("board/opd2515/scripts/build-opd2515-drivers.py", "# driver builder\n")
        self._write("releases/efi/LICENSE", "EFI license\n")
        self._write("releases/efi/unixnu.toml.template", 'version = 1\n[ui]\ntheme = "picker"\n')
        (self.repo / "releases/efi/UniXNU.efi").write_bytes(b"MZ" + b"\x00" * 64)
        (self.repo / "releases/efi/DarwinBoot.efi").write_bytes(b"MZ" + b"\x01" * 64)
        for name in ("OPDTouchControl.app", "OPDCamera-kit", "OPDUnlock-kit", "OPDPenBridge-kit", "opd-hw-check"):
            kit = f"releases/companion/{name}.tar.zst"
            dst = self.repo / kit
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes((ROOT / kit).read_bytes())
        self._git("add", ".")
        self._git("commit", "-qm", "initial synthetic tree")
        self.commit = self._git("rev-parse", "HEAD").strip()

        # Synthetic tree/build containing BOTH clean BSD objects AND every forbidden artifact class.
        self.build_root = self.root / "build_root"
        (self.build_root / "armcpu").mkdir(parents=True)
        (self.build_root / "armcpu/libArmCpu.a").write_bytes(_make_ar_archive([("ArmCpu.o", b"\xcf\xfa\xed\xfeCLEAN")]))
        (self.build_root / "opd2515-drivers").mkdir(parents=True)
        (self.build_root / "opd2515-drivers/Opd2515Stage6.o").write_bytes(b"\xcf\xfa\xed\xfeSTAGE6")
        # Non-distributable / build-identity objects MUST ALL be excluded by packer:
        (self.build_root / "opd2515-drivers/Opd2515GpuFirmware.o").write_bytes(b"SECRET_GPU_FW")
        (self.build_root / "opd2515-drivers/Opd2515WifiBdf.o").write_bytes(b"SECRET_WIFI_BDF")
        (self.build_root / "opd2515-drivers/Opd2515HwMon.o").write_bytes(b"BAKED_BUILD_ID")
        (self.build_root / "opd2515-drivers/RootAnchor.o").write_bytes(b"OWNER_KEY")
        (self.build_root / "opd2515-drivers/iris_VtHost.o").write_bytes(b"GPL2_ONLY_IRIS")
        (self.build_root / "opd2515-drivers/Opd2515AudioDevice.late.o").write_bytes(b"APPLE_VA_LATE")
        (self.build_root / "opd2515-drivers/surf-addresses.o").write_bytes(b"APPLE_VA_ADDR")
        (self.build_root / "opd2515-drivers/surf-bindings.o").write_bytes(b"APPLE_STUB_BIND")
        (self.build_root / "native-legacy-display").mkdir(parents=True)
        (self.build_root / "native-legacy-display/NativeLegacyDisplay.o").write_bytes(b"APPLE_ABI_LAYOUT")
        (self.build_root / "native-legacy-display/original-addresses.o").write_bytes(b"APPLE_VA_ORIG")
        (self.build_root / "native-legacy-display/original-bindings.o").write_bytes(b"APPLE_STUB_ORIG")
        (self.build_root / "native-legacy-display/libNativeLegacyDisplay.late.a").write_bytes(
            _make_ar_archive([("Opd2515GpuFirmware.o", b"SECRET_GPU_FW")])
        )
        (self.build_root / "corecrypto-2023").mkdir(parents=True)
        (self.build_root / "corecrypto-2023/libcorecrypto_kernel_noasm.a").write_bytes(b"APPLE_CC")
        # Linked XNU kernel binary MUST NEVER be packed!
        (self.build_root / "xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837").mkdir(parents=True)
        (self.build_root / "xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837").write_bytes(
            b"\xcf\xfa\xed\xfeLINKED_XNU_WITH_FW"
        )

    def _git(self, *args: str) -> str:
        return subprocess.check_output(["git", "-C", str(self.repo), *args], text=True)

    def _write(self, rel: str, content: str) -> None:
        p = self.repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")

    def test_pack_excludes_linked_xnu_gpl_apple_va_and_firmware_objects(self) -> None:
        out1 = self.root / "dist1"
        out2 = self.root / "dist2"
        m1 = prb.pack_prebuilt_release(repo_root=self.repo, build_root=self.build_root, out_dir=out1, release="v0.6.0")
        m2 = prb.pack_prebuilt_release(repo_root=self.repo, build_root=self.build_root, out_dir=out2, release="v0.6.0")

        self.assertEqual(m1["archives"]["kernel_objs"]["sha256"], m2["archives"]["kernel_objs"]["sha256"])
        self.assertEqual(m1["archives"]["boot"]["sha256"], m2["archives"]["boot"]["sha256"])

        fps = prb.compute_source_fingerprints(self.repo)
        verified = prb.verify_prebuilt_dir(out1, expected_fingerprints=fps)
        self.assertEqual(verified["release"], "v0.6.0")

        hyd = self.root / "hydrated"
        target_build = self.root / "target_build"
        res = prb.hydrate_prebuilt_kernel_objs(
            out1 / prb.ARCHIVE_ROLES["kernel_objs"],
            hyd,
            expected_sha256=m1["archives"]["kernel_objs"]["sha256"],
            expected_fingerprints=fps,
            build_root=target_build,
        )
        self.assertIn("armcpu/libArmCpu.a", res["installed_libs"])
        self.assertTrue((hyd / "objs/opd2515-drivers/Opd2515Stage6.o").is_file())
        for forbidden_rel in (
            "objs/opd2515-drivers/Opd2515GpuFirmware.o",
            "objs/opd2515-drivers/Opd2515WifiBdf.o",
            "objs/opd2515-drivers/Opd2515HwMon.o",
            "objs/opd2515-drivers/RootAnchor.o",
            "objs/opd2515-drivers/iris_VtHost.o",
            "objs/opd2515-drivers/Opd2515AudioDevice.late.o",
            "objs/opd2515-drivers/surf-addresses.o",
            "objs/opd2515-drivers/surf-bindings.o",
            "objs/native-legacy-display/NativeLegacyDisplay.o",
            "objs/native-legacy-display/original-addresses.o",
            "objs/native-legacy-display/original-bindings.o",
            "xnu/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837",
        ):
            self.assertFalse((hyd / forbidden_rel).exists(), f"forbidden file leaked: {forbidden_rel}")
        self.assertTrue((target_build / "armcpu/libArmCpu.a").is_file())
        self.assertFalse((target_build / "xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837").exists())

    def test_blacklist_rejects_linked_xnu_gpl_apple_va_firmware_and_ar_members(self) -> None:
        cases: list[tuple[str, bytes]] = [
            ("xnu/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837", b"linked"),
            ("xnu/mach_kernel", b"linked"),
            ("objs/opd2515-drivers/Opd2515GpuFirmware.o", b"clean"),
            ("objs/opd2515-drivers/Opd2515WifiBdf.o", b"clean"),
            ("objs/opd2515-drivers/Opd2515HwMon.o", b"baked"),
            ("objs/opd2515-drivers/RootAnchor.o", b"clean"),
            ("objs/opd2515-drivers/iris_VtHost.o", b"gpl"),
            ("objs/opd2515-drivers/Opd2515AudioDevice.late.o", b"late"),
            ("objs/opd2515-drivers/surf-addresses.o", b"va"),
            ("objs/opd2515-drivers/surf-bindings.o", b"stub"),
            ("objs/native-legacy-display/NativeLegacyDisplay.o", b"abi"),
            ("objs/native-legacy-display/original-addresses.o", b"va"),
            ("objs/native-legacy-display/original-bindings.o", b"stub"),
            ("firmware/gen80900_zap.mbn", b"blob"),
            ("payload/kernel.macho", b"linked"),
            ("objs/foo.o", b"prefix libclang_rt.cc_kext suffix"),
            ("libs/sneaky.a", _make_ar_archive([("Opd2515GpuFirmware.o", b"payload")])),
            ("libs/sneaky_iris.a", _make_ar_archive([("iris_vpu.o", b"payload")])),
            ("libs/sneaky_orig.a", _make_ar_archive([("original-addresses.o", b"payload")])),
            ("libs/profile.a", _make_ar_archive([("Ok.o", b"___llvm_profile_register_function")])),
            ("../escape.o", b"bad"),
        ]
        for name, data in cases:
            with self.subTest(member=name):
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes(name, data)

    def test_malformed_ar_headers_cannot_infinite_loop_or_raise_valueerror(self) -> None:
        # Negative size (-60) would previously yield pos = pos (infinite loop).
        neg_hdr = b"!<arch>\n" + f"{'bad.o':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'-60':<10}`\n".encode("ascii")
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/neg.a", neg_hdr)

        # Malformed BSD #1/abc length must raise ComplianceError, not unhandled ValueError.
        bad_bsd = b"!<arch>\n" + f"{'#1/abc':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'4':<10}`\n".encode("ascii") + b"1234"
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/bsd_abc.a", bad_bsd)

        # Negative BSD #1/-4 length must raise ComplianceError.
        neg_bsd = b"!<arch>\n" + f"{'#1/-4':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'4':<10}`\n".encode("ascii") + b"1234"
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/bsd_neg.a", neg_bsd)

    def test_archive_audit_rejects_symlink_escape(self) -> None:
        tar_path = self.root / "bad.tar"
        with tarfile.open(tar_path, "w") as tf:
            info = tarfile.TarInfo("objs/link.o")
            info.type = tarfile.SYMTYPE
            info.linkname = "../../etc/passwd"
            tf.addfile(info)
        zst_path = self.root / "bad.tar.zst"
        subprocess.run([prb.resolve_zstd_bin(), "-q", "-f", str(tar_path), "-o", str(zst_path)], check=True)
        with self.assertRaises(prb.ComplianceError):
            prb.audit_archive(zst_path)

    def test_resolve_zstd_bin_finds_workspace_toolchain_under_bare_launchd_path(self) -> None:
        ws = self.root / "bare-ws"
        zstd_fake = ws / "toolchain/bin/zstd"
        zstd_fake.parent.mkdir(parents=True)
        zstd_fake.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        zstd_fake.chmod(0o755)
        with patch.object(prb.shutil, "which", return_value=None):
            found = prb.resolve_zstd_bin(workspace=ws)
        self.assertEqual(Path(found).resolve(), zstd_fake.resolve())

    def test_source_fingerprint_drift_is_rejected(self) -> None:
        dist = self.root / "dist"
        prb.pack_prebuilt_release(repo_root=self.repo, build_root=self.build_root, out_dir=dist, release="v0.6.0")
        self._write("board/opd2515/board.toml", "schema_version = 2\n# mutated\n")
        drifted = prb.compute_source_fingerprints(self.repo)
        with self.assertRaises(prb.ComplianceError):
            prb.verify_prebuilt_dir(dist, expected_fingerprints=drifted)

    def test_build_ota_manifest_prebuilt_unlinked_signs_and_embeds_source_build(self) -> None:
        dist = self.root / "prebuilt"
        prb.pack_prebuilt_release(
            repo_root=self.repo, build_root=self.build_root, out_dir=dist, release="v0.6.0", commit=self.commit
        )
        key = self.root / "ed25519.key"
        key.write_bytes(b"k" * 32)
        out = self.root / "ota-out"
        with patch.object(bom, "ed25519_sign_and_pubkey", return_value=(b"s" * 64, b"p" * 32)) as sign:
            m_path, s_path, _ = bom.build_compliant_ota_release(
                mode="prebuilt-unlinked",
                repo_root=self.repo,
                out_dir=out,
                release="v0.6.0",
                channel="stable",
                git_sha=self.commit[:8],
                abi_epoch=1,
                breaking_level="none",
                min_updater_version="1.0.0",
                min_efi_version="0x3d,0x3e-74ed59f",
                required_vroot_sha256="",
                required_firmware=[],
                changelog_md="## v0.6.0",
                unixnu_efi=self.repo / "releases/efi/UniXNU.efi",
                darwinboot_efi=self.repo / "releases/efi/DarwinBoot.efi",
                companions=[],
                signing_key_path=key,
                prebuilt_dir=dist,
                source_commit=self.commit,
            )
        sign.assert_called_once()
        self.assertTrue(s_path.is_file())
        manifest = json.loads(m_path.read_text(encoding="utf-8"))
        self.assertEqual(manifest["ota_mode"], "prebuilt_unlinked")
        self.assertEqual(manifest["min_updater_version"], "2.3.0")
        self.assertIn("source_build", manifest)
        pb = manifest["prebuilt_unlinked"]
        self.assertEqual(pb["unixnu_commit"], "deabd0d")
        self.assertEqual(pb["boot_asset"], "")
        kobj_file = out / pb["kernel_objs_asset"]
        self.assertEqual(prb.sha256_file(kobj_file), pb["kernel_objs_sha256"])
        prb.audit_archive(kobj_file)

    def test_ota_local_build_check_prebuilt_enforces_real_toolchain_and_zstd(self) -> None:
        ws = self.root / "ws"
        ws.mkdir()
        (ws / "work/UniXNU").mkdir(parents=True)
        (ws / "work/UniXNU/unixnu").write_text("#!/bin/sh\n", encoding="utf-8")
        (ws / "apple-cache").mkdir(parents=True)
        (ws / "apple-cache/kernelcache.decompressed").write_bytes(b"kc")
        rt = ws / "work/UniXNU" / olb.RUNTIME_REL
        rt.mkdir(parents=True)
        (rt / "opd2515-gpu-addon.bin").write_bytes(b"gpu")
        (rt / "opd2515-owner-trust-gpu.bundle").write_bytes(b"tc")
        (rt / "data-306g.dbr").write_bytes(b"dbr")

        with patch.object(olb.shutil, "which", return_value="/usr/bin/git"), \
             patch.object(olb, "discover_python311", return_value=Path("/usr/bin/python3")), \
             patch.object(olb, "discover_llvm_bin", return_value=Path("/opt/llvm/bin")), \
             patch.object(olb, "discover_dtc", return_value=Path("/opt/bin/dtc")), \
             patch.object(olb.otc, "discover_tool", return_value=Path("/opt/tool")), \
             patch.object(olb.otc, "has_clt_macos_sdk", return_value=(False, "")), \
             patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
             patch.object(olb.otc, "has_clt_xnu_shim", return_value=False), \
             patch.object(olb, "verify_workspace_firmware", return_value=(True, [])):
            res_pb_no_clt = olb.check_builder(ws, None, mode="prebuilt-unlinked")
        self.assertFalse(res_pb_no_clt["ready"])
        self.assertIn("toolchain:xcode-clt(CommandLineTools)", res_pb_no_clt["missing"])

        with patch.object(olb.shutil, "which", return_value="/usr/bin/git"), \
             patch.object(olb, "discover_python311", return_value=Path("/usr/bin/python3")), \
             patch.object(olb, "discover_llvm_bin", return_value=Path("/opt/llvm/bin")), \
             patch.object(olb, "discover_dtc", return_value=Path("/opt/bin/dtc")), \
             patch.object(olb.otc, "discover_tool", return_value=Path("/opt/tool")), \
             patch.object(olb.otc, "has_clt_macos_sdk", return_value=(True, "/Library/Developer")), \
             patch.object(olb.otc, "has_full_xcode_iphoneos", return_value=False), \
             patch.object(olb.otc, "has_clt_xnu_shim", return_value=True), \
             patch.object(olb, "verify_workspace_firmware", return_value=(True, [])), \
             patch.object(prb, "resolve_zstd_bin", side_effect=prb.ComplianceError("missing zstd")):
            res_pb_no_zstd = olb.check_builder(ws, None, mode="prebuilt-unlinked")
        self.assertFalse(res_pb_no_zstd["ready"])
        self.assertIn("toolchain:zstd", res_pb_no_zstd["missing"])

    def test_ota_local_build_link_prebuilt_mock_end_to_end_and_sha_disagreement(self) -> None:
        dist = self.root / "prebuilt"
        pb_man = prb.pack_prebuilt_release(
            repo_root=self.repo, build_root=self.build_root, out_dir=dist, release="v0.6.0", commit=self.commit
        )
        src_tar = self.root / "src.tar.gz"
        bom.pack_compliant_source_tarball(self.repo, src_tar, commit=self.commit)
        ws = self.root / "ws"
        ws.mkdir()
        out_dir = self.root / "link-out"

        marker = self.root / "mock-saw-prebuilt.txt"
        mock_script = self.root / "mock_build.py"
        mock_script.write_text(
            "import os, pathlib\n"
            "pb = pathlib.Path(os.environ['OPD_PREBUILT_OBJS_DIR'])\n"
            "assert (pb / 'objs/opd2515-drivers/Opd2515Stage6.o').is_file()\n"
            "assert not (pb / 'objs/opd2515-drivers/Opd2515GpuFirmware.o').exists()\n"
            "assert not (pb / 'objs/opd2515-drivers/iris_VtHost.o').exists()\n"
            f"pathlib.Path({str(marker)!r}).write_text(str(pb))\n"
            "pathlib.Path(os.environ['OPD_OTA_OUT_IMG']).write_bytes(b'MOCK')\n",
            encoding="utf-8",
        )
        fake_comps = [
            {
                "id": "kernel.macho",
                "esp_relpath": "Payloads/kernel-next.macho",
                "stable_relpath": "Payloads/kernel-stable.macho",
                "local_path": str(out_dir / "kernel.macho"),
                "size": 4,
                "sha256": hashlib.sha256(b"kern").hexdigest(),
                "required": True,
            }
        ]
        # Disagreement between --prebuilt-sha256 and prebuilt-manifest.json MUST fail closed.
        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": f"{sys.executable} {mock_script}"}):
            with self.assertRaises(RuntimeError):
                olb.build_from_source_tarball(
                    source_tarball=src_tar,
                    workspace=ws,
                    out_dir=out_dir,
                    release="v0.6.0",
                    git_sha=self.commit[:8],
                    prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                    prebuilt_manifest=dist / prb.PREBUILT_MANIFEST_NAME,
                    prebuilt_sha256="0" * 64,
                )

        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": f"{sys.executable} {mock_script}"}), \
             patch.object(olb, "extract_payloads_from_bootimg", return_value=("serial=3", fake_comps)):
            res = olb.build_from_source_tarball(
                source_tarball=src_tar,
                workspace=ws,
                out_dir=out_dir,
                release="v0.6.0",
                git_sha=self.commit[:8],
                prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                prebuilt_manifest=dist / prb.PREBUILT_MANIFEST_NAME,
                prebuilt_sha256=pb_man["archives"]["kernel_objs"]["sha256"],
            )
        self.assertTrue(res["ok"])
        self.assertEqual(res["mode"], "prebuilt_unlinked")
        self.assertEqual(res["prebuilt_objects"], 2)
        self.assertTrue(marker.is_file())


    def test_ofl_1_1_license_files_contain_all_five_verbatim_conditions(self) -> None:
        ofl_text = (ROOT / "LICENSES/OFL-1.1.txt").read_text(encoding="utf-8").strip()
        for marker in (
            "SIL OPEN FONT LICENSE Version 1.1 - 26 February 2007",
            "1) Neither the Font Software nor any of its individual components",
            "2) Original or Modified Versions of the Font Software may be bundled",
            "3) No Modified Version of the Font Software may use the Reserved Font",
            "4) The name(s) of the Copyright Holder(s) or the Author(s)",
            "5) The Font Software, modified or unmodified, in part or in whole",
            "INCLUDING ANY GENERAL, SPECIAL, INDIRECT, INCIDENTAL, OR CONSEQUENTIAL",
        ):
            self.assertIn(marker, ofl_text)
        self.assertNotIn("EXEMPLARY", ofl_text)
        efi_license = (ROOT / "releases/efi/LICENSE").read_text(encoding="utf-8")
        self.assertIn(ofl_text, efi_license)

    def test_case_insensitive_blacklist_and_non_standard_ar_fail_closed(self) -> None:
        # Case-variant forbidden names MUST be rejected on APFS case-insensitive filesystems.
        for bad in (
            "objs/opd2515-drivers/opd2515hwmon.o",
            "objs/opd2515-drivers/OPD2515HWMON.O",
            "objs/native-legacy-display/nativelegacydisplay.o",
            "objs/native-legacy-display/NATIVELEGACYDISPLAY.O",
            "objs/opd2515-drivers/ORIGINAL-BINDINGS.O",
        ):
            with self.subTest(bad=bad):
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes(bad, b"\xcf\xfa\xed\xfe")
                self.assertFalse(prb._is_clean_driver_object(Path(bad).name))

        # Nested uppercase forbidden member inside a standard ar archive MUST be rejected.
        bad_ar = _make_ar_archive([("OPD2515HWMON.O", b"\xcf\xfa\xed\xfe")])
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", bad_ar)

        # Non-!<arch>\n `.a` (macOS FAT 0xCAFEBABE, GNU thin archive, corrupt magic) MUST fail closed.
        for label, payload in (
            ("fat_macho", b"\xca\xfe\xba\xbe\x00\x00\x00\x01" + b"\x00" * 32),
            ("gnu_thin", b"!<thin>\n" + b"\x00" * 60),
            ("trailing_trunc", _make_ar_archive([("clean.o", b"ok")]) + b"trailing"),
        ):
            with self.subTest(ar_case=label):
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes("libs/armcpu/libArmCpu.a", payload)

    def test_verify_prebuilt_dir_rejects_filename_traversal(self) -> None:
        dist = self.root / "dist-trav"
        prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        man_path = dist / prb.PREBUILT_MANIFEST_NAME
        man = json.loads(man_path.read_text(encoding="utf-8"))
        for bad_fname in ("../escape.tar.zst", "/etc/passwd", "sub/nested.tar.zst"):
            with self.subTest(bad_fname=bad_fname):
                bad_man = json.loads(json.dumps(man))
                bad_man["archives"]["kernel_objs"]["filename"] = bad_fname
                man_path.write_text(json.dumps(bad_man, indent=2), encoding="utf-8")
                with self.assertRaises(prb.ComplianceError):
                    prb.verify_prebuilt_dir(dist, require_sums=False)

    def test_dot_root_entry_extracts_and_case_collision_is_rejected(self) -> None:
        # 1. Tar containing a "." root directory entry passes audit AND extracts cleanly.
        tar_dot = self.root / "dot-root.tar"
        with tarfile.open(tar_dot, "w") as tf:
            d = tarfile.TarInfo(".")
            d.type = tarfile.DIRTYPE
            d.mode = 0o755
            tf.addfile(d)
            f = tarfile.TarInfo("objs/opd2515-drivers/Clean.o")
            payload = b"clean-obj"
            f.size = len(payload)
            f.mode = 0o644
            tf.addfile(f, io.BytesIO(payload))
        zst_dot = self.root / "dot-root.tar.zst"
        prb._compress_tar_to_zst(tar_dot, zst_dot)
        extract_dir = self.root / "dot-extract"
        prb.safe_extract_tar_zst(zst_dot, extract_dir)
        self.assertEqual((extract_dir / "objs/opd2515-drivers/Clean.o").read_bytes(), payload)

        # 2. Case-colliding duplicate entries (Clean.o vs clean.o) MUST be rejected.
        tar_dup = self.root / "case-dup.tar"
        with tarfile.open(tar_dup, "w") as tf:
            for name in ("objs/opd2515-drivers/Clean.o", "objs/opd2515-drivers/clean.o"):
                f = tarfile.TarInfo(name)
                f.size = 2
                f.mode = 0o644
                tf.addfile(f, io.BytesIO(b"ok"))
        zst_dup = self.root / "case-dup.tar.zst"
        prb._compress_tar_to_zst(tar_dup, zst_dup)
        with self.assertRaises(prb.ComplianceError):
            prb.audit_archive(zst_dup)

    def test_hydrate_preserves_existing_dir_on_failure_and_rejects_bad_manifest(self) -> None:
        dist = self.root / "dist-atomic"
        pb_man = prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        hydrate_dir = self.root / "hydrate-live"
        hydrate_dir.mkdir(parents=True)
        sentinel = hydrate_dir / "keep-me.txt"
        sentinel.write_text("previous-good-state", encoding="utf-8")

        # Failed SHA check MUST NOT wipe existing hydrate_dir.
        with self.assertRaises(prb.ComplianceError):
            prb.hydrate_prebuilt_kernel_objs(
                dist / prb.ARCHIVE_ROLES["kernel_objs"],
                hydrate_dir,
                expected_sha256="0" * 64,
            )
        self.assertTrue(sentinel.is_file())
        self.assertEqual(sentinel.read_text(encoding="utf-8"), "previous-good-state")

        # link-prebuilt MUST fail closed when prebuilt_manifest has wrong format or missing kernel_objs sha256.
        src_tar = self.root / "src-badman.tar.gz"
        bom.pack_compliant_source_tarball(self.repo, src_tar, commit=self.commit)
        ws = self.root / "ws-badman"
        ws.mkdir()
        bad_fmt = self.root / "bad-fmt.json"
        m1 = json.loads(json.dumps(pb_man))
        m1["format"] = 99
        bad_fmt.write_text(json.dumps(m1), encoding="utf-8")
        bad_sha = self.root / "bad-sha.json"
        m2 = json.loads(json.dumps(pb_man))
        m2["archives"]["kernel_objs"]["sha256"] = ""
        bad_sha.write_text(json.dumps(m2), encoding="utf-8")

        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": "true"}):
            for bad_m in (bad_fmt, bad_sha):
                with self.subTest(bad_manifest=bad_m.name):
                    with self.assertRaises(RuntimeError):
                        olb.build_from_source_tarball(
                            source_tarball=src_tar,
                            workspace=ws,
                            out_dir=self.root / f"out-{bad_m.stem}",
                            release="v0.6.0",
                            git_sha=self.commit[:8],
                            prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                            prebuilt_manifest=bad_m,
                            prebuilt_sha256=pb_man["archives"]["kernel_objs"]["sha256"],
                        )

    def test_video_probe_gpl_object_excluded_and_rejected(self) -> None:
        # Opd2515VideoProbe.cpp includes GPL-2.0-only qcom_iris headers; must never be prebuilt.
        for bad in ("objs/opd2515-drivers/Opd2515VideoProbe.o", "objs/opd2515-drivers/opd2515videoprobe.o"):
            with self.subTest(bad=bad):
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes(bad, b"\xcf\xfa\xed\xfe")
                self.assertFalse(prb._is_clean_driver_object(Path(bad).name))
        # Ensure build-opd2515-drivers.py also blacklists Opd2515VideoProbe.o.
        drv_src = (ROOT / "board/opd2515/scripts/build-opd2515-drivers.py").read_text(encoding="utf-8")
        self.assertIn("'opd2515videoprobe.o'", drv_src)

    def test_relative_symlink_ar_bypass_and_unindexed_lib_rejected(self) -> None:
        # 1. Even a relative symlink without '..' (e.g. libArmCpu.a -> blob.bin hiding FAT .a) MUST be rejected.
        tar_sym = self.root / "rel-sym.tar"
        fat_blob = b"\xca\xfe\xba\xbe\x00\x00\x00\x01" + b"\x00" * 32
        with tarfile.open(tar_sym, "w") as tf:
            f = tarfile.TarInfo("libs/armcpu/blob.bin")
            f.size = len(fat_blob)
            f.mode = 0o644
            tf.addfile(f, io.BytesIO(fat_blob))
            s = tarfile.TarInfo("libs/armcpu/libArmCpu.a")
            s.type = tarfile.SYMTYPE
            s.linkname = "blob.bin"
            tf.addfile(s)
        zst_sym = self.root / "rel-sym.tar.zst"
        prb._compress_tar_to_zst(tar_sym, zst_sym)
        with self.assertRaises(prb.ComplianceError):
            prb.audit_archive(zst_sym)
        with self.assertRaises(prb.ComplianceError):
            prb.safe_extract_tar_zst(zst_sym, self.root / "rel-sym-out")

        # 2. Unindexed static lib inside libs/ MUST NOT be copied into build_root.
        clean_o = b"\xcf\xfa\xed\xfe" + b"\x00" * 16
        clean_a = _make_ar_archive([("ArmCpu.o", clean_o)])
        obj_man = json.dumps({
            "format": prb.PREBUILT_MANIFEST_FORMAT,
            "release": "v0.6.0",
            "fingerprints": {},
            "objects": {
                "objs/opd2515-drivers/Opd2515Stage6.o": {"sha256": prb.sha256_bytes(clean_o), "size": len(clean_o)},
            },
        }).encode("utf-8")
        tar_unidx = self.root / "unindexed-lib.tar"
        with tarfile.open(tar_unidx, "w") as tf:
            for name, payload in (
                ("objs/opd2515-drivers/Opd2515Stage6.o", clean_o),
                ("libs/armcpu/libArmCpu.a", clean_a),
                (prb.OBJ_MANIFEST_REL, obj_man),
            ):
                ti = tarfile.TarInfo(name)
                ti.size = len(payload)
                ti.mode = 0o644
                tf.addfile(ti, io.BytesIO(payload))
        zst_unidx = self.root / "unindexed-lib.tar.zst"
        prb._compress_tar_to_zst(tar_unidx, zst_unidx)
        fake_build = self.root / "build-unidx"
        res = prb.hydrate_prebuilt_kernel_objs(zst_unidx, self.root / "hyd-unidx", build_root=fake_build)
        self.assertEqual(res["installed_libs"], [])
        self.assertFalse((fake_build / "armcpu/libArmCpu.a").exists())

    def test_source_build_strips_prebuilt_env_and_link_prebuilt_checks_unixnu_commit(self) -> None:
        src_tar = self.root / "src-env.tar.gz"
        bom.pack_compliant_source_tarball(self.repo, src_tar, commit=self.commit)
        ws = self.root / "ws-env"
        ws.mkdir()
        out_dir = self.root / "out-env"
        mock_script = self.root / "mock_check_env.py"
        mock_script.write_text(
            "import os, pathlib\n"
            "assert 'OPD_PREBUILT_OBJS_DIR' not in os.environ, 'leaked OPD_PREBUILT_OBJS_DIR into source-build'\n"
            "pathlib.Path(os.environ['OPD_OTA_OUT_IMG']).write_bytes(b'MOCK')\n",
            encoding="utf-8",
        )
        fake_comps = [{
            "id": "kernel.macho",
            "esp_relpath": "Payloads/kernel-next.macho",
            "stable_relpath": "Payloads/kernel-stable.macho",
            "local_path": str(out_dir / "kernel.macho"),
            "size": 4,
            "sha256": hashlib.sha256(b"kern").hexdigest(),
            "required": True,
        }]
        # Inherited OPD_PREBUILT_OBJS_DIR MUST be stripped during regular source-build.
        with patch.dict(os.environ, {
            "OPD_PREBUILT_OBJS_DIR": "/tmp/stale-prebuilt",
            "OPD_OTA_BUILDER_MOCK_CMD": f"{sys.executable} {mock_script}",
        }), patch.object(olb, "extract_payloads_from_bootimg", return_value=("serial=3", fake_comps)):
            res = olb.build_from_source_tarball(
                source_tarball=src_tar,
                workspace=ws,
                out_dir=out_dir,
                release="v0.6.0",
                git_sha=self.commit[:8],
            )
        self.assertTrue(res["ok"])
        self.assertEqual(res["mode"], "source_build")

        # Conflicting --unixnu-commit vs source tarball setup_build.sh MUST fail closed in link-prebuilt.
        dist = self.root / "dist-commit"
        prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": "true"}):
            with self.assertRaises(RuntimeError):
                olb.build_from_source_tarball(
                    source_tarball=src_tar,
                    workspace=ws,
                    out_dir=self.root / "out-commit-mismatch",
                    release="v0.6.0",
                    git_sha=self.commit[:8],
                    unixnu_commit="0000000",
                    prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                )

    def test_bsd_ar_embedded_nul_and_nested_archive_rejected(self) -> None:
        # Crafted BSD #1/<len> member with embedded NUL (`foo.late.o\0xxxx`) MUST be rejected.
        bad_name = b"foo.late.o\x00xxxx\x00"  # 16 bytes
        payload = b"data"
        body = bad_name + payload
        hdr = f"#1/{len(bad_name):<13}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(body):<10}`\n".encode("ascii")
        crafted_ar = b"!<arch>\n" + hdr + body + (b"\n" if len(body) & 1 else b"")
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", crafted_ar)
        with self.assertRaises(prb.ComplianceError):
            prb._check_member_name("objs/opd2515-drivers/foo.late.o\x00pad")
        # Nested .a archive inside .a MUST also be rejected.
        inner_ar = _make_ar_archive([("inner.o", b"ok")])
        outer_ar = _make_ar_archive([("nested.a", inner_ar)])
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", outer_ar)

    def test_unixnu_lock_and_sm8845_mutations_trigger_fingerprint_drift(self) -> None:
        # Add unixnu.lock and board/sm8845/patches/xnu/soc.patch to a fresh temp worktree copy.
        tree = self.root / "fp-tree"
        shutil.copytree(self.repo, tree, ignore=shutil.ignore_patterns(".git"))
        lock_file = tree / "board/opd2515/unixnu.lock"
        lock_file.write_text("xnu = 'rev1'\n", encoding="utf-8")
        sm_patch = tree / "board/sm8845/patches/xnu/0001-soc.patch"
        sm_patch.parent.mkdir(parents=True, exist_ok=True)
        sm_patch.write_text("--- a\n+++ b\n", encoding="utf-8")
        fp0 = prb.compute_source_fingerprints(tree)

        lock_file.write_text("xnu = 'rev2'\n", encoding="utf-8")
        fp_lock = prb.compute_source_fingerprints(tree)
        self.assertNotEqual(fp0["board_toml"], fp_lock["board_toml"])

        sm_patch.write_text("--- a\n+++ b\n+changed\n", encoding="utf-8")
        fp_sm = prb.compute_source_fingerprints(tree)
        self.assertNotEqual(fp_lock["xnu_patches"], fp_sm["xnu_patches"])

    def test_verify_prebuilt_dir_rejects_malformed_manifest_types_as_compliance_error(self) -> None:
        dist = self.root / "dist-malformed"
        base_man = prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        man_path = dist / prb.PREBUILT_MANIFEST_NAME
        cases = []
        # 1. Non-dict fingerprints
        c1 = json.loads(json.dumps(base_man))
        c1["fingerprints"] = []
        cases.append(("non_dict_fp", c1, {"unixnu_commit": "deabd0d"}))
        # 2. Missing sha256
        c2 = json.loads(json.dumps(base_man))
        del c2["archives"]["kernel_objs"]["sha256"]
        cases.append(("missing_sha", c2, None))
        # 3. Boolean size (True is an int subclass in Python!)
        c3 = json.loads(json.dumps(base_man))
        c3["archives"]["kernel_objs"]["size"] = True
        cases.append(("bool_size", c3, None))
        for label, payload, exp_fp in cases:
            with self.subTest(case=label):
                man_path.write_text(json.dumps(payload, indent=2), encoding="utf-8")
                with self.assertRaises(prb.ComplianceError):
                    prb.verify_prebuilt_dir(dist, expected_fingerprints=exp_fp, require_sums=False)

    def test_link_prebuilt_fails_closed_when_unixnu_git_status_fails(self) -> None:
        src_tar = self.root / "src-gitfail.tar.gz"
        bom.pack_compliant_source_tarball(self.repo, src_tar, commit=self.commit)
        dist = self.root / "dist-gitfail"
        prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        ws = self.root / "ws-gitfail"
        unixnu_dir = ws / "work" / "UniXNU"
        (unixnu_dir / ".git").mkdir(parents=True)
        llvm_dir = ws / "llvm"
        llvm_dir.mkdir(parents=True)
        dtc_bin = ws / "dtc"
        dtc_bin.write_text("#!/bin/sh\n", encoding="utf-8")

        def fake_run(cmd, *args, **kwargs):
            if "rev-parse" in cmd and "HEAD" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout="deabd0d000000000000000000000000000000000\n", stderr="")
            if "submodule" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
            if "status" in cmd:
                return subprocess.CompletedProcess(cmd, 128, stdout="", stderr="fatal: corrupt index")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}), \
             patch.object(olb, "discover_llvm_bin", return_value=llvm_dir), \
             patch.object(olb, "discover_dtc", return_value=dtc_bin), \
             patch.object(olb.otc, "run_git_resilient", return_value=None), \
             patch.object(olb.subprocess, "run", side_effect=fake_run):
            with self.assertRaisesRegex(RuntimeError, "git status failed"):
                olb.build_from_source_tarball(
                    source_tarball=src_tar,
                    workspace=ws,
                    out_dir=self.root / "out-gitfail",
                    release="v0.6.0",
                    git_sha=self.commit[:8],
                    prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                )

    def test_gnu_ar_extended_name_newline_differential_and_leading_space_spoof_rejected(self) -> None:
        # 1. GNU `//` extended-name differential: `surf-addresses.o\nbenign.o/\n` with `/0`
        # must terminate at the FIRST `\n` and reject `surf-addresses.o`.
        ext_table = b"surf-addresses.o\nbenign.o/\n"
        ext_hdr = f"{'//':<16}{'0':<12}{'0':<6}{'0':<6}{'0':<8}{len(ext_table):<10}`\n".encode("ascii")
        mem_payload = b"obj"
        mem_hdr = f"{'/0':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(mem_payload):<10}`\n".encode("ascii")
        gnu_ar = (
            b"!<arch>\n"
            + ext_hdr + ext_table + (b"\n" if len(ext_table) & 1 else b"")
            + mem_hdr + mem_payload + (b"\n" if len(mem_payload) & 1 else b"")
        )
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", gnu_ar)

        # 2. Leading-space spoofing (`  __.SYMDEF     `) MUST NOT be treated as a symbol table.
        nested_bad = _make_ar_archive([("Opd2515HwMon.o", b"bad")])
        spoof_hdr = f"{'  __.SYMDEF':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(nested_bad):<10}`\n".encode("ascii")
        spoof_ar = b"!<arch>\n" + spoof_hdr + nested_bad + (b"\n" if len(nested_bad) & 1 else b"")
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", spoof_ar)

        # 3. Disguised GNU thin archive under a `.o` filename MUST fail closed.
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("objs/opd2515-drivers/Clean.o", b"!<thin>\n" + b"\x00" * 60)

    def test_bool_format_and_non_dict_fingerprints_rejected_everywhere(self) -> None:
        dist = self.root / "dist-boolfmt"
        base_man = prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        man_path = dist / prb.PREBUILT_MANIFEST_NAME
        # 1. verify_prebuilt_dir rejects format=True (JSON bool, Python int subclass)
        bool_man = json.loads(json.dumps(base_man))
        bool_man["format"] = True
        man_path.write_text(json.dumps(bool_man, indent=2), encoding="utf-8")
        with self.assertRaises(prb.ComplianceError):
            prb.verify_prebuilt_dir(dist, require_sums=False)

        # 2. ota_local_build rejects format=True and fingerprints=[]
        src_tar = self.root / "src-boolfmt.tar.gz"
        bom.pack_compliant_source_tarball(self.repo, src_tar, commit=self.commit)
        ws = self.root / "ws-boolfmt"
        ws.mkdir()
        fp_list_man = self.root / "fp-list-man.json"
        m2 = json.loads(json.dumps(base_man))
        m2["fingerprints"] = []
        fp_list_man.write_text(json.dumps(m2, indent=2), encoding="utf-8")
        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": "true"}):
            for bad_m in (man_path, fp_list_man):
                with self.subTest(bad_m=bad_m.name):
                    with self.assertRaises(RuntimeError):
                        olb.build_from_source_tarball(
                            source_tarball=src_tar,
                            workspace=ws,
                            out_dir=self.root / f"out-{bad_m.stem}",
                            release="v0.6.0",
                            git_sha=self.commit[:8],
                            prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                            prebuilt_manifest=bad_m,
                            prebuilt_sha256=base_man["archives"]["kernel_objs"]["sha256"],
                        )

        # 3. hydrate_prebuilt_kernel_objs rejects format=True and fingerprints=[] inside prebuilt-obj-manifest.json
        clean_o = b"\xcf\xfa\xed\xfe" + b"\x00" * 16
        for label, bad_obj_man in (
            ("bool_format", {"format": True, "fingerprints": {}, "objects": {"objs/opd2515-drivers/Clean.o": {"sha256": prb.sha256_bytes(clean_o)}}}),
            ("list_fp", {"format": 1, "fingerprints": [], "objects": {"objs/opd2515-drivers/Clean.o": {"sha256": prb.sha256_bytes(clean_o)}}}),
        ):
            with self.subTest(hydrate_case=label):
                t = self.root / f"{label}.tar"
                with tarfile.open(t, "w") as tf:
                    for nm, data in (("objs/opd2515-drivers/Clean.o", clean_o), (prb.OBJ_MANIFEST_REL, json.dumps(bad_obj_man).encode())):
                        ti = tarfile.TarInfo(nm)
                        ti.size = len(data)
                        ti.mode = 0o644
                        tf.addfile(ti, io.BytesIO(data))
                z = self.root / f"{label}.tar.zst"
                prb._compress_tar_to_zst(t, z)
                with self.assertRaises(prb.ComplianceError):
                    prb.hydrate_prebuilt_kernel_objs(z, self.root / f"hyd-{label}", expected_fingerprints={})

    def test_ar_slash_terminator_differential_and_segment_whitespace_rejected(self) -> None:
        # 1. Standard 16-byte ar header containing internal '/' (GNU/LLVM ar terminates at first '/')
        for raw_hdr_name in (
            "iris_x.o/ok.o   ",
            "a.late.o/ok.o   ",
            "a-addresses.o/ok",
            "a-bindings.o/ok ",
        ):
            with self.subTest(std_hdr=raw_hdr_name):
                payload = b"obj"
                hdr = f"{raw_hdr_name:<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(payload):<10}`\n".encode("ascii")
                ar = b"!<arch>\n" + hdr + payload + b"\n"
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes("libs/armcpu/libArmCpu.a", ar)

        # 2. GNU `//` extended name and BSD `#1/` with internal '/'
        ext_table = b"surf-addresses.o/ok.o/\n"
        ext_hdr = f"{'//':<16}{'0':<12}{'0':<6}{'0':<6}{'0':<8}{len(ext_table):<10}`\n".encode("ascii")
        mem_hdr = f"{'/0':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'3':<10}`\n".encode("ascii")
        gnu_slash = b"!<arch>\n" + ext_hdr + ext_table + b"\n" + mem_hdr + b"obj\n"
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", gnu_slash)

        bsd_slash = _make_ar_archive([("iris_VtHost.o/ok.o", b"obj")])
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", bsd_slash)

        # 3. Tar path-segment shadowing and leading/trailing whitespace
        for bad_path in (
            "objs/iris_VtHost.o/ok.o",
            "objs/Opd2515HwMon.o/ok.o",
            "objs/opd2515-drivers/  iris_vpu.o",
            "objs/opd2515-drivers/a.late.o ",
            " objs/opd2515-drivers/Clean.o",
        ):
            with self.subTest(bad_path=bad_path):
                with self.assertRaises(prb.ComplianceError):
                    prb._check_member_name(bad_path)

    def test_prebuilt_sha256sums_negative_paths_fail_closed(self) -> None:
        dist = self.root / "dist-sums-neg"
        prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=self.commit,
        )
        sums_path = dist / prb.PREBUILT_SUMS_NAME
        orig_sums = sums_path.read_text(encoding="utf-8")

        # 1. Missing PREBUILT-SHA256SUMS when require_sums=True
        sums_path.unlink()
        with self.assertRaises(prb.ComplianceError):
            prb.verify_prebuilt_dir(dist, require_sums=True)

        # 2. Malformed line, bad hex digest, duplicate entry, file-set mismatch, tampered digest
        bad_hash = "0" * 64
        for label, content in (
            ("malformed_line", "not-a-valid-sums-line\n"),
            ("bad_hex", f"{'z' * 64}  {prb.PREBUILT_MANIFEST_NAME}\n"),
            ("duplicate_entry", orig_sums + f"{bad_hash}  {prb.PREBUILT_MANIFEST_NAME}\n"),
            ("fileset_mismatch", orig_sums + f"{bad_hash}  extra-unexpected.tar.zst\n"),
            ("tampered_digest", orig_sums.replace(orig_sums[:8], "ffffffff", 1)),
        ):
            with self.subTest(sums_case=label):
                sums_path.write_text(content, encoding="utf-8")
                with self.assertRaises(prb.ComplianceError):
                    prb.verify_prebuilt_dir(dist, require_sums=True)

    def test_ar_special_table_smuggling_and_post_member_symtab_rejected(self) -> None:
        nested_bad = _make_ar_archive([("Opd2515HwMon.o", b"bad")])
        pad_n = b"\n" if len(nested_bad) & 1 else b""

        # 1. Trailing-slash `__.SYMDEF/` carrying nested archive MUST be rejected.
        hdr_slash = f"{'__.SYMDEF/':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(nested_bad):<10}`\n".encode("ascii")
        ar_slash = b"!<arch>\n" + hdr_slash + nested_bad + pad_n
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", ar_slash)

        # 2. GNU `//` lookup resolving to `__.SYMDEF` carrying nested archive MUST be rejected.
        ext = b"__.SYMDEF/\n"
        ext_hdr = f"{'//':<16}{'0':<12}{'0':<6}{'0':<6}{'0':<8}{len(ext):<10}`\n".encode("ascii")
        ref_hdr = f"{'/0':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(nested_bad):<10}`\n".encode("ascii")
        ar_gnu = b"!<arch>\n" + ext_hdr + ext + (b"\n" if len(ext) & 1 else b"") + ref_hdr + nested_bad + pad_n
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", ar_gnu)

        # 3. Post-regular-member special tables (`__.SYMDEF`, `/`, `//`) carrying nested archive MUST be rejected.
        regular = _make_ar_archive([("Clean.o", b"ok")])
        for post_name in ("__.SYMDEF", "/", "//"):
            with self.subTest(post_name=post_name):
                post_hdr = f"{post_name:<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(nested_bad):<10}`\n".encode("ascii")
                ar_post = regular + post_hdr + nested_bad + pad_n
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes("libs/armcpu/libArmCpu.a", ar_post)

    def test_uppercase_unixnu_commit_and_precise_cli_commit_verified_cleanly(self) -> None:
        # Uppercase UNIXNU_COMMIT in setup_build.sh must match lowercase git rev-parse HEAD,
        # and a full 40-char --unixnu-commit must enforce full precision on HEAD.
        upper_repo = self.root / "upper-repo"
        shutil.copytree(self.repo, upper_repo, ignore=shutil.ignore_patterns(".git"))
        (upper_repo / "scripts/setup_build.sh").write_text('UNIXNU_COMMIT="DEABD0D"\n', encoding="utf-8")
        subprocess.run(["git", "-C", str(upper_repo), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(upper_repo), "config", "user.email", "t@e.invalid"], check=True)
        subprocess.run(["git", "-C", str(upper_repo), "config", "user.name", "Test"], check=True)
        subprocess.run(["git", "-C", str(upper_repo), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(upper_repo), "commit", "-q", "-m", "upper"], check=True)
        u_commit = subprocess.check_output(["git", "-C", str(upper_repo), "rev-parse", "HEAD"], text=True).strip()

        src_tar = self.root / "src-upper.tar.gz"
        bom.pack_compliant_source_tarball(upper_repo, src_tar, commit=u_commit)
        dist = self.root / "dist-upper"
        prb.pack_prebuilt_release(
            repo_root=upper_repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.0",
            commit=u_commit,
        )
        ws = self.root / "ws-upper"
        (ws / "work" / "UniXNU" / ".git").mkdir(parents=True)
        llvm_dir = ws / "llvm"
        llvm_dir.mkdir(parents=True)
        dtc_bin = ws / "dtc"
        dtc_bin.write_text("#!/bin/sh\n", encoding="utf-8")

        def fake_run(cmd, *args, **kwargs):
            if "rev-parse" in cmd and "HEAD" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout="deabd0d111111111111111111111111111111111\n", stderr="")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        # Full 40-char --unixnu-commit differing after first 7 chars MUST fail closed at HEAD verification.
        with patch.dict(os.environ, {"OPD_OTA_BUILDER_MOCK_CMD": ""}), \
             patch.object(olb, "discover_llvm_bin", return_value=llvm_dir), \
             patch.object(olb, "discover_dtc", return_value=dtc_bin), \
             patch.object(olb.otc, "run_git_resilient", return_value=None), \
             patch.object(olb.subprocess, "run", side_effect=fake_run):
            with self.assertRaisesRegex(RuntimeError, "does not match prebuilt UNIXNU_COMMIT"):
                olb.build_from_source_tarball(
                    source_tarball=src_tar,
                    workspace=ws,
                    out_dir=self.root / "out-upper-mismatch",
                    release="v0.6.0",
                    git_sha=u_commit[:8],
                    unixnu_commit="deabd0d222222222222222222222222222222222",
                    prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                )

            # Matching lowercase HEAD against uppercase DEABD0D passes HEAD & git status checks
            # (and stops only at missing local kernelcache later in the pipeline).
            with self.assertRaisesRegex(RuntimeError, "kernelcache"):
                olb.build_from_source_tarball(
                    source_tarball=src_tar,
                    workspace=ws,
                    out_dir=self.root / "out-upper-ok",
                    release="v0.6.0",
                    git_sha=u_commit[:8],
                    prebuilt_kernel_objs=dist / prb.ARCHIVE_ROLES["kernel_objs"],
                )

    def test_duplicate_leading_ar_strtab_and_symtab_rejected(self) -> None:
        # 1. Duplicate leading GNU `//` string table overwrite differential MUST fail closed.
        ext1 = b"Opd2515GpuFirmware.o/\n"
        ext2 = b"CleanSafeDummyObj000.o/\n"
        h1 = f"{'//':<16}{'0':<12}{'0':<6}{'0':<6}{'0':<8}{len(ext1):<10}`\n".encode("ascii")
        h2 = f"{'//':<16}{'0':<12}{'0':<6}{'0':<6}{'0':<8}{len(ext2):<10}`\n".encode("ascii")
        h3 = f"{'/0':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'4':<10}`\n".encode("ascii")
        dup_strtab = b"!<arch>\n" + h1 + ext1 + h2 + ext2 + h3 + b"\xcf\xfa\xed\xfe"
        with self.assertRaises(prb.ComplianceError):
            prb.audit_member_bytes("libs/armcpu/libArmCpu.a", dup_strtab)

        # 2. Duplicate leading symbol tables (raw `__.SYMDEF`, `/`, or BSD `#1/` `__.SYMDEF`) MUST fail closed.
        sym_raw = f"{'__.SYMDEF':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'4':<10}`\n".encode("ascii") + b"\x00\x00\x00\x00"
        sym_slash = f"{'/':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{'4':<10}`\n".encode("ascii") + b"\x00\x00\x00\x00"
        bsd_sym_body = b"__.SYMDEF\x00\x00\x00" + b"\x00\x00\x00\x00"
        sym_bsd = f"{'#1/12':<16}{'0':<12}{'0':<6}{'0':<6}{'100644':<8}{len(bsd_sym_body):<10}`\n".encode("ascii") + bsd_sym_body
        for label, payload in (
            ("dup_raw_symdef", b"!<arch>\n" + sym_raw + sym_raw),
            ("dup_slash", b"!<arch>\n" + sym_slash + sym_slash),
            ("raw_then_bsd_symdef", b"!<arch>\n" + sym_raw + sym_bsd),
            ("dup_bsd_symdef", b"!<arch>\n" + sym_bsd + sym_bsd),
        ):
            with self.subTest(dup_sym=label):
                with self.assertRaises(prb.ComplianceError):
                    prb.audit_member_bytes("libs/armcpu/libArmCpu.a", payload)

        # 3. Backslash in archive member name rejected by _check_member_name.
        with self.assertRaises(prb.ComplianceError):
            prb._check_member_name(r"objs\iris_VtHost.o")

    def test_prebuilt_hydrate_cli_and_build_and_audit_flag(self) -> None:
        dist = self.root / "dist-cli-hyd"
        prb.pack_prebuilt_release(
            repo_root=self.repo,
            build_root=self.build_root,
            out_dir=dist,
            release="v0.6.1",
            commit=self.commit,
        )
        hyd_dir = self.root / "hyd-out"
        target_build = self.root / "target-build"
        res = subprocess.run(
            [
                sys.executable,
                str(ROOT / "scripts/prebuilt_release.py"),
                "hydrate",
                str(dist),
                "--hydrate-dir", str(hyd_dir),
                "--build-root", str(target_build),
                "--repo", str(self.repo),
                "--commit", self.commit,
            ],
            capture_output=True, text=True, check=True,
        )
        summary = json.loads(res.stdout)
        self.assertEqual(Path(summary["hydrate_dir"]), hyd_dir.resolve())
        self.assertGreater(summary["object_count"], 0)
        self.assertTrue((target_build / "armcpu/libArmCpu.a").is_file())

        # Syntax check & --prebuilt help/fail-closed argument handling in build_and_audit.sh
        subprocess.run(["bash", "-n", str(ROOT / "scripts/build_and_audit.sh")], check=True)
        help_res = subprocess.run(
            ["bash", str(ROOT / "scripts/build_and_audit.sh"), "--help"],
            capture_output=True, text=True, check=True,
        )
        self.assertIn("--prebuilt", help_res.stdout)
        self.assertIn("--output", help_res.stdout)
        bad_arg = subprocess.run(
            ["bash", str(ROOT / "scripts/build_and_audit.sh"), "--prebuilt"],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(bad_arg.returncode, 2)
        self.assertIn("--prebuilt expects", bad_arg.stderr)

        # Verify explicit --prebuilt fails closed on BOTH:
        # (a) work/UniXNU HEAD mismatch against UNIXNU_COMMIT, AND
        # (b) matching HEAD == UNIXNU_COMMIT with dirty tracked modifications!
        fake_root = self.root / "fake-build-root"
        shutil.copytree(self.repo, fake_root, ignore=shutil.ignore_patterns(".git"))
        shutil.copy2(ROOT / "scripts/build_and_audit.sh", fake_root / "scripts/build_and_audit.sh")
        shutil.copy2(ROOT / "scripts/prebuilt_release.py", fake_root / "scripts/prebuilt_release.py")
        fake_unixnu = fake_root / "work/UniXNU"
        fake_unixnu.mkdir(parents=True)
        subprocess.run(["git", "-C", str(fake_unixnu), "init", "-q"], check=True)
        subprocess.run(["git", "-C", str(fake_unixnu), "config", "user.email", "t@e.invalid"], check=True)
        subprocess.run(["git", "-C", str(fake_unixnu), "config", "user.name", "t"], check=True)
        (fake_unixnu / "README.md").write_text("base\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(fake_unixnu), "add", "."], check=True)
        subprocess.run(["git", "-C", str(fake_unixnu), "commit", "-qm", "init"], check=True)
        fake_head = subprocess.check_output(["git", "-C", str(fake_unixnu), "rev-parse", "HEAD"], text=True).strip()
        env = dict(os.environ, OPD_BUILD_LOCK_BYPASS="1", OPD_SKIP_COMPANION_SYNC="1")

        # (a) HEAD mismatch (clean tree, wrong commit)
        refused_head = subprocess.run(
            ["bash", str(fake_root / "scripts/build_and_audit.sh"), "--build-only", "--no-audit", "--prebuilt", str(dist)],
            capture_output=True, text=True, env=env, check=False,
        )
        self.assertEqual(refused_head.returncode, 1)
        self.assertIn("does not match UNIXNU_COMMIT", refused_head.stderr)

        # (b) Matching HEAD == UNIXNU_COMMIT, but dirty tracked file
        setup_sh = fake_root / "scripts/setup_build.sh"
        setup_sh.write_text(f'UNIXNU_COMMIT="{fake_head[:12]}"\n', encoding="utf-8")
        (fake_unixnu / "README.md").write_text("dirty\n", encoding="utf-8")
        refused_dirty = subprocess.run(
            ["bash", str(fake_root / "scripts/build_and_audit.sh"), "--build-only", "--no-audit", "--prebuilt", str(dist)],
            capture_output=True, text=True, env=env, check=False,
        )
        self.assertEqual(refused_dirty.returncode, 1)
        self.assertIn("uncommitted tracked modifications", refused_dirty.stderr)


if __name__ == "__main__":
    unittest.main()
