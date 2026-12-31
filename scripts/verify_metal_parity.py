#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""AdrenoMetal -> NativeMetal A/B Parity Verification & Go/No-Go Diff Suite for OPD2515.

Provides:
  build        Compile & ad-hoc sign `tools/tablet/verify_metal_parity.mm` on the Mac host
               (outside any device lease) and generate a fresh pre-2.3 MTLB 2.2 fixture
               (zero extended-header gap) via `xcrun metal`/`metallib`.
  run-local    Run the parity suite on the local Apple Silicon Mac host as an independent
               Apple Metal golden baseline.
  run          Acquire `device_lease.py`, collect pre/post kernel serial (`sys snap`,
               `gpu agx`, `gpu status`) and macOS health (`pid_drift`, `new_ips`, active
               Metal plugin), execute `verify_metal_parity` (plus optional L2/L4 companion
               suites: OPDMark, nm-gpubench, nm-glcheck, verify_macos_apis, bench_low_fps,
               daily_workload), and emit a unified JSON + Markdown report.
  compare      Offline A/B comparison of two report bundles (Baseline A vs Candidate B) with
               deterministic `GO` / `NO_GO` / `BLOCKED` gate evaluation.
  audit-abi    Offline mechanical audit of `Opd2515AgxAccelerator.cpp` `kAGXParams*` flags vs
               upstream `UniXNU/NativeMetal` and fork `GuangYiDing/NativeMetal` bit maps, plus
               `board.toml` L-18 boot-arg budget check and P01..P16 case completeness.

Zero third-party Python dependencies (Python 3.9+ stdlib only).
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SRC_MM = ROOT / "tools" / "tablet" / "verify_metal_parity.mm"
AGX_CPP = ROOT / "board" / "opd2515" / "package" / "Opd2515AgxAccelerator.cpp"
BOARD_TOML = ROOT / "board" / "opd2515" / "board.toml"
DEFAULT_OUT_DIR = ROOT / "out" / "verify-metal-parity"
REMOTE_BIN = "/tmp/opd2515_verify_metal_parity"
REMOTE_MTLB22 = "/tmp/opd2515_parity_v22.metallib"

MAX_BOOT_ARGS_BYTES = 1019  # docs/LESSONS_LEARNED.md L-18 (CommandLine[1024] limit)
NM_SELECTOR_SUFFIX = " agx-nmone=0 agx-nmv2=/"

FRAMEWORKS = (
    "Foundation",
    "Metal",
    "MetalPerformanceShaders",
    "CoreImage",
    "CoreGraphics",
    "CoreVideo",
    "IOSurface",
    "ImageIO",
    "QuartzCore",
    "IOKit",
    "UniformTypeIdentifiers",
)

WATCHED_DAEMONS = (
    "WindowServer",
    "OPDTouchControl",
    "coreaudiod",
    "VTEncoderXPCService",
    "VTDecoderXPCService",
)

EXPECTED_PARITY_CASES = (
    "P01_CoreImage_RuntimeKernel_Drawable",
    "P02_Pre23_MTLB_NoExtendedHeader",
    "P03_RefusedCB_MTLSharedEvent_Advance",
    "P04_DepthStencil_FeedbackRead",
    "P05_ArgumentEncoder_GpuResourceID_ImageIO",
    "P06_XR10_WideColor_BGR10_XR",
    "P07_FamilyCapabilities_Flutter_Weather",
    "P08_IOSurface_SurfaceLockWaits_SeedCoherence",
    "P09_SkyLight_Capture_Sync",
    "P10_GlassBlur_MultiSurface_ManifestFlex",
    "P11_HonestSampleCounts_MSAA_Resolve",
    "P12_Viewport_DepthRange_Clamp",
    "P13_ShaderCache_Warm_vs_Cold_And_Concurrent",
    "P14_YCbCr_BiPlanar_CVPixelBufferPool_Reuse",
    "P15_SimdMatrix_MPS_Compute_Accuracy",
    "P16_Compute_SerialOrder_And_TextureBarrier",
)

# Authoritative upstream UniXNU/NativeMetal (2ff51c48) abi.rs::params_flags bit mask map.
UPSTREAM_NATIVEMETAL_PARAMS_FLAGS: dict[str, int] = {
    "HOST_IMPORT": 1 << 0,
    "OWNED_COHERENT": 1 << 1,
    "MEMORY_PRESSURE": 1 << 2,
    "SUBMIT_MANIFEST": 1 << 3,
    "SUBMIT_MANIFEST_SEED": 1 << 4,
    "STATUS_PAGE": 1 << 5,
    "SUBMIT_MANIFEST_FLEX": 1 << 6,
    "IMPORT_RW_COHERENT": 1 << 7,
    "IMPORT_UNCACHED_PROBE": 1 << 8,
    "SCANOUT_CANCEL_RETURN": 1 << 9,
    "DPU_UBWC_MODE_LO": 1 << 10,
    "DPU_UBWC_MODE_HI": 1 << 11,
    "UBWC_COMPANION_STATE": 1 << 12,
}

# Authoritative fork GuangYiDing/NativeMetal (opd2515 @ 5b5e2af2) abi.rs::params_flags bit mask map.
FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS: dict[str, int] = {
    "HOST_IMPORT": 1 << 0,
    "OWNED_COHERENT": 1 << 1,
    "MEMORY_PRESSURE": 1 << 2,
    "SUBMIT_MANIFEST": 1 << 3,
    "SUBMIT_MANIFEST_SEED": 1 << 4,
    "STATUS_PAGE": 1 << 5,
    "SUBMIT_MANIFEST_FLEX": 1 << 6,
    "IMPORT_RW_COHERENT": 1 << 7,
    "IMPORT_UNCACHED_PROBE": 1 << 8,
    "NM_ABI_FLAG_KERNEL_FULL_EPILOGUE": 1 << 9,
    "NM_ABI_FLAG_WS_MARK": 1 << 10,
    "SURFACE_LOCK_WAITS": 1 << 24,
}

# Target collision-free OPD2515 high-bit private ABI flags (>= bit 24, outside upstream bits 0..12).
OPD2515_PRIVATE_PARAMS_FLAGS: dict[str, int] = {
    "SURFACE_LOCK_WAITS": 1 << 24,
    "NM_ABI_FLAG_KERNEL_FULL_EPILOGUE": 1 << 25,
    "NM_ABI_FLAG_WS_MARK": 1 << 26,
}

# Mapping from kernel Opd2515AgxAccelerator.cpp kAGXParams* names to canonical ABI names.
KERNEL_TO_CANONICAL_FLAG_MAP: dict[str, str] = {
    "kAGXParamsHostImport": "HOST_IMPORT",
    "kAGXParamsOwnedCoherent": "OWNED_COHERENT",
    "kAGXParamsSubmitManifest": "SUBMIT_MANIFEST",
    "kAGXParamsManifestSeed": "SUBMIT_MANIFEST_SEED",
    "kAGXParamsStatusPage": "STATUS_PAGE",
    "kAGXParamsManifestFlex": "SUBMIT_MANIFEST_FLEX",
    "kAGXParamsSurfaceLockWaits": "SURFACE_LOCK_WAITS",
    "kAGXParamsKernelFullEpilogue": "NM_ABI_FLAG_KERNEL_FULL_EPILOGUE",
}

