#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Compliant unlinked prebuilt release archiver, auditor, and hydrator for OPD2515.

Splits distributable pure open-source compilation products from non-distributable outputs:
  - Distributable (open-source BSD/MIT/Apache/APSL-2.0, unlinked):
      * Open-source UEFI loaders (`UniXNU.efi`, `DarwinBoot.efi`)
      * Clean unlinked open-source static libraries (`libArmCpu.a`, `libArmDTPlatform.a`,
        `libAppleKeyStoreState.a`, `libpthread_kernel.a`, `libNativeGOPPresenter.a`)
      * Clean unlinked BSD-2-Clause-Patent OPD2515 driver `.o` files (e.g. Wi-Fi, Rproc,
        GPU probe, DPU, Audio, USB, Bluetooth, Thermal, Sensors)
  - STRICTLY NEVER distributable (always compiled/linked locally on the user's device):
      * Any linked XNU kernel binary (`mach.development.*`, `mach_kernel`, `kernel.macho`)
      * Firmware-embedding objects (`Opd2515GpuFirmware.*`, `Opd2515WifiBdf.*`)
      * Combined archives containing firmware/GPL objects (`libNativeLegacyDisplay.late.a`)
      * Per-device owner key objects (`RootAnchor.o`, `verified-root-*`)
      * GPL-2.0-only driver objects (`iris_*.o`, distributed in source form only per THIRD_PARTY_NOTICES.md)
      * Apple kernelcache-VA-bound objects (`*.late.o`, `*-addresses.o`, `original-addresses.o`)
      * Apple `corecrypto`, IPSW/kernelcache/kexts/TrustCache/dyld, vendor firmware (`.mbn`/`.fw`/`bdwlan`/`regdb.bin`),
        `opd2515-gpu-addon.bin`, `scratch-data.img`, and signing keys.

Every archive is written deterministically (`uid=gid=mtime=0`, sorted members), audited
against strict forbidden-substring / suffix / binary-marker / ar-member blacklists, and
bound to deterministic source-tree fingerprints (`prebuilt-manifest.json`).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path, PurePosixPath
from typing import Any

sys.dont_write_bytecode = True

PREBUILT_MANIFEST_FORMAT = 1
PREBUILT_MANIFEST_NAME = "prebuilt-manifest.json"
PREBUILT_SUMS_NAME = "PREBUILT-SHA256SUMS"
OBJ_MANIFEST_REL = "prebuilt-obj-manifest.json"

ARCHIVE_ROLES = {
    "boot": "opd2515-prebuilt-boot.tar.zst",
    "kernel_objs": "opd2515-prebuilt-kernel-objs.tar.zst",
}

# Exact basenames (lowercased for macOS case-insensitive APFS safety) that MUST NEVER enter a prebuilt archive.
NEVER_PREBUILT_OBJECTS = frozenset({
    "opd2515gpufirmware.o",
    "opd2515gpufirmware.c",
    "opd2515gpufirmware.late.o",
    "opd2515wifibdf.o",
    "opd2515wifibdf.c",
    "opd2515wifibdf.late.o",
    "opd2515hwmon.o",
    "opd2515hwmon.cpp",
    "opd2515videoprobe.o",
    "opd2515videoprobe.cpp",
    "nativelegacydisplay.o",
    "rootanchor.o",
    "rootanchor.c",
    "original-addresses.o",
    "original-bindings.o",
})

# Lowercased path/member substrings strictly forbidden in any public prebuilt archive.
FORBIDDEN_SUBSTRINGS = (
    "kernel.macho",
    "kernelcollection",
    "kernelcache",
    "mach.development",
    "mach.release",
    "mach_kernel",
    "boot.bin",
    "boot.img",
    "boot-esp",
    "payload.img",
    "disk.img",
    "disk.sparse",
    "esp.fat",
    "trustcache",
    "gpuaddon",
    "gpu-addon",
    "vroot",
    "scratch-data",
    "scratch-disk",
    "data-ram",
    "opd2515gpufirmware",
    "opd2515wifibdf",
    "opd2515hwmon",
    "opd2515videoprobe",
    "nativelegacydisplay",
    "rootanchor",
    "libnativelegacydisplay",
    "corecrypto",
    "verified-root-",
    "macosx",
    "iphoneos",
    "kernel_debug_kit",
    "command_line_tools",
    "cltools",
    "libclang_rt.cc_kext",
    "gen80900_",
    "bdwlan",
    "regdb.bin",
    "amss",
    "wcn7750",
    "capture/",
    "inputs/",
    "identity.bin",
    "sensors-registry",
    "ota-release.ed25519",
    ".ota_keys",
)

# Basename prefixes strictly forbidden (GPL-2.0-only iris_*.o must remain source-only).
FORBIDDEN_BASENAME_PREFIXES = (
    "iris_",
)

# Lowercased suffixes strictly forbidden (incl. Apple-VA-bound `.late.o`, `-addresses.o`, `-bindings.o`).
FORBIDDEN_SUFFIXES = (
    ".late.o",
    "-addresses.o",
    "-bindings.o",
    ".ipsw",
    ".dmg",
    ".pkg",
    ".xip",
    ".aea",
    ".fcs.pem",
    ".mbn",
    ".mdt",
    ".fw",
    ".ko",
    ".opdpkg",
    ".macho",
    ".dbr",
    ".key",
    ".pem",
)

FORBIDDEN_BINARY_MARKERS = (
    b"libclang_rt.cc_kext",
    b"LLVM_PROFILE_FILE",
    b"___llvm_profile_register_function",
    b"lprofGetHostName",
)

# Clean open-source static library outputs under `<build_root>/` safe to include.
CLEAN_STATIC_LIBS = (
    "armcpu/libArmCpu.a",
    "armdt-platform/libArmDTPlatform.a",
    "apple-key-store-state/libAppleKeyStoreState.a",
    "libpthread-kernel/libpthread_kernel.a",
    "native-gop-presenter/libNativeGOPPresenter.a",
)

# Clean driver object directories under `<build_root>/` whose pure BSD `.o` files can be cached.
CLEAN_OBJ_DIRS = (
    "opd2515-drivers",
    "opd2515-hid",
    "opd2515-xhci",
    "native-legacy-display",
)


class ComplianceError(ValueError):
    """Raised when an archive or payload violates OPD2515 compliance / safety rules."""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def resolve_zstd_bin(zstd_bin: str | Path | None = None, *, workspace: Path | None = None) -> str:
    """Resolve an executable `zstd` binary even under launchd's minimal PATH."""
    candidates: list[Path] = []
    if zstd_bin is not None:
        candidates.append(Path(zstd_bin))
    if workspace is not None:
        candidates.append(workspace / "toolchain" / "bin" / "zstd")
    which = shutil.which("zstd")
    if which:
        candidates.append(Path(which))
    for std in (
        Path("/opt/homebrew/bin/zstd"),
        Path("/usr/local/bin/zstd"),
        Path("/usr/bin/zstd"),
    ):
        candidates.append(std)
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise ComplianceError("zstd executable not found (checked explicit path, workspace toolchain, PATH, Homebrew)")


def _check_member_name(name: str) -> None:
    if "\0" in name or "\n" in name or "\r" in name or "\\" in name:
        raise ComplianceError(f"Control character or backslash in archive member path: {name!r}")
    if name != name.strip():
        raise ComplianceError(f"Leading or trailing whitespace in archive member path: {name!r}")
    rel = PurePosixPath(name)
    if rel.is_absolute() or ".." in rel.parts or not rel.parts or name in ("", "."):
        raise ComplianceError(f"Unsafe archive member path: {name!r}")
    low = rel.as_posix().lower()
    for sub in FORBIDDEN_SUBSTRINGS:
        if sub in low:
            raise ComplianceError(f"Forbidden path substring {sub!r} in archive member: {name}")
    # Check EVERY path segment so tar entries without directory headers (e.g. objs/iris_VtHost.o/ok.o)
    # or whitespace-padded names cannot shadow forbidden prefixes/suffixes/basenames.
    for part in rel.parts:
        if part != part.strip():
            raise ComplianceError(f"Leading or trailing whitespace in path component {part!r} of {name!r}")
        part_low = part.lower()
        if part_low in NEVER_PREBUILT_OBJECTS:
            raise ComplianceError(f"Forbidden non-distributable object in archive: {name}")
        for pref in FORBIDDEN_BASENAME_PREFIXES:
            if part_low.startswith(pref):
                raise ComplianceError(f"Forbidden source-only prefix {pref!r} in archive member: {name}")
        for suf in FORBIDDEN_SUFFIXES:
            if part_low.endswith(suf):
                raise ComplianceError(f"Forbidden file suffix {suf!r} in archive member: {name}")


def _iter_ar_members(data: bytes, archive_label: str) -> list[tuple[str, bytes]]:
    """Parse standard Unix/BSD ar archive (`!<arch>\\n`) into (member_name, payload) pairs.

    Fails closed on non-standard `.a` formats (macOS universal/FAT 0xCAFEBABE, GNU thin
    `!<thin>\\n`, or corrupt headers/trailing bytes) so hidden nested objects can never slip past audit.
    """
    if not data.startswith(b"!<arch>\n"):
        raise ComplianceError(
            f"Unsupported or corrupt static archive format (expected '!<arch>\\n'): {archive_label}"
        )
    out: list[tuple[str, bytes]] = []
    pos = 8
    n = len(data)
    ext_names = b""
    seen_strtab = False
    seen_symtab = False
    while pos + 60 <= n:
        hdr = data[pos : pos + 60]
        if hdr[58:60] != b"`\n":
            raise ComplianceError(f"Malformed ar header in {archive_label} at offset {pos}")
        raw_name = hdr[0:16].decode("ascii", errors="replace").rstrip(" ")
        size_str = hdr[48:58].decode("ascii", errors="replace").rstrip(" ")
        if not size_str or not size_str.isascii() or not size_str.isdigit():
            raise ComplianceError(f"Malformed ar member size in {archive_label}: {size_str!r}")
        size = int(size_str)
        body_start = pos + 60
        body_end = body_start + size
        if body_end > n:
            raise ComplianceError(f"Truncated ar member {raw_name!r} in {archive_label}")
        body = data[body_start:body_end]
        next_pos = body_end + (size & 1)
        if next_pos <= pos:
            raise ComplianceError(f"Non-advancing ar member in {archive_label} at offset {pos}")
        pos = next_pos

        # Only exempt at most ONE leading string table (`//`) and ONE leading symbol table
        # BEFORE the first regular member (`not out`), never via trailing-slash stripping or
        # GNU `//` lookup, and reject nested archive magic inside them.
        if not out and raw_name == "//":
            if seen_strtab:
                raise ComplianceError(f"Duplicate GNU string table '//' in {archive_label}")
            if body.startswith(b"!<arch>\n") or body.startswith(b"!<thin>\n"):
                raise ComplianceError(f"Nested archive magic inside GNU string table in {archive_label}")
            seen_strtab = True
            ext_names = body
            continue
        if not out and raw_name in ("/", "/SYM64/", "__.SYMDEF", "__.SYMDEF SORTED"):
            if seen_symtab:
                raise ComplianceError(f"Duplicate leading symbol table {raw_name!r} in {archive_label}")
            if body.startswith(b"!<arch>\n") or body.startswith(b"!<thin>\n"):
                raise ComplianceError(f"Nested archive magic inside symbol table {raw_name!r} in {archive_label}")
            seen_symtab = True
            continue
        is_bsd_ext = False
        if raw_name.startswith("#1/"):
            is_bsd_ext = True
            len_str = raw_name[3:]
            if not len_str or not len_str.isascii() or not len_str.isdigit():
                raise ComplianceError(f"Malformed BSD ar member name length in {archive_label}: {raw_name!r}")
            name_len = int(len_str)
            if name_len < 0 or name_len > len(body):
                raise ComplianceError(f"Invalid BSD ar member name length ({name_len}) in {archive_label}")
            raw_bsd_name = body[:name_len].rstrip(b"\0")
            if b"\0" in raw_bsd_name or b"\n" in raw_bsd_name or b"\r" in raw_bsd_name:
                raise ComplianceError(f"Invalid control byte in BSD ar member name in {archive_label}: {raw_bsd_name!r}")
            mname = raw_bsd_name.decode("utf-8", errors="replace")
            mbody = body[name_len:]
        elif raw_name.startswith("/") and len(raw_name) > 1 and raw_name[1:].isascii() and raw_name[1:].isdigit():
            off = int(raw_name[1:])
            if off < 0 or off >= len(ext_names):
                raise ComplianceError(f"Out-of-range GNU ar extended name offset {off} in {archive_label}")
            end = ext_names.find(b"\n", off)
            raw_gnu_name = ext_names[off : end if end >= 0 else len(ext_names)]
            if raw_gnu_name.endswith(b"/"):
                raw_gnu_name = raw_gnu_name[:-1]
            if b"\0" in raw_gnu_name or b"\n" in raw_gnu_name or b"\r" in raw_gnu_name:
                raise ComplianceError(f"Invalid control byte in GNU ar member name in {archive_label}: {raw_gnu_name!r}")
            mname = raw_gnu_name.decode("utf-8", errors="replace")
            mbody = body
        else:
            mname = raw_name[:-1] if raw_name.endswith("/") else raw_name
            mbody = body
        if not out and is_bsd_ext and mname in ("__.SYMDEF", "__.SYMDEF SORTED"):
            if seen_symtab:
                raise ComplianceError(f"Duplicate leading BSD symbol table {mname!r} in {archive_label}")
            if mbody.startswith(b"!<arch>\n") or mbody.startswith(b"!<thin>\n"):
                raise ComplianceError(f"Nested archive magic inside BSD symbol table {mname!r} in {archive_label}")
            seen_symtab = True
            continue
        if "/" in mname or "\\" in mname:
            raise ComplianceError(
                f"Static archive member name must be a flat basename (no path separators): {mname!r} in {archive_label}"
            )
        out.append((mname, mbody))
    if pos != n:
        raise ComplianceError(
            f"Trailing truncated ar bytes in {archive_label} (parsed {pos} of {n} bytes)"
        )
    return out


def audit_member_bytes(name: str, data: bytes) -> None:
    """Audit a single file's path, binary markers, and (for .a archives) nested member names."""
    _check_member_name(name)
    for marker in FORBIDDEN_BINARY_MARKERS:
        if marker in data:
            raise ComplianceError(f"Forbidden binary marker {marker!r} found in {name}")
    if name.lower().endswith(".a") or data.startswith(b"!<arch>\n") or data.startswith(b"!<thin>\n"):
        for mname, mbody in _iter_ar_members(data, name):
            if mname.lower().endswith(".a") or mbody.startswith(b"!<arch>\n") or mbody.startswith(b"!<thin>\n"):
                raise ComplianceError(f"Nested static archive forbidden inside {name}: {mname}")
            # Check raw nested member name directly so exact basename rules (NEVER_PREBUILT_OBJECTS / prefixes) match.
            _check_member_name(mname)
            for marker in FORBIDDEN_BINARY_MARKERS:
                if marker in mbody:
                    raise ComplianceError(f"Forbidden binary marker {marker!r} found in {name}:{mname}")


def _decompress_zst_to_tar(archive_path: Path, tar_out: Path, *, zstd_bin: str | Path | None = None, workspace: Path | None = None) -> None:
    exe = resolve_zstd_bin(zstd_bin, workspace=workspace)
    subprocess.run(
        [exe, "-q", "-d", "-f", str(archive_path), "-o", str(tar_out)],
        check=True,
    )


def _compress_tar_to_zst(tar_in: Path, archive_out: Path, *, zstd_bin: str | Path | None = None, workspace: Path | None = None) -> None:
    exe = resolve_zstd_bin(zstd_bin, workspace=workspace)
    subprocess.run(
        [exe, "-q", "-15", "--threads=0", "-f", str(tar_in), "-o", str(archive_out)],
        check=True,
    )


def _stage_and_audit_archive(
    archive_path: Path,
    work_dir: Path,
    *,
    expected_sha256: str = "",
    zstd_bin: str | Path | None = None,
    workspace: Path | None = None,
) -> tuple[Path, str, dict[str, Any]]:
    """Copy archive once into a private staging dir, verify SHA-256, decompress once, and audit.

    Eliminates TOCTOU windows between hashing, compliance auditing, and extraction while avoiding
    redundant zstd decompression.
    """
    if not archive_path.is_file():
        raise ComplianceError(f"Archive not found: {archive_path}")
    staged_copy = work_dir / f"staged-{archive_path.name}"
    h = hashlib.sha256()
    size = 0
    with archive_path.open("rb") as src_f, staged_copy.open("wb") as dst_f:
        for chunk in iter(lambda: src_f.read(1 << 20), b""):
            h.update(chunk)
            dst_f.write(chunk)
            size += len(chunk)
    digest = h.hexdigest()
    if expected_sha256 and digest != expected_sha256.lower():
        raise ComplianceError(
            f"Prebuilt archive SHA-256 mismatch for {archive_path.name}: "
            f"expected {expected_sha256.lower()}, got {digest}"
        )

    tar_path = staged_copy
    mode = "r:*"
    if archive_path.name.endswith(".tar.zst") or archive_path.name.endswith(".zst"):
        tar_path = work_dir / "archive.tar"
        _decompress_zst_to_tar(staged_copy, tar_path, zstd_bin=zstd_bin, workspace=workspace)
        mode = "r:"

    member_count = 0
    total_bytes = 0
    seen: set[str] = set()
    with tarfile.open(tar_path, mode) as tf:
        for member in tf.getmembers():
            if member.isdev() or member.isfifo() or member.islnk():
                raise ComplianceError(f"Unsupported archive entry type: {member.name}")
            norm = PurePosixPath(member.name).as_posix()
            norm_low = norm.lower()
            if norm_low in seen:
                raise ComplianceError(f"Duplicate (or case-colliding) archive member: {norm}")
            seen.add(norm_low)
            if member.isdir():
                if norm not in (".", ""):
                    _check_member_name(norm)
                continue
            if member.issym():
                raise ComplianceError(f"Symlinks are forbidden in prebuilt archives: {member.name} -> {member.linkname}")
            if member.isfile():
                fh = tf.extractfile(member)
                if fh is None:
                    raise ComplianceError(f"Unreadable archive member: {member.name}")
                data = fh.read()
                audit_member_bytes(norm, data)
                member_count += 1
                total_bytes += len(data)
            else:
                raise ComplianceError(f"Unsupported tar entry type ({member.type!r}): {member.name}")
    summary = {
        "path": str(archive_path),
        "members": member_count,
        "uncompressed_bytes": total_bytes,
        "sha256": digest,
        "size": size,
    }
    return tar_path, mode, summary


def audit_archive(archive_path: Path, *, zstd_bin: str | Path | None = None, workspace: Path | None = None) -> dict[str, Any]:
    """Audit every member of a `.tar.zst` or `.tar.gz` or `.tar` prebuilt archive."""
    with tempfile.TemporaryDirectory(prefix=".opd-prebuilt-audit-") as td:
        _, _, summary = _stage_and_audit_archive(
            archive_path,
            Path(td),
            zstd_bin=zstd_bin,
            workspace=workspace,
        )
        return summary


def pack_deterministic_tar_zst(
    items: list[tuple[str, Path, int | None]],
    dest_zst: Path,
    *,
    zstd_bin: str | Path | None = None,
    workspace: Path | None = None,
) -> dict[str, Any]:
    """Write a deterministic `.tar.zst` archive after auditing every member."""
    dest_zst = dest_zst.resolve()
    dest_zst.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest_zst.parent, prefix=".opd-pack-zst-") as td:
        td_p = Path(td)
        tar_path = td_p / "archive.tar"
        out_zst = td_p / dest_zst.name
        seen: set[str] = set()
        with tarfile.open(tar_path, "w") as tf:
            for arcname, src, mode_override in sorted(items, key=lambda x: x[0]):
                norm = PurePosixPath(arcname).as_posix()
                norm_low = norm.lower()
                if norm_low in seen:
                    raise ComplianceError(f"Duplicate (or case-colliding) archive member: {norm}")
                seen.add(norm_low)
                src = Path(src)
                if src.is_symlink():
                    raise ComplianceError(f"Symlinks are forbidden in prebuilt archives: {norm} -> {os.readlink(src)}")
                data = src.read_bytes()
                audit_member_bytes(norm, data)
                info = tarfile.TarInfo(norm)
                info.size = len(data)
                info.uid = info.gid = info.mtime = 0
                info.uname = info.gname = "root"
                info.mode = mode_override if mode_override is not None else (src.stat().st_mode & 0o777)
                tf.addfile(info, io.BytesIO(data))
        _compress_tar_to_zst(tar_path, out_zst, zstd_bin=zstd_bin, workspace=workspace)
        summary = audit_archive(out_zst, zstd_bin=zstd_bin, workspace=workspace)
        out_zst.replace(dest_zst)
        summary["path"] = str(dest_zst)
        return summary


