#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the OPD2515 17.0.2.300 Android picker workaround offline (Python 3.11+)."""

import argparse
import copy
import hashlib
from pathlib import Path
import shutil
import tempfile
import tomllib

# Byte-for-byte identity of the Normal Boot EFI tested on the CN01 build.
# Never take a replacement hash from the command line or infer compatibility.
NORMAL_SHA256 = "c977b9b907ea2b8e2acc99a6918ecf5f74db2c1810a3c145f6e74de6ec44d7bc"
EFI_NAME = "ABL_0300.EFI"


def render(menu: bytes) -> bytes:
    """Accept the project's canonical Android stanza, preserving all other bytes."""
    config = tomllib.loads(menu.decode())
    boot = config.get("boot")
    entries = config.get("entry")
    if (type(config.get("version")) is not int or config["version"] != 1
            or not isinstance(boot, dict)
            or any(boot.get(k) != "macos-stable" for k in ("default", "fallback"))
            or not isinstance(entries, list) or not all(isinstance(e, dict) for e in entries)):
        raise ValueError("expected a version 1 menu with Stable default and fallback")
    expected = copy.deepcopy(config)
    by_id = {e["id"]: e for e in expected["entry"] if isinstance(e.get("id"), str)}
    if len(by_id) != len(entries) or by_id.get("macos-stable", {}).get("type") != "xnu":
        raise ValueError("missing Stable or ambiguous entry ids")
    android = by_id.get("android", {})
    if android.get("type") != "action" or android.pop("action", None) != "android" or "path" in android:
        raise ValueError("expected the original Android action")
    android.update(type="efi", path=EFI_NAME)
    nl = b"\r\n" if b"\r\n" in menu else b"\n"
    old = nl.join((b'type = "action"', b'action = "android"'))
    new = nl.join((b'type = "efi"', b'path = "ABL_0300.EFI"'))
    if menu.count(old) != 1 or len(old) != len(new):
        raise ValueError("expected one canonical action block")
    result = menu.replace(old, new)
    if tomllib.loads(result.decode()) != expected:
        raise ValueError("unexpected changes outside the Android entry")
    return result


def stage(menu: Path, normal: Path, parent: Path) -> Path:
    if not menu.is_file() or not normal.is_file():
        raise ValueError("supply two regular local files")
    if menu.stat().st_size > 1024 * 1024 or normal.stat().st_size > 32 * 1024 * 1024:
        raise ValueError("unexpected input size")
    image = normal.read_bytes()
    if hashlib.sha256(image).hexdigest() != NORMAL_SHA256:
        raise ValueError("unrecognized Normal Boot EFI for OPD2515_17.0.2.300(CN01)")
    result = render(menu.read_bytes())
    # Never mount a volume or overwrite an existing file, even on repeated runs.
    folder = Path(tempfile.mkdtemp(prefix="picker-300-", dir=parent))
    try:
        (folder / EFI_NAME).write_bytes(image)
        (folder / "unixnu.toml").write_bytes(result)
    except OSError:
        shutil.rmtree(folder)
        raise
    return folder


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("menu", type=Path, help="copy of the current unixnu.toml")
    parser.add_argument("normal", type=Path, help="already boot-tested ABL_normal.efi")
    parser.add_argument("--output-dir", type=Path, required=True, help="existing private scratch directory")
    args = parser.parse_args()
    try:
        print(stage(args.menu, args.normal, args.output_dir))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
