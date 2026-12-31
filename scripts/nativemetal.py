#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""NativeMetal for the Adreno 829: default mainline graphics driver, with AdrenoMetal (Turnip) retained for automatic fallback.

  nativemetal.py build                  make NMAdrenoMetal.bundle of the pinned commit, below work/nativemetal (once for each commit)
  nativemetal.py add                    put it beside the Turnip fallback driver in the runtime inputs, for every image built afterwards
  nativemetal.py remove                 take it out again; the runtime inputs revert to Turnip-only, byte for byte
  nativemetal.py status                 what is pinned, built and added
  nativemetal.py select FILE on|off     switch the entry macos-next of a copy of unixnu.toml; the file is only written with --apply

Default RAM/ESP builds inject NMAdrenoMetal.bundle beside NativeAdrenoMetal.bundle and route with "agx-nmone=0 agx-nmv2=/"
(arming automatic kernel fallback to Turnip via agx-nmfb if WindowServer fails before its first swap). Pass
`--gpu-backend turnip` to build_and_audit.sh / pack_bootimg.py to build an explicit Turnip fallback image.
--checkout DIR builds a local checkout instead of the pinned commit, for the development of the driver.

The RAM boot image and the routing began as Weverses' pull request 137.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import uuid
import zlib
from pathlib import Path

from patch_bootimg_args import patch_toml_args
from prepare_esp_upgrade import patch_slot_toml
from prepare_runtime_inputs import (
    DEFAULT_UNIXNU,
    ROOT,
    RUNTIME_REL,
    _codesign_cdhash,
    parse_unixnu_local_toml,
    trust_bundle_cdhashes,
    validate_gpu_addon,
    validate_trust_bundle,
)

SOURCE = "https://github.com/GuangYiDing/NativeMetal.git"
REVISION = "f013f1593157e6e5c45d52df248d59339c5c7cce"  # branch opd2515 (GuangYiDing/NativeMetal#3); built from this commit
WORK = ROOT / "work/nativemetal"
GPU = "Payloads/kernel.macho.gpuaddon"
TRUST = "Payloads/kernel.macho.trustcache"
CONFIG = "unixnu.toml"
BUNDLE = "GPUBundles/NMAdrenoMetal.bundle/"
# Sidecar outside the signed bundle (matching NativeAdrenoMetal.publish/primelist) so
# NMAdrenoMetal.bundle remains byte-for-byte identical to the codesigned artifact.
NM_METADATA = "GPUBundles/NMAdrenoMetal.gpu-build.json"
FALLBACK = "GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
ON = ["agx-nmone=0", "agx-nmv2=/"]  # agx-nmone=0 is what arms the way back to the default driver
KEYS = ["agx-nmone", "agx-nmv2"]
MAX_ARGS = 1019  # docs/LESSONS_LEARNED.md L-18
MODULE = uuid.uuid5(uuid.NAMESPACE_URL, "opd2515.nativemetal").bytes  # names our module of the trust bundle, whatever its hash


def pinned() -> str:
    if not re.fullmatch(r"[0-9a-f]{40}", REVISION):
        raise SystemExit(f"ERROR: REVISION in scripts/nativemetal.py is {REVISION!r}, not a commit: the source of the driver is not public yet.\n"
                         "  Put the full commit id there, or build a local checkout with --checkout DIR.")
    return REVISION


# ---- the bundle ------------------------------------------------------------------------------------------------------

def build_bundle(checkout: Path | None = None) -> Path:
    """The bundle of the pinned commit (or of a local checkout), built when it is not there yet."""
    if checkout is None:
        revision = pinned()
        src = WORK / "src"
        if not (src / ".git").is_dir():
            src.mkdir(parents=True, exist_ok=True)
            subprocess.run(["git", "init", "-q", str(src)], check=True)
        have = subprocess.run(["git", "rev-parse", "-q", "--verify", revision + "^{commit}"], cwd=src, capture_output=True)
        if have.returncode != 0:
            subprocess.run(["git", "fetch", "-q", "--depth=1", SOURCE, revision], cwd=src, check=True)
        subprocess.run(["git", "checkout", "-q", "--force", "--detach", revision], cwd=src, check=True)
    else:
        src = checkout.resolve()
        revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=src, text=True).strip()
    out = WORK / f"build-{revision[:12]}"
    bundle = out / "NMAdrenoMetal.bundle"
    # Downloads are kept for the next commit; the script itself compares each with its hash and skips what is done.
    env = dict(os.environ, NM_DOWNLOADS=str(WORK / "downloads"))
    subprocess.run([str(src / "tools/build-bundle"), str(out)], cwd=src, env=env, check=True)
    facts = dict(line.split("=", 1) for line in (out / "build.txt").read_text(encoding="utf-8").splitlines() if "=" in line)
    if facts.get("source") != revision:
        raise RuntimeError(f"{out}/build.txt says it was made from {facts.get('source')}, not from {revision}")
    subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
    return bundle