def safe_extract_tar_zst(
    archive_path: Path,
    dest_root: Path,
    *,
    expected_sha256: str = "",
    zstd_bin: str | Path | None = None,
    workspace: Path | None = None,
) -> dict[str, Any]:
    """Verify SHA-256 + compliance blacklist and safely extract `.tar.zst` into `dest_root` (single-pass, TOCTOU-free)."""
    dest_root = dest_root.resolve()
    dest_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".opd-prebuilt-extract-") as td:
        tar_path, mode, summary = _stage_and_audit_archive(
            archive_path,
            Path(td),
            expected_sha256=expected_sha256,
            zstd_bin=zstd_bin,
            workspace=workspace,
        )
        with tarfile.open(tar_path, mode) as tf:
            for member in tf.getmembers():
                rel = PurePosixPath(member.name)
                if member.isdir() and rel.as_posix() in (".", ""):
                    continue
                if rel.is_absolute() or ".." in rel.parts or not rel.parts:
                    raise ComplianceError(f"Unsafe archive path: {member.name}")
                parent = (dest_root / rel.parent).resolve()
                if parent != dest_root and not parent.is_relative_to(dest_root):
                    raise ComplianceError(f"Archive path escapes root: {member.name}")
                target = parent / rel.name
                if member.isdir():
                    if target.is_symlink() or target.is_file():
                        raise ComplianceError(f"Archive directory collides with non-directory: {member.name}")
                    target.mkdir(parents=True, exist_ok=True)
                elif member.issym() or member.islnk():
                    raise ComplianceError(f"Symlinks/hardlinks are forbidden in prebuilt archives: {member.name} -> {member.linkname}")
                elif member.isfile():
                    if target.is_dir() and not target.is_symlink():
                        raise ComplianceError(f"Archive file collides with directory: {member.name}")
                    target.parent.mkdir(parents=True, exist_ok=True)
                    if target.is_symlink() or target.exists():
                        target.unlink()
                    fh = tf.extractfile(member)
                    assert fh is not None
                    with target.open("wb") as out_f:
                        shutil.copyfileobj(fh, out_f)
                    target.chmod(member.mode & 0o777)
                else:
                    raise ComplianceError(f"Unsupported tar entry type ({member.type!r}): {member.name}")
    return summary