RE_CASE = re.compile(r"^\[(PASS|FAIL|SKIP)\]\s+(\S+)\s+\(([0-9.]+)\s+ms\):\s*(.*)$")
RE_SUMMARY = re.compile(r"^=== SUMMARY:\s+(\d+)\s+passed,\s+(\d+)\s+failed,\s+(\d+)\s+skipped\s+===$")
RE_DEVICE = re.compile(r"^Device:\s*(.*?)\s*\|\s*Plugin:\s*(\S+)\s+\(([^)]*)\)\s*\|\s*Cores:\s*(\S+)")
RE_SYS_SNAP = re.compile(r"\[sys\]\s+snap:.*?\btsens_max_c=([0-9.]+).*?\bsmmu_err=(\d+)")
RE_SYS_SNAP_SMMU_ONLY = re.compile(r"\[sys\]\s+snap:.*?\bsmmu_err=(\d+)")
RE_GPU_FAULTS = re.compile(r"\bfaults?=(\d+)")
RE_GPU_CPULOCK = re.compile(r"\bcpulock(?:_waits)?=(\d+)")
RE_AGX_FLAG_LINE = re.compile(
    r"\b(kAGXParams[A-Za-z0-9_]+)\s*=\s*((?:1u?\s*<<\s*\d+)|(?:0x[0-9a-fA-F]+u?)|(?:\d+u?))"
)


# ---------------------------------------------------------------------------
# Pure Parsers & Static ABI / Boot-Arg Audits (Gate C host-tested)
# ---------------------------------------------------------------------------


def _parse_c_uint_expr(expr: str) -> int:
    s = expr.strip().rstrip("uUlL")
    m = re.fullmatch(r"1u?\s*<<\s*(\d+)", s)
    if m:
        return 1 << int(m.group(1))
    return int(s, 0)


def parse_kernel_agx_params_flags(cpp_text: str) -> dict[str, int]:
    """Extract `kAGXParams* = <val>` bit definitions from Opd2515AgxAccelerator.cpp."""
    found: dict[str, int] = {}
    for m in RE_AGX_FLAG_LINE.finditer(cpp_text):
        found[m.group(1)] = _parse_c_uint_expr(m.group(2))
    return found


def find_flag_bit_collisions(
    table_a: dict[str, int],
    table_b: dict[str, int],
) -> list[dict[str, Any]]:
    """Return all bit positions where two ABI flag tables assign different names to the same bit."""
    collisions: list[dict[str, Any]] = []
    for name_a, mask_a in sorted(table_a.items()):
        for name_b, mask_b in sorted(table_b.items()):
            shared = mask_a & mask_b
            if shared and name_a != name_b:
                collisions.append({
                    "mask": shared,
                    "bit": (shared & -shared).bit_length() - 1,
                    "left": name_a,
                    "right": name_b,
                })
    return collisions


def audit_abi_contracts(
    agx_cpp: Path = AGX_CPP,
    board_toml: Path = BOARD_TOML,
    src_mm: Path = SRC_MM,
) -> dict[str, Any]:
    """Audit kernel kAGXParams* bits, upstream vs fork collisions, L-18 boot-args, and P01..P16 catalog."""
    errors: list[str] = []
    warnings: list[str] = []

    cpp_text = agx_cpp.read_text(encoding="utf-8")
    kflags = parse_kernel_agx_params_flags(cpp_text)
    if not kflags:
        errors.append(f"no kAGXParams* constants found in {agx_cpp}")

    # 1. Internal uniqueness within kernel kAGXParams*
    seen_bits: dict[int, str] = {}
    for name, mask in kflags.items():
        if mask <= 0 or (mask & (mask - 1)) != 0:
            errors.append(f"kernel flag {name} has non-single-bit mask {mask:#x}")
            continue
        if mask in seen_bits:
            errors.append(f"kernel flag bit collision: {seen_bits[mask]} and {name} share {mask:#x}")
        seen_bits[mask] = name

    # 2. Kernel flags must match canonical upstream / OPD2515 contract exactly
    for kname, cname in KERNEL_TO_CANONICAL_FLAG_MAP.items():
        if kname not in kflags:
            errors.append(f"missing expected kernel ABI flag {kname}")
            continue
        expected = UPSTREAM_NATIVEMETAL_PARAMS_FLAGS.get(
            cname, OPD2515_PRIVATE_PARAMS_FLAGS.get(cname)
        )
        if expected is not None and kflags[kname] != expected:
            errors.append(
                f"kernel flag {kname}={kflags[kname]:#x} != canonical {cname}={expected:#x}"
            )

    # 3. Kernel flags must never collide with any differently-named upstream flag
    canonical_kernel = {
        KERNEL_TO_CANONICAL_FLAG_MAP.get(k, k): v for k, v in kflags.items()
    }
    kernel_vs_upstream = find_flag_bit_collisions(canonical_kernel, UPSTREAM_NATIVEMETAL_PARAMS_FLAGS)
    for col in kernel_vs_upstream:
        errors.append(
            f"kernel/upstream ABI bit {col['bit']} collision: {col['left']} vs {col['right']}"
        )

    # 4. Detect upstream vs fork opd2515 bit collisions (documented Milestone 2 merge blocker)
    upstream_vs_fork = find_flag_bit_collisions(
        UPSTREAM_NATIVEMETAL_PARAMS_FLAGS, FORK_OPD2515_NATIVEMETAL_PARAMS_FLAGS
    )
    for col in upstream_vs_fork:
        warnings.append(
            f"upstream vs fork NativeMetal bit {col['bit']} ({col['mask']:#x}) collision: "
            f"{col['left']} vs {col['right']} (must remap fork private bits >= 25 before upstream merge)"
        )

    # 5. L-18 boot-arg byte budget check on board/opd2515/board.toml
    toml_text = board_toml.read_text(encoding="utf-8")
    m_args = re.search(r"kernel_args\s*=\s*\[(.*?)\]", toml_text, re.DOTALL)
    if not m_args:
        errors.append(f"could not locate kernel_args array in {board_toml}")
        base_bytes = 0
        nm_bytes = 0
    else:
        tokens = re.findall(r'"([^"]+)"', m_args.group(1))
        base_line = " ".join(tokens)
        base_bytes = len(base_line.encode("utf-8"))
        nm_bytes = len((base_line + NM_SELECTOR_SUFFIX).encode("utf-8"))
        if nm_bytes > MAX_BOOT_ARGS_BYTES:
            errors.append(
                f"L-18 overflow: kernel_args + NativeMetal selectors = {nm_bytes} B > {MAX_BOOT_ARGS_BYTES} B"
            )

    # 6. Parity binary catalog completeness check
    mm_text = src_mm.read_text(encoding="utf-8")
    missing_cases = [cid for cid in EXPECTED_PARITY_CASES if f'"{cid}"' not in mm_text]
    if missing_cases:
        errors.append(f"verify_metal_parity.mm missing parity cases: {missing_cases}")

    return {
        "ok": len(errors) == 0,
        "errors": errors,
        "warnings": warnings,
        "kernel_flags": kflags,
        "upstream_vs_fork_collisions": upstream_vs_fork,
        "boot_args_bytes": {"base": base_bytes, "with_nativemetal": nm_bytes, "limit": MAX_BOOT_ARGS_BYTES},
        "parity_case_count": len(EXPECTED_PARITY_CASES) - len(missing_cases),
    }