# ---- the two runtime files ---------------------------------------------------------------------------------------------

def addon_split(data: bytes) -> list[tuple[str, bytes]]:
    """The members of an NGPUADD2 file as (name, bytes as they lie there). validate_gpu_addon has checked the file."""
    count, at, out = struct.unpack_from("<I", data, 8)[0], 24, []
    for _ in range(count):
        plen, _mode, _size, packed = struct.unpack_from("<IIQQ", data, at)
        end = at + 24 + ((plen + 7) & ~7) + ((packed + 7) & ~7)
        out.append((data[at + 24:at + 24 + plen - 1].decode("utf-8"), data[at:end]))
        at = end
    return out


def addon_join(members: list[tuple[str, bytes]]) -> bytes:
    body = b"".join(raw for _, raw in members)
    return b"NGPUADD2" + struct.pack("<IIQ", len(members), 0, 24 + len(body)) + body


def addon_member(name: str, mode: int, data: bytes) -> tuple[str, bytes]:
    raw, packed = name.encode("utf-8") + b"\0", zlib.compress(data, 9)
    pad = lambda b: b + bytes(-len(b) % 8)  # noqa: E731
    return name, struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)


def addon_without(data: bytes) -> bytes:
    return addon_join([m for m in addon_split(data) if not m[0].startswith(BUNDLE) and m[0] != NM_METADATA])


def make_gpu_build_metadata(revision: str, target: str = "macos27", local_checkout: bool = False) -> bytes:
    """Return canonical gpu-build.json bytes for a NativeMetal bundle revision."""
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise ValueError(f"not a 40-char NativeMetal commit id: {revision!r}")
    payload: dict[str, object] = {"backend": "nativemetal", "component": revision, "target": target}
    if local_checkout:
        payload["checkout"] = True
    return (json.dumps(payload, sort_keys=True) + "\n").encode("utf-8")


def validate_gpu_build_metadata(raw: bytes, expected_revision: str | None = None) -> dict:
    """Validate NativeMetal sidecar GPUBundles/NMAdrenoMetal.gpu-build.json content (fail-closed)."""
    try:
        doc = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"malformed NativeMetal gpu-build.json: {exc}") from exc
    if not isinstance(doc, dict) or doc.get("backend") != "nativemetal":
        raise ValueError("NativeMetal gpu-build.json missing backend='nativemetal'")
    comp = doc.get("component")
    if not isinstance(comp, str) or not re.fullmatch(r"[0-9a-f]{40}", comp):
        raise ValueError(f"NativeMetal gpu-build.json invalid component: {comp!r}")
    if "checkout" in doc and not isinstance(doc["checkout"], bool):
        raise ValueError(f"NativeMetal gpu-build.json invalid checkout flag: {doc['checkout']!r}")
    if expected_revision is not None and comp != expected_revision:
        raise ValueError(f"NativeMetal gpu-build.json component {comp} != expected {expected_revision}")
    return doc


def bundle_revision(bundle: Path) -> str | None:
    """Read the 40-char source commit from sibling build.txt when present."""
    build_txt = bundle.parent / "build.txt"
    if not build_txt.is_file():
        return None
    facts = dict(
        line.split("=", 1)
        for line in build_txt.read_text(encoding="utf-8").splitlines()
        if "=" in line
    )
    src = facts.get("source", "").strip()
    return src if re.fullmatch(r"[0-9a-f]{40}", src) else None