def _hash_tree_entries(entries: list[tuple[str, bytes]]) -> str:
    h = hashlib.sha256()
    for rel, data in sorted(entries, key=lambda item: item[0]):
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(hashlib.sha256(data).hexdigest().encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


def _extract_unixnu_commit(setup_text: str) -> str:
    for line in setup_text.splitlines():
        s = line.strip()
        if s.startswith("UNIXNU_COMMIT="):
            return s.split("=", 1)[1].strip().strip('"').strip("'")
    return ""


def compute_source_fingerprints(repo_root: Path, *, commit: str | None = None) -> dict[str, str]:
    """Compute deterministic per-component source fingerprints from git commit or worktree.

    Covers only kernel/driver build inputs that are present in both the git repository and
    `opd2515-<release>-src.tar.gz` (which excludes `releases/`), so host verification and
    on-tablet prebuilt hydration compute identical digests.
    """
    repo_root = repo_root.resolve()
    groups: dict[str, list[tuple[str, bytes]]] = {
        "board_toml": [],
        "board_dts": [],
        "xnu_patches": [],
        "driver_sources": [],
    }
    setup_bytes = b""

    single_files = (
        "scripts/setup_build.sh",
        "board/opd2515/board.toml",
        "board/opd2515/unixnu.lock",
        "board/opd2515/feeds.toml",
        "board/opd2515/configs/opd2515_macos_defconfig",
        "board/sm8845/soc.toml",
    )
    tree_prefixes = (
        "board/opd2515/dts/",
        "board/opd2515/patches/xnu/",
        "board/opd2515/package/",
        "board/opd2515/scripts/",
        "board/sm8845/configs/",
        "board/sm8845/dts/",
        "board/sm8845/patches/",
    )

    def _classify(rel: str, data: bytes) -> None:
        nonlocal setup_bytes
        if rel == "scripts/setup_build.sh":
            setup_bytes = data
        elif rel in (
            "board/opd2515/board.toml",
            "board/opd2515/unixnu.lock",
            "board/opd2515/feeds.toml",
            "board/opd2515/configs/opd2515_macos_defconfig",
            "board/sm8845/soc.toml",
        ) or rel.startswith("board/sm8845/configs/"):
            groups["board_toml"].append((rel, data))
        elif rel.startswith(("board/opd2515/dts/", "board/sm8845/dts/")):
            groups["board_dts"].append((rel, data))
        elif rel.startswith(("board/opd2515/patches/xnu/", "board/sm8845/patches/")):
            groups["xnu_patches"].append((rel, data))
        elif rel.startswith(("board/opd2515/package/", "board/opd2515/scripts/")):
            groups["driver_sources"].append((rel, data))

    if commit:
        raw = subprocess.check_output(
            ["git", "-C", str(repo_root), "ls-tree", "-r", "--name-only", "-z", commit],
        )
        paths = [p.decode("utf-8") for p in raw.split(b"\0") if p]
        wanted = [
            p for p in paths
            if p in single_files or p.startswith(tree_prefixes)
        ]
        for rel in sorted(wanted):
            data = subprocess.check_output(["git", "-C", str(repo_root), "show", f"{commit}:{rel}"])
            _classify(rel, data)
    else:
        for single in single_files:
            p = repo_root / single
            if p.is_file():
                _classify(single, p.read_bytes())
        for prefix in tree_prefixes:
            d = repo_root / prefix.rstrip("/")
            if not d.is_dir():
                continue
            for p in sorted(d.rglob("*")):
                if p.is_file() and "__pycache__" not in p.parts and not p.name.endswith(".pyc"):
                    _classify(p.relative_to(repo_root).as_posix(), p.read_bytes())

    return {
        "unixnu_commit": _extract_unixnu_commit(setup_bytes.decode("utf-8", errors="replace")),
        "board_toml": _hash_tree_entries(groups["board_toml"]),
        "board_dts": _hash_tree_entries(groups["board_dts"]),
        "xnu_patches": _hash_tree_entries(groups["xnu_patches"]),
        "driver_sources": _hash_tree_entries(groups["driver_sources"]),
    }


def _is_clean_driver_object(filename: str) -> bool:
    """Return True iff a `.o` filename is pure open-source BSD/unlinked (not firmware/GPL/Apple-VA)."""
    low = filename.lower()
    if not low.endswith(".o"):
        return False
    if low in NEVER_PREBUILT_OBJECTS:
        return False
    if any(low.startswith(pref) for pref in FORBIDDEN_BASENAME_PREFIXES):
        return False
    if any(low.endswith(suf) for suf in (".late.o", "-addresses.o", "-bindings.o")):
        return False
    if any(sub in low for sub in FORBIDDEN_SUBSTRINGS):
        return False
    return True


def _collect_clean_kernel_objs(build_root: Path) -> tuple[list[tuple[str, Path, int | None]], dict[str, dict[str, Any]]]:
    """Collect ONLY compliant, non-firmware, non-GPL, non-Apple-VA unlinked objects & clean static libs."""
    items: list[tuple[str, Path, int | None]] = []
    obj_index: dict[str, dict[str, Any]] = {}

    # 1. Clean open-source static libraries (NEVER libNativeLegacyDisplay.late.a or corecrypto)
    for rel in CLEAN_STATIC_LIBS:
        src = build_root / rel
        if src.is_file():
            items.append((f"libs/{rel}", src, 0o644))
            obj_index[f"libs/{rel}"] = {"sha256": sha256_file(src), "size": src.stat().st_size}

    # 2. Clean unlinked BSD driver `.o` files (strictly excluding firmware, RootAnchor, GPL iris_*, *.late.o, *-addresses.o)
    # NOTE: NEVER pack `mach.development.*` — it is an already-linked kernel binary containing
    # libNativeLegacyDisplay.late.a (firmware + GPL iris + RootAnchor) and Apple corecrypto.
    for dname in CLEAN_OBJ_DIRS:
        ddir = build_root / dname
        if not ddir.is_dir():
            continue
        for p in sorted(ddir.iterdir()):
            if not p.is_file() or not _is_clean_driver_object(p.name):
                continue
            arc = f"objs/{dname}/{p.name}"
            items.append((arc, p, 0o644))
            obj_index[arc] = {"sha256": sha256_file(p), "size": p.stat().st_size}

    return items, obj_index


def pack_prebuilt_release(
    *,
    repo_root: Path,
    build_root: Path,
    out_dir: Path,
    release: str,
    unixnu_efi: Path | None = None,
    darwinboot_efi: Path | None = None,
    commit: str | None = None,
    zstd_bin: str | Path | None = None,
) -> dict[str, Any]:
    """Pack compliant unlinked prebuilt archives + `prebuilt-manifest.json` + `PREBUILT-SHA256SUMS`."""
    out_dir = out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    fingerprints = compute_source_fingerprints(repo_root, commit=commit)

    archives_meta: dict[str, dict[str, Any]] = {}

    # 1. Boot archive (open-source UEFI loaders & template)
    boot_items: list[tuple[str, Path, int | None]] = []
    u_efi = unixnu_efi or (repo_root / "releases/efi/UniXNU.efi")
    d_efi = darwinboot_efi or (repo_root / "releases/efi/DarwinBoot.efi")
    tmpl = repo_root / "releases/efi/unixnu.toml.template"
    lic = repo_root / "releases/efi/LICENSE"
    if u_efi.is_file():
        boot_items.append(("efi/UniXNU.efi", u_efi, 0o644))
    if d_efi.is_file():
        boot_items.append(("efi/DarwinBoot.efi", d_efi, 0o644))
    if tmpl.is_file():
        boot_items.append(("efi/unixnu.toml.template", tmpl, 0o644))
    if lic.is_file():
        boot_items.append(("efi/LICENSE", lic, 0o644))
    if boot_items:
        boot_path = out_dir / ARCHIVE_ROLES["boot"]
        summary = pack_deterministic_tar_zst(boot_items, boot_path, zstd_bin=zstd_bin)
        archives_meta["boot"] = {
            "filename": ARCHIVE_ROLES["boot"],
            "sha256": summary["sha256"],
            "size": summary["size"],
            "members": summary["members"],
        }

    # 2. Unlinked clean open-source driver objects & static libs archive
    obj_items, obj_index = _collect_clean_kernel_objs(build_root)
    if not obj_items:
        raise ComplianceError(f"No clean unlinked driver/library objects found under {build_root}")

    with tempfile.TemporaryDirectory(prefix=".opd-obj-manifest-") as td:
        obj_manifest_path = Path(td) / OBJ_MANIFEST_REL
        obj_manifest_payload = {
            "format": PREBUILT_MANIFEST_FORMAT,
            "release": release,
            "fingerprints": fingerprints,
            "objects": obj_index,
        }
        obj_manifest_path.write_text(json.dumps(obj_manifest_payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        obj_items.append((OBJ_MANIFEST_REL, obj_manifest_path, 0o644))
        kobj_path = out_dir / ARCHIVE_ROLES["kernel_objs"]
        summary = pack_deterministic_tar_zst(obj_items, kobj_path, zstd_bin=zstd_bin)
        archives_meta["kernel_objs"] = {
            "filename": ARCHIVE_ROLES["kernel_objs"],
            "sha256": summary["sha256"],
            "size": summary["size"],
            "members": summary["members"],
        }

    manifest = {
        "format": PREBUILT_MANIFEST_FORMAT,
        "release": release,
        "fingerprints": fingerprints,
        "archives": archives_meta,
    }
    manifest_path = out_dir / PREBUILT_MANIFEST_NAME
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    # Write PREBUILT-SHA256SUMS covering manifest + all archives
    sum_files = [PREBUILT_MANIFEST_NAME] + sorted(meta["filename"] for meta in archives_meta.values())
    sums_lines = [f"{sha256_file(out_dir / fn)}  {fn}\n" for fn in sum_files]
    (out_dir / PREBUILT_SUMS_NAME).write_text("".join(sums_lines), encoding="utf-8")
    return manifest


def parse_sums_file(sums_path: Path) -> dict[str, str]:
    parsed: dict[str, str] = {}
    try:
        content = sums_path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise ComplianceError(f"Unreadable checksum file {sums_path}: {exc}") from exc
    for raw in content.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            raise ComplianceError(f"Malformed checksum line in {sums_path}: {raw!r}")
        digest, fname = parts[0].lower(), parts[1].strip()
        if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            raise ComplianceError(f"Invalid SHA-256 digest in {sums_path}: {digest!r}")
        if fname in parsed:
            raise ComplianceError(f"Duplicate filename entry in {sums_path}: {fname!r}")
        parsed[fname] = digest
    return parsed


def _validate_safe_basename(fname: str, *, context: str) -> str:
    if (
        not isinstance(fname, str)
        or not fname
        or fname != fname.strip()
        or "\0" in fname
        or "\n" in fname
        or "\r" in fname
        or "/" in fname
        or "\\" in fname
        or fname in (".", "..")
        or Path(fname).name != fname
    ):
        raise ComplianceError(f"Unsafe archive filename in {context}: {fname!r}")
    return fname


def _is_hex_sha256(val: Any) -> bool:
    return isinstance(val, str) and len(val) == 64 and all(c in "0123456789abcdefABCDEF" for c in val)


def _is_valid_manifest_format(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val == PREBUILT_MANIFEST_FORMAT


def verify_prebuilt_dir(
    prebuilt_dir: Path,
    *,
    expected_fingerprints: dict[str, str] | None = None,
    require_sums: bool = True,
    zstd_bin: str | Path | None = None,
    workspace: Path | None = None,
) -> dict[str, Any]:
    """Verify checksums, compliance blacklists, and optional source fingerprints."""
    prebuilt_dir = prebuilt_dir.resolve()
    manifest_path = prebuilt_dir / PREBUILT_MANIFEST_NAME
    if not manifest_path.is_file():
        raise ComplianceError(f"Missing {PREBUILT_MANIFEST_NAME} in {prebuilt_dir}")
    try:
        manifest_bytes = manifest_path.read_bytes()
        manifest = json.loads(manifest_bytes.decode("utf-8"))
    except (OSError, UnicodeDecodeError, ValueError) as exc:
        raise ComplianceError(f"Invalid JSON in {PREBUILT_MANIFEST_NAME}: {exc}") from exc
    if not isinstance(manifest, dict) or not _is_valid_manifest_format(manifest.get("format")):
        raise ComplianceError(f"Unsupported prebuilt manifest format: {manifest.get('format') if isinstance(manifest, dict) else type(manifest).__name__!r}")

    archives = manifest.get("archives")
    if not isinstance(archives, dict) or "kernel_objs" not in archives:
        raise ComplianceError("prebuilt-manifest.json missing required 'kernel_objs' archive")

    safe_filenames: dict[str, str] = {}
    for role, meta in archives.items():
        if not isinstance(meta, dict):
            raise ComplianceError(f"Malformed archive entry for {role!r} in {PREBUILT_MANIFEST_NAME}")
        fname = _validate_safe_basename(meta.get("filename", ""), context=f"{PREBUILT_MANIFEST_NAME}:{role}")
        arc_resolved = (prebuilt_dir / fname).resolve()
        if arc_resolved.parent != prebuilt_dir:
            raise ComplianceError(f"Archive path escapes prebuilt_dir: {fname!r}")
        safe_filenames[role] = fname

    sums_path = prebuilt_dir / PREBUILT_SUMS_NAME
    sums: dict[str, str] = {}
    if require_sums or sums_path.is_file():
        if not sums_path.is_file():
            raise ComplianceError(f"Missing {PREBUILT_SUMS_NAME} in {prebuilt_dir}")
        sums = parse_sums_file(sums_path)
        expected_files = {PREBUILT_MANIFEST_NAME} | set(safe_filenames.values())
        if set(sums) != expected_files:
            raise ComplianceError(
                f"{PREBUILT_SUMS_NAME} file set mismatch: expected {sorted(expected_files)}, got {sorted(sums)}"
            )
        if sha256_bytes(manifest_bytes) != sums[PREBUILT_MANIFEST_NAME]:
            raise ComplianceError(f"SHA-256 mismatch for {PREBUILT_MANIFEST_NAME}")

    for role, meta in archives.items():
        fname = safe_filenames[role]
        want_sha = meta.get("sha256")
        want_size = meta.get("size")
        if not _is_hex_sha256(want_sha):
            raise ComplianceError(f"Malformed or missing sha256 for {role} ({fname}) in {PREBUILT_MANIFEST_NAME}")
        if not isinstance(want_size, int) or isinstance(want_size, bool) or want_size < 0:
            raise ComplianceError(f"Malformed or missing size for {role} ({fname}) in {PREBUILT_MANIFEST_NAME}")
        arc_path = prebuilt_dir / fname
        summary = audit_archive(arc_path, zstd_bin=zstd_bin, workspace=workspace)
        if summary["sha256"] != str(want_sha).lower():
            raise ComplianceError(f"Archive SHA-256 mismatch for {role} ({fname})")
        if summary["size"] != want_size:
            raise ComplianceError(f"Archive size mismatch for {role} ({fname})")
        if sums and summary["sha256"] != sums[fname]:
            raise ComplianceError(f"Archive SHA-256 disagrees with {PREBUILT_SUMS_NAME} for {fname}")

    if expected_fingerprints is not None:
        got_fp = manifest.get("fingerprints")
        if not isinstance(got_fp, dict):
            raise ComplianceError(f"Malformed fingerprints table in {PREBUILT_MANIFEST_NAME}")
        mismatches = [
            f"{k}: manifest={got_fp.get(k)!r} != source={v!r}"
            for k, v in expected_fingerprints.items()
            if got_fp.get(k) != v
        ]
        if mismatches:
            raise ComplianceError(
                "Prebuilt release does not match source checkout fingerprints: " + "; ".join(mismatches)
            )
    return manifest


def hydrate_prebuilt_kernel_objs(
    archive_path: Path,
    hydrate_dir: Path,
    *,
    expected_sha256: str = "",
    expected_fingerprints: dict[str, str] | None = None,
    build_root: Path | None = None,
    zstd_bin: str | Path | None = None,
    workspace: Path | None = None,
) -> dict[str, Any]:
    """Audit, verify, and atomically hydrate clean unlinked driver/library objects into `hydrate_dir`."""
    # Resolve only the parent so if `hydrate_dir` itself is a symlink we replace the symlink, not its target.
    hydrate_parent = hydrate_dir.parent.resolve()
    hydrate_dir = hydrate_parent / hydrate_dir.name
    hydrate_parent.mkdir(parents=True, exist_ok=True)
    stage_dir = Path(tempfile.mkdtemp(prefix=f".{hydrate_dir.name}.staging.", dir=str(hydrate_parent)))
    try:
        summary = safe_extract_tar_zst(
            archive_path,
            stage_dir,
            expected_sha256=expected_sha256,
            zstd_bin=zstd_bin,
            workspace=workspace,
        )

        obj_manifest_path = stage_dir / OBJ_MANIFEST_REL
        if not obj_manifest_path.is_file():
            raise ComplianceError(f"Prebuilt kernel_objs archive missing {OBJ_MANIFEST_REL}")
        try:
            obj_manifest = json.loads(obj_manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            raise ComplianceError(f"Malformed {OBJ_MANIFEST_REL}: {exc}") from exc
        if not isinstance(obj_manifest, dict) or not _is_valid_manifest_format(obj_manifest.get("format")):
            raise ComplianceError(
                f"Unsupported {OBJ_MANIFEST_REL} format: {obj_manifest.get('format') if isinstance(obj_manifest, dict) else type(obj_manifest).__name__!r}"
            )

        if expected_fingerprints is not None:
            got_fp = obj_manifest.get("fingerprints")
            if not isinstance(got_fp, dict):
                raise ComplianceError(f"Malformed fingerprints in {OBJ_MANIFEST_REL}")
            mismatches = [
                f"{k}: prebuilt={got_fp.get(k)!r} != source={v!r}"
                for k, v in expected_fingerprints.items()
                if got_fp.get(k) != v
            ]
            if mismatches:
                raise ComplianceError("Hydrated prebuilt fingerprints mismatch source: " + "; ".join(mismatches))

        # Verify every listed object's digest and ensure no forbidden object snuck in.
        objects = obj_manifest.get("objects")
        if not isinstance(objects, dict) or not objects:
            raise ComplianceError(f"Empty or malformed 'objects' table in {OBJ_MANIFEST_REL}")
        for rel, info in objects.items():
            if not isinstance(rel, str) or not isinstance(info, dict) or not _is_hex_sha256(info.get("sha256")):
                raise ComplianceError(f"Malformed object entry in {OBJ_MANIFEST_REL}: {rel!r}")
            _check_member_name(rel)
            p = stage_dir / rel
            if p.is_symlink() or not p.is_file():
                raise ComplianceError(f"Missing or non-regular hydrated prebuilt object: {rel}")
            if sha256_file(p) != str(info["sha256"]).lower():
                raise ComplianceError(f"Hydrated prebuilt object SHA-256 mismatch: {rel}")

        # All checks passed: replace hydrate_dir atomically (staging -> live).
        backup_dir: Path | None = None
        if hydrate_dir.exists() or hydrate_dir.is_symlink():
            backup_dir = Path(tempfile.mkdtemp(prefix=f".{hydrate_dir.name}.old.", dir=str(hydrate_dir.parent)))
            backup_dir.rmdir()
            hydrate_dir.rename(backup_dir)
        try:
            stage_dir.rename(hydrate_dir)
        except BaseException:
            if backup_dir is not None and (backup_dir.exists() or backup_dir.is_symlink()) and not (hydrate_dir.exists() or hydrate_dir.is_symlink()):
                backup_dir.rename(hydrate_dir)
            raise
        if backup_dir is not None and (backup_dir.exists() or backup_dir.is_symlink()):
            if backup_dir.is_symlink() or backup_dir.is_file():
                backup_dir.unlink(missing_ok=True)
            else:
                shutil.rmtree(backup_dir, ignore_errors=True)
    except BaseException:
        if stage_dir.exists():
            shutil.rmtree(stage_dir, ignore_errors=True)
        raise

    installed_libs: list[str] = []
    if build_root is not None:
        build_root = build_root.resolve()
        # Hydrate ONLY manifest-indexed clean static libs into build_root atomically (current mtime, not tar mtime=0)
        libs_root = hydrate_dir / "libs"
        if libs_root.is_dir():
            for rel in CLEAN_STATIC_LIBS:
                obj_key = f"libs/{rel}"
                if obj_key not in objects:
                    continue
                src = libs_root / rel
                if not src.is_symlink() and src.is_file():
                    dst = build_root / rel
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    tmp = dst.with_name(f".{dst.name}.prebuilt.{os.getpid()}")
                    try:
                        shutil.copyfile(src, tmp)
                        os.replace(tmp, dst)
                    except BaseException:
                        tmp.unlink(missing_ok=True)
                        raise
                    installed_libs.append(rel)

    return {
        "hydrate_dir": str(hydrate_dir),
        "archive_sha256": summary["sha256"],
        "object_count": len(objects),
        "installed_libs": installed_libs,
        "fingerprints": obj_manifest.get("fingerprints") or {},
    }


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser(description="Pack, audit, verify, and hydrate OPD2515 compliant unlinked prebuilts.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_fp = sub.add_parser("fingerprints", help="Print deterministic source fingerprints")
    p_fp.add_argument("--repo", type=Path, default=repo_root)
    p_fp.add_argument("--commit", default=None)

    p_pack = sub.add_parser("pack", help="Pack compliant unlinked prebuilt archives from a local build tree")
    p_pack.add_argument("--repo", type=Path, default=repo_root)
    p_pack.add_argument("--build-root", type=Path, required=True)
    p_pack.add_argument("--out", type=Path, required=True)
    p_pack.add_argument("--release", required=True)
    p_pack.add_argument("--unixnu-efi", type=Path, default=None)
    p_pack.add_argument("--darwinboot-efi", type=Path, default=None)
    p_pack.add_argument("--commit", default=None)

    p_aud = sub.add_parser("audit", help="Run strict compliance blacklist audit on an archive")
    p_aud.add_argument("archive", type=Path)

    p_ver = sub.add_parser("verify", help="Verify a prebuilt release directory against checksums, blacklist, and source")
    p_ver.add_argument("prebuilt_dir", type=Path)
    p_ver.add_argument("--repo", type=Path, default=repo_root)
    p_ver.add_argument("--commit", default=None)
    p_ver.add_argument("--skip-fingerprints", action="store_true")

    p_hyd = sub.add_parser("hydrate", help="Verify a prebuilt release directory and atomically hydrate unlinked objects + clean libs")
    p_hyd.add_argument("prebuilt_dir", type=Path)
    p_hyd.add_argument("--hydrate-dir", type=Path, required=True)
    p_hyd.add_argument("--build-root", type=Path, default=None)
    p_hyd.add_argument("--repo", type=Path, default=repo_root)
    p_hyd.add_argument("--commit", default=None)

    args = ap.parse_args()
    if args.cmd == "fingerprints":
        print(json.dumps(compute_source_fingerprints(args.repo, commit=args.commit), indent=2, sort_keys=True))
        return 0
    if args.cmd == "pack":
        res = pack_prebuilt_release(
            repo_root=args.repo,
            build_root=args.build_root,
            out_dir=args.out,
            release=args.release,
            unixnu_efi=args.unixnu_efi,
            darwinboot_efi=args.darwinboot_efi,
            commit=args.commit,
        )
        print(json.dumps(res, indent=2, sort_keys=True))
        return 0
    if args.cmd == "audit":
        res = audit_archive(args.archive)
        print(json.dumps(res, indent=2, sort_keys=True))
        return 0
    if args.cmd == "verify":
        fps = None if args.skip_fingerprints else compute_source_fingerprints(args.repo, commit=args.commit)
        res = verify_prebuilt_dir(args.prebuilt_dir, expected_fingerprints=fps)
        print(json.dumps(res, indent=2, sort_keys=True))
        return 0
    if args.cmd == "hydrate":
        fps = compute_source_fingerprints(args.repo, commit=args.commit)
        manifest = verify_prebuilt_dir(args.prebuilt_dir, expected_fingerprints=fps)
        kmeta = manifest["archives"]["kernel_objs"]
        arc_path = args.prebuilt_dir.resolve() / kmeta["filename"]
        res = hydrate_prebuilt_kernel_objs(
            arc_path,
            args.hydrate_dir,
            expected_sha256=str(kmeta["sha256"]),
            expected_fingerprints=fps,
            build_root=args.build_root,
        )
        print(json.dumps(res, indent=2, sort_keys=True))
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
