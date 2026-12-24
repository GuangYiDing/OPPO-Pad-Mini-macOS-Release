#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Pure Read-Only ColorOS ACDB -> OPDTune Speaker Calibration JSON Extractor.

Reads YOUR OWN device's ColorOS Qualcomm ACDB calibration blob
(`/odm/etc/acdbdata/acdb_cal.acdb`, never distributed in Git), scans for NXP
TFA9866 CoolFlux `BQFB.SetCoeffs` RPC payloads (size=552, header `00 82 00`),
decodes active 24-bit Q23+exponent biquad stages, validates Jury/Schur pole
stability, classifies Media vs Vocal banks acoustically, and writes
`speaker_calib.json` for runtime loading by `OPDTune.app`.

Safety guarantee: 100% READ-ONLY on Android (when using --adb). Never modifies
any Android partition and never distributes proprietary OEM coefficients in Git.
"""

from __future__ import annotations

import argparse
import cmath
import hashlib
import json
import math
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Sequence

NXP_BQFB_PAYLOAD_SIZE = 552
NXP_BQFB_RPC_HEADER = b"\x00\x82\x00"  # module=0x82 (BQFB), cmd=0x00 (SetCoeffs)
NXP_Q23_SCALE = float(1 << 23)         # 8388608.0
DEFAULT_SAMPLE_RATE = 48000.0
MAX_BIQUADS_PER_CH = 16


def decode_s24_be(buf: bytes, offset: int) -> int:
    """Decode a signed 24-bit big-endian two's complement integer."""
    val = (buf[offset] << 16) | (buf[offset + 1] << 8) | buf[offset + 2]
    if val & 0x800000:
        val -= 0x1000000
    return val


def encode_s24_be(val: int) -> bytes:
    """Encode a signed 24-bit big-endian two's complement integer (used by tests)."""
    if not (-0x800000 <= val <= 0x7FFFFF):
        raise ValueError(f"Signed 24-bit integer out of range: {val}")
    if val < 0:
        val += 0x1000000
    return bytes(((val >> 16) & 0xFF, (val >> 8) & 0xFF, val & 0xFF))


def is_biquad_stable(bq: dict[str, float]) -> bool:
    """Strict Jury/Schur pole-stability check for a Direct-Form II biquad (a0 == 1)."""
    vals = (bq["b0"], bq["b1"], bq["b2"], bq["a1"], bq["a2"])
    if not all(math.isfinite(v) for v in vals):
        return False
    a1 = bq["a1"]
    a2 = bq["a2"]
    return abs(a2) < 1.0 - 1e-9 and abs(a1) < (1.0 + a2) - 1e-9


def biquad_cascade_mag_db(stages: Sequence[dict[str, float]], freq_hz: float, fs: float = DEFAULT_SAMPLE_RATE) -> float:
    """Evaluate cascaded biquad magnitude response in dB at `freq_hz`."""
    w = 2.0 * math.pi * freq_hz / fs
    z1 = cmath.exp(-1j * w)
    z2 = z1 * z1
    h = 1.0 + 0.0j
    for s in stages:
        num = s["b0"] + s["b1"] * z1 + s["b2"] * z2
        den = 1.0 + s["a1"] * z1 + s["a2"] * z2
        if abs(den) < 1e-15:
            return 120.0
        h *= num / den
    mag = abs(h)
    return 20.0 * math.log10(max(mag, 1e-12))


def decode_nxp_bqfb_payload(payload: bytes) -> dict | None:
    """Decode one 552-byte NXP TFA9866 `BQFB.SetCoeffs` block.

    Returns None for disabled banks (`enabled == 0`), raises ValueError on
    malformed payloads or unstable poles.
    """
    if len(payload) != NXP_BQFB_PAYLOAD_SIZE or payload[:3] != NXP_BQFB_RPC_HEADER:
        raise ValueError("Invalid NXP BQFB.SetCoeffs payload header or length")

    body = payload[3:]
    word_count = len(body) // 3  # 183 words (2 header + 30*6 biquad + 1 trailing pad)
    words = [decode_s24_be(body, i * 3) for i in range(word_count)]

    enabled = words[0]
    biquads_per_ch = words[1]
    if enabled == 0:
        return None
    if enabled not in (1, 2):
        raise ValueError(f"Unexpected BQFB enabled flag: {enabled}")
    if not (1 <= biquads_per_ch <= MAX_BIQUADS_PER_CH):
        raise ValueError(f"Invalid BQFB biquads_per_channel: {biquads_per_ch}")
    if 2 + (2 * biquads_per_ch * 6) > len(words):
        raise ValueError("Truncated BQFB biquad coefficient table")

    left: list[dict[str, float]] = []
    right: list[dict[str, float]] = []

    for bi in range(2 * biquads_per_ch):
        base = 2 + bi * 6
        g = tuple(words[base : base + 6])
        # CoolFlux bypass sentinels: (-1, 0, 0, 0, 0, 0x400000) or all zeros
        if g == (-1, 0, 0, 0, 0, 4194304) or all(v == 0 for v in g):
            continue
        exp = abs(g[0])
        if exp > 12:
            raise ValueError(f"Implausible BQFB exponent {g[0]} at stage {bi}")
        sc = (2.0 ** exp) / NXP_Q23_SCALE
        bq = {
            "b0": round(g[5] * sc, 10),
            "b1": round(g[4] * sc, 10),
            "b2": round(g[3] * sc, 10),
            "a1": round(-g[2] * sc, 10),
            "a2": round(-g[1] * sc, 10),
        }
        if not is_biquad_stable(bq):
            raise ValueError(f"Unstable decoded biquad at stage {bi}: {bq}")
        if bi < biquads_per_ch:
            left.append(bq)
        else:
            right.append(bq)

    if not left and not right:
        return None
    return {"left": left, "right": right}