def addon_with(data: bytes, bundle: Path, revision: str | None = None, local_checkout: bool = False) -> bytes:
    files = sorted(p for p in bundle.rglob("*") if p.is_file())
    new: list[tuple[str, bytes]] = [
        addon_member(BUNDLE + p.relative_to(bundle).as_posix(), 0o755 if p.parent.name == "MacOS" else 0o644, p.read_bytes())
        for p in files
    ]
    rev = revision if revision is not None else bundle_revision(bundle)
    if rev is not None:
        meta_bytes = make_gpu_build_metadata(rev, local_checkout=local_checkout)
        validate_gpu_build_metadata(meta_bytes, expected_revision=rev)
        new.append(addon_member(NM_METADATA, 0o644, meta_bytes))
    return addon_join(addon_split(addon_without(data)) + new)


def trust_split(data: bytes) -> list[bytes]:
    count = struct.unpack_from("<I", data)[0]
    starts = [*struct.unpack_from(f"<{count}I", data, 4), len(data)]
    return [data[a:b] for a, b in zip(starts, starts[1:])]


def trust_join(modules: list[bytes]) -> bytes:
    at, offsets = 4 + 4 * len(modules), []
    for m in modules:
        offsets.append(at)
        at += len(m)
    return struct.pack(f"<{len(modules) + 1}I", len(modules), *offsets) + b"".join(modules)


def trust_without(data: bytes) -> bytes:
    return trust_join([m for m in trust_split(data) if m[4:20] != MODULE])


def trust_with(data: bytes, cdhash: str) -> bytes:
    if not re.fullmatch(r"[0-9a-f]{40}", cdhash):
        raise ValueError(f"not a CDHash: {cdhash!r}")
    module = struct.pack("<I16sI", 2, MODULE, 1) + bytes.fromhex(cdhash) + bytes([2, 0, 0, 0])
    return trust_join(trust_split(trust_without(data)) + [module])


def trusted_hash(data: bytes) -> str | None:
    for m in trust_split(data):
        if len(m) >= 44 and m[4:20] == MODULE and struct.unpack_from("<I", m, 20)[0] >= 1:
            return m[24:44].hex()
    return None


def addon_nativemetal_trusted(gpu: Path, trust: Path, expected_revision: str | None = None) -> str | None:
    """Return the verified NMAdrenoMetal CDHash iff gpu+trust stage both drivers, match REVISION (or --checkout), and trust it."""
    try:
        meta = validate_gpu_addon(gpu)
        entries = meta.get("entries", [])
        if not (meta.get("has_native_adreno_metal") and meta.get("has_nativemetal")):
            return None
        if "GPUBundles/NativeAdrenoMetal.primelist" not in entries or (BUNDLE + "Contents/Info.plist") not in entries:
            return None
        members = dict(addon_split(gpu.read_bytes()))
        raw = members.get(BUNDLE + "Contents/MacOS/NMAdrenoMetal")
        meta_raw = members.get(NM_METADATA)
        if raw is None or meta_raw is None:
            return None
        doc = validate_gpu_build_metadata(_decompress_addon_record(meta_raw))
        if expected_revision is not None:
            if doc.get("component") != expected_revision:
                return None
        elif not doc.get("checkout") and doc.get("component") != REVISION:
            return None
        binary = _decompress_addon_record(raw)
        with tempfile.TemporaryDirectory(prefix="opd-nm-bin-") as td:
            tmp_bin = Path(td) / "NMAdrenoMetal"
            tmp_bin.write_bytes(binary)
            cdhash = _codesign_cdhash(tmp_bin)
        if cdhash in trust_bundle_cdhashes(trust):
            return cdhash
    except Exception:
        return None
    return None


def check_base(gpu: Path, trust: Path) -> None:
    names = validate_gpu_addon(gpu)["entries"]
    if FALLBACK not in names or "GPUBundles/NativeAdrenoMetal.primelist" not in names:
        raise ValueError("the runtime inputs need the default driver (NativeAdrenoMetal and its primelist): it is the way back from NativeMetal")
    validate_trust_bundle(trust)


def replace_checked(path: Path, data: bytes, check) -> None:
    fd, tmp_name = tempfile.mkstemp(dir=path.parent, prefix=path.name + ".")
    tmp = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        check(tmp)
        os.chmod(tmp, path.stat().st_mode & 0o777)
        os.replace(tmp, path)
    finally:
        tmp.unlink(missing_ok=True)