def strip_mtlb_extended_header(data: bytes) -> bytes:
    """Convert an MTLB >=2.3 binary with an extended-header gap into a pre-2.3 MTLB 2.2 container.

    Sets container version to 2.2, removes any bytes between `entries_end = fn_off + 4 + fn_sz`
    and `pub_off`, and adjusts `file_size`, `pub_off`, `priv_off`, and `bc_off` accordingly.
    """
    if len(data) < 88 or data[:4] != b"MTLB":
        raise ValueError("invalid MTLB header")
    fn_off, fn_sz, pub_off, pub_sz, priv_off, priv_sz, bc_off, bc_sz = struct.unpack_from("<8Q", data, 24)
    entries_end = fn_off + 4 + fn_sz
    if entries_end > pub_off or pub_off > len(data):
        raise ValueError(
            f"unexpected MTLB section layout: entries_end={entries_end}, pub_off={pub_off}, len={len(data)}"
        )
    gap = pub_off - entries_end
    out = bytearray(data[:entries_end] + data[pub_off:])
    struct.pack_into("<HH", out, 6, 2, 2)  # version 2.2
    struct.pack_into("<Q", out, 16, len(out))  # file_size
    struct.pack_into("<QQ", out, 40, pub_off - gap, pub_sz)
    struct.pack_into("<QQ", out, 56, priv_off - gap, priv_sz)
    struct.pack_into("<QQ", out, 72, bc_off - gap, bc_sz)
    return bytes(out)


def parse_parity_stdout(text: str) -> dict[str, Any]:
    """Parse stdout from `verify_metal_parity` into structured case and device results."""
    cases: list[dict[str, Any]] = []
    device_line: dict[str, str] = {}
    summary_passed: int | None = None
    summary_failed: int | None = None
    summary_skipped: int | None = None

    for raw in text.splitlines():
        line = raw.strip()
        md = RE_DEVICE.match(line)
        if md:
            device_line = {
                "name": md.group(1),
                "metal_plugin_name": md.group(2),
                "metal_plugin_class_name": md.group(3),
                "gpu_core_count": md.group(4),
            }
            continue
        mc = RE_CASE.match(line)
        if mc:
            cases.append({
                "status": mc.group(1),
                "id": mc.group(2),
                "elapsed_ms": float(mc.group(3)),
                "detail": mc.group(4),
            })
            continue
        ms = RE_SUMMARY.match(line)
        if ms:
            summary_passed = int(ms.group(1))
            summary_failed = int(ms.group(2))
            summary_skipped = int(ms.group(3))

    passed = sum(1 for c in cases if c["status"] == "PASS")
    failed = sum(1 for c in cases if c["status"] == "FAIL")
    skipped = sum(1 for c in cases if c["status"] == "SKIP")
    ok = (
        len(cases) > 0
        and failed == 0
        and summary_passed == passed
        and summary_failed == failed
        and summary_skipped == skipped
    )
    return {
        "device": device_line,
        "cases": cases,
        "passed": passed,
        "failed": failed,
        "skipped": skipped,
        "summary_passed": summary_passed,
        "summary_failed": summary_failed,
        "summary_skipped": summary_skipped,
        "ok": ok,
    }


def parse_serial_snapshot(text: str) -> dict[str, Any]:
    """Extract SMMU errors, thermal max, GPU faults, and cpulock counters from serial output."""
    smmu_err: int | None = None
    tsens_max_c: float | None = None
    gpu_faults: int | None = None
    cpulock_waits: int | None = None

    for raw in text.splitlines():
        line = raw.strip()
        ms = RE_SYS_SNAP.search(line)
        if ms:
            tsens_max_c = float(ms.group(1))
            smmu_err = int(ms.group(2))
        else:
            ms2 = RE_SYS_SNAP_SMMU_ONLY.search(line)
            if ms2:
                smmu_err = int(ms2.group(1))
        if "[gpu]" in line or "agx:" in line:
            mf = RE_GPU_FAULTS.search(line)
            if mf:
                gpu_faults = int(mf.group(1))
            mc = RE_GPU_CPULOCK.search(line)
            if mc:
                cpulock_waits = int(mc.group(1))
    return {
        "smmu_err": smmu_err,
        "tsens_max_c": tsens_max_c,
        "gpu_faults": gpu_faults,
        "cpulock_waits": cpulock_waits,
    }


def evaluate_serial_invariants(
    before: dict[str, Any],
    after: dict[str, Any],
    max_tsens_c: float = 95.0,
) -> dict[str, Any]:
    """Fail-closed kernel serial invariant check across a Metal parity run."""
    failures: list[str] = []
    deltas: dict[str, Any] = {}

    if after.get("smmu_err") is None:
        failures.append("missing post-run sys snap smmu_err")
    elif after["smmu_err"] != 0:
        failures.append(f"smmu_err={after['smmu_err']} (expected 0)")

    tsens = after.get("tsens_max_c")
    if tsens is not None:
        deltas["tsens_max_c"] = tsens
        if tsens >= max_tsens_c:
            failures.append(f"thermal limit exceeded: tsens_max_c={tsens} >= {max_tsens_c}")

    fb = before.get("gpu_faults")
    fa = after.get("gpu_faults")
    if fa is not None:
        delta_f = fa - (fb if fb is not None else 0)
        deltas["gpu_faults_delta"] = delta_f
        if delta_f > 0:
            failures.append(f"GPU faults increased by {delta_f} (before={fb}, after={fa})")

    cb = before.get("cpulock_waits")
    ca = after.get("cpulock_waits")
    if cb is not None and ca is not None:
        deltas["cpulock_waits_delta"] = ca - cb

    return {"ok": len(failures) == 0, "failures": failures, "deltas": deltas}


def _valid_health_snapshot(data: Any) -> bool:
    if not isinstance(data, dict) or not {"pids", "ips_count"}.issubset(data.keys()):
        return False
    pids, count = data["pids"], data["ips_count"]
    return (
        type(count) is int
        and count >= 0
        and isinstance(pids, dict)
        and set(pids) == set(WATCHED_DAEMONS)
        and all(pid is None or (type(pid) is int and pid > 0) for pid in pids.values())
    )


def evaluate_system_health(before: dict[str, Any], after: dict[str, Any]) -> dict[str, Any]:
    """Fail-closed check for daemon PID drift and new .ips crash reports."""
    failures: list[str] = []
    pid_drift: dict[str, list[int | None]] | None = None
    new_ips: int | None = None

    for phase, snap in (("pre", before), ("post", after)):
        if not _valid_health_snapshot(snap):
            failures.append(f"{phase}-run health unavailable: {snap.get('error', 'invalid snapshot')}")

    if not failures:
        pid_drift = {}
        for name in WATCHED_DAEMONS:
            pb = before["pids"][name]
            pa = after["pids"][name]
            if pb is not None and pa != pb:
                pid_drift[name] = [pb, pa]
        if pid_drift:
            failures.append(f"daemon PID drift: {pid_drift}")
        new_ips = max(0, after["ips_count"] - before["ips_count"])
        if new_ips > 0:
            failures.append(f"new crash reports (.ips): {new_ips}")

    return {
        "ok": len(failures) == 0,
        "pid_drift": pid_drift,
        "new_ips": new_ips,
        "failures": failures,
    }


# ---------------------------------------------------------------------------
# Companion Suite Summary Extractors & A/B Go / No-Go Gate Evaluator
# ---------------------------------------------------------------------------


def extract_opdmark_summary(doc: dict[str, Any]) -> dict[str, Any]:
    """Normalize an OPDMark JSON report into module scores and pass flags."""
    modules: dict[str, dict[str, Any]] = {}
    for mod in doc.get("modules", []):
        name = str(mod.get("id") or mod.get("category") or mod.get("name") or "")
        if not name:
            continue
        score = mod.get("score")
        status = str(mod.get("status") or ("PASS" if mod.get("ok") else "FAIL")).upper()
        modules[name] = {
            "status": status,
            "score": float(score) if isinstance(score, (int, float)) else None,
        }
    return {
        "overall_score": float(doc["overall_score"]) if isinstance(doc.get("overall_score"), (int, float)) else None,
        "modules": modules,
    }


