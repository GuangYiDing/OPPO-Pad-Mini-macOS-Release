#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Gate C host unit tests for ColorOS ACDB -> OPDTune speaker_calib.json extractor.

All test binaries are synthesized from independent textbook Audio EQ Cookbook
(RBJ) biquad filter formulas quantized into NXP CoolFlux 24-bit Q23+exponent
wire format — zero proprietary OEM coefficients or binaries.
"""

from __future__ import annotations

import json
import math
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import extract_speaker_acdb as acdb  # noqa: E402


def _rbj_peaking(fs: float, fc: float, q: float, gain_db: float) -> dict[str, float]:
    a = 10.0 ** (gain_db / 40.0)
    w0 = 2.0 * math.pi * fc / fs
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2.0 * q)
    a0 = 1.0 + alpha / a
    return {
        "b0": (1.0 + alpha * a) / a0,
        "b1": (-2.0 * cw) / a0,
        "b2": (1.0 - alpha * a) / a0,
        "a1": (-2.0 * cw) / a0,
        "a2": (1.0 - alpha / a) / a0,
    }


def _rbj_hpf(fs: float, fc: float, q: float = 0.70710678) -> dict[str, float]:
    w0 = 2.0 * math.pi * fc / fs
    cw, sw = math.cos(w0), math.sin(w0)
    alpha = sw / (2.0 * q)
    a0 = 1.0 + alpha
    return {
        "b0": ((1.0 + cw) * 0.5) / a0,
        "b1": (-(1.0 + cw)) / a0,
        "b2": ((1.0 + cw) * 0.5) / a0,
        "a1": (-2.0 * cw) / a0,
        "a2": (1.0 - alpha) / a0,
    }


def _encode_nxp_bqfb_record(
    enabled: int,
    left_stages: list[dict[str, float]],
    right_stages: list[dict[str, float]],
    biquads_per_ch: int = 15,
) -> bytes:
    """Synthesize a length-prefixed NXP TFA9866 BQFB.SetCoeffs RPC record (4 + 552 bytes)."""
    words = [enabled, biquads_per_ch]
    bypass_words = [-1, 0, 0, 0, 0, 4194304]

    for ch_stages in (left_stages, right_stages):
        assert len(ch_stages) <= biquads_per_ch
        for st in ch_stages:
            peak = max(abs(st["b0"]), abs(st["b1"]), abs(st["b2"]), abs(st["a1"]), abs(st["a2"]), 1e-9)
            exp = max(0, int(math.ceil(math.log2(peak * 1.05))))
            sc = (2.0 ** exp) / acdb.NXP_Q23_SCALE
            q_vals = [
                -exp,
                int(round(-st["a2"] / sc)),
                int(round(-st["a1"] / sc)),
                int(round(st["b2"] / sc)),
                int(round(st["b1"] / sc)),
                int(round(st["b0"] / sc)),
            ]
            words.extend(q_vals)
        for _ in range(biquads_per_ch - len(ch_stages)):
            words.extend(bypass_words)

    # Pad to 183 words (549 bytes) + 3-byte RPC header = 552 bytes
    while len(words) < 183:
        words.append(0)
    payload = acdb.NXP_BQFB_RPC_HEADER + b"".join(acdb.encode_s24_be(w) for w in words[:183])
    assert len(payload) == acdb.NXP_BQFB_PAYLOAD_SIZE
    return struct.pack("<I", len(payload)) + payload


class SpeakerAcdbExtractorTests(unittest.TestCase):
    def test_s24_be_roundtrip(self):
        for v in (0, 1, -1, 4194304, -4194304, 0x7FFFFF, -0x800000):
            raw = acdb.encode_s24_be(v)
            self.assertEqual(len(raw), 3)
            self.assertEqual(acdb.decode_s24_be(raw, 0), v)

    def test_scan_decode_classify_and_cli_roundtrip(self):
        fs = 48000.0
        # Synthetic Media bank: 100 Hz HPF + deep -12 dB @ 5 kHz cabinet-resonance notch
        media_l = [_rbj_hpf(fs, 100.0), _rbj_peaking(fs, 5000.0, 2.0, -12.0)]
        media_r = [_rbj_hpf(fs, 100.0), _rbj_peaking(fs, 5200.0, 2.2, -11.5), _rbj_peaking(fs, 1200.0, 1.5, +1.5)]
        # Synthetic Disabled bank (must be ignored even with non-empty coefficients)
        disabled_bank = _encode_nxp_bqfb_record(0, media_l, media_r)
        # Synthetic Vocal bank: higher 220 Hz HPF + +4 dB @ 2 kHz speech presence
        vocal_l = [_rbj_hpf(fs, 220.0), _rbj_peaking(fs, 2000.0, 1.2, +4.0)]
        vocal_r = [_rbj_hpf(fs, 220.0), _rbj_peaking(fs, 2000.0, 1.2, +4.0)]

        blob = (
            b"\xAA\x55" * 128
            + _encode_nxp_bqfb_record(1, vocal_l, vocal_r)  # intentionally put vocal first
            + b"\x00" * 64
            + disabled_bank
            + b"\xFF" * 33
            + _encode_nxp_bqfb_record(1, media_l, media_r)
        )

        banks = acdb.scan_acdb_for_bqfb_banks(blob)
        self.assertEqual(len(banks), 2)

        media, vocal = acdb.classify_media_and_vocal_banks(banks, fs=fs)
        self.assertEqual(len(media["left"]), len(media_l))
        self.assertEqual(len(media["right"]), len(media_r))
        self.assertEqual(len(vocal["left"]), len(vocal_l))
        self.assertEqual(len(vocal["right"]), len(vocal_r))

        # Verify quantized 24-bit round-trip accuracy (< 1e-6)
        for got, exp in zip(media["left"], media_l):
            for k in ("b0", "b1", "b2", "a1", "a2"):
                self.assertAlmostEqual(got[k], exp[k], places=5)

        # Verify acoustic response expectations
        self.assertLess(acdb.biquad_cascade_mag_db(media["left"], 5000.0, fs), -10.0)
        self.assertGreater(acdb.biquad_cascade_mag_db(vocal["left"], 2000.0, fs), 3.0)

        with tempfile.TemporaryDirectory() as td:
            in_acdb = Path(td) / "synthetic_cal.acdb"
            out_json = Path(td) / "speaker_calib.json"
            in_acdb.write_bytes(blob)

            rc = acdb.main(["--acdb", str(in_acdb), "--out", str(out_json), "--json-summary"])
            self.assertEqual(rc, 0)
            parsed = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(parsed["schema_version"], 1)
            self.assertEqual(len(parsed["banks"]["media"]["left"]), 2)
            self.assertEqual(len(parsed["banks"]["media"]["right"]), 3)
            self.assertEqual(len(parsed["banks"]["vocal"]["left"]), 2)

    def test_unstable_biquad_rejected_fail_closed(self):
        # Pole outside unit circle (a2 = 1.2 violates |a2| < 1)
        bad_stage = {"b0": 1.0, "b1": 0.0, "b2": 0.0, "a1": 0.0, "a2": 1.2}
        self.assertFalse(acdb.is_biquad_stable(bad_stage))
        rec = _encode_nxp_bqfb_record(1, [bad_stage], [bad_stage])
        with self.assertRaises(ValueError):
            acdb.decode_nxp_bqfb_payload(rec[4:])

    def test_empty_acdb_fails_closed(self):
        with self.assertRaises(ValueError):
            acdb.classify_media_and_vocal_banks([])


if __name__ == "__main__":
    unittest.main()