def put_beside(
    gpu: Path,
    trust: Path,
    bundle: Path,
    cdhash: str,
    revision: str | None = None,
    local_checkout: bool = False,
) -> None:
    check_base(gpu, trust)
    # the hash first: a driver without it cannot load, a hash without its driver does nothing
    replace_checked(trust, trust_with(trust.read_bytes(), cdhash), validate_trust_bundle)
    replace_checked(gpu, addon_with(gpu.read_bytes(), bundle, revision=revision, local_checkout=local_checkout), validate_gpu_addon)


def runtime_files(unixnu: Path) -> tuple[Path, Path]:
    cfg = parse_unixnu_local_toml(unixnu / "unixnu.local.toml")
    out = []
    for key, name in (("gpu_addon", "opd2515-gpu-addon.bin"), ("owner_trust_cache", "opd2515-owner-trust-gpu.bundle")):
        path = unixnu / cfg[key] if cfg.get(key) else unixnu / RUNTIME_REL / name  # (an absolute path stays one)
        if not path.is_file():
            raise SystemExit(f"ERROR: {path} is missing: prepare the runtime inputs first (python3 scripts/prepare_runtime_inputs.py check)")
        out.append(path)
    return out[0], out[1]


def add(unixnu: Path = DEFAULT_UNIXNU, checkout: Path | None = None) -> None:
    gpu, trust = runtime_files(unixnu)
    check_base(gpu, trust)
    bundle = build_bundle(checkout)
    cdhash = _codesign_cdhash(bundle)
    put_beside(gpu, trust, bundle, cdhash, local_checkout=(checkout is not None))
    print(f"NativeMetal added beside the Turnip fallback driver: {gpu.name}, {trust.name}, CDHash={cdhash}\n"
          "  The Turnip fallback driver is unchanged. Build an image as usual (or use `nativemetal.py select` for macos-next).")


def warm(unixnu: Path = DEFAULT_UNIXNU) -> Path | None:
    """Pre-warm the pinned NativeMetal bundle offline unless runtime/ already stages a trusted one."""
    try:
        gpu, trust = runtime_files(unixnu)
        trusted = addon_nativemetal_trusted(gpu, trust)
    except SystemExit:
        trusted = None
    if trusted is not None:
        print(f"NativeMetal warm: runtime already stages trusted bundle (CDHash={trusted}); skipping build")
        return None
    bundle = build_bundle()
    print(f"NativeMetal warm: ready at {bundle}")
    return bundle


def remove(unixnu: Path = DEFAULT_UNIXNU) -> None:
    gpu, trust = runtime_files(unixnu)
    replace_checked(gpu, addon_without(gpu.read_bytes()), validate_gpu_addon)
    replace_checked(trust, trust_without(trust.read_bytes()), validate_trust_bundle)
    print(f"NativeMetal is not in {gpu.name} and {trust.name}")


def _decompress_addon_record(raw: bytes) -> bytes:
    plen, _mode, _size, packed = struct.unpack_from("<IIQQ", raw)
    at = 24 + ((plen + 7) & ~7)
    return zlib.decompress(raw[at:at + packed])


def status_info(unixnu: Path = DEFAULT_UNIXNU) -> dict:
    built = []
    for facts in sorted(WORK.glob("build-*/build.txt")):
        parsed = dict(
            line.split("=", 1)
            for line in facts.read_text(encoding="utf-8").splitlines()
            if "=" in line
        )
        built.append({"dir": facts.parent.name, "facts": parsed})
    gpu, trust = runtime_files(unixnu)
    validate_gpu_addon(gpu)
    validate_trust_bundle(trust)
    members = dict(addon_split(gpu.read_bytes()))
    raw = members.get(BUNDLE + "Contents/MacOS/NMAdrenoMetal")
    have = trusted_hash(trust.read_bytes())
    meta_raw = members.get(NM_METADATA)
    component = None
    if meta_raw is not None:
        component = validate_gpu_build_metadata(_decompress_addon_record(meta_raw)).get("component")
    bin_sha = hashlib.sha256(_decompress_addon_record(raw)).hexdigest() if raw is not None else None
    return {
        "pinned_source": SOURCE,
        "pinned_revision": REVISION,
        "built": built,
        "added": raw is not None,
        "binary_sha256": bin_sha,
        "component": component,
        "trusted_cdhash": have,
        "trusted_ok": (raw is not None and have is not None),
    }