def extract_gpubench_summary(doc: dict[str, Any]) -> dict[str, Any]:
    """Normalize an nm-gpubench JSON report into per-scenario pass flags and median latencies."""
    scenarios: dict[str, dict[str, Any]] = {}
    for sc in doc.get("scenarios", []):
        name = str(sc.get("name") or "")
        if not name:
            continue
        wall_p50 = (sc.get("wall_ms") or {}).get("p50") if isinstance(sc.get("wall_ms"), dict) else None
        gpu_p50 = (sc.get("gpu_ms") or {}).get("p50") if isinstance(sc.get("gpu_ms"), dict) else None
        scenarios[name] = {
            "pass": bool(sc.get("pass")),
            "timed": bool(sc.get("timed")),
            "wall_p50_ms": float(wall_p50) if isinstance(wall_p50, (int, float)) else None,
            "gpu_p50_ms": float(gpu_p50) if isinstance(gpu_p50, (int, float)) else None,
        }
    return {
        "all_pass": bool(doc.get("all_pass")),
        "scenarios": scenarios,
    }


def extract_glcheck_summary(text_or_doc: Any) -> dict[str, Any]:
    """Normalize nm-glcheck stdout or dict summary into passed/failed counts."""
    if isinstance(text_or_doc, dict):
        passed = int(text_or_doc.get("passed", 0))
        failed = int(text_or_doc.get("failed", 0))
        return {"passed": passed, "failed": failed, "ok": failed == 0 and passed > 0}
    passed = 0
    failed = 0
    for raw in str(text_or_doc).splitlines():
        line = raw.strip()
        if line.startswith("PASS ") or "[PASS]" in line:
            passed += 1
        elif line.startswith("FAIL ") or "[FAIL]" in line:
            failed += 1
    return {"passed": passed, "failed": failed, "ok": failed == 0 and passed > 0}


def extract_low_fps_summary(doc: dict[str, Any]) -> dict[str, Any]:
    """Normalize bench_low_fps.py summary JSON into per-scenario FPS metrics."""
    scenarios: dict[str, float] = {}
    items = doc.get("scenarios")
    if isinstance(items, dict):
        for k, v in items.items():
            fps = v.get("fps") if isinstance(v, dict) else v
            if isinstance(fps, (int, float)):
                scenarios[str(k)] = float(fps)
    elif isinstance(items, list):
        for item in items:
            if isinstance(item, dict) and item.get("name") and isinstance(item.get("fps"), (int, float)):
                scenarios[str(item["name"])] = float(item["fps"])
    return {"scenarios": scenarios}


