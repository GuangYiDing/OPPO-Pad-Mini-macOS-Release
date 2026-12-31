#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Gate C host unit tests for scripts/verify_metal_parity.py & tools/tablet/verify_metal_parity.mm."""
from __future__ import annotations

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import verify_metal_parity as vmp  # noqa: E402


def _make_report(
    plugin: str,
    overrides: dict[str, str] | None = None,
    *,
    smmu_err: int = 0,
    gpu_faults_delta: int = 0,
    new_ips: int = 0,
    pid_drift: dict[str, list[int]] | None = None,
    companions: dict | None = None,
) -> dict:
    overrides = overrides or {}
    cases = []
    for cid in vmp.EXPECTED_PARITY_CASES:
        st = overrides.get(cid, "PASS")
        cases.append({"id": cid, "status": st, "elapsed_ms": 12.5, "detail": f"mock-{st}"})
    serial_ok = (smmu_err == 0 and gpu_faults_delta == 0)
    health_ok = (new_ips == 0 and not pid_drift)
    return {
        "schema_version": "1.0",
        "ok": all(c["status"] != "FAIL" for c in cases) and serial_ok and health_ok,
        "parity": {
            "device": {"name": "Qualcomm Adreno 829", "metal_plugin_name": plugin},
            "cases": cases,
            "ok": all(c["status"] != "FAIL" for c in cases),
        },
        "companions": companions or {},
        "serial_after": {"smmu_err": smmu_err, "tsens_max_c": 56.0, "gpu_faults": gpu_faults_delta},
        "serial_check": {
            "ok": serial_ok,
            "failures": ([] if serial_ok else [f"smmu_err={smmu_err} gpu_faults_delta={gpu_faults_delta}"]),
            "deltas": {"gpu_faults_delta": gpu_faults_delta},
        },
        "health_check": {
            "ok": health_ok,
            "pid_drift": pid_drift or {},
            "new_ips": new_ips,
            "failures": ([] if health_ok else [f"new_ips={new_ips} pid_drift={pid_drift}"]),
        },
    }


