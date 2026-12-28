#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "${1:?usage: build-viewer.sh OUT}"
out="$(cd "$1" && pwd)"
app="$out/OPDLiveText.app"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/libOpdDetector.a"; rmdir "$tmp"' EXIT
OPD_NPU_SIMULATOR=0 bash "$src/build-detector.sh" "$tmp"
args=(-parse-as-library -O -target arm64-apple-macos14.0 -import-objc-header "$src/Detector.h"
      "$src/TextRegion.swift" -L "$tmp" -lOpdDetector -lc++ -framework Foundation -framework CoreFoundation
      -framework IOKit -framework IOSurface -framework Accelerate)
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cp "$src/Viewer.plist" "$app/Contents/Info.plist"
cp "$src/../LICENSE.sqlsec" "$src/../../../../LICENSES/BSD-2-Clause-Patent.txt" "$app/Contents/Resources/"
xcrun --sdk macosx swiftc "${args[@]}" "$src/Viewer.swift" -o "$app/Contents/MacOS/OPDLiveText"
xcrun --sdk macosx swiftc "${args[@]}" -DOPD_REGION_CHECK "$src/LiveText.swift" -o "$out/opd-region-check"
for f in "$app" "$out/opd-region-check"; do
    codesign --force --sign - "$f"
    codesign --verify --strict "$f"
done
