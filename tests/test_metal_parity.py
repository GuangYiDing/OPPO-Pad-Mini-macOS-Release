#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Gate C host unit tests for scripts/verify_metal_parity.py & tools/tablet/verify_metal_parity.mm."""
from __future__ import annotations

import argparse
import io
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import verify_metal_parity as vmp  # noqa: E402


# Authoritative real serial output verbatim from Opd2515GpuProbe.cpp:5526 & Opd2515AgxAccelerator.cpp:1516
REAL_SERIAL_BEFORE = """\
[gpu] up=1 chip=0x44050000 gpu_mhz=410 opp=5 gx=1 busy=0 busy_pct=2% dcvs=1 ifpc=1(96%) bw=0K issued=120 retired=120 irqs=120 lost=0 back=0 curSpace=1 spaces=2/32
[gpu] rptr=240 wptr=240 rbbm=0x00000000 int0=0x00000000 cpInt=0x00000000 CB0_FSR=0x00000000 FAR=0x000000000 dwake=0 cc=1(1/1/1/1)
[agx] cpulock=1 surfaces=18 (now 4, no room 0, refused 0, of these other memory 0) marks=120 asked=40 waited=12 late=0 all=480us longest=120us
[sys] snap: uptime_ms=101234 tsens_max_c=52.1 smmu_err=0
"""

REAL_SERIAL_AFTER_OK = """\
[gpu] up=1 chip=0x44050000 gpu_mhz=680 opp=7 gx=1 busy=0 busy_pct=8% dcvs=1 ifpc=1(88%) bw=0K issued=410 retired=410 irqs=410 lost=0 back=0 curSpace=1 spaces=2/32
[gpu] rptr=820 wptr=820 rbbm=0x00000000 int0=0x00000000 cpInt=0x00000000 CB0_FSR=0x00000000 FAR=0x000000000 dwake=0 cc=1(1/1/1/1)
[agx] cpulock=1 surfaces=42 (now 4, no room 0, refused 0, of these other memory 0) marks=390 asked=95 waited=30 late=0 all=1120us longest=180us
[sys] snap: uptime_ms=132000 tsens_max_c=61.4 smmu_err=0
"""


def _real_opdmark_report(gpu_score: float = 1000.0, display_score: float = 950.0, fail_count: int = 0) -> dict:
    """Real OPDMarkReport schema from tools/tablet/OPDMark/Sources/Core/BenchmarkModels.swift."""
    return {
        "schema_version": "1.0",
        "tool_version": "1.0",
        "mode": "standard",
        "summary": {
            "overall_score": (gpu_score + display_score) / 2.0,
            "category_scores": {"gpu": gpu_score, "display": display_score},
            "passed_count": 2 - fail_count,
            "fallback_count": 0,
            "skip_count": 0,
            "fail_count": fail_count,
            "total_count": 2,
            "certification": {
                "hardware_accel_verified": True,
                "zero_smmu_errors": True,
                "zero_audio_sleep_leak": True,
                "zero_memory_leak": True,
                "all_checksums_valid": fail_count == 0,
                "verdict": "PASS" if fail_count == 0 else "FAIL",
                "grade": "A",
                "notes": [],
            },
            "efficiency": {"avg_power_w": 4.2, "smmu_err_delta": 0},
        },
        "results": [
            {"id": "gpu_alu_fp32", "category": "gpu", "status": "FAIL" if fail_count else "PASS", "score": gpu_score},
            {"id": "display_120hz", "category": "display", "status": "PASS", "score": display_score},
        ],
    }


def _real_bench_low_fps(glass_fps: float = 118.0, scroll_fps: float = 119.0) -> dict:
    """Real bench_low_fps.py output schema from scripts/bench_low_fps.py:427-603."""
    return {
        "tag": "parity-lowfps",
        "results": [
            {"profile": "current", "label": "current/glass_blur", "scenario": "glass_blur",
             "app": {"avg_fps": glass_fps, "low1_fps": glass_fps - 4.0}, "fb_perf": {"distinct_fps": glass_fps}},
            {"profile": "current", "label": "current/scroll_list", "scenario": "scroll_list",
             "app": {"avg_fps": scroll_fps, "low1_fps": scroll_fps - 2.0}, "fb_perf": {"distinct_fps": scroll_fps}},
        ],
    }


