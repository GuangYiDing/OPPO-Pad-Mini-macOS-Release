# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Add the A829 driver only to the packer's private RAM payload copy."""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

from patch_bootimg_args import patch_toml_args
from prepare_runtime_inputs import DEFAULT_UNIXNU, _codesign_cdhash, validate_gpu_addon, validate_trust_bundle

SOURCE = "https://github.com/Weverses/NativeMetal-A829.git"
REVISION = "9f2197324cabb64b8ae1f18028b92e6d210c0b8f"
GPU = "Payloads/kernel.macho.gpuaddon"
TRUST = "Payloads/kernel.macho.trustcache"
CONFIG = "unixnu.toml"


def route(config: str) -> str:
    # The RAM payload has one kernel entry. Never modify a dual-slot ESP config.
    kernels = [entry for entry in tomllib.loads(config).get("entry", []) if "args" in entry]
    if len(kernels) != 1 or kernels[0].get("path") != "Payloads/kernel.macho":
        raise ValueError("Expected one RAM kernel entry pointing to Payloads/kernel.macho")
    updated = patch_toml_args(config, ["agx-nmone=0", "agx-nmv2=/"], [])
    args = next(entry["args"] for entry in tomllib.loads(updated)["entry"] if "args" in entry)
    size = len(args.encode("utf-8"))
    if size >= 1020:
        raise ValueError(f"NativeMetal boot args too long: {size} bytes (limit 1019)")
    return updated


def build_bundle(work: Path) -> Path:
    src = work / "src"
    subprocess.run(["git", "init", "-q", src], check=True)
    subprocess.run(["git", "fetch", "--depth=1", SOURCE, REVISION], cwd=src, check=True)
    subprocess.run(["git", "checkout", "-q", "--detach", REVISION], cwd=src, check=True)
    output = work / "build"
    subprocess.run(["tools/build-bundle-a829", output], cwd=src, check=True)
    bundle = output / "NMAdrenoMetal.bundle"
    subprocess.run(["codesign", "--verify", "--strict", bundle], check=True)
    return bundle


def inject(payload: Path) -> None:
    scripts = DEFAULT_UNIXNU / "scripts"
    with tempfile.TemporaryDirectory(prefix="opd-nm-") as tmp:
        work = Path(tmp).resolve()
        for name in (GPU, TRUST, CONFIG):
            subprocess.run(["mcopy", "-i", payload, "::/EFI/UniXNU/" + name, work / Path(name).name], check=True)

        config = work / CONFIG
        config.write_text(route(config.read_text(encoding="utf-8")), encoding="utf-8")
        gpu = work / Path(GPU).name
        trust = work / Path(TRUST).name
        base = validate_gpu_addon(gpu)
        if not base["has_native_adreno_metal"] or "GPUBundles/NativeAdrenoMetal.primelist" not in base["entries"]:
            raise ValueError("Base payload must include the Turnip plugin and primelist")
        validate_trust_bundle(trust)

        bundle = build_bundle(work)
        cdhash = _codesign_cdhash(bundle)
        stage = work / "stage"
        shutil.copytree(bundle, stage / bundle.name)
        subprocess.run([sys.executable, scripts / "addon-add-dir.py", gpu, work / "gpu",
                        "GPUBundles", stage], check=True)
        subprocess.run([sys.executable, scripts / "trust-append-module.py", trust, work / "trust",
                        cdhash], check=True)

        # Publish the route last, only after both binaries round-trip on FAT.
        for name, src in ((GPU, work / "gpu"), (TRUST, work / "trust"), (CONFIG, config)):
            dst = "::/EFI/UniXNU/" + name
            subprocess.run(["mcopy", "-o", "-i", payload, src, dst], check=True)
            rb = subprocess.check_output(["mcopy", "-i", payload, dst, "-"])
            if rb != src.read_bytes():
                raise RuntimeError(f"NativeMetal readback mismatch: {name}")
        print(f"NativeMetal-A829 {REVISION} CDHash={cdhash} (all processes)")
