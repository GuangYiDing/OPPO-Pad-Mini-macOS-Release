# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the optional NativeMetal driver: the route of a boot, and the two runtime files it is added to."""
import os
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import nativemetal as nm
import prepare_runtime_inputs as pri

ENTRY = '[[entry]]\npath = "Payloads/kernel.macho"\n'
TEMPLATE = (ROOT / "board/opd2515/configs/unixnu.toml.template").read_text(encoding="utf-8")
HASH = "76364b6fe14f180c20e172b4115fa3135996bbbc"


def addon(files):
    """An NGPUADD2 file as UniXNU's scripts/make-gpu-addon.py describes it, written here independently of nativemetal.py."""
    pad = lambda b: b + b"\0" * (-len(b) % 8)
    body = b""
    for name, mode, data in files:
        raw, packed = name.encode() + b"\0", zlib.compress(data, 1)
        body += struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)
    return b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body


def trust(modules):
    """A trust bundle: number of modules, their offsets, version-2 modules with entries of 24 bytes."""
    raw = [struct.pack("<I16sI", 2, bytes([i + 1]) * 16, len(hs)) + b"".join(bytes.fromhex(h) + b"\2\0\0\0" for h in sorted(hs))
           for i, hs in enumerate(modules)]
    head = 4 + 4 * len(raw)
    offsets = [head + sum(map(len, raw[:i])) for i in range(len(raw))]
    return struct.pack(f"<{len(raw) + 1}I", len(raw), *offsets) + b"".join(raw)