def status(unixnu: Path = DEFAULT_UNIXNU, as_json: bool = False) -> None:
    info = status_info(unixnu)
    if as_json:
        print(json.dumps(info, indent=2, sort_keys=True))
        return
    print(f"pinned   {info['pinned_source']} {info['pinned_revision']}")
    for b in info["built"]:
        pairs = ", ".join(f"{k}={v}" for k, v in b["facts"].items())
        print(f"built    {b['dir']}: {pairs}")
    if not info["added"]:
        have = info["trusted_cdhash"]
        print("added    no" + (f" (but its hash {have} is trusted: run `remove`)" if have else ""))
        return
    comp = f", component={info['component']}" if info["component"] else ""
    have = info["trusted_cdhash"]
    print(f"added    sha256={info['binary_sha256']}{comp}, "
          + (f"trusted as {have}" if have else "NOT TRUSTED: run `add` again"))


# ---- which driver a boot uses ------------------------------------------------------------------------------------------

def checked_args(args: str) -> str:
    size = len(args.encode("utf-8"))
    if size > MAX_ARGS:
        raise ValueError(f"NativeMetal boot args too long: {size} bytes (limit {MAX_ARGS})")
    return args


def route(config: str) -> str:
    # The RAM payload has one kernel entry. Never modify a dual-slot ESP config.
    kernels = [entry for entry in tomllib.loads(config).get("entry", []) if "args" in entry]
    if len(kernels) != 1 or kernels[0].get("path") != "Payloads/kernel.macho":
        raise ValueError("Expected one RAM kernel entry pointing to Payloads/kernel.macho")
    updated = patch_toml_args(config, ON, [])
    checked_args(next(entry["args"] for entry in tomllib.loads(updated)["entry"] if "args" in entry))
    return updated


def strip_route(config: str) -> str:
    """Strip NativeMetal selectors from a single-entry RAM unixnu.toml (for explicit Turnip fallback)."""
    kernels = [entry for entry in tomllib.loads(config).get("entry", []) if "args" in entry]
    if len(kernels) != 1 or kernels[0].get("path") != "Payloads/kernel.macho":
        raise ValueError("Expected one RAM kernel entry pointing to Payloads/kernel.macho")
    updated = patch_toml_args(config, [], KEYS)
    checked_args(next(entry["args"] for entry in tomllib.loads(updated)["entry"] if "args" in entry))
    return updated


def eject_route(payload: Path) -> None:
    """Ensure a RAM payload's unixnu.toml boots on Turnip fallback (strips any agx-nmone/agx-nmv2 selectors)."""
    with tempfile.TemporaryDirectory(prefix="opd-turnip-") as tmp:
        cfg_path = Path(tmp).resolve() / CONFIG
        subprocess.run(["mcopy", "-i", payload, "::/EFI/UniXNU/" + CONFIG, cfg_path], check=True)
        orig = cfg_path.read_bytes().decode("utf-8")
        cleaned = strip_route(orig)
        if cleaned == orig:
            return
        cfg_path.write_bytes(cleaned.encode("utf-8"))
        dst = "::/EFI/UniXNU/" + CONFIG
        subprocess.run(["mcopy", "-o", "-i", payload, cfg_path, dst], check=True)
        rb = subprocess.check_output(["mcopy", "-i", payload, dst, "-"])
        if rb != cfg_path.read_bytes():
            raise RuntimeError(f"Turnip fallback config readback mismatch: {CONFIG}")


def select(config: str, on: bool, entry: str = "macos-next") -> str:
    """The text of an ESP's unixnu.toml with one entry on NativeMetal, or back on the default driver."""
    if entry == "macos-stable":
        raise ValueError("macos-stable stays on the default driver: Boot Guard returns to it when macos-next does not start")
    old = next((e.get("args") for e in tomllib.loads(config).get("entry", []) if e.get("id") == entry), None)
    if old is None:
        raise ValueError(f"no entry {entry!r} with args in this file")
    words = [w for w in old.split() if w.split("=", 1)[0] not in KEYS]
    return patch_slot_toml(config, entry, checked_args(" ".join(words + (ON if on else []))))[0]