def _real_daily_workload_report(power_mw: float = 4490.0, temp_max_c: float = 59.7, slo_passed: bool = True, smmu_err_max: int = 0) -> dict:
    """Real daily_workload.py report.json schema from scripts/daily_workload_lib.py:1314-1357."""
    return {
        "meta": {"scenario": "l2_multiapp_heavy"},
        "phases": [
            {
                "name": "steady",
                "samples": 60,
                "tsens_max_c": {"min": 54.0, "mean": temp_max_c - 2.0, "max": temp_max_c},
                "bat_sys_mw": {"min": power_mw - 200.0, "mean": power_mw, "max": power_mw + 300.0},
                "est_total_mw": {"min": power_mw - 200.0, "mean": power_mw, "max": power_mw + 300.0},
                "smmu_err_max": smmu_err_max,
            }
        ],
        "slo_result": {"passed": slo_passed, "failures": [] if slo_passed else ["power > slo"]},
    }


def _make_report(
    plugin: str,
    overrides: dict[str, str] | None = None,
    *,
    mode: str = "tablet",
    exit_code: int = 0,
    smmu_err: int | None = 0,
    gpu_lost_delta: int = 0,
    new_ips: int = 0,
    pid_drift: dict[str, list[int]] | None = None,
    companions: dict | None = None,
) -> dict:
    overrides = overrides or {}
    cases = []
    for cid in vmp.EXPECTED_PARITY_CASES:
        st = overrides.get(cid, "PASS")
        if st == "OMIT":
            continue
        cases.append({"id": cid, "status": st, "elapsed_ms": 12.5, "detail": f"mock-{st}"})
    serial_ok = (smmu_err == 0 and gpu_lost_delta == 0) if smmu_err is not None else True
    health_ok = (new_ips == 0 and not pid_drift)
    serial_after = (
        {"smmu_err": smmu_err, "tsens_max_c": 56.0, "gpu_lost": gpu_lost_delta, "gpu_back": 0, "cb0_fsr": 0}
        if smmu_err is not None
        else {}
    )
    return {
        "schema_version": "1.0",
        "mode": mode,
        "exit_code": exit_code,
        "ok": exit_code == 0 and all(c["status"] != "FAIL" for c in cases) and serial_ok and health_ok,
        "parity": {
            "device": {"name": "Qualcomm Adreno 829", "metal_plugin_name": plugin},
            "cases": cases,
            "ok": all(c["status"] != "FAIL" for c in cases),
        },
        "companions": companions or {},
        "serial_after": serial_after,
        "serial_check": {
            "ok": serial_ok,
            "failures": ([] if serial_ok else [f"smmu_err={smmu_err} gpu_lost_delta={gpu_lost_delta}"]),
            "deltas": {"gpu_lost_delta": gpu_lost_delta},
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
        # Phase B mainline default ON: agx-nm-epilogue defaults to 1 with agx-nm-epilogue=0 hot-fallback
        agx_txt = vmp.AGX_CPP.read_text(encoding="utf-8")
        self.assertIn('PE_parse_boot_argn("agx-nm-epilogue", &v, sizeof(v))', agx_txt)
        m_ep = agx_txt.split("agx_nm_epilogue(void)", 1)[1].split("}", 1)[0]
        self.assertIn("uint32_t v = 1;", m_ep)

    def test_upstream_vs_fork_abi_bit_collision_detection(self) -> None:
        # Synced Fork PR #2 (342da753) must have zero bit collisions with upstream 2ff51c48
        self.assertEqual(
            vmp.find_flag_bit_collisions(
                vmp.UPSTREAM_NATIVEMETAL_PARAMS_FLAGS,
                vmp.FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS,
            ),
            [],
        )
        audit = vmp.audit_abi_contracts()
        self.assertTrue(audit["ok"], audit)
        self.assertEqual(audit["upstream_vs_fork_collisions"], [])
        self.assertEqual(audit["warnings"], [])

        # Negative vector: pre-sync Fork layout (private bits on 9/10) must be caught on bits {9, 10}
        legacy_fork = {
            k: v
            for k, v in vmp.FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS.items()
            if k not in ("SCANOUT_CANCEL_RETURN", "DPU_UBWC_MODE_LO", "DPU_UBWC_MODE_HI", "UBWC_COMPANION_STATE")
        }
        legacy_fork["NM_ABI_FLAG_KERNEL_FULL_EPILOGUE"] = 1 << 9
        legacy_fork["NM_ABI_FLAG_WS_MARK"] = 1 << 10
        cols = vmp.find_flag_bit_collisions(vmp.UPSTREAM_NATIVEMETAL_PARAMS_FLAGS, legacy_fork)
        self.assertEqual({c["bit"] for c in cols}, {9, 10})
        with patch.object(vmp, "FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS", legacy_fork):
            bad_audit = vmp.audit_abi_contracts()
            self.assertFalse(bad_audit["ok"])
            self.assertEqual(len(bad_audit["upstream_vs_fork_collisions"]), 2)
            self.assertTrue(any("upstream vs fork NativeMetal bit" in e for e in bad_audit["errors"]))

    def test_l18_boot_args_budget_handles_comments_and_overflow(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            # Comment containing ']' and quotes inside kernel_args must not confuse parser
            commented = Path(td) / "commented.toml"
            commented.write_text(
                '[payload]\nkernel_args = [\n  # ignore ["fake] comment"\n  "cpus=8",\n  "gpu-addon=1",\n]\n',
                encoding="utf-8",
            )
            ok_res = vmp.audit_abi_contracts(board_toml=commented)
            self.assertTrue(ok_res["ok"], ok_res)
            self.assertEqual(ok_res["boot_args_bytes"]["base"], len("cpus=8 gpu-addon=1"))

            bad_toml = Path(td) / "overflow.toml"
            bad_toml.write_text('[payload]\nkernel_args = ["' + ("a" * 1005) + '"]\n', encoding="utf-8")
            bad_res = vmp.audit_abi_contracts(board_toml=bad_toml)
            self.assertFalse(bad_res["ok"])
            self.assertTrue(any("L-18 overflow" in e for e in bad_res["errors"]))

    def test_strip_mtlb_extended_header_layout_and_negative_bounds(self) -> None:
        def make_mtlb(fn_off: int, priv_zero: bool = False, corrupt_bc: int | None = None) -> bytes:
            fn_payload = b"FUNC_ENTRY_DATA!"
            fn_sz = len(fn_payload)
            entries_end = fn_off + 4 + fn_sz
            ext_hdr = b"ENDT"
            pub_off = entries_end + len(ext_hdr)
            pub_data = b"PUBMETA!"
            priv_data = b"" if priv_zero else b"PRVMETA!"
            priv_off = 0 if priv_zero else (pub_off + len(pub_data))
            bc_off = (pub_off + len(pub_data) + len(priv_data)) if corrupt_bc is None else corrupt_bc
            bc_data = b"BITCODE_PAYLOAD_BYTES"
            total = pub_off + len(pub_data) + len(priv_data) + len(bc_data)
            hdr = bytearray(max(88, fn_off))
            hdr[0:4] = b"MTLB"
            struct.pack_into("<HH", hdr, 6, 2, 4)
            struct.pack_into("<Q", hdr, 16, total)
            struct.pack_into("<8Q", hdr, 24, fn_off, fn_sz, pub_off, len(pub_data), priv_off, len(priv_data), bc_off, len(bc_data))
            return bytes(hdr) + struct.pack("<I", 1) + fn_payload + ext_hdr + pub_data + priv_data + bc_data

        # Standard v2.4 with 4-byte ENDT gap
        stripped = vmp.strip_mtlb_extended_header(make_mtlb(88))
        self.assertEqual(struct.unpack_from("<HH", stripped, 6), (2, 2))
        s_fn_off, s_fn_sz, s_pub_off, s_pub_sz, s_priv_off, s_priv_sz, s_bc_off, s_bc_sz = struct.unpack_from("<8Q", stripped, 24)
        self.assertEqual(s_pub_off, s_fn_off + 4 + s_fn_sz)
        self.assertEqual(stripped[s_pub_off:s_pub_off + s_pub_sz], b"PUBMETA!")
        self.assertEqual(stripped[s_priv_off:s_priv_off + s_priv_sz], b"PRVMETA!")
        self.assertEqual(stripped[s_bc_off:s_bc_off + s_bc_sz], b"BITCODE_PAYLOAD_BYTES")

        # Optional empty private_metadata (priv_off == 0) must stay 0 without unsigned underflow
        stripped_no_priv = vmp.strip_mtlb_extended_header(make_mtlb(88, priv_zero=True))
        _, _, _, _, np_priv_off, _, np_bc_off, np_bc_sz = struct.unpack_from("<8Q", stripped_no_priv, 24)
        self.assertEqual(np_priv_off, 0)
        self.assertEqual(stripped_no_priv[np_bc_off:np_bc_off + np_bc_sz], b"BITCODE_PAYLOAD_BYTES")

        # Corrupt fn_off < 88 and corrupt bc_off < pub_off must raise ValueError
        with self.assertRaises(ValueError):
            vmp.strip_mtlb_extended_header(make_mtlb(40))
        with self.assertRaises(ValueError):
            vmp.strip_mtlb_extended_header(make_mtlb(88, corrupt_bc=90))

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
        self.assertFalse(vmp.parse_parity_stdout("[PASS] P01_CoreImage_RuntimeKernel_Drawable (1.0 ms): ok\n")["ok"])
        # All-SKIP output (passed == 0) must fail closed, matching verify_metal_parity.mm exit rule
        all_skip = (
            "[SKIP] P01_CoreImage_RuntimeKernel_Drawable (0.10 ms): skipped\n"
            "=== SUMMARY: 0 passed, 0 failed, 1 skipped ===\n"
        )
        self.assertFalse(vmp.parse_parity_stdout(all_skip)["ok"])

    def test_real_kernel_serial_and_health_invariants_fail_closed(self) -> None:
        before_s = vmp.parse_serial_snapshot(REAL_SERIAL_BEFORE)
        after_s = vmp.parse_serial_snapshot(REAL_SERIAL_AFTER_OK)
        self.assertEqual(before_s["gpu_lost"], 0)
        self.assertEqual(before_s["cb0_fsr"], 0)
        self.assertEqual(before_s["cpulock_waited"], 12)
        self.assertEqual(after_s["cpulock_waited"], 30)

        ok_s = vmp.evaluate_serial_invariants(before_s, after_s)
        self.assertTrue(ok_s["ok"], ok_s)
        self.assertEqual(ok_s["deltas"]["cpulock_waited_delta"], 18)
        self.assertEqual(ok_s["deltas"]["gpu_lost_delta"], 0)

        # Healthy SM8845P SMMU500 CB0_FSR=0x00000400 (bit 10 FORMAT only, outside kFsrAll=0xc00001fe) must PASS
        self.assertTrue(vmp.evaluate_serial_invariants(before_s, dict(after_s, cb0_fsr=0x00000400))["ok"])

        # Fail closed on SMMU error, GPU restart (lost/back), CB0_FSR fault/missing, missing gpu status, thermal limit
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, smmu_err=1))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, gpu_lost=1))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, gpu_back=1))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, cb0_fsr=0x40000002))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, cb0_fsr=0x00000402))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, cb0_fsr=None))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, gpu_lost=None))["ok"])
        self.assertFalse(vmp.evaluate_serial_invariants(before_s, dict(after_s, tsens_max_c=95.5))["ok"])

        hb = {"pids": {d: (100 + i if d != "VTEncoderXPCService" else None) for i, d in enumerate(vmp.WATCHED_DAEMONS)}, "ips_count": 1}
        ha = {"pids": dict(hb["pids"], VTEncoderXPCService=999), "ips_count": 1}
        self.assertTrue(vmp.evaluate_system_health(hb, ha)["ok"])
        self.assertFalse(vmp.evaluate_system_health(hb, {"pids": dict(ha["pids"], WindowServer=777), "ips_count": 1})["ok"])
        self.assertFalse(vmp.evaluate_system_health(hb, dict(ha, ips_count=2))["ok"])

    def test_compare_reports_real_schemas_and_fail_closed_gates(self) -> None:
        comp_a = {
            "opdmark": _real_opdmark_report(gpu_score=1000.0, display_score=950.0),
            "gpubench": {"all_pass": True, "scenarios": [{"name": "blur_chain_offscreen", "pass": True, "timed": True, "wall_ms": {"p50": 10.0}}]},
            "glcheck": "PASS gl21-tri\nPASS gl41-mip\n",
            "bench_low_fps": _real_bench_low_fps(glass_fps=118.0, scroll_fps=119.0),
            "daily_workload": _real_daily_workload_report(power_mw=4490.0, temp_max_c=59.7),
        }
        comp_b_ok = {
            "opdmark": _real_opdmark_report(gpu_score=985.0, display_score=945.0),
            "gpubench": {"all_pass": True, "scenarios": [{"name": "blur_chain_offscreen", "pass": True, "timed": True, "wall_ms": {"p50": 10.2}}]},
            "glcheck": "PASS gl21-tri\nPASS gl41-mip\n",
            "bench_low_fps": _real_bench_low_fps(glass_fps=116.5, scroll_fps=118.5),
            "daily_workload": _real_daily_workload_report(power_mw=4420.0, temp_max_c=58.9),
        }
        a = _make_report("NativeAdrenoMetal", companions=comp_a)
        b_ok = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        res_go = vmp.compare_reports(a, b_ok)
        self.assertEqual(res_go["verdict"], "GO", res_go)
        self.assertIn("NMAdrenoMetal", vmp.render_compare_markdown(res_go))

        # 1. Parity regression / missing case / non-zero exit_code / all-SKIP / ok==False / invalid status -> NO_GO
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", overrides={"P01_CoreImage_RuntimeKernel_Drawable": "FAIL"}))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", overrides={"P04_DepthStencil_FeedbackRead": "OMIT"}))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", exit_code=139))["verdict"], "NO_GO")
        all_skip_map = {cid: "SKIP" for cid in vmp.EXPECTED_PARITY_CASES}
        a_skip = _make_report("NativeAdrenoMetal", overrides=all_skip_map)
        b_skip = _make_report("NMAdrenoMetal", overrides=all_skip_map)
        self.assertEqual(vmp.compare_reports(a_skip, b_skip)["verdict"], "NO_GO")
        b_parity_false = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_parity_false["parity"]["ok"] = False
        self.assertEqual(vmp.compare_reports(a, b_parity_false)["verdict"], "NO_GO")
        b_top_false = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_top_false["ok"] = False
        self.assertEqual(vmp.compare_reports(a, b_top_false)["verdict"], "NO_GO")
        a_one_skip = _make_report("NativeAdrenoMetal", overrides={"P06_XR10_WideColor_BGR10_XR": "SKIP"})
        b_bad_stat = _make_report("NMAdrenoMetal", overrides={"P06_XR10_WideColor_BGR10_XR": "ERROR"})
        self.assertEqual(vmp.compare_reports(a_one_skip, b_bad_stat)["verdict"], "NO_GO")

        # 2. Tablet run without serial verification (--no-serial) or missing serial_check / serial_after / health_check must fail closed
        b_noser = _make_report("NMAdrenoMetal", smmu_err=None, companions=comp_b_ok)
        self.assertEqual(vmp.compare_reports(a, b_noser)["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_noser, allow_no_serial=True)["verdict"], "GO")

        b_missing_ser = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_missing_ser.pop("serial_after")
        self.assertEqual(vmp.compare_reports(a, b_missing_ser)["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_missing_ser, allow_no_serial=True)["verdict"], "GO")

        b_missing_ser_chk = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_missing_ser_chk.pop("serial_check")
        self.assertEqual(vmp.compare_reports(a, b_missing_ser_chk)["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_missing_ser_chk, allow_no_serial=True)["verdict"], "GO")

        # Healthy SM8845P SMMU500 CB0_FSR=0x400 (bit 10 FORMAT only, outside kFsrAll=0xc00001fe) must PASS GO
        b_fsr_fmt = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_fsr_fmt["serial_after"]["cb0_fsr"] = 0x00000400
        self.assertEqual(vmp.compare_reports(a, b_fsr_fmt)["verdict"], "GO")

        # Fault bits set alongside bit 10 (0x402 = FORMAT + TF) or bit 30 (0x40000002) must block NO_GO
        b_fsr_fault_tf = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_fsr_fault_tf["serial_after"]["cb0_fsr"] = 0x00000402
        self.assertEqual(vmp.compare_reports(a, b_fsr_fault_tf)["verdict"], "NO_GO")

        b_fsr_fault = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_fsr_fault["serial_after"]["cb0_fsr"] = 0x40000002
        self.assertEqual(vmp.compare_reports(a, b_fsr_fault)["verdict"], "NO_GO")

        b_missing_health = _make_report("NMAdrenoMetal", companions=comp_b_ok)
        b_missing_health["health_check"] = None
        self.assertEqual(vmp.compare_reports(a, b_missing_health)["verdict"], "NO_GO")

        # 3. Stability failures (SMMU / GPU hang / IPS / PID drift) -> NO_GO
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", smmu_err=1))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", gpu_lost_delta=1))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", new_ips=1))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", pid_drift={"WindowServer": [120, 450]}))["verdict"], "NO_GO")

        # 4. Real companion regressions, missing scenarios, empty daily_workload & verify_macos_apis failures -> NO_GO
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, verify_macos_apis={"ok": False, "exit_code": 1})))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, verify_macos_apis={"ok": True})))["verdict"], "GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, opdmark=_real_opdmark_report(gpu_score=920.0))))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, opdmark={"ok": False, "exit_code": 1})))["verdict"], "NO_GO")
        bad_om_mod = _real_opdmark_report(gpu_score=1000.0)
        bad_om_mod["results"][0]["status"] = "FAIL"  # fail_count stays 0, module status is FAIL -> must fail closed
        self.assertFalse(vmp.extract_opdmark_summary(bad_om_mod)["ok"])
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, gpubench={"all_pass": True, "scenarios": [{"name": "blur_chain_offscreen", "pass": True, "wall_ms": {"p50": 11.0}}]})))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, glcheck="")))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, bench_low_fps=_real_bench_low_fps(glass_fps=100.0))))["verdict"], "NO_GO")
        # Dropped bench_low_fps scenario in Candidate B must block
        lf_drop = {"results": [_real_bench_low_fps()["results"][0]]}
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, bench_low_fps=lf_drop)))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, bench_low_fps={"ok": False, "exit_code": 2})))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, daily_workload=_real_daily_workload_report(power_mw=5100.0, temp_max_c=65.0))))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, daily_workload=_real_daily_workload_report(slo_passed=False))))["verdict"], "NO_GO")
        # Empty/unrecognized daily_workload JSON & slo_passed=False passthrough must fail closed (never silently GO)
        self.assertFalse(vmp.extract_daily_workload_summary({})["ok"])
        self.assertFalse(vmp.extract_daily_workload_summary({"phases": []})["ok"])
        self.assertFalse(vmp.extract_daily_workload_summary({"steady_power_w": 4.2, "tsens_max_c": 58.0, "slo_passed": False})["ok"])
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, daily_workload={})))["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, _make_report("NMAdrenoMetal", companions=dict(comp_b_ok, daily_workload={"phases": []})))["verdict"], "NO_GO")

        # Explicit empty {} and non-dict CLI overrides MUST NOT fall back to passing embedded companions
        self.assertEqual(vmp.compare_reports(a, b_ok, daily_b={})["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_ok, opdmark_b={})["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_ok, gpubench_b={})["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_ok, low_fps_b={})["verdict"], "NO_GO")
        for bad_val in ([], False, "error"):
            self.assertEqual(vmp.compare_reports(a, b_ok, opdmark_b=bad_val)["verdict"], "NO_GO")
            self.assertEqual(vmp.compare_reports(a, b_ok, gpubench_b=bad_val)["verdict"], "NO_GO")
            self.assertEqual(vmp.compare_reports(a, b_ok, low_fps_b=bad_val)["verdict"], "NO_GO")
            self.assertEqual(vmp.compare_reports(a, b_ok, daily_b=bad_val)["verdict"], "NO_GO")

        # daily_workload report with slo_result.passed=True but meta.invariants.ok=False (pid_drift/new_ips) must fail closed
        dw_inv_fail = _real_daily_workload_report(power_mw=4200.0, temp_max_c=57.0, slo_passed=True)
        dw_inv_fail["meta"] = {"invariants": {"ok": False, "pid_drift": {"WindowServer": [120, 456]}, "new_ips": 1, "smmu_err_delta": 0}}
        self.assertFalse(vmp.extract_daily_workload_summary(dw_inv_fail)["ok"])
        self.assertEqual(vmp.compare_reports(a, b_ok, daily_b=dw_inv_fail)["verdict"], "NO_GO")

        # Pre-normalized and raw list gpubench schemas must fail closed on failing/malformed scenarios
        self.assertFalse(vmp.extract_gpubench_summary({"all_pass": True, "scenarios": {}})["all_pass"])
        self.assertFalse(vmp.extract_gpubench_summary({"all_pass": True, "scenarios": {"s1": {"pass": False}}})["all_pass"])
        self.assertFalse(vmp.extract_gpubench_summary({"all_pass": True, "scenarios": [{"name": "s1", "pass": False}]})["all_pass"])
        self.assertFalse(vmp.extract_gpubench_summary({"all_pass": True, "scenarios": None})["all_pass"])
        self.assertFalse(vmp.extract_gpubench_summary({"all_pass": True, "scenarios": ["bad"]})["all_pass"])
        self.assertFalse(vmp.extract_gpubench_summary([])["all_pass"])
        self.assertEqual(vmp.compare_reports(a, b_ok, gpubench_b={"all_pass": True, "scenarios": {}})["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports(a, b_ok, gpubench_b={"all_pass": True, "scenarios": [{"name": "s1", "pass": False}]})["verdict"], "NO_GO")

        # Non-dict modules inside pre-normalized OPDMark and non-dict parity block must not crash
        self.assertFalse(vmp.extract_opdmark_summary({"ok": True, "modules": {"gpu": "FAIL"}})["ok"])
        self.assertEqual(vmp.compare_reports(a, b_ok, opdmark_b={"ok": True, "modules": {"gpu": "FAIL"}})["verdict"], "NO_GO")
        self.assertEqual(vmp.compare_reports({"parity": None}, b_ok)["verdict"], "BLOCKED")

        # 5. Missing parity cases -> BLOCKED
        self.assertEqual(vmp.compare_reports({"parity": {"cases": []}}, b_ok)["verdict"], "BLOCKED")

    def test_companion_helpers_daily_paths_and_comment_stripping(self) -> None:
        # companions_all_ok must catch any failing companion (including verify_macos_apis and gpubench)
        ok_all, failed_none = vmp.companions_all_ok({
            "verify_macos_apis": {"ok": True},
            "opdmark": {"ok": True},
            "gpubench": {"all_pass": True},
            "glcheck": {"ok": True},
            "bench_low_fps": {"ok": True},
            "daily_workload": {"ok": True},
        })
        self.assertTrue(ok_all)
        self.assertEqual(failed_none, [])

        ok_bad, failed_list = vmp.companions_all_ok({
            "verify_macos_apis": {"ok": False},
            "gpubench": {"all_pass": False},
            "opdmark": {"ok": True},
        })
        self.assertFalse(ok_bad)
        self.assertEqual(set(failed_list), {"verify_macos_apis", "gpubench"})

        # daily_workload.py writes to <out-dir>/<tag>/report.json and must forward --no-serial & absolute --out-dir
        with tempfile.TemporaryDirectory() as td:
            base = Path(td) / "daily"
            cmd = vmp.build_daily_workload_cmd(
                "v2_s1_native_120hz",
                dw_tag="nm-v2_s1-20260101-120000",
                dw_base_dir=base,
                host="macos@fe80::1%en1",
                no_serial=True,
            )
            self.assertIn("--no-serial", cmd)
            self.assertIn("--no-lease", cmd)
            self.assertIn("--host", cmd)
            out_dir_arg = cmd[cmd.index("--out-dir") + 1]
            self.assertTrue(Path(out_dir_arg).is_absolute())
            rep = vmp.daily_workload_report_path(Path(out_dir_arg), "nm-v2_s1-20260101-120000")
            self.assertEqual(rep, base.resolve() / "nm-v2_s1-20260101-120000" / "report.json")

        # sanitize_tag & make_daily_workload_tag block path traversal ('/' and '..') & deduplicate repeated scenarios
        self.assertNotIn("/", vmp.sanitize_tag("../../nm/r1"))
        self.assertNotIn("..", vmp.sanitize_tag("../../nm/r1"))
        t0 = vmp.make_daily_workload_tag("nm/tag", "../scripts/scenarios/l2_multiapp_heavy.json", "20260101-120000", index=0)
        t1 = vmp.make_daily_workload_tag("nm/tag", "../scripts/scenarios/l2_multiapp_heavy.json", "20260101-120000", index=1)
        self.assertNotIn("/", t0)
        self.assertNotIn("..", t0)
        self.assertNotEqual(t0, t1)

        # _run_on_device survives TimeoutExpired & malformed companion JSON, still collecting post-run telemetry & writing report
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            fake_bin = out_dir / "verify_metal_parity"
            fake_bin.write_bytes(b"fake")
            serial_calls: list[int] = []
            health_calls: list[int] = []

            def fake_serial():
                serial_calls.append(1)
                return vmp.parse_serial_snapshot(REAL_SERIAL_BEFORE if len(serial_calls) == 1 else REAL_SERIAL_AFTER_OK)

            def fake_health(_target):
                health_calls.append(1)
                return {"pids": {d: 100 + i for i, d in enumerate(vmp.WATCHED_DAEMONS)}, "ips_count": 0}

            def fake_subproc_timeout(cmd, **kwargs):
                if isinstance(cmd, list) and cmd[0] == "ssh" and "cat >" in cmd[-1]:
                    return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
                if isinstance(cmd, list) and cmd[0] == "ssh" and "--json" in cmd[-1] and "opd2515_mp_" in cmd[-1]:
                    raise subprocess.TimeoutExpired(cmd, 240, output="partial", stderr="hung")
                if isinstance(cmd, list) and len(cmd) > 1 and "bench_low_fps.py" in cmd[1]:
                    lf_tag = cmd[cmd.index("--tag") + 1]
                    (out_dir / f"{lf_tag}.json").write_text("[]", encoding="utf-8")
                    return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            ns_dev = argparse.Namespace(
                out_dir=out_dir, tag="../../nm/r1", host="fe80::1%en1", only=None,
                no_window=True, no_serial=False, json=False,
                with_macos_apis=False, with_opdmark=False, opdmark_bin="",
                with_gpubench=None, with_glcheck=None, with_low_fps=True,
                with_daily_workload=None,
            )
            with patch.object(vmp, "_read_serial_snapshot", side_effect=fake_serial), \
                 patch.object(vmp, "_read_remote_health", side_effect=fake_health), \
                 patch.object(vmp.subprocess, "run", side_effect=fake_subproc_timeout), \
                 redirect_stdout(io.StringIO()):
                rc_dev = vmp._run_on_device(ns_dev, fake_bin, None)
            self.assertEqual(rc_dev, 1)
            self.assertEqual(len(serial_calls), 2)
            self.assertEqual(len(health_calls), 2)
            safe_rep = out_dir / f"{vmp.sanitize_tag('../../nm/r1')}-report.json"
            self.assertTrue(safe_rep.is_file())
            rep_j = json.loads(safe_rep.read_text(encoding="utf-8"))
            self.assertEqual(rep_j["exit_code"], 124)
            self.assertFalse(rep_j["ok"])
            self.assertFalse(rep_j["companions"]["bench_low_fps"]["ok"])

        # _read_serial_snapshot survives TimeoutExpired / OSError and returns empty snapshot so evaluate_serial_invariants fails closed
        with patch.object(vmp.subprocess, "run", side_effect=subprocess.TimeoutExpired(["usb_console.py"], 30)):
            snap_to = vmp._read_serial_snapshot()
        self.assertEqual(snap_to, {})
        self.assertFalse(vmp.evaluate_serial_invariants({}, snap_to)["ok"])

        # Per-run unique remote temp paths avoid cross-run /tmp collisions
        p1 = vmp.make_remote_temp_paths()
        p2 = vmp.make_remote_temp_paths()
        self.assertNotEqual(p1["bin"], p2["bin"])
        self.assertNotEqual(p1["parity_json"], p2["parity_json"])

        # _run_local unlinks stale <tag>-parity-raw.json before running and falls back on malformed JSON
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            stale = out_dir / "t1-parity-raw.json"
            stale.write_text('{"ok": true, "passed": 16, "failed": 0, "cases": []}', encoding="utf-8")
            fake_bin = out_dir / "verify_metal_parity"
            fake_bin.write_bytes(b"fake")
            ns = argparse.Namespace(out_dir=out_dir, arch="arm64", tag="t1", only=None, no_window=True, json=False)

            def fake_run_crash(cmd, **kwargs):
                # Stale JSON must already be deleted before child runs
                self.assertFalse(stale.exists())
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="crash")

            with patch.object(vmp, "compile_parity_suite", return_value=fake_bin), \
                 patch.object(vmp, "build_mtlb22_fixture", return_value=None), \
                 patch.object(vmp.subprocess, "run", side_effect=fake_run_crash), \
                 redirect_stdout(io.StringIO()):
                rc = vmp._run_local(ns)
            self.assertEqual(rc, 1)
            rep_doc = json.loads((out_dir / "t1-report.json").read_text(encoding="utf-8"))
            self.assertFalse(rep_doc["ok"])
            self.assertFalse(rep_doc["parity"]["ok"])

        # run --with-macos-apis --json pre-build must redirect stdout to DEVNULL so JSON stdout is not corrupted
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            fake_bin = out_dir / "verify_metal_parity"
            fake_bin.write_bytes(b"fake")
            seen_calls: list[tuple[list[str], dict]] = []

            def fake_subproc(cmd, **kwargs):
                seen_calls.append((list(cmd), dict(kwargs)))
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

            with patch.object(vmp, "compile_parity_suite", return_value=fake_bin), \
                 patch.object(vmp, "build_mtlb22_fixture", return_value=None), \
                 patch.object(vmp, "_run_on_device", return_value=0), \
                 patch.object(vmp.subprocess, "run", side_effect=fake_subproc):
                rc = vmp.main(["run", "--no-lease", "--with-macos-apis", "--json", "--out-dir", td])
            self.assertEqual(rc, 0)
            self.assertEqual(len(seen_calls), 1)
            self.assertIn("--build-only", seen_calls[0][0])
            self.assertEqual(seen_calls[0][1].get("stdout"), subprocess.DEVNULL)

        # Quote-aware TOML comment stripping preserves '#' inside quoted values
        stripped = vmp._strip_toml_comments('a = "keep#hash" # drop comment\n# full comment\nb = \'also#keep\'\n')
        self.assertIn('"keep#hash"', stripped)
        self.assertIn("'also#keep'", stripped)
        self.assertNotIn("drop comment", stripped)
        self.assertNotIn("full comment", stripped)

        # Verify P05 and P15 explicitly reject IEEE-754 NaN/Inf via std::isfinite
        mm_src = (ROOT / "tools" / "tablet" / "verify_metal_parity.mm").read_text(encoding="utf-8")
        self.assertGreaterEqual(mm_src.count("std::isfinite("), 3)

    def test_lease_mode_and_ttl_helpers(self) -> None:
        # Deploying & running GPU/MPS parity workloads always requires exclusive-ui per device_lease.py
        ns_base = argparse.Namespace(no_serial=True, with_opdmark=False, with_low_fps=False, with_daily_workload=None, with_macos_apis=False, with_gpubench=None, with_glcheck=None)
        self.assertTrue(vmp.need_exclusive_lease(ns_base))
        self.assertEqual(vmp.compute_lease_ttl(ns_base), 600)

        # Adding companion suites extends TTL appropriately
        ns_ex = argparse.Namespace(no_serial=True, with_opdmark=True, with_low_fps=True, with_daily_workload="v2_s1_native_120hz,l2_multiapp_heavy", with_macos_apis=True, with_gpubench=None, with_glcheck=None)
        self.assertTrue(vmp.need_exclusive_lease(ns_ex))
        self.assertGreaterEqual(vmp.compute_lease_ttl(ns_ex), 2400)

    def test_verify_metal_parity_mm_compiles_on_darwin(self) -> None:
        if sys.platform != "darwin":
            self.skipTest("Objective-C++ Metal frameworks only available on macOS")
        with tempfile.TemporaryDirectory() as td:
            out_bin = vmp.compile_parity_suite(Path(td) / "verify_metal_parity")
            self.assertTrue(out_bin.is_file())


if __name__ == "__main__":
    unittest.main()