def scan_acdb_for_bqfb_banks(acdb_bytes: bytes) -> list[dict]:
    """Scan an ACDB binary for all active NXP TFA9866 `BQFB.SetCoeffs` blocks."""
    needle = struct.pack("<I", NXP_BQFB_PAYLOAD_SIZE) + NXP_BQFB_RPC_HEADER
    banks: list[dict] = []
    pos = 0
    while True:
        idx = acdb_bytes.find(needle, pos)
        if idx < 0:
            break
        payload_start = idx + 4
        payload_end = payload_start + NXP_BQFB_PAYLOAD_SIZE
        if payload_end <= len(acdb_bytes):
            decoded = decode_nxp_bqfb_payload(acdb_bytes[payload_start:payload_end])
            if decoded is not None:
                decoded["offset_hex"] = f"0x{payload_start:x}"
                banks.append(decoded)
        pos = idx + 1
    return banks


def classify_media_and_vocal_banks(banks: Sequence[dict], fs: float = DEFAULT_SAMPLE_RATE) -> tuple[dict, dict]:
    """Assign active BQFB banks to `media` (full-range music) and `vocal` (voice/call).

    Acoustic heuristic:
      - Micro-speaker media calibration notches the upper-mid cabinet resonance (~4-6 kHz)
        and preserves deeper low-mid extension (~150-300 Hz).
      - Vocal/handset-voice calibration emphasizes 1-3 kHz intelligibility relative to 5 kHz.
    If only one active bank exists, it is used for both `media` and `vocal`.
    """
    if not banks:
        raise ValueError("No active NXP TFA9866 BQFB.SetCoeffs filter banks found in ACDB")
    if len(banks) == 1:
        b = banks[0]
        return b, b

    def vocal_score(bank: dict) -> float:
        stages = bank["left"] or bank["right"]
        # Higher mid-band presence (1.5-2.5 kHz) and higher bass rolloff (120 Hz attenuation)
        # characterize vocal/speech presets over full-range media presets.
        g_120 = biquad_cascade_mag_db(stages, 120.0, fs)
        g_2000 = biquad_cascade_mag_db(stages, 2000.0, fs)
        g_5000 = biquad_cascade_mag_db(stages, 5000.0, fs)
        return (g_2000 - g_120) + 0.5 * g_5000

    # Deduplicate identical banks while preserving discovery order
    unique: list[dict] = []
    seen_sigs: set[str] = set()
    for b in banks:
        sig = json.dumps({"l": b["left"], "r": b["right"]}, sort_keys=True)
        if sig not in seen_sigs:
            seen_sigs.add(sig)
            unique.append(b)

    if len(unique) == 1:
        return unique[0], unique[0]

    ordered = sorted(unique, key=vocal_score)
    media_bank = ordered[0]
    vocal_bank = ordered[-1]
    return media_bank, vocal_bank


def extract_speaker_calibration(acdb_path: Path, out_json: Path, fs: float = DEFAULT_SAMPLE_RATE) -> dict:
    """Extract active speaker biquad banks from `acdb_path` and write `out_json`."""
    raw = acdb_path.read_bytes()
    banks = scan_acdb_for_bqfb_banks(raw)
    media, vocal = classify_media_and_vocal_banks(banks, fs=fs)

    doc = {
        "schema_version": 1,
        "sample_rate": fs,
        "source_file": acdb_path.name,
        "source_sha256": hashlib.sha256(raw).hexdigest(),
        "banks": {
            "media": {
                "left": media["left"],
                "right": media["right"],
            },
            "vocal": {
                "left": vocal["left"],
                "right": vocal["right"],
            },
        },
    }

    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")

    return {
        "source_file": acdb_path.name,
        "source_sha256": doc["source_sha256"],
        "out_json": str(out_json),
        "active_banks_found": len(banks),
        "media_stages": {"left": len(media["left"]), "right": len(media["right"])},
        "vocal_stages": {"left": len(vocal["left"]), "right": len(vocal["right"])},
        "media_5khz_db": round(biquad_cascade_mag_db(media["left"], 5000.0, fs), 2),
        "vocal_2khz_db": round(biquad_cascade_mag_db(vocal["left"], 2000.0, fs), 2),
    }