BASE = [("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"turnip" * 99),
        ("GPUBundles/NativeAdrenoMetal.primelist", 0o644, b"WindowServer\n"), ("sbin/BlueTool", 0o755, b"bt")]


class NativeMetalTests(unittest.TestCase):
    def test_route_replaces_stale_selectors(self):
        # Opd2515AgxAccelerator.cpp: agx_nm_route + agx_nmv2; "/" matches all processes.
        cfg = ENTRY + 'args = "gpuprobe=1 agx-nmone=1 agx-nmv2=Finder autologin=1"\n'
        self.assertEqual(nm.route(cfg), ENTRY + 'args = "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/"\n')

    def test_board_arguments_fit_and_keep_their_order(self):
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8"))
        args = " ".join(board["payload"]["kernel_args"])
        self.assertNotIn("agx-nm", args)  # base board.toml stays clean; pack_bootimg/nativemetal injects selectors
        cfg = nm.route(ENTRY + f'args = "{args}"\n')
        self.assertEqual(tomllib.loads(cfg)["entry"][0]["args"], args + " agx-nmone=0 agx-nmv2=/")
        # strip_route cleanly reverts to Turnip fallback args
        stripped = nm.strip_route(cfg)
        self.assertEqual(tomllib.loads(stripped)["entry"][0]["args"], args)

    def test_ram_only(self):
        with self.assertRaises(ValueError):
            nm.route(TEMPLATE)
        with self.assertRaises(ValueError):
            nm.route('[boot]\n')

    def test_l18_byte_limit_includes_selectors(self):
        suffix = " agx-nmone=0 agx-nmv2=/"
        room = 1019 - len(suffix)
        self.assertIn(suffix, nm.route(ENTRY + 'args = "' + 'x' * room + '"'))
        with self.assertRaises(ValueError):
            nm.route(ENTRY + 'args = "' + 'x' * (room - 1) + 'é"')
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE.replace("@KERNEL_ARGS@", "x" * (room + 1)), True)

    def test_gpu_backend_mode_constraints_and_build_only_warm(self):
        # --audit-only rejects explicit --gpu-backend
        for backend in ("nativemetal", "turnip"):
            result = subprocess.run(["bash", "scripts/build_and_audit.sh", "--audit-only",
                                     "--gpu-backend", backend], cwd=ROOT,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("cannot be combined with --audit-only", result.stderr)

        # --build-only accepts --gpu-backend turnip (skips nativemetal.py warm AND forwards --without-nativemetal
        # to companion_freshness.py), while default/--gpu-backend nativemetal invokes warm in Stage 1.
        import shutil
        with tempfile.TemporaryDirectory() as td:
            fake_root = Path(td)
            (fake_root / "scripts").mkdir()
            (fake_root / "board/opd2515").mkdir(parents=True)
            unixnu = fake_root / "work/UniXNU"
            unixnu.mkdir(parents=True)
            shutil.copy2(ROOT / "scripts/build_and_audit.sh", fake_root / "scripts/build_and_audit.sh")
            log_file = fake_root / "calls.log"
            stub_unixnu = unixnu / "unixnu"
            stub_unixnu.write_text("#!/usr/bin/env bash\nexit 0\n", encoding="utf-8")
            stub_unixnu.chmod(0o755)
            (fake_root / "scripts/nativemetal.py").write_text(
                f"import sys\nwith open({str(log_file)!r}, 'a') as f: f.write('nm:' + ' '.join(sys.argv[1:]) + '\\n')\n",
                encoding="utf-8",
            )
            (fake_root / "scripts/companion_freshness.py").write_text(
                f"import sys\nwith open({str(log_file)!r}, 'a') as f: f.write('comp:' + ' '.join(sys.argv[1:]) + '\\n')\n",
                encoding="utf-8",
            )
            env = dict(os.environ, OPD_BUILD_LOCK_BYPASS="1", OPD_SKIP_COMPANION_SYNC="0")

            # Turnip --build-only: MUST succeed, skip nm warm, and pass --without-nativemetal to companion_freshness
            r_turnip = subprocess.run(
                ["bash", str(fake_root / "scripts/build_and_audit.sh"), "--build-only", "--no-audit", "--gpu-backend", "turnip"],
                cwd=fake_root, env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_turnip.returncode, 0, r_turnip.stderr)
            lines_t = log_file.read_text(encoding="utf-8").splitlines()
            self.assertTrue(any(l.startswith("comp:") and "--without-nativemetal" in l for l in lines_t), lines_t)
            self.assertFalse(any(l.startswith("nm:") for l in lines_t), lines_t)

            # Default (nativemetal) --build-only: invokes nm warm and omits --without-nativemetal
            log_file.unlink()
            r_nm = subprocess.run(
                ["bash", str(fake_root / "scripts/build_and_audit.sh"), "--build-only", "--no-audit"],
                cwd=fake_root, env=env, capture_output=True, text=True,
            )
            self.assertEqual(r_nm.returncode, 0, r_nm.stderr)
            lines_nm = log_file.read_text(encoding="utf-8").splitlines()
            self.assertTrue(any(l.startswith("comp:") and "--without-nativemetal" not in l for l in lines_nm), lines_nm)
            self.assertIn("nm:warm", lines_nm)

    def test_mainline_defaults_and_turnip_fallback_contracts(self):
        # 1. trusted_hash rejects a 0-entry 24-byte MODULE (must return None, never "")
        empty_mod = struct.pack("<I16sI", 2, nm.MODULE, 0)
        empty_tc = struct.pack("<II", 1, 8) + empty_mod
        self.assertIsNone(nm.trusted_hash(empty_tc))

        # 2. pack_bootimg.main() behavioral dispatch: default routes to inject(), --gpu-backend turnip routes to eject_route()
        import pack_bootimg as pb
        with tempfile.TemporaryDirectory() as td:
            u_efi = Path(td) / "UniXNU.efi"
            d_efi = Path(td) / "DarwinBoot.efi"
            pay = Path(td) / "payload.img"
            out_img = Path(td) / "out.img"
            for p in (u_efi, d_efi, pay):
                p.write_bytes(b"stub")
            base_argv = ["pack_bootimg.py", "--unixnu-efi", str(u_efi), "--payload", str(pay),
                         "--darwinboot-efi", str(d_efi), "--output", str(out_img)]
            with mock.patch.object(sys, "argv", base_argv), \
                    mock.patch.object(pb, "verify_aarch64_pe"), \
                    mock.patch.object(pb, "inject_darwinboot"), \
                    mock.patch.object(pb, "pack_and_verify"), \
                    mock.patch.object(nm, "inject") as m_inj, \
                    mock.patch.object(nm, "eject_route") as m_ej:
                pb.main()
            m_inj.assert_called_once()
            m_ej.assert_not_called()

            with mock.patch.object(sys, "argv", base_argv + ["--gpu-backend", "turnip"]), \
                    mock.patch.object(pb, "verify_aarch64_pe"), \
                    mock.patch.object(pb, "inject_darwinboot"), \
                    mock.patch.object(pb, "pack_and_verify"), \
                    mock.patch.object(nm, "inject") as m_inj, \
                    mock.patch.object(nm, "eject_route") as m_ej:
                pb.main()
            m_inj.assert_not_called()
            m_ej.assert_called_once()

        # 3. prepare_runtime_inputs.py CLI default parser: with_nativemetal=True by default, False with opt-out flags
        captured_args = {}
        def fake_cmd_gpu(ns):
            captured_args["ns"] = ns
            return 0
        for cli_extra, expect_nm in (([], True), (["--without-nativemetal"], False), (["--turnip-only"], False)):
            captured_args.clear()
            with mock.patch.object(sys, "argv", ["prepare_runtime_inputs.py", "build-gpu-and-trust", *cli_extra]), \
                    mock.patch.object(pri, "cmd_build_gpu_and_trust", side_effect=fake_cmd_gpu):
                self.assertEqual(pri.main(), 0)
            self.assertIs(captured_args["ns"].with_nativemetal, expect_nm, cli_extra)

        # 4. nm.eject_route() behavioral tests: no-op, rewrite+readback, and mismatch error
        with tempfile.TemporaryDirectory() as td:
            payload = Path(td) / "payload.img"
            payload.write_bytes(b"fake-fat")
            turnip_cfg = ENTRY + 'args = "gpuprobe=215 autologin=1"\n'
            nm_cfg = ENTRY + 'args = "gpuprobe=215 autologin=1 agx-nmone=0 agx-nmv2=/"\n'

            calls = []
            def fake_run_noop(cmd, **kw):
                calls.append(cmd)
                if cmd[0] == "mcopy" and "-o" not in cmd:
                    Path(cmd[-1]).write_text(turnip_cfg, encoding="utf-8")
                return subprocess.CompletedProcess(cmd, 0)
            with mock.patch.object(nm.subprocess, "run", side_effect=fake_run_noop), \
                    mock.patch.object(nm.subprocess, "check_output") as co:
                nm.eject_route(payload)
            self.assertEqual(len(calls), 1)
            co.assert_not_called()

            written = {}
            def fake_run_strip(cmd, **kw):
                if cmd[0] == "mcopy" and "-o" not in cmd:
                    Path(cmd[-1]).write_text(nm_cfg, encoding="utf-8")
                elif cmd[0] == "mcopy" and "-o" in cmd:
                    written["cfg"] = Path(cmd[-2]).read_bytes()
                return subprocess.CompletedProcess(cmd, 0)
            with mock.patch.object(nm.subprocess, "run", side_effect=fake_run_strip), \
                    mock.patch.object(nm.subprocess, "check_output", side_effect=lambda *a, **k: written["cfg"]):
                nm.eject_route(payload)
            self.assertEqual(written["cfg"].decode("utf-8"), turnip_cfg)

            with mock.patch.object(nm.subprocess, "run", side_effect=fake_run_strip), \
                    mock.patch.object(nm.subprocess, "check_output", return_value=b"corrupt"):
                with self.assertRaisesRegex(RuntimeError, "readback mismatch"):
                    nm.eject_route(payload)

        # 5. nm.inject() revision enforcement:
        #    5a. Reuses pre-staged bundle matching REVISION (or explicit local_checkout=True) without calling build_bundle()
        #    5b. Rejects stale component != REVISION and rebuilds + rewrites gpu, trust, and config
        #    5c. Rejects truncated bundle missing Contents/Info.plist and rebuilds
        with tempfile.TemporaryDirectory() as td:
            payload = Path(td) / "payload.img"
            payload.write_bytes(b"fake-fat")
            bundle = Path(td) / "NMAdrenoMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
            (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(b"\xcf\xfa\xed\xfe" + b"nm-bin")
            turnip_cfg = ENTRY + 'args = "gpuprobe=215 autologin=1"\n'

            def run_inject_case(staged_gpu_bytes: bytes, staged_tc_bytes: bytes, expect_reuse: bool):
                written_dsts = []
                written_data = {}
                def fake_mcopy(cmd, **kw):
                    if cmd[0] == "mcopy" and "-o" not in cmd:
                        src_fat, dst_path = cmd[-2], Path(cmd[-1])
                        if src_fat.endswith(nm.GPU):
                            dst_path.write_bytes(staged_gpu_bytes)
                        elif src_fat.endswith(nm.TRUST):
                            dst_path.write_bytes(staged_tc_bytes)
                        else:
                            dst_path.write_text(turnip_cfg, encoding="utf-8")
                    elif cmd[0] == "mcopy" and "-o" in cmd:
                        written_dsts.append(cmd[-1])
                        written_data[cmd[-1]] = Path(cmd[-2]).read_bytes()
                    return subprocess.CompletedProcess(cmd, 0)
                with mock.patch.object(nm.subprocess, "run", side_effect=fake_mcopy), \
                        mock.patch.object(nm.subprocess, "check_output", side_effect=lambda cmd, **k: written_data[cmd[-2]]), \
                        mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                        mock.patch.object(nm, "build_bundle", return_value=bundle) as bb:
                    nm.inject(payload, checkout=None)
                if expect_reuse:
                    bb.assert_not_called()
                    self.assertEqual(written_dsts, ["::/EFI/UniXNU/" + nm.CONFIG])
                else:
                    bb.assert_called_once_with(None)
                    self.assertEqual(written_dsts, ["::/EFI/UniXNU/" + nm.GPU, "::/EFI/UniXNU/" + nm.TRUST, "::/EFI/UniXNU/" + nm.CONFIG])
                self.assertIn("agx-nmone=0 agx-nmv2=/", written_data["::/EFI/UniXNU/" + nm.CONFIG].decode("utf-8"))

            staged_gpu = Path(td) / "staged.gpu"
            staged_tc = Path(td) / "staged.tc"

            # 5a-i: Matching REVISION -> reused
            staged_gpu.write_bytes(addon(BASE))
            staged_tc.write_bytes(trust([["11" * 20]]))
            nm.put_beside(staged_gpu, staged_tc, bundle, HASH, revision=nm.REVISION)
            run_inject_case(staged_gpu.read_bytes(), staged_tc.read_bytes(), expect_reuse=True)

            # 5a-ii: Explicit --checkout marker with different SHA -> preserved & reused
            staged_gpu.write_bytes(addon(BASE))
            staged_tc.write_bytes(trust([["11" * 20]]))
            nm.put_beside(staged_gpu, staged_tc, bundle, HASH, revision="aa" * 20, local_checkout=True)
            run_inject_case(staged_gpu.read_bytes(), staged_tc.read_bytes(), expect_reuse=True)

            # 5b: Stale REVISION without checkout marker -> MUST NOT reuse, must rebuild!
            staged_gpu.write_bytes(addon(BASE))
            staged_tc.write_bytes(trust([["11" * 20]]))
            nm.put_beside(staged_gpu, staged_tc, bundle, HASH, revision="bb" * 20, local_checkout=False)
            run_inject_case(staged_gpu.read_bytes(), staged_tc.read_bytes(), expect_reuse=False)

            # 5c: Missing Contents/Info.plist -> MUST NOT reuse, must rebuild!
            trunc_gpu = addon(BASE + [
                (nm.BUNDLE + "Contents/MacOS/NMAdrenoMetal", 0o755, b"\xcf\xfa\xed\xfe" + b"nm-bin"),
                (nm.NM_METADATA, 0o644, nm.make_gpu_build_metadata(nm.REVISION)),
            ])
            run_inject_case(trunc_gpu, staged_tc.read_bytes(), expect_reuse=False)

        # 6. ota_local_build.resolve_ota_kernel_args() real NGPUADD2 extraction (no _extract_addon_macho_cdhashes mock!)
        #    verifying single-binary codesign isolation, Py3.9 compatibility, owner-module trust, Info.plist check & L-18 cap.
        import ota_local_build as olb
        with tempfile.TemporaryDirectory() as td:
            gpu = Path(td) / "kernel.macho.gpuaddon"
            tc = Path(td) / "kernel.macho.trustcache"
            bundle = Path(td) / "NMAdrenoMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
            (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(b"\xcf\xfa\xed\xfe" + b"nm-macho")

            # Pack an unrelated unsigned Mach-O beside Turnip: resolve_ota_kernel_args MUST only hash NMAdrenoMetal!
            base_with_extra_macho = BASE + [("bin/unsigned_helper", 0o755, b"\xcf\xfa\xed\xfe" + b"unsigned-junk")]

            # 6a. Turnip-only legacy ESP: stays Turnip AND strips any stale selectors
            gpu.write_bytes(addon(base_with_extra_macho))
            tc.write_bytes(trust([["11" * 20]]))
            self.assertEqual(
                olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                "gpuprobe=215 autologin=1",
            )

            # 6b. Dual-driver ESP with NMAdrenoMetal CDHash in nm.MODULE + unrelated unsigned Mach-O + tomllib=None (Py3.9)
            nm.put_beside(gpu, tc, bundle, HASH, revision=nm.REVISION)
            fake_pri = mock.MagicMock(wraps=pri)
            def only_nm_codesign(p: Path) -> str:
                self.assertEqual(p.name, "NMAdrenoMetal")
                return HASH
            fake_pri._codesign_cdhash.side_effect = only_nm_codesign
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri), \
                    mock.patch.dict(sys.modules, {"tomllib": None}):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1 agx-nmone=0 agx-nmv2=/",
                )
            fake_pri._codesign_cdhash.assert_called_once()

            # 6c. Dual-driver ESP with NMAdrenoMetal CDHash in owner trust module (as prepare_ota_gpu writes)
            tc.write_bytes(trust([["11" * 20, HASH]]))
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1 agx-nmone=0 agx-nmv2=/",
                )

            # 6d. L-18 overflow (> 1019 B after appending selectors) -> fail-closed to Turnip
            long_args = " ".join(["k=123456789"] * 84)  # 1007 B; + 23 B selectors = 1030 B > 1019 B
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(olb.resolve_ota_kernel_args(long_args, gpu, tc), long_args)

            # 6e. Mismatched CDHash -> fail-closed to Turnip + strips stale selectors
            tc.write_bytes(trust([["11" * 20]]))
            nm.put_beside(gpu, tc, bundle, "de" * 20, revision=nm.REVISION)
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1",
                )

            # 6f. Empty 0-entry nm.MODULE -> fail-closed to Turnip
            tc.write_bytes(empty_tc)
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1",
                )

            # 6g. Missing Contents/Info.plist -> fail-closed to Turnip
            gpu.write_bytes(addon(BASE + [
                (nm.BUNDLE + "Contents/MacOS/NMAdrenoMetal", 0o755, b"\xcf\xfa\xed\xfe" + b"nm-macho"),
                (nm.NM_METADATA, 0o644, nm.make_gpu_build_metadata(nm.REVISION)),
            ]))
            tc.write_bytes(trust([["11" * 20, HASH]]))
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1",
                )

            # 6h. Unversioned pre-PR#483 bundle (missing GPUBundles/NMAdrenoMetal.gpu-build.json) -> fail-closed to Turnip
            gpu.write_bytes(addon(BASE + [
                (nm.BUNDLE + "Contents/Info.plist", 0o644, b"<plist/>"),
                (nm.BUNDLE + "Contents/MacOS/NMAdrenoMetal", 0o755, b"\xcf\xfa\xed\xfe" + b"nm-macho"),
            ]))
            tc.write_bytes(trust([["11" * 20, HASH]]))
            with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                self.assertEqual(
                    olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                    "gpuprobe=215 autologin=1",
                )

            # 6i. Missing Turnip fallback (NativeAdrenoMetal.primelist or NativeAdrenoMetal.bundle) -> fail-closed to Turnip
            nm_complete = [
                (nm.BUNDLE + "Contents/Info.plist", 0o644, b"<plist/>"),
                (nm.BUNDLE + "Contents/MacOS/NMAdrenoMetal", 0o755, b"\xcf\xfa\xed\xfe" + b"nm-macho"),
                (nm.NM_METADATA, 0o644, nm.make_gpu_build_metadata(nm.REVISION)),
            ]
            for missing_idx in (0, 1):
                gpu.write_bytes(addon(BASE[:missing_idx] + BASE[missing_idx + 1:] + nm_complete))
                with mock.patch.object(olb, "_load_pri_module", return_value=fake_pri):
                    self.assertEqual(
                        olb.resolve_ota_kernel_args("gpuprobe=215 agx-nmone=0 agx-nmv2=/ autologin=1", gpu, tc),
                        "gpuprobe=215 autologin=1",
                    )

        # 7. scripts/deploy_esp_kernel.sh end-to-end: fresh ESP, existing --slot next (Turnip->NM & NM->Turnip),
        #    and existing --slot stable --promote-stable (never clobbers macos-next or [ui] customizations)
        if sys.platform == "darwin":
            import shutil
            with tempfile.TemporaryDirectory() as td:
                td_p = Path(td)
                fake_repo = td_p / "repo"
                (fake_repo / "scripts").mkdir(parents=True)
                (fake_repo / "board/opd2515/configs").mkdir(parents=True)
                shutil.copy2(ROOT / "scripts/deploy_esp_kernel.sh", fake_repo / "scripts/deploy_esp_kernel.sh")
                for pyf in (ROOT / "scripts").glob("*.py"):
                    (fake_repo / "scripts" / pyf.name).symlink_to(pyf)
                shutil.copy2(ROOT / "board/opd2515/configs/unixnu.toml.template",
                             fake_repo / "board/opd2515/configs/unixnu.toml.template")
                out_base = fake_repo / "work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos"
                (out_base / "payload").mkdir(parents=True)
                (out_base / "package/Build/Out/AARCH64-DEBUG").mkdir(parents=True)
                (out_base / "tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64").mkdir(parents=True)
                (out_base / "payload/payload.img").write_bytes(b"stub-fat")
                (out_base / "payload/payload.json").write_text('{"kernel_args": "gpuprobe=215 autologin=1"}', encoding="utf-8")
                (out_base / "package/Build/Out/AARCH64-DEBUG/UniXNU.efi").write_bytes(b"efi-u")
                (out_base / "tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi").write_bytes(b"efi-d")

                # Build real ad-hoc 4K-signed NMAdrenoMetal binary so real codesign runs end-to-end
                real_nm_bundle = td_p / "NMAdrenoMetal.bundle"
                (real_nm_bundle / "Contents/MacOS").mkdir(parents=True)
                (real_nm_bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
                nm_exe = real_nm_bundle / "Contents/MacOS/NMAdrenoMetal"
                shutil.copyfile("/usr/bin/true", nm_exe)
                nm_exe.chmod(0o755)
                subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", str(nm_exe)],
                               check=True, capture_output=True)
                real_nm_hash = pri._codesign_cdhash(nm_exe)

                # Prepare fixture directory served by stub mcopy
                fixtures = td_p / "fixtures"
                fixtures.mkdir()
                for fname in ("kernel.macho", "kernel.macho.adt", "kernel.macho.vroot", "scratch-data.img"):
                    (fixtures / fname).write_bytes(fname.encode())
                bin_dir = td_p / "bin"
                bin_dir.mkdir()
                fake_mcopy = bin_dir / "mcopy"
                fake_mcopy.write_text(
                    f"#!/usr/bin/env bash\nset -euo pipefail\nsrc=\"${{3##*/}}\"\ncp \"{fixtures}/$src\" \"$4\"\n",
                    encoding="utf-8",
                )
                fake_mcopy.chmod(0o755)
                dep_env = dict(os.environ, PATH=f"{bin_dir}:{os.environ['PATH']}")

                def stage_payload(dual_driver: bool) -> None:
                    gpu_p = fixtures / "kernel.macho.gpuaddon"
                    tc_p = fixtures / "kernel.macho.trustcache"
                    gpu_p.write_bytes(addon(BASE))
                    tc_p.write_bytes(trust([["11" * 20]]))
                    if dual_driver:
                        nm.put_beside(gpu_p, tc_p, real_nm_bundle, real_nm_hash, revision=nm.REVISION)

                esp = td_p / "esp"
                toml_path = esp / "EFI/UniXNU/unixnu.toml"

                # 7a. Fresh ESP with Turnip-only payload -> creates unixnu.toml without agx-nm*
                stage_payload(dual_driver=False)
                r = subprocess.run(
                    ["bash", str(fake_repo / "scripts/deploy_esp_kernel.sh"), "--target", str(esp), "--slot", "next", "--apply"],
                    env=dep_env, capture_output=True, text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                entries = {e["id"]: e.get("args") for e in tomllib.loads(toml_path.read_text(encoding="utf-8"))["entry"]}
                self.assertEqual(entries["macos-stable"], "gpuprobe=215 autologin=1")
                self.assertEqual(entries["macos-next"], "gpuprobe=215 autologin=1")

                # Add a custom [ui] marker to verify slot patching preserves user config
                toml_path.write_text(toml_path.read_text(encoding="utf-8") + "\n# user-custom-marker\n", encoding="utf-8")

                # 7b. Existing ESP + --slot next with dual-driver payload -> ONLY macos-next upgraded to NativeMetal!
                stage_payload(dual_driver=True)
                r = subprocess.run(
                    ["bash", str(fake_repo / "scripts/deploy_esp_kernel.sh"), "--target", str(esp), "--slot", "next", "--apply"],
                    env=dep_env, capture_output=True, text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                txt = toml_path.read_text(encoding="utf-8")
                self.assertIn("# user-custom-marker", txt)
                entries = {e["id"]: e.get("args") for e in tomllib.loads(txt)["entry"]}
                self.assertEqual(entries["macos-next"], "gpuprobe=215 autologin=1 agx-nmone=0 agx-nmv2=/")
                self.assertEqual(entries["macos-stable"], "gpuprobe=215 autologin=1")

                # 7c. Existing ESP + --slot next with Turnip-only payload -> macos-next MUST fail-closed strip selectors!
                stage_payload(dual_driver=False)
                r = subprocess.run(
                    ["bash", str(fake_repo / "scripts/deploy_esp_kernel.sh"), "--target", str(esp), "--slot", "next", "--apply"],
                    env=dep_env, capture_output=True, text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                entries = {e["id"]: e.get("args") for e in tomllib.loads(toml_path.read_text(encoding="utf-8"))["entry"]}
                self.assertEqual(entries["macos-next"], "gpuprobe=215 autologin=1")
                self.assertEqual(entries["macos-stable"], "gpuprobe=215 autologin=1")

                # 7d. Existing ESP + --slot stable --promote-stable with dual-driver -> ONLY macos-stable upgraded, macos-next untouched!
                stage_payload(dual_driver=True)
                r = subprocess.run(
                    ["bash", str(fake_repo / "scripts/deploy_esp_kernel.sh"), "--target", str(esp),
                     "--slot", "stable", "--promote-stable", "--apply"],
                    env=dep_env, capture_output=True, text=True,
                )
                self.assertEqual(r.returncode, 0, r.stderr)
                txt = toml_path.read_text(encoding="utf-8")
                self.assertIn("# user-custom-marker", txt)
                entries = {e["id"]: e.get("args") for e in tomllib.loads(txt)["entry"]}
                self.assertEqual(entries["macos-stable"], "gpuprobe=215 autologin=1 agx-nmone=0 agx-nmv2=/")
                self.assertEqual(entries["macos-next"], "gpuprobe=215 autologin=1")

        # 8. nm.warm() covers all 4 states: Turnip-only -> builds, stale REVISION -> builds,
        #    matching REVISION -> skips, local_checkout=True -> skips; explicit expected_revision stays strict
        with tempfile.TemporaryDirectory() as td:
            unixnu = Path(td) / "UniXNU"
            runtime = unixnu / "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"
            runtime.mkdir(parents=True)
            (unixnu / "unixnu.local.toml").write_text("", encoding="utf-8")
            gpu = runtime / "opd2515-gpu-addon.bin"
            tc = runtime / "opd2515-owner-trust-gpu.bundle"
            bundle = Path(td) / "NMAdrenoMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
            (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(b"\xcf\xfa\xed\xfe" + b"nm-bin")

            # 8a. Turnip-only runtime -> warm builds pinned bundle
            gpu.write_bytes(addon(BASE))
            tc.write_bytes(trust([["11" * 20]]))
            with mock.patch.object(nm, "build_bundle", return_value=bundle) as bb:
                self.assertEqual(nm.warm(unixnu), bundle)
            bb.assert_called_once_with()

            # 8b. Stale REVISION (without checkout marker) -> warm rebuilds pinned bundle
            nm.put_beside(gpu, tc, bundle, HASH, revision="cc" * 20, local_checkout=False)
            with mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                    mock.patch.object(nm, "build_bundle", return_value=bundle) as bb:
                self.assertEqual(nm.warm(unixnu), bundle)
            bb.assert_called_once_with()

            # 8c. Local --checkout bundle (checkout=True) -> warm skips build_bundle,
            #     while explicit expected_revision=nm.REVISION still rejects mismatched SHA
            nm.put_beside(gpu, tc, bundle, HASH, revision="dd" * 20, local_checkout=True)
            with mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                    mock.patch.object(nm, "build_bundle", return_value=bundle) as bb:
                self.assertIsNone(nm.warm(unixnu))
                self.assertIsNone(nm.addon_nativemetal_trusted(gpu, tc, expected_revision=nm.REVISION))
                self.assertEqual(nm.addon_nativemetal_trusted(gpu, tc, expected_revision="dd" * 20), HASH)
            bb.assert_not_called()

            # 8d. Current trusted NativeMetal runtime -> warm skips build_bundle
            nm.put_beside(gpu, tc, bundle, HASH, revision=nm.REVISION)
            with mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                    mock.patch.object(nm, "build_bundle", return_value=bundle) as bb:
                self.assertIsNone(nm.warm(unixnu))
            bb.assert_not_called()

        # 9. cmd_build_gpu_and_trust(with_nativemetal=True): atomic rollback on failure AND dual-driver success path
        with tempfile.TemporaryDirectory() as td:
            unixnu = Path(td) / "UniXNU"
            runtime = unixnu / "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"
            plugin = unixnu / "build/adreno-metal-plugin-macos27"
            (plugin / "NativeAdrenoMetal.bundle/Contents/MacOS").mkdir(parents=True)
            (plugin / "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal").write_bytes(b"orig-turnip")
            (plugin / "trust.json").write_text('{"cdhash":"' + "11" * 20 + '","turnip_cdhash":"' + "22" * 20 + '"}', encoding="utf-8")
            airdrop_builder = unixnu / pri.AIRDROP_COMPAT_BUILDER_REL
            airdrop_builder.parent.mkdir(parents=True, exist_ok=True)
            airdrop_builder.write_text("# stub airdrop-compat builder\n", encoding="utf-8")
            runtime.mkdir(parents=True)
            (runtime / "opd2515-boot-shims.bin").write_bytes(b"")
            orig_gpu = b"EXISTING-GPU-ADDON-BYTES"
            orig_tc = b"EXISTING-TRUST-BUNDLE-BYTES"
            dst_gpu = runtime / "opd2515-gpu-addon.bin"
            dst_tc = runtime / "opd2515-owner-trust-gpu.bundle"
            dst_gpu.write_bytes(orig_gpu)
            dst_tc.write_bytes(orig_tc)

            nm_out = Path(td) / "nm-built"
            nm_bundle = nm_out / "NMAdrenoMetal.bundle"
            (nm_bundle / "Contents/MacOS").mkdir(parents=True)
            (nm_bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
            (nm_bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(b"\xcf\xfa\xed\xfe" + b"nm-built-bin")
            (nm_out / "build.txt").write_text(f"source={nm.REVISION}\n", encoding="utf-8")

            def fake_subproc(cmd, **kw):
                joined = " ".join(str(x) for x in cmd)
                if "airdrop-compat/build.py" in joined:
                    out_dylib = Path(cmd[2]) / pri.AIRDROP_COMPAT_ENTRY
                    out_dylib.parent.mkdir(parents=True, exist_ok=True)
                    out_dylib.write_bytes(b"airdrop-compat")
                elif "addon-add-dir.py" in joined:
                    Path(cmd[3]).write_bytes(b"staged-addon")
                elif "make-macos-autologin-addon.py" in joined:
                    Path(cmd[3]).write_bytes(addon(BASE))
                elif "trust-append-module.py" in joined:
                    Path(cmd[3]).write_bytes(trust([["11" * 20]]))
                return subprocess.CompletedProcess(cmd, 0)

            ns = pri.argparse.Namespace(
                unixnu=unixnu, build_plugin=False, force=False, user="macos:macos",
                ipsw=None, sim_dylibs_dir=None, camera_cdhash=[], forget_camera_cdhash=[],
                extra_cdhash=[], with_nativemetal=True,
            )
            # 9a. Failure path: existing runtime/ untouched byte-for-byte
            with mock.patch.object(pri.subprocess, "run", side_effect=fake_subproc), \
                    mock.patch.object(pri.subprocess, "check_output", return_value="/fake/sdk\n"), \
                    mock.patch.object(pri.shutil, "which", return_value=None), \
                    mock.patch.object(pri, "_codesign_cdhash", return_value=HASH), \
                    mock.patch.object(pri, "_fetch_ipsw_trustcaches", return_value=[]), \
                    mock.patch.object(pri, "_extract_addon_macho_cdhashes", return_value={pri.AIRDROP_COMPAT_ENTRY: "aa" * 20}), \
                    mock.patch.object(pri, "camera_cdhashes", return_value=set()), \
                    mock.patch.object(pri, "read_camera_record", return_value=[]), \
                    mock.patch.object(nm, "build_bundle", side_effect=RuntimeError("simulated nm build failure")):
                with self.assertRaisesRegex(RuntimeError, "simulated nm build failure"):
                    pri.cmd_build_gpu_and_trust(ns)
            self.assertEqual(dst_gpu.read_bytes(), orig_gpu)
            self.assertEqual(dst_tc.read_bytes(), orig_tc)

            # 9b. Success path: stages Turnip + NativeMetal + trust module atomically into runtime/
            with mock.patch.object(pri.subprocess, "run", side_effect=fake_subproc), \
                    mock.patch.object(pri.subprocess, "check_output", return_value="/fake/sdk\n"), \
                    mock.patch.object(pri.shutil, "which", return_value=None), \
                    mock.patch.object(pri, "_codesign_cdhash", return_value=HASH), \
                    mock.patch.object(pri, "_fetch_ipsw_trustcaches", return_value=[]), \
                    mock.patch.object(pri, "_extract_addon_macho_cdhashes", return_value={pri.AIRDROP_COMPAT_ENTRY: "aa" * 20}), \
                    mock.patch.object(pri, "camera_cdhashes", return_value=set()), \
                    mock.patch.object(pri, "read_camera_record", return_value=[]), \
                    mock.patch.object(pri, "ensure_root_policies", return_value={"trusted_key_sha256": "00" * 32}), \
                    mock.patch.object(nm, "build_bundle", return_value=nm_bundle), \
                    mock.patch.object(nm, "_codesign_cdhash", return_value=HASH):
                self.assertEqual(pri.cmd_build_gpu_and_trust(ns), 0)
            gmeta = pri.validate_gpu_addon(dst_gpu)
            self.assertTrue(gmeta["has_native_adreno_metal"])
            self.assertTrue(gmeta["has_nativemetal"])
            self.assertEqual(gmeta["nativemetal_component"], nm.REVISION)
            self.assertEqual(nm.trusted_hash(dst_tc.read_bytes()), HASH)

        # 10. companion_freshness.sync_companions forwards --without-nativemetal to build-gpu-and-trust
        import companion_freshness as cf
        with tempfile.TemporaryDirectory() as td:
            fake_repo = Path(td)
            (fake_repo / "scripts").mkdir()
            (fake_repo / "scripts/prepare_runtime_inputs.py").write_text("# stub\n", encoding="utf-8")
            (fake_repo / "inputs").mkdir()
            stale_cam = [cf.KitStatus("camera", "releases/companion/OPDCamera-kit.tar.zst", True, "stale")]
            seen_cmds = []
            def fake_cf_run(cmd, **kw):
                seen_cmds.append(cmd)
                return subprocess.CompletedProcess(cmd, 0)
            with mock.patch.object(cf, "check_companions", return_value=stale_cam), \
                    mock.patch.object(cf.subprocess, "run", side_effect=fake_cf_run):
                rc = cf.sync_companions(fake_repo, refresh_trust=True, without_nativemetal=True)
            self.assertEqual(rc, 0)
            self.assertTrue(any("build-gpu-and-trust" in c and "--without-nativemetal" in c for c in seen_cmds), seen_cmds)

    def test_select_switches_one_entry_and_returns(self):
        for eol in ("\n", "\r\n"):
            cfg = TEMPLATE.replace("@KERNEL_ARGS@", "gpuprobe=1 autologin=1").replace("\n", eol)
            on = nm.select(cfg, True)
            args = {e["id"]: e.get("args") for e in tomllib.loads(on)["entry"]}
            self.assertEqual(args["macos-next"], "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/")
            self.assertEqual(args["macos-stable"], "gpuprobe=1 autologin=1")
            self.assertEqual(nm.select(on, True), on)
            self.assertEqual(nm.select(on, False), cfg)
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "macos-stable")
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "tools")

    def test_added_beside_the_default_driver_and_removed_again(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc, bundle = Path(td) / "gpu", Path(td) / "trust", Path(td) / "NMAdrenoMetal.bundle"
            old_gpu, old_trust = addon(BASE), trust([["11" * 20, "22" * 20], ["33" * 20]])
            gpu.write_bytes(old_gpu)
            tc.write_bytes(old_trust)
            for version, cdhash in ((b"one", HASH), (b"two" * 50, "ab" * 20)):  # the second one takes the place of the first
                (bundle / "Contents/MacOS").mkdir(parents=True, exist_ok=True)
                (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
                (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(version)
                nm.put_beside(gpu, tc, bundle, cdhash)
                meta, tmeta = pri.validate_gpu_addon(gpu), pri.validate_trust_bundle(tc)
                self.assertTrue(meta["has_native_adreno_metal"])
                self.assertEqual(meta["entries"], [f[0] for f in BASE] + ["GPUBundles/NMAdrenoMetal.bundle/Contents/Info.plist",
                                                                          "GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal"])
                self.assertEqual(gpu.read_bytes()[24:len(old_gpu)], old_gpu[24:])  # every other member as it was
                self.assertIn(version, zlib.decompress(gpu.read_bytes()[gpu.read_bytes().rindex(b"\x78\xda"):]))
                self.assertEqual(tmeta["entries_per_module"], [2, 1, 1])
                self.assertEqual(nm.trusted_hash(tc.read_bytes()), cdhash)
                self.assertEqual(tc.read_bytes()[-24:], bytes.fromhex(cdhash) + b"\2\0\0\0")
            self.assertEqual(nm.addon_without(gpu.read_bytes()), old_gpu)
            self.assertEqual(nm.trust_without(tc.read_bytes()), old_trust)
            self.assertEqual(sorted(p.name for p in Path(td).iterdir()), ["NMAdrenoMetal.bundle", "gpu", "trust"])

    def test_no_way_back_no_driver(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc = Path(td) / "gpu", Path(td) / "trust"
            tc.write_bytes(trust([["11" * 20]]))
            for missing in (0, 1):
                gpu.write_bytes(addon(BASE[:missing] + BASE[missing + 1:]))
                before = gpu.read_bytes()
                with self.assertRaisesRegex(ValueError, "way back"):
                    nm.put_beside(gpu, tc, Path(td), HASH)
                self.assertEqual(gpu.read_bytes(), before)
                self.assertIsNone(nm.trusted_hash(tc.read_bytes()))

    def test_unpublished_source_stops_before_any_download(self):
        with mock.patch.object(nm, "REVISION", "NOT-PUBLISHED-YET"), mock.patch.object(nm.subprocess, "run") as run, \
                self.assertRaisesRegex(SystemExit, "not public yet"):
            nm.build_bundle()
        run.assert_not_called()
        self.assertRegex(nm.REVISION, r"^([0-9a-f]{40}|NOT-PUBLISHED-YET)$")  # never a branch or a short id

    def test_gpu_build_json_metadata_and_status_json(self):
        rev = "5b5e2af214cdce7d382ed4331344dbbbca9658a6"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            unixnu = root / "UniXNU"
            runtime = unixnu / "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"
            runtime.mkdir(parents=True)
            (unixnu / "unixnu.local.toml").write_text("", encoding="utf-8")
            gpu = runtime / "opd2515-gpu-addon.bin"
            tc = runtime / "opd2515-owner-trust-gpu.bundle"
            old_gpu, old_trust = addon(BASE), trust([["11" * 20]])
            gpu.write_bytes(old_gpu)
            tc.write_bytes(old_trust)

            out_dir = root / "build-5b5e2af214cd"
            bundle = out_dir / "NMAdrenoMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
            (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(b"nm-binary")
            (out_dir / "build.txt").write_text(f"source={rev}\n", encoding="utf-8")

            nm.put_beside(gpu, tc, bundle, HASH)
            meta = pri.validate_gpu_addon(gpu)
            self.assertTrue(meta["has_nativemetal"])
            self.assertEqual(meta["nativemetal_component"], rev)
            # Sidecar lives outside the signed bundle so no unsealed file is added inside NMAdrenoMetal.bundle/
            self.assertEqual(nm.NM_METADATA, "GPUBundles/NMAdrenoMetal.gpu-build.json")
            self.assertIn(nm.NM_METADATA, meta["entries"])
            bundle_entries = [e for e in meta["entries"] if e.startswith(nm.BUNDLE)]
            self.assertEqual(bundle_entries, [
                "GPUBundles/NMAdrenoMetal.bundle/Contents/Info.plist",
                "GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal",
            ])

            info = nm.status_info(unixnu)
            self.assertTrue(info["added"])
            self.assertTrue(info["trusted_ok"])
            self.assertEqual(info["component"], rev)
            self.assertEqual(info["trusted_cdhash"], HASH)

            # remove restores both runtime files byte-for-byte (including removing the sidecar)
            nm.remove(unixnu)
            self.assertEqual(gpu.read_bytes(), old_gpu)
            self.assertEqual(tc.read_bytes(), old_trust)

            # Fail-closed on invalid revision / malformed metadata
            with self.assertRaises(ValueError):
                nm.make_gpu_build_metadata("not-a-sha")
            with self.assertRaises(ValueError):
                nm.validate_gpu_build_metadata(b'{"backend":"turnip","component":"bad"}')

    def test_documents_name_the_pinned_source(self):
        source = nm.SOURCE.removesuffix(".git")
        for name in ("docs/BUILD_FROM_SOURCE.md", "NOTICE"):
            text = (ROOT / name).read_text(encoding="utf-8")
            self.assertTrue(source in text, f"{name} does not name {source}")
            for commit in re.findall(re.escape(source) + r"/(?:tree|blob|commit)/([0-9A-Za-z-]+)", text):
                self.assertEqual(commit, nm.REVISION, name)


if __name__ == "__main__":
    unittest.main()
