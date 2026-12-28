# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Opt into CDSP on the packer's private RAM payload, never on a stock ADT or an ESP."""
import struct
import subprocess
import tempfile
import tomllib
from pathlib import Path

from patch_bootimg_args import patch_toml_args

# AlorP no-map ranges: modem:cdsp (PAS 18) and modem:cdsp_dtb (PAS 37).
REGIONS = ((0x9D700000, 0x01900000), (0x9F000000, 0x80000))


def verify_reservations(adt: bytes) -> None:
    # UniXNU devicetree.py: a 32-byte name, little-endian size and whole <QQ> pairs.
    key = b"darwinboot-memory-outside-kept".ljust(32, b"\0")
    if adt.count(key) != 1:
        raise ValueError("Expected a single /chosen/darwinboot-memory-outside-kept")
    at = adt.index(key) + len(key)
    start = at + 4
    size = int.from_bytes(adt[at:start], "little")
    end = start + size
    if at % 4 or not size or size % 16 or end > len(adt):
        raise ValueError("Malformed outside-kept table")
    kept = list(struct.iter_unpack("<QQ", adt[start:end]))
    if any(not length or base + length >= 1 << 64 for base, length in kept):
        raise ValueError("Invalid outside-kept range")
    for start, size in REGIONS:
        if not any(base <= start and base + length >= start + size for base, length in kept):
            raise ValueError(f"Missing CDSP reservation at {start:#x}; rebuild the board payload")


def route(config: str, *, ane: bool = False) -> str:
    entries = [e for e in tomllib.loads(config).get("entry", []) if "args" in e]
    if len(entries) != 1 or entries[0].get("path") != "Payloads/kernel.macho":
        raise ValueError("Expected a single RAM kernel entry")
    options = ["opd-npu=1"]
    if ane:
        options.append("opd-ane=1")
    updated = patch_toml_args(config, options, ["opd-ane"])
    args = next(e["args"] for e in tomllib.loads(updated)["entry"] if "args" in e)
    if len(args.encode()) > 1019:
        raise ValueError("NPU boot arguments exceed 1019 bytes")
    return updated


def inject(payload: Path, *, ane: bool = False) -> None:
    root = "::/EFI/UniXNU/"
    read = ["mcopy", "-i", payload]
    verify_reservations(subprocess.check_output([*read, root + "Payloads/kernel.macho.adt", "-"]))
    dest = root + "unixnu.toml"
    config = subprocess.check_output([*read, dest, "-"], text=True)
    updated = route(config, ane=ane).encode()
    with tempfile.TemporaryDirectory(prefix="opd-npu-") as tmp:
        path = Path(tmp) / "unixnu.toml"
        path.write_bytes(updated)
        subprocess.run(["mcopy", "-o", "-i", payload, path, dest], check=True)
    if subprocess.check_output([*read, dest, "-"]) != updated:
        raise RuntimeError("NPU readback mismatch: unixnu.toml")
    print("CDSP: PAS 18/37 verified, opd-npu=1" + (", opd-ane=1" if ane else ""))