def compare_reports(
    baseline_a: dict[str, Any],
    candidate_b: dict[str, Any],
    *,
    max_perf_regression: float = 0.03,
    max_steady_power_w: float = 4.6,
    max_steady_temp_c: float = 62.0,
    opdmark_a: dict[str, Any] | None = None,
    opdmark_b: dict[str, Any] | None = None,
    gpubench_a: dict[str, Any] | None = None,
    gpubench_b: dict[str, Any] | None = None,
    glcheck_a: dict[str, Any] | None = None,
    glcheck_b: dict[str, Any] | None = None,
    low_fps_a: dict[str, Any] | None = None,
    low_fps_b: dict[str, Any] | None = None,
    daily_a: dict[str, Any] | None = None,
    daily_b: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Compare Baseline A (AdrenoMetal) vs Candidate B (NativeMetal) and compute GO/NO_GO/BLOCKED verdict."""
    blockers: list[str] = []
    warnings: list[str] = []
    blocked_reasons: list[str] = []

    cases_a = {c["id"]: c for c in (baseline_a.get("parity", baseline_a).get("cases") or [])}
    cases_b = {c["id"]: c for c in (candidate_b.get("parity", candidate_b).get("cases") or [])}
    all_ids = list(EXPECTED_PARITY_CASES)
    for cid in list(cases_a.keys()) + list(cases_b.keys()):
        if cid not in all_ids:
            all_ids.append(cid)

    if not cases_a:
        blocked_reasons.append("baseline A has no parity cases")
    if not cases_b:
        blocked_reasons.append("candidate B has no parity cases")

    case_diffs: list[dict[str, Any]] = []
    regressions: list[str] = []
    improvements: list[str] = []
    for cid in all_ids:
        ca = cases_a.get(cid)
        cb = cases_b.get(cid)
        sa = ca["status"] if ca else "MISSING"
        sb = cb["status"] if cb else "MISSING"
        outcome = "MATCH"
        if sa == "PASS" and sb != "PASS":
            outcome = "REGRESSION"
            regressions.append(f"{cid}: {sa} -> {sb}")
            blockers.append(f"parity regression {cid}: {sa} -> {sb}")
        elif sb == "FAIL":
            outcome = "FAIL"
            blockers.append(f"candidate B failed {cid}: {cb.get('detail', '') if cb else ''}")
        elif sa != "PASS" and sb == "PASS":
            outcome = "IMPROVED"
            improvements.append(f"{cid}: {sa} -> {sb}")
        elif sa == "MISSING" or sb == "MISSING":
            outcome = "INCOMPLETE"
            warnings.append(f"{cid} missing in {'A' if sa == 'MISSING' else 'B'}")
        case_diffs.append({
            "id": cid,
            "baseline_a": sa,
            "candidate_b": sb,
            "outcome": outcome,
            "a_ms": ca.get("elapsed_ms") if ca else None,
            "b_ms": cb.get("elapsed_ms") if cb else None,
            "b_detail": cb.get("detail") if cb else "",
        })

    # Candidate B hard stability gates (when present on tablet runs)
    serial_b = candidate_b.get("serial_check")
    if isinstance(serial_b, dict) and not serial_b.get("ok", False):
        for f in serial_b.get("failures") or ["serial_check failed"]:
            blockers.append(f"candidate B serial invariant: {f}")
    serial_after_b = candidate_b.get("serial_after")
    if isinstance(serial_after_b, dict) and serial_after_b.get("smmu_err") not in (None, 0):
        blockers.append(f"candidate B smmu_err={serial_after_b.get('smmu_err')} != 0")

    health_b = candidate_b.get("health_check")
    if isinstance(health_b, dict) and not health_b.get("ok", False):
        for f in health_b.get("failures") or ["health_check failed"]:
            blockers.append(f"candidate B health invariant: {f}")

    # Optional L2 OPDMark comparison
    opdmark_diff: dict[str, Any] | None = None
    om_a = opdmark_a or (baseline_a.get("companions") or {}).get("opdmark")
    om_b = opdmark_b or (candidate_b.get("companions") or {}).get("opdmark")
    if isinstance(om_a, dict) and isinstance(om_b, dict):
        sa_norm = extract_opdmark_summary(om_a) if "modules" in om_a and isinstance(om_a["modules"], list) else om_a
        sb_norm = extract_opdmark_summary(om_b) if "modules" in om_b and isinstance(om_b["modules"], list) else om_b
        mod_diffs: dict[str, Any] = {}
        mods_a = sa_norm.get("modules") or {}
        mods_b = sb_norm.get("modules") or {}
        for mname in sorted(set(mods_a) | set(mods_b)):
            ma, mb = mods_a.get(mname, {}), mods_b.get(mname, {})
            ratio = None
            if isinstance(ma.get("score"), (int, float)) and ma["score"] > 0 and isinstance(mb.get("score"), (int, float)):
                ratio = round(mb["score"] / ma["score"], 4)
                if ratio < (1.0 - max_perf_regression):
                    blockers.append(
                        f"OPDMark {mname} score regression: B/A={ratio:.3f} < {1.0 - max_perf_regression:.3f}"
                    )
            if ma.get("status") == "PASS" and mb.get("status") != "PASS":
                blockers.append(f"OPDMark {mname} status regression: {ma.get('status')} -> {mb.get('status')}")
            mod_diffs[mname] = {"a": ma, "b": mb, "ratio": ratio}
        opdmark_diff = {"modules": mod_diffs}

    # Optional L2 nm-gpubench comparison
    gpubench_diff: dict[str, Any] | None = None
    gb_a = gpubench_a or (baseline_a.get("companions") or {}).get("gpubench")
    gb_b = gpubench_b or (candidate_b.get("companions") or {}).get("gpubench")
    if isinstance(gb_a, dict) and isinstance(gb_b, dict):
        ga_norm = extract_gpubench_summary(gb_a) if isinstance(gb_a.get("scenarios"), list) else gb_a
        gb_norm = extract_gpubench_summary(gb_b) if isinstance(gb_b.get("scenarios"), list) else gb_b
        if not gb_norm.get("all_pass", False):
            blockers.append("nm-gpubench candidate B all_pass == false")
        sc_diffs: dict[str, Any] = {}
        scs_a = ga_norm.get("scenarios") or {}
        scs_b = gb_norm.get("scenarios") or {}
        for sname in sorted(set(scs_a) | set(scs_b)):
            xa, xb = scs_a.get(sname, {}), scs_b.get(sname, {})
            if xa.get("pass") and not xb.get("pass"):
                blockers.append(f"nm-gpubench scenario {sname} regressed PASS -> FAIL")
            ratio = None
            ta = xa.get("wall_p50_ms")
            tb = xb.get("wall_p50_ms")
            if isinstance(ta, (int, float)) and ta > 0 and isinstance(tb, (int, float)):
                ratio = round(tb / ta, 4)
                if ratio > (1.0 + max_perf_regression):
                    blockers.append(
                        f"nm-gpubench {sname} wall_p50 regression: B/A={ratio:.3f} > {1.0 + max_perf_regression:.3f}"
                    )
            sc_diffs[sname] = {"a_wall_p50_ms": ta, "b_wall_p50_ms": tb, "ratio": ratio, "b_pass": xb.get("pass")}
        gpubench_diff = {"scenarios": sc_diffs}

    # Optional L2 nm-glcheck comparison
    glcheck_diff: dict[str, Any] | None = None
    gl_a = glcheck_a or (baseline_a.get("companions") or {}).get("glcheck")
    gl_b = glcheck_b or (candidate_b.get("companions") or {}).get("glcheck")
    if gl_b is not None:
        gb_norm_gl = extract_glcheck_summary(gl_b)
        ga_norm_gl = extract_glcheck_summary(gl_a) if gl_a is not None else None
        if gb_norm_gl["failed"] > 0:
            blockers.append(f"nm-glcheck candidate B failed {gb_norm_gl['failed']} cases")
        if ga_norm_gl and gb_norm_gl["passed"] < ga_norm_gl["passed"]:
            blockers.append(
                f"nm-glcheck passed regression: B={gb_norm_gl['passed']} < A={ga_norm_gl['passed']}"
            )
        glcheck_diff = {"a": ga_norm_gl, "b": gb_norm_gl}

    # Optional L4 bench_low_fps comparison
    low_fps_diff: dict[str, Any] | None = None
    lf_a = low_fps_a or (baseline_a.get("companions") or {}).get("bench_low_fps")
    lf_b = low_fps_b or (candidate_b.get("companions") or {}).get("bench_low_fps")
    if isinstance(lf_a, dict) and isinstance(lf_b, dict):
        la_sc = extract_low_fps_summary(lf_a)["scenarios"]
        lb_sc = extract_low_fps_summary(lf_b)["scenarios"]
        lf_rows: dict[str, Any] = {}
        for sname in sorted(set(la_sc) | set(lb_sc)):
            fa, fb = la_sc.get(sname), lb_sc.get(sname)
            ratio = None
            if isinstance(fa, (int, float)) and fa > 0 and isinstance(fb, (int, float)):
                ratio = round(fb / fa, 4)
                if ratio < (1.0 - max_perf_regression):
                    blockers.append(
                        f"bench_low_fps {sname} FPS regression: B/A={ratio:.3f} < {1.0 - max_perf_regression:.3f}"
                    )
            lf_rows[sname] = {"a_fps": fa, "b_fps": fb, "ratio": ratio}
        low_fps_diff = {"scenarios": lf_rows}

    # Optional L4 daily_workload power / thermal SLO check
    daily_diff: dict[str, Any] | None = None
    dw_b = daily_b or (candidate_b.get("companions") or {}).get("daily_workload")
    dw_a = daily_a or (baseline_a.get("companions") or {}).get("daily_workload")
    if isinstance(dw_b, dict):
        pw = dw_b.get("steady_power_w")
        tc = dw_b.get("tsens_max_c")
        if isinstance(pw, (int, float)) and pw > max_steady_power_w:
            blockers.append(f"daily_workload steady_power_w={pw:.2f} W > {max_steady_power_w:.2f} W")
        if isinstance(tc, (int, float)) and tc > max_steady_temp_c:
            blockers.append(f"daily_workload tsens_max_c={tc:.1f} C > {max_steady_temp_c:.1f} C")
        daily_diff = {"a": dw_a, "b": dw_b}

    if blocked_reasons:
        verdict = "BLOCKED"
    elif blockers:
        verdict = "NO_GO"
    else:
        verdict = "GO"

    return {
        "schema_version": "1.0",
        "verdict": verdict,
        "blockers": blockers,
        "blocked_reasons": blocked_reasons,
        "warnings": warnings,
        "baseline_plugin": (baseline_a.get("parity", baseline_a).get("device") or {}).get("metal_plugin_name"),
        "candidate_plugin": (candidate_b.get("parity", candidate_b).get("device") or {}).get("metal_plugin_name"),
        "summary": {
            "total_cases": len(case_diffs),
            "regressions": len(regressions),
            "improvements": len(improvements),
        },
        "cases": case_diffs,
        "opdmark": opdmark_diff,
        "gpubench": gpubench_diff,
        "glcheck": glcheck_diff,
        "bench_low_fps": low_fps_diff,
        "daily_workload": daily_diff,
    }


def render_compare_markdown(diff: dict[str, Any]) -> str:
    """Render a concise Markdown A/B comparison table and Go/No-Go gate summary."""
    lines = [
        "# OPD2515 Metal Backend A/B Parity Comparison",
        "",
        f"- **Verdict**: `{diff['verdict']}`",
        f"- **Baseline A Plugin**: `{diff.get('baseline_plugin') or 'unknown'}`",
        f"- **Candidate B Plugin**: `{diff.get('candidate_plugin') or 'unknown'}`",
        f"- **Cases**: {diff['summary']['total_cases']} total | "
        f"{diff['summary']['regressions']} regressions | {diff['summary']['improvements']} improvements",
        "",
    ]
    if diff["blocked_reasons"]:
        lines.append("## Blocked Reasons")
        for r in diff["blocked_reasons"]:
            lines.append(f"- {r}")
        lines.append("")
    if diff["blockers"]:
        lines.append("## Go/No-Go Blockers")
        for b in diff["blockers"]:
            lines.append(f"- {b}")
        lines.append("")
    if diff["warnings"]:
        lines.append("## Warnings")
        for w in diff["warnings"]:
            lines.append(f"- {w}")
        lines.append("")

    lines.extend([
        "## L3 Parity Matrix (P01..P16)",
        "",
        "| Case | Baseline A | Candidate B | Outcome | B Time (ms) | Candidate B Detail |",
        "|---|---|---|---|---:|---|",
    ])
    for c in diff["cases"]:
        b_ms = f"{c['b_ms']:.1f}" if isinstance(c.get("b_ms"), (int, float)) else "-"
        detail = str(c.get("b_detail") or "").replace("|", "/")
        lines.append(
            f"| `{c['id']}` | `{c['baseline_a']}` | `{c['candidate_b']}` | `{c['outcome']}` | {b_ms} | {detail} |"
        )
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Host Compilation & Fixture Generation (never holds device lease)
# ---------------------------------------------------------------------------


def compile_parity_suite(out_bin: Path, src: Path = SRC_MM, arch: str = "arm64") -> Path:
    """Compile and ad-hoc sign `tools/tablet/verify_metal_parity.mm` on the Mac host."""
    out_bin.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-arch", arch, "-fobjc-arc"]
    for fw in FRAMEWORKS:
        cmd.extend(["-framework", fw])
    cmd.extend([str(src), "-o", str(out_bin)])
    subprocess.run(cmd, check=True)
    subprocess.run(["codesign", "-f", "-s", "-", str(out_bin)], check=True, stdout=subprocess.DEVNULL)
    return out_bin


def build_mtlb22_fixture(out_path: Path) -> Path | None:
    """Compile a minimal MSL kernel via `xcrun metal`/`metallib` and strip to pre-2.3 MTLB 2.2 (gap=0)."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="opd-mtlb22-") as td:
        td_p = Path(td)
        src = td_p / "add1.metal"
        air = td_p / "add1.air"
        lib = td_p / "add1.metallib"
        src.write_text(
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void add1(device uint* a [[buffer(0)]], uint i [[thread_position_in_grid]]) { a[i] += 1u; }\n",
            encoding="utf-8",
        )
        r1 = subprocess.run(
            ["xcrun", "-sdk", "macosx", "metal", "-std=macos-metal2.2", "-mmacosx-version-min=10.15",
             "-c", str(src), "-o", str(air)],
            capture_output=True, text=True,
        )
        if r1.returncode != 0:
            return None
        r2 = subprocess.run(
            ["xcrun", "-sdk", "macosx", "metallib", str(air), "-o", str(lib)],
            capture_output=True, text=True,
        )
        if r2.returncode != 0:
            return None
        out_path.write_bytes(strip_mtlb_extended_header(lib.read_bytes()))
        return out_path


# ---------------------------------------------------------------------------
# On-Device Execution & Telemetry Collection
# ---------------------------------------------------------------------------


def _ssh_opts() -> list[str]:
    return [
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "ConnectTimeout=5",
        "-o", "LogLevel=ERROR",
    ]


def _resolve_ssh_target(host_override: str | None) -> str:
    if host_override:
        return host_override if "@" in host_override else f"macos@{host_override}"
    sys.path.insert(0, str(ROOT / "scripts"))
    import ui_harness  # noqa: E402

    _iface, ip = ui_harness.discover_en1_ssh_target(wait_sec=5.0)
    if not ip:
        raise RuntimeError("OPD2515 USB-C en1 IPv6 SSH target not detected")
    return f"macos@{ip}"


def _read_serial_snapshot() -> dict[str, Any]:
    cmd = [
        sys.executable,
        str(ROOT / "scripts" / "usb_console.py"),
        "--no-lease",
        "--step", r"exec:gpu status::\[gpu\]::6",
        "--step", r"exec:gpu agx::agx|\[gpu\]::6",
        "--step", r"exec:sys snap::\[sys\] snap:.*::6",
        "--seconds", "0.5",
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    return parse_serial_snapshot(res.stdout + "\n" + res.stderr)


def _read_remote_health(target: str) -> dict[str, Any]:
    program = """\
import json, pathlib, subprocess, sys

pids = {}
for name in sys.argv[1:]:
    res = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True)
    if res.returncode == 1 and not res.stdout.strip():
        pids[name] = None
    else:
        res.check_returncode()
        pids[name] = int(res.stdout.splitlines()[0])

ips = 0
for d in (pathlib.Path("/Library/Logs/DiagnosticReports"), pathlib.Path.home() / "Library/Logs/DiagnosticReports"):
    try:
        ips += sum(1 for e in d.iterdir() if e.name.endswith(".ips"))
    except FileNotFoundError:
        pass
print(json.dumps({"pids": pids, "ips_count": ips}))
"""
    script = shlex.join(["python3", "-c", program, *WATCHED_DAEMONS])
    try:
        res = subprocess.run(["ssh", *_ssh_opts(), target, script], capture_output=True, text=True, timeout=15)
        if res.returncode != 0:
            return {"error": f"health command exited {res.returncode}"}
        data = json.loads(res.stdout)
    except (subprocess.TimeoutExpired, OSError, ValueError) as exc:
        return {"error": f"cannot read remote health: {exc}"}
    return data if _valid_health_snapshot(data) else {"error": "invalid health snapshot"}


def _run_local(args: argparse.Namespace) -> int:
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    bin_path = compile_parity_suite(out_dir / "verify_metal_parity", arch=args.arch)
    mtlb_path = build_mtlb22_fixture(out_dir / "parity_v22.metallib")

    parity_json = out_dir / f"{args.tag}-parity-raw.json"
    cmd = [str(bin_path), "--json", str(parity_json)]
    if mtlb_path:
        cmd.extend(["--mtlb22", str(mtlb_path)])
    if args.only:
        cmd.extend(["--only", args.only])
    if args.no_window:
        cmd.append("--no-window")

    t0 = time.monotonic()
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    elapsed_s = round(time.monotonic() - t0, 2)
    parsed = json.loads(parity_json.read_text(encoding="utf-8")) if parity_json.is_file() else parse_parity_stdout(res.stdout)

    report = {
        "schema_version": "1.0",
        "mode": "local-mac-golden",
        "timestamp": dt.datetime.now().isoformat(timespec="seconds"),
        "tag": args.tag,
        "elapsed_s": elapsed_s,
        "exit_code": res.returncode,
        "ok": res.returncode == 0 and bool(parsed.get("ok")),
        "parity": parsed,
    }
    report_path = out_dir / f"{args.tag}-report.json"
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    else:
        print(res.stdout.rstrip())
        print(f"Report: {report_path}")
    return 0 if report["ok"] else 1


def _run_on_device(args: argparse.Namespace, bin_path: Path, mtlb_path: Path | None) -> int:
    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    target = _resolve_ssh_target(args.host)
    before_serial = _read_serial_snapshot() if not args.no_serial else {}
    before_health = _read_remote_health(target)

    with bin_path.open("rb") as fh:
        subprocess.run(
            ["ssh", *_ssh_opts(), target, f"cat > {REMOTE_BIN} && chmod +x {REMOTE_BIN}"],
            stdin=fh, check=True, timeout=30,
        )
    if mtlb_path and mtlb_path.is_file():
        with mtlb_path.open("rb") as fh:
            subprocess.run(
                ["ssh", *_ssh_opts(), target, f"cat > {REMOTE_MTLB22}"],
                stdin=fh, check=True, timeout=30,
            )

    remote_json = "/tmp/opd2515_verify_metal_parity.json"
    remote_args = [REMOTE_BIN, "--json", remote_json]
    if mtlb_path and mtlb_path.is_file():
        remote_args.extend(["--mtlb22", REMOTE_MTLB22])
    if args.only:
        remote_args.extend(["--only", args.only])
    if args.no_window:
        remote_args.append("--no-window")
    remote_cmd = (
        f"{shlex.join(remote_args)}; rc=$?; "
        f"rm -f {REMOTE_BIN} {REMOTE_MTLB22}; exit $rc"
    )

    t0 = time.monotonic()
    run_res = subprocess.run(
        ["ssh", *_ssh_opts(), target, remote_cmd],
        capture_output=True, text=True, timeout=240,
    )
    elapsed_s = round(time.monotonic() - t0, 2)

    raw_json_res = subprocess.run(
        ["ssh", *_ssh_opts(), target, f"cat {remote_json} 2>/dev/null; rm -f {remote_json}"],
        capture_output=True, text=True, timeout=20,
    )
    try:
        parity = json.loads(raw_json_res.stdout) if raw_json_res.stdout.strip() else parse_parity_stdout(run_res.stdout)
    except ValueError:
        parity = parse_parity_stdout(run_res.stdout)

    companions: dict[str, Any] = {}
    if args.with_macos_apis:
        api_res = subprocess.run(
            [sys.executable, str(ROOT / "scripts" / "verify_macos_apis.py"),
             "--no-lease", "--tag", f"{args.tag}-apis", "--json"]
            + (["--no-serial"] if args.no_serial else [])
            + (["--host", args.host] if args.host else []),
            capture_output=True, text=True, timeout=300,
        )
        try:
            companions["verify_macos_apis"] = json.loads(api_res.stdout)
        except ValueError:
            companions["verify_macos_apis"] = {"ok": api_res.returncode == 0, "exit_code": api_res.returncode}

    if args.with_opdmark:
        om_remote_json = "/tmp/opdmark-parity.json"
        om_cmd = (
            f"{shlex.quote(args.opdmark_bin)} --cli --mode standard "
            f"--only gpu,memory,display,ai_vision,web,media --json {om_remote_json}"
        )
        om_res = subprocess.run(["ssh", *_ssh_opts(), target, om_cmd], capture_output=True, text=True, timeout=300)
        om_cat = subprocess.run(
            ["ssh", *_ssh_opts(), target, f"cat {om_remote_json} 2>/dev/null; rm -f {om_remote_json}"],
            capture_output=True, text=True, timeout=20,
        )
        try:
            companions["opdmark"] = extract_opdmark_summary(json.loads(om_cat.stdout))
        except ValueError:
            companions["opdmark"] = {"ok": om_res.returncode == 0, "exit_code": om_res.returncode}

    if args.with_gpubench:
        gb_remote_json = "/tmp/nm-gpubench-parity.json"
        gb_cmd = f"{shlex.quote(args.with_gpubench)} --iters 60 --warmup 5 --json {gb_remote_json}"
        gb_res = subprocess.run(["ssh", *_ssh_opts(), target, gb_cmd], capture_output=True, text=True, timeout=300)
        gb_cat = subprocess.run(
            ["ssh", *_ssh_opts(), target, f"cat {gb_remote_json} 2>/dev/null; rm -f {gb_remote_json}"],
            capture_output=True, text=True, timeout=20,
        )
        try:
            companions["gpubench"] = extract_gpubench_summary(json.loads(gb_cat.stdout))
        except ValueError:
            companions["gpubench"] = {"all_pass": gb_res.returncode == 0, "exit_code": gb_res.returncode}

    if args.with_glcheck:
        gl_res = subprocess.run(
            ["ssh", *_ssh_opts(), target, shlex.quote(args.with_glcheck)],
            capture_output=True, text=True, timeout=300,
        )
        companions["glcheck"] = extract_glcheck_summary(gl_res.stdout)

    if args.with_low_fps:
        lf_res = subprocess.run(
            [sys.executable, str(ROOT / "scripts" / "bench_low_fps.py"), "--tag", f"{args.tag}-lowfps"],
            capture_output=True, text=True, timeout=300,
        )
        companions["bench_low_fps"] = {"exit_code": lf_res.returncode, "ok": lf_res.returncode == 0}

    if args.with_daily_workload:
        dw_runs: dict[str, Any] = {}
        for sc in [s.strip() for s in args.with_daily_workload.split(",") if s.strip()]:
            dw_tag = f"{args.tag}-{sc}"
            dw_res = subprocess.run(
                [sys.executable, str(ROOT / "scripts" / "daily_workload.py"),
                 "run", sc, "--tag", dw_tag, "--no-lease"],
                capture_output=True, text=True, timeout=600,
            )
            dw_runs[sc] = {"exit_code": dw_res.returncode, "tag": dw_tag}
        companions["daily_workload_runs"] = dw_runs

    after_serial = _read_serial_snapshot() if not args.no_serial else {}
    after_health = _read_remote_health(target)
    serial_check = (
        evaluate_serial_invariants(before_serial, after_serial)
        if not args.no_serial
        else {"ok": True, "failures": [], "deltas": {}}
    )
    health_check = evaluate_system_health(before_health, after_health)

    overall_ok = (run_res.returncode == 0) and bool(parity.get("ok")) and serial_check["ok"] and health_check["ok"]
    report = {
        "schema_version": "1.0",
        "mode": "tablet",
        "timestamp": dt.datetime.now().isoformat(timespec="seconds"),
        "tag": args.tag,
        "target": target,
        "elapsed_s": elapsed_s,
        "exit_code": run_res.returncode,
        "ok": overall_ok,
        "parity": parity,
        "companions": companions,
        "serial_before": before_serial,
        "serial_after": after_serial,
        "serial_check": serial_check,
        "health_before": before_health,
        "health_after": after_health,
        "health_check": health_check,
    }
    report_path = out_dir / f"{args.tag}-report.json"
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    else:
        print(run_res.stdout.rstrip())
        if not args.no_serial:
            print(
                f"Serial invariants: {'PASS' if serial_check['ok'] else 'FAIL'} "
                f"smmu_err={after_serial.get('smmu_err')} deltas={json.dumps(serial_check['deltas'])}"
            )
        print(
            f"System health: {'PASS' if health_check['ok'] else 'FAIL'} "
            f"pid_drift={health_check['pid_drift']} new_ips={health_check['new_ips']}"
        )
        print(f"Report: {report_path}")
    return 0 if overall_ok else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Compile verify_metal_parity binary & pre-2.3 MTLB 2.2 fixture on host")
    p_build.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    p_build.add_argument("--arch", default="arm64", choices=("arm64", "arm64e"))
    p_build.add_argument("--json", action="store_true")

    p_local = sub.add_parser("run-local", help="Run parity suite on local Apple Silicon Mac (golden baseline)")
    p_local.add_argument("--tag", default="mac-golden")
    p_local.add_argument("--only", help="Comma-separated case filters (e.g. P01,P04)")
    p_local.add_argument("--no-window", action="store_true")
    p_local.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    p_local.add_argument("--arch", default="arm64", choices=("arm64", "arm64e"))
    p_local.add_argument("--json", action="store_true")

    p_run = sub.add_parser("run", help="Run parity suite on OPD2515 over USB-C SSH + serial (via device_lease)")
    p_run.add_argument("--tag", default="latest")
    p_run.add_argument("--only", help="Comma-separated case filters (e.g. P01,P04)")
    p_run.add_argument("--host", help="SSH host override (default: auto-discover USB-C en1)")
    p_run.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    p_run.add_argument("--arch", default="arm64", choices=("arm64", "arm64e"))
    p_run.add_argument("--no-serial", action="store_true")
    p_run.add_argument("--no-window", action="store_true")
    p_run.add_argument("--no-lease", action="store_true")
    p_run.add_argument("--lease-wait", type=float, default=180.0)
    p_run.add_argument("--with-macos-apis", action="store_true")
    p_run.add_argument("--with-opdmark", action="store_true")
    p_run.add_argument("--opdmark-bin", default="/tmp/OPDMark.app/Contents/MacOS/OPDMark")
    p_run.add_argument("--with-gpubench", metavar="REMOTE_BIN", help="Remote path to nm-gpubench binary on tablet")
    p_run.add_argument("--with-glcheck", metavar="REMOTE_BIN", help="Remote path to nm-glcheck binary on tablet")
    p_run.add_argument("--with-low-fps", action="store_true", help="Also run scripts/bench_low_fps.py")
    p_run.add_argument("--with-daily-workload", metavar="SCENARIOS", help="Comma-separated daily_workload.py scenarios")
    p_run.add_argument("--json", action="store_true")

    p_cmp = sub.add_parser("compare", help="Compare Baseline A vs Candidate B reports and compute GO/NO_GO")
    p_cmp.add_argument("baseline_a", type=Path)
    p_cmp.add_argument("candidate_b", type=Path)
    p_cmp.add_argument("--opdmark-a", type=Path)
    p_cmp.add_argument("--opdmark-b", type=Path)
    p_cmp.add_argument("--gpubench-a", type=Path)
    p_cmp.add_argument("--gpubench-b", type=Path)
    p_cmp.add_argument("--glcheck-a", type=Path)
    p_cmp.add_argument("--glcheck-b", type=Path)
    p_cmp.add_argument("--low-fps-a", type=Path)
    p_cmp.add_argument("--low-fps-b", type=Path)
    p_cmp.add_argument("--daily-a", type=Path)
    p_cmp.add_argument("--daily-b", type=Path)
    p_cmp.add_argument("--max-perf-regression", type=float, default=0.03)
    p_cmp.add_argument("--max-steady-power-w", type=float, default=4.6)
    p_cmp.add_argument("--max-steady-temp-c", type=float, default=62.0)
    p_cmp.add_argument("--json-out", type=Path)
    p_cmp.add_argument("--md-out", type=Path)
    p_cmp.add_argument("--json", action="store_true")

    p_abi = sub.add_parser("audit-abi", help="Static ABI flag bit-collision, L-18 budget, and catalog audit")
    p_abi.add_argument("--json", action="store_true")

    args = ap.parse_args(argv)

    if args.cmd == "audit-abi":
        res = audit_abi_contracts()
        if args.json:
            print(json.dumps(res, ensure_ascii=False, indent=2))
        else:
            print(f"ABI Audit: {'PASS' if res['ok'] else 'FAIL'}")
            print(f"  Kernel flags ({len(res['kernel_flags'])}): {sorted(res['kernel_flags'].keys())}")
            print(f"  Boot args: base={res['boot_args_bytes']['base']} B, "
                  f"with_nm={res['boot_args_bytes']['with_nativemetal']} B / {res['boot_args_bytes']['limit']} B")
            print(f"  Parity cases: {res['parity_case_count']}/{len(EXPECTED_PARITY_CASES)}")
            for w in res["warnings"]:
                print(f"  WARN: {w}")
            for e in res["errors"]:
                print(f"  ERROR: {e}", file=sys.stderr)
        return 0 if res["ok"] else 1

    if args.cmd == "build":
        bin_p = compile_parity_suite(args.out_dir / "verify_metal_parity", arch=args.arch)
        mtlb_p = build_mtlb22_fixture(args.out_dir / "parity_v22.metallib")
        info = {"ok": True, "binary": str(bin_p), "mtlb22": str(mtlb_p) if mtlb_p else None}
        if args.json:
            print(json.dumps(info, ensure_ascii=False, indent=2))
        else:
            print(f"OK: built {bin_p} (mtlb22={mtlb_p})")
        return 0

    if args.cmd == "run-local":
        return _run_local(args)

    if args.cmd == "compare":
        load_opt = lambda p: json.loads(p.read_text(encoding="utf-8")) if p else None  # noqa: E731
        diff = compare_reports(
            json.loads(args.baseline_a.read_text(encoding="utf-8")),
            json.loads(args.candidate_b.read_text(encoding="utf-8")),
            max_perf_regression=args.max_perf_regression,
            max_steady_power_w=args.max_steady_power_w,
            max_steady_temp_c=args.max_steady_temp_c,
            opdmark_a=load_opt(args.opdmark_a),
            opdmark_b=load_opt(args.opdmark_b),
            gpubench_a=load_opt(args.gpubench_a),
            gpubench_b=load_opt(args.gpubench_b),
            glcheck_a=load_opt(args.glcheck_a),
            glcheck_b=load_opt(args.glcheck_b),
            low_fps_a=load_opt(args.low_fps_a),
            low_fps_b=load_opt(args.low_fps_b),
            daily_a=load_opt(args.daily_a),
            daily_b=load_opt(args.daily_b),
        )
        md = render_compare_markdown(diff)
        if args.json_out:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(json.dumps(diff, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        if args.md_out:
            args.md_out.parent.mkdir(parents=True, exist_ok=True)
            args.md_out.write_text(md, encoding="utf-8")
        print(json.dumps(diff, ensure_ascii=False, indent=2) if args.json else md)
        return 0 if diff["verdict"] == "GO" else 1

    # cmd == "run": compile on host BEFORE acquiring device lease
    bin_p = compile_parity_suite(args.out_dir / "verify_metal_parity", arch=args.arch)
    mtlb_p = build_mtlb22_fixture(args.out_dir / "parity_v22.metallib")
    if args.no_lease:
        return _run_on_device(args, bin_p, mtlb_p)

    lease_mode = "shared-ro" if args.no_serial else "exclusive-ui"
    cmd = [
        sys.executable,
        str(ROOT / "scripts" / "device_lease.py"),
        "run",
        "--mode", lease_mode,
        "--owner", f"verify-metal-parity:{args.tag}",
        "--wait", str(args.lease_wait),
        "--ttl", "600",
        "--",
        sys.executable,
        str(Path(__file__).resolve()),
        "run",
        "--no-lease",
        "--tag", args.tag,
        "--out-dir", str(args.out_dir),
        "--arch", args.arch,
    ]
    if args.only:
        cmd.extend(["--only", args.only])
    if args.host:
        cmd.extend(["--host", args.host])
    if args.no_serial:
        cmd.append("--no-serial")
    if args.no_window:
        cmd.append("--no-window")
    if args.with_macos_apis:
        cmd.append("--with-macos-apis")
    if args.with_opdmark:
        cmd.extend(["--with-opdmark", "--opdmark-bin", args.opdmark_bin])
    if args.with_gpubench:
        cmd.extend(["--with-gpubench", args.with_gpubench])
    if args.with_glcheck:
        cmd.extend(["--with-glcheck", args.with_glcheck])
    if args.with_low_fps:
        cmd.append("--with-low-fps")
    if args.with_daily_workload:
        cmd.extend(["--with-daily-workload", args.with_daily_workload])
    if args.json:
        cmd.append("--json")
    return subprocess.run(cmd).returncode


if __name__ == "__main__":
    raise SystemExit(main())