def _pull_acdb_via_adb(dest_dir: Path) -> Path:
    """Strictly read-only pull of the device's own acdb_cal.acdb via rooted ADB."""
    adb = shutil.which("adb")
    if not adb:
        raise RuntimeError("Missing 'adb' in PATH (install Android platform-tools)")

    devs = subprocess.check_output([adb, "devices"], text=True, timeout=15)
    online = [ln.split()[0] for ln in devs.splitlines()[1:] if ln.strip().endswith("\tdevice")]
    if not online:
        raise RuntimeError("No Android ADB device connected (boot stock ColorOS with USB debugging)")

    model = subprocess.check_output([adb, "shell", "getprop", "ro.product.model"], text=True, timeout=15).strip()
    device = subprocess.check_output([adb, "shell", "getprop", "ro.product.device"], text=True, timeout=15).strip()
    if "OPD2515" not in model and "OP6548L1" not in device:
        raise RuntimeError(f"Expected OPPO Pad Mini (OPD2515/OP6548L1), got model={model!r} device={device!r}")

    find_cmd = (
        "for f in /odm/etc/acdbdata/acdb_cal.acdb "
        "/vendor/etc/acdbdata/acdb_cal.acdb "
        "/odm/etc/acdbdata/*.acdb; do "
        "[ -f \"$f\" ] && echo \"$f\" && break; done"
    )
    remote = subprocess.check_output([adb, "shell", "su", "-c", find_cmd], text=True, timeout=15).strip().splitlines()
    if not remote or not remote[0]:
        raise RuntimeError("Could not locate acdb_cal.acdb under /odm/etc/acdbdata/ on device")

    remote_path = remote[0].strip()
    raw = subprocess.check_output([adb, "exec-out", f"su -c 'cat {shlex.quote(remote_path)}'"], timeout=15)
    if not raw:
        raise RuntimeError(f"Empty read from {remote_path}")
    local_path = dest_dir / Path(remote_path).name
    local_path.write_bytes(raw)
    return local_path


def main(argv: Sequence[str] | None = None) -> int:
    repo_dir = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(
        description="Extract OPPO Pad Mini (OPD2515) ColorOS ACDB TFA9866 biquads into OPDTune speaker_calib.json."
    )
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--acdb", type=Path, help="Path to locally extracted acdb_cal.acdb")
    src.add_argument("--adb", action="store_true", help="Pull acdb_cal.acdb read-only from rooted ColorOS via ADB")
    ap.add_argument(
        "--out",
        type=Path,
        default=repo_dir / "vendor-fw-out" / "opdtune" / "speaker_calib.json",
        help="Output JSON path (default: vendor-fw-out/opdtune/speaker_calib.json)",
    )
    ap.add_argument("--json-summary", action="store_true", help="Print summary as JSON")
    args = ap.parse_args(argv)

    if args.adb:
        with tempfile.TemporaryDirectory(prefix="opd2515-acdb-") as td:
            acdb_path = _pull_acdb_via_adb(Path(td))
            summary = extract_speaker_calibration(acdb_path, args.out)
    else:
        if not args.acdb.is_file():
            print(f"ERROR: ACDB file not found: {args.acdb}", file=sys.stderr)
            return 1
        summary = extract_speaker_calibration(args.acdb, args.out)

    if args.json_summary:
        print(json.dumps(summary, indent=2, ensure_ascii=False))
    else:
        print(f"Decoded ACDB: {summary['source_file']} (active BQFB banks: {summary['active_banks_found']})")
        print(f"  Media bank: L={summary['media_stages']['left']} R={summary['media_stages']['right']} biquads (5 kHz = {summary['media_5khz_db']:+.2f} dB)")
        print(f"  Vocal bank: L={summary['vocal_stages']['left']} R={summary['vocal_stages']['right']} biquads (2 kHz = {summary['vocal_2khz_db']:+.2f} dB)")
        print(f"  Wrote: {summary['out_json']}")
        print("\nInstall onto tablet macOS for OPDTune.app:")
        print("  ssh macos@<TABLET_IP> 'mkdir -p \"~/Library/Application Support/OPDTune\"'")
        print(f"  scp {args.out} 'macos@<TABLET_IP>:~/Library/Application Support/OPDTune/speaker_calib.json'")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