def inject(payload: Path, checkout: Path | None = None) -> None:
    """Make the packer's private copy of the RAM payload boot on NativeMetal.

    When checkout is None and the payload already carries a verified NMAdrenoMetal.bundle whose
    Mach-O CDHash is trusted in kernel.macho.trustcache (e.g. staged by `build-gpu-and-trust`,
    `nativemetal.py add --checkout`, or `import-from-esp`), reuse that bundle in-place and only
    route unixnu.toml so local checkouts, offline rebuilds, and dev_cycle leases are never disrupted.
    """
    with tempfile.TemporaryDirectory(prefix="opd-nm-") as tmp:
        work = Path(tmp).resolve()
        for name in (GPU, TRUST, CONFIG):
            subprocess.run(["mcopy", "-i", payload, "::/EFI/UniXNU/" + name, work / Path(name).name], check=True)
        config, gpu, trust = work / CONFIG, work / Path(GPU).name, work / Path(TRUST).name
        config.write_bytes(route(config.read_bytes().decode("utf-8")).encode("utf-8"))

        reused = addon_nativemetal_trusted(gpu, trust) if checkout is None else None
        if reused is not None:
            to_write = ((CONFIG, config),)
            cdhash = reused
        else:
            bundle = build_bundle(checkout)
            cdhash = _codesign_cdhash(bundle)
            put_beside(gpu, trust, bundle, cdhash, local_checkout=(checkout is not None))
            to_write = ((GPU, gpu), (TRUST, trust), (CONFIG, config))

        # Publish the route last, only after any updated binaries round-trip on FAT.
        for name, src in to_write:
            dst = "::/EFI/UniXNU/" + name
            subprocess.run(["mcopy", "-o", "-i", payload, src, dst], check=True)
            rb = subprocess.check_output(["mcopy", "-i", payload, dst, "-"])
            if rb != src.read_bytes():
                raise RuntimeError(f"NativeMetal readback mismatch: {name}")
        note = "reused staged bundle, all processes" if reused is not None else "all processes"
        print(f"NativeMetal CDHash={cdhash} ({note})")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--unixnu", type=Path, default=DEFAULT_UNIXNU, help="work/UniXNU checkout")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("build", "add"):
        sub.add_parser(name).add_argument("--checkout", type=Path, help="a local checkout instead of the pinned commit")
    sub.add_parser("remove")
    sub.add_parser("warm")
    p_st = sub.add_parser("status")
    p_st.add_argument("--json", action="store_true", help="print status as JSON")
    p = sub.add_parser("select")
    p.add_argument("file", type=Path)
    p.add_argument("state", choices=("on", "off"))
    p.add_argument("--entry", default="macos-next")
    p.add_argument("--apply", action="store_true", help="write the file; the old one is kept beside it as unixnu.toml.before-nm")
    args = ap.parse_args()
    unixnu = args.unixnu.resolve()
    if args.cmd == "build":
        print(build_bundle(args.checkout))
    elif args.cmd == "add":
        add(unixnu, args.checkout)
    elif args.cmd == "remove":
        remove(unixnu)
    elif args.cmd == "warm":
        warm(unixnu)
    elif args.cmd == "status":
        status(unixnu, as_json=args.json)
    else:
        old = args.file.read_bytes()
        new = select(old.decode("utf-8"), args.state == "on", args.entry).encode("utf-8")
        words = next(e["args"] for e in tomllib.loads(new.decode("utf-8"))["entry"] if e.get("id") == args.entry)
        print(f"{args.entry}: {words}")
        if new == old:
            print("no change needed")
        elif args.apply:
            shutil.copy2(args.file, args.file.with_name(args.file.name + ".before-nm"))
            args.file.write_bytes(new)
            if args.file.read_bytes() != new:
                raise RuntimeError(f"readback mismatch: {args.file}")
            print(f"written: {args.file}")
        else:
            print("nothing written (add --apply)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, RuntimeError) as err:
        sys.exit(f"ERROR: {err}")