class MetalParityHostTests(unittest.TestCase):
    def test_abi_audit_passes_on_repo_and_pins_exact_bitmasks(self) -> None:
        res = vmp.audit_abi_contracts()
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["parity_case_count"], 16)
        self.assertLessEqual(res["boot_args_bytes"]["with_nativemetal"], 1019)
        # Independent ABI v2 specification bit values (UniXNU NativeAdrenoABI.h + OPD2515 SurfaceLockWaits)
        expected = {
            "kAGXParamsHostImport": 1,
            "kAGXParamsOwnedCoherent": 2,
            "kAGXParamsSubmitManifest": 8,
            "kAGXParamsManifestSeed": 16,
            "kAGXParamsStatusPage": 32,
            "kAGXParamsManifestFlex": 64,
            "kAGXParamsSurfaceLockWaits": 1 << 24,
            "kAGXParamsKernelFullEpilogue": 1 << 25,
        }
        for k, v in expected.items():
            self.assertEqual(res["kernel_flags"].get(k), v, k)
        # Hot-Toggle safety: agx-nm-epilogue must default OFF (uint32_t v = 0) in Opd2515AgxAccelerator.cpp
        agx_txt = vmp.AGX_CPP.read_text(encoding="utf-8")
        self.assertIn('PE_parse_boot_argn("agx-nm-epilogue", &v, sizeof(v))', agx_txt)
        m_ep = agx_txt.split("agx_nm_epilogue(void)", 1)[1].split("}", 1)[0]
        self.assertIn("uint32_t v = 0;", m_ep)

    def test_upstream_vs_fork_abi_bit_collision_detection(self) -> None:
        cols = vmp.find_flag_bit_collisions(
            vmp.UPSTREAM_NATIVEMETAL_PARAMS_FLAGS,
            vmp.FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS,
        )
        bits = {c["bit"] for c in cols}
        # Must catch the real Bit 9 (512) and Bit 10 (1024) collisions documented for Milestone 2
        self.assertEqual(bits, {9, 10})

        # Once fork private bits are moved >= 25 (Milestone 2 fix), collisions drop to zero
        remapped_fork = dict(vmp.FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS)
        remapped_fork["NM_ABI_FLAG_KERNEL_FULL_EPILOGUE"] = 1 << 25
        remapped_fork["NM_ABI_FLAG_WS_MARK"] = 1 << 26
        self.assertEqual(vmp.find_flag_bit_collisions(vmp.UPSTREAM_NATIVEMETAL_PARAMS_FLAGS, remapped_fork), [])

    def test_l18_boot_args_overflow_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bad_toml = Path(td) / "board.toml"
            bad_toml.write_text('kernel_args = ["' + ("a" * 1005) + '"]\n', encoding="utf-8")
            res = vmp.audit_abi_contracts(board_toml=bad_toml)
            self.assertFalse(res["ok"])
            self.assertTrue(any("L-18 overflow" in e for e in res["errors"]))

    def test_strip_mtlb_extended_header_produces_valid_v22_layout(self) -> None:
        # Build an independent synthetic MTLB 2.4 binary with a 4-byte 'ENDT' extended header gap
        fn_off = 88
        fn_payload = b"FUNC_ENTRY_DATA!"  # 16 bytes
        fn_sz = len(fn_payload)
        entries_end = fn_off + 4 + fn_sz  # 108
        ext_hdr = b"ENDT"  # 4-byte extended header gap
        pub_off = entries_end + len(ext_hdr)  # 112
        pub_data = b"PUBMETA!"  # 8 bytes
        priv_off = pub_off + len(pub_data)  # 120
        priv_data = b"PRVMETA!"  # 8 bytes
        bc_off = priv_off + len(priv_data)  # 128
        bc_data = b"BITCODE_PAYLOAD_BYTES"  # 21 bytes
        total = bc_off + len(bc_data)

        hdr = bytearray(88)
        hdr[0:4] = b"MTLB"
        struct.pack_into("<HH", hdr, 6, 2, 4)
        struct.pack_into("<Q", hdr, 16, total)
        struct.pack_into("<8Q", hdr, 24, fn_off, fn_sz, pub_off, len(pub_data), priv_off, len(priv_data), bc_off, len(bc_data))
        raw = bytes(hdr) + struct.pack("<I", 1) + fn_payload + ext_hdr + pub_data + priv_data + bc_data

        stripped = vmp.strip_mtlb_extended_header(raw)
        self.assertEqual(len(stripped), total - 4)
        self.assertEqual(struct.unpack_from("<HH", stripped, 6), (2, 2))
        self.assertEqual(struct.unpack_from("<Q", stripped, 16)[0], len(stripped))
        s_fn_off, s_fn_sz, s_pub_off, s_pub_sz, s_priv_off, s_priv_sz, s_bc_off, s_bc_sz = struct.unpack_from("<8Q", stripped, 24)
        self.assertEqual(s_pub_off, s_fn_off + 4 + s_fn_sz)  # zero extended-header gap
        self.assertEqual(stripped[s_pub_off:s_pub_off + s_pub_sz], pub_data)
        self.assertEqual(stripped[s_priv_off:s_priv_off + s_priv_sz], priv_data)
        self.assertEqual(stripped[s_bc_off:s_bc_off + s_bc_sz], bc_data)

    def test_parse_parity_stdout_and_fail_closed(self) -> None:
        txt = (
            "=== OPD2515 Metal Backend Parity Suite ===\n"
            "Device: Qualcomm Adreno 829 | Plugin: NMAdrenoMetal (NMAdrenoMetalDevice) | Cores: 4\n"
            "[PASS] P01_CoreImage_RuntimeKernel_Drawable (12.34 ms): maxErr=0/255\n"
            "[SKIP] P06_XR10_WideColor_BGR10_XR (0.50 ms): fallback\n"
            "=== SUMMARY: 1 passed, 0 failed, 1 skipped ===\n"
        )
        parsed = vmp.parse_parity_stdout(txt)
        self.assertTrue(parsed["ok"])
        self.assertEqual(parsed["device"]["metal_plugin_name"], "NMAdrenoMetal")
        self.assertEqual(parsed["passed"], 1)
        self.assertEqual(parsed["skipped"], 1)

        # Truncated output without SUMMARY fails closed
        self.assertFalse(vmp.parse_parity_stdout("[PASS] P01_CoreImage_RuntimeKernel_Drawable (1.0 ms): ok\n")["ok"])

    def test_serial_and_health_invariants_fail_closed(self) -> None:
        before_s = vmp.parse_serial_snapshot("[gpu] faults=0 cpulock_waits=10\n[sys] snap: tsens_max_c=52.1 smmu_err=0\n")
        after_s = vmp.parse_serial_snapshot("[gpu] faults=0 cpulock_waits=24\n[sys] snap: tsens_max_c=61.4 smmu_err=0\n")
        ok_s = vmp.evaluate_serial_invariants(before_s, after_s)
        self.assertTrue(ok_s["ok"], ok_s)
        self.assertEqual(ok_s["deltas"]["cpulock_waits_delta"], 14)

        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, smmu_err=1))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, gpu_faults=1))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, tsens_max_c=95.5))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, smmu_err=None))["ok"])

        hb = {"pids": {d: (100 + i if d != "VTEncoderXPCService" else None) for i, d in enumerate(vmp.WATCHED_DAEMONS)}, "ips_count": 1}
        ha = {"pids": dict(hb["pids"], VTEncoderXPCService=999), "ips_count": 1}
        self.assertTrue(vmp.evaluate_system_health(hb, ha)["ok"])
        self.assertFalse(vmp.evaluate_system_health(hb, {"pids": dict(ha["pids"], WindowServer=777), "ips_count": 1})["ok"])
        self.assertFalse(vmp.evaluate_system_health(hb, dict(ha, ips_count=2))["ok"])

    def test_compare_reports_go_nogo_and_blocked_gates(self) -> None:
        comp_a = {
            "opdmark": {"modules": {"gpu": {"status": "PASS", "score": 1000.0}}},
            "gpubench": {"all_pass": True, "scenarios": {"blur_chain_offscreen": {"pass": True, "wall_p50_ms": 10.0}}},
            "glcheck": {"passed": 80, "failed": 0},
            "bench_low_fps": {"scenarios": {"glass_blur": {"fps": 118.0}}},
            "daily_workload": {"steady_power_w": 4.49, "tsens_max_c": 59.7},
        }
        comp_b_ok = {
            "opdmark": {"modules": {"gpu": {"status": "PASS", "score": 985.0}}},  # -1.5% within 3% noise
            "gpubench": {"all_pass": True, "scenarios": {"blur_chain_offscreen": {"pass": True, "wall_p50_ms": 10.2}}},
            "glcheck": {"passed": 80, "failed": 0},
            "bench_low_fps": {"scenarios": {"glass_blur": {"fps": 116.5}}},
            "daily_workload": {"steady_power_w": 4.42, "tsens_max_c": 58.9},
        }
        a = _make_report("NativeAdrenoMetal", companions=comp_a)
        b_ok = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        res_go = vmp.compare_reports(a, b_ok)
        self.assertEqual(res_go["verdict"], "GO", res_go)
        self.assertIn("NMAdrenoMetal", vmp.render_compare_markdown(res_go))

        # 1. Single parity regression -> NO_GO
        b_reg = _make_report("NMAdrenoMetal", overrides={"P01_CoreImage_RuntimeKernel_Drawable": "FAIL"})
        self.assertEqual(vmp.compare_reports(a, b_reg)["verdict"], "NO_GO")

        # 2. Stability failure (SMMU / IPS / PID drift) -> NO_GO
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", smmu_err=1))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", new_ips=1))["verdict"], "NO_GO")
        self.assertEqual(
            vmp.compare_reports(a, _make_report("NMAdrenoMetal", pid_drift={"WindowServer": [120, 450]}))["verdict"],
            "NO_GO",
        )

        # 3. Performance regression (>3%) on OPDMark / gpubench / bench_low_fps -> NO_GO
        comp_slow_om = dict(comp_b_ok, opdmark={"modules": {"gpu": {"status": "PASS", "score": 920.0}}})
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=comp_slow_om))["verdict"], "NO_GO")
        comp_slow_gb = dict(comp_b_ok, gpubench={"all_pass": True, "scenarios": {"blur_chain_offscreen": {"pass": True, "wall_p50_ms": 11.0}}})
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=comp_slow_gb))["verdict"], "NO_GO")
        comp_slow_fps = dict(comp_b_ok, bench_low_fps={"scenarios": {"glass_blur": {"fps": 100.0}}})
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=comp_slow_fps))["verdict"], "NO_GO")

        # 4. Power/thermal SLO breach -> NO_GO
        comp_hot = dict(comp_b_ok, daily_workload={"steady_power_w": 5.1, "tsens_max_c": 65.0})
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=comp_hot))["verdict"], "NO_GO")

        # 5. Missing cases -> BLOCKED
        self.assertEqual(vmp.compare_reports({"parity": {"cases": []}}, b_ok)["verdict"], "BLOCKED")

    def test_verify_metal_parity_mm_compiles_on_darwin(self) -> None:
        if sys.platform != "darwin":
            self.skipTest("Objective-C++ Metal frameworks only available on macOS")
        with tempfile.TemporaryDirectory() as td:
            out_bin = vmp.compile_parity_suite(Path(td) / "verify_metal_parity")
            self.assertTrue(out_bin.is_file())


if __name__ == "__main__":
    unittest.main()
