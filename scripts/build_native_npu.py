#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a standalone arm64/Hexagon kit. Stock files stay on the owner's host."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile

from device_lease import DeviceLease, LeaseError

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "tools/tablet/OPDNativeNPU"
SHELL = "fastrpc_shell_unsigned_3"
LIMIT = 5 << 20  # OPPO dsp-kernel/dsp/fastrpc_shared.h: INIT_FILELEN_MAX
SHELL_DIRS = (
    "/vendor/dsp/cdsp", "/vendor/dsp", "/vendor/bin", "/vendor/lib/rfsa/adsp",
    "/vendor/lib64/rfsa/adsp", "/odm/dsp/cdsp", "/odm/lib/rfsa/adsp", "/dsp/cdsp",
)


def check_elf(data: bytes, *, shell: bool) -> None:
    """Accept a complete ELF32 Hexagon executable or DSO, never the Android stub."""
    if len(data) < 52 or len(data) > (LIMIT if shell else 16 << 20):
        raise ValueError("invalid Hexagon image length")
    ident, kind, machine, version, _, off, _, _, eh, size, count = struct.unpack_from(
        "<16sHHIIIIIHHH", data)
    if (ident[:7] != b"\x7fELF\x01\x01\x01" or machine != 164 or version != 1 or
            not (kind == 3 or (shell and kind == 2))):
        raise ValueError("expected ELF32 little-endian EM_HEXAGON")
    if eh != 52 or size != 32 or not count or off < eh or off + size * count > len(data):
        raise ValueError("incomplete ELF program headers")
    executable = False
    for index in range(count):
        typ, start, _, _, file_size, mem_size, flags, _ = struct.unpack_from(
            "<8I", data, off + index * size)
        if typ == 1:
            if file_size > mem_size or start + file_size > len(data):
                raise ValueError("truncated ELF load segment")
            executable |= bool(file_size and flags & 1)
    if not executable:
        raise ValueError("no executable load segment")


def from_device(root: bool) -> bytes:
    # The device never chooses a command, file name or local path.
    def adb(*args: str) -> bytes:
        return subprocess.check_output(["adb", "-d", *args], timeout=20)

    with DeviceLease(mode="exclusive-ui", owner="npu-shell", wait_sec=30):
        model = adb("shell", "getprop", "ro.product.model").strip()
        device = adb("shell", "getprop", "ro.product.device").strip()
        if model != b"OPD2515" or device not in (b"OP6548L1", b"OPD2515"):
            raise ValueError("expected one USB OPPO Pad Mini (OPD2515)")
        command = ("for d in " + " ".join(SHELL_DIRS) + "; do "
                   'if [ -f "$d/' + SHELL + '" ] && [ -r "$d/' + SHELL + '" ]; then '
                   'exec cat "$d/' + SHELL + '"; fi; done')
        data = adb("exec-out", "su -c '" + command + "'" if root else command)
        if not data:
            raise ValueError(f"no readable {SHELL} on the selected tablet")
        check_elf(data, shell=True)
        return data


def read_shell(path: Path) -> bytes:
    meta = path.lstat()
    if path.name != SHELL or not stat.S_ISREG(meta.st_mode) or meta.st_size > LIMIT:
        raise ValueError(f"expected a regular {SHELL} file of at most 5 MiB")
    data = path.read_bytes()
    check_elf(data, shell=True)
    return data


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--shell", type=Path, help="shell extracted from your own OPD2515")
    source.add_argument("--adb", action="store_true", help="read only the shell via USB in ColorOS")
    parser.add_argument("--root", action="store_true", help="use an authorized Android su for --adb")
    args = parser.parse_args()
    if args.root and not args.adb:
        parser.error("--root requires --adb")
    os.umask(0o077)
    stock = from_device(args.root) if args.adb else read_shell(args.shell) if args.shell else None
    out = ROOT / "out"
    out.mkdir(exist_ok=True)
    dst = out / ("OPDNativeNPU-local" if stock else "OPDNativeNPU")
    # An older kit may still be serving the current RAM session. Keep its
    # root intact; the kernel ABI changed and the two clients cannot mix.
    if dst.is_symlink():
        raise ValueError("refusing to stage into a symlink")
    if (dst / "opd-npu").exists() and not (dst / "opd-npud").exists():
        dst = dst / "npu4"
    with tempfile.TemporaryDirectory(dir=out, prefix=".npu-") as tmp:
        kit = Path(tmp) / "kit"
        subprocess.run(["bash", SRC / "build.sh", kit], check=True)
        subprocess.run(["bash", "build.sh", kit / "dsp"], cwd=SRC / "dsp", check=True)
        check_elf((kit / "dsp/libopd_npu_skel.so").read_bytes(), shell=False)
        for path in (SRC / "README.md", SRC / "LICENSE.sqlsec", SRC / "dsp/LICENSE.ggml",
                     ROOT / "LICENSES/BSD-2-Clause-Patent.txt"):
            shutil.copy(path, kit)
        if stock:
            (kit / "dsp" / SHELL).write_bytes(stock)
            subprocess.run(["bash", SRC / "dsp/check-elf.sh", kit / "dsp/libopd_npu_skel.so",
                            kit / "dsp" / SHELL], check=True)
        # Refresh only the kit's own files. Never remove user-supplied dependencies.
        if dst.is_symlink() or any((dst / d).is_symlink() for d in ("include", "include/dsp", "dsp")):
            raise ValueError("refusing to stage into a symlink")
        if not stock and (dst / "dsp" / SHELL).exists():
            raise ValueError("a private shell is present in the source-only output directory")
        for src in kit.rglob("*"):
            if src.is_file():
                target = dst / src.relative_to(kit)
                target.parent.mkdir(parents=True, exist_ok=True)
                src.replace(target)
    print(f"{dst}: " + ("local kit with stock shell" if stock else "code only; no stock shell"))


if __name__ == "__main__":
    try:
        main()
    except (LeaseError, OSError, ValueError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"NativeNPU: {exc}") from exc
