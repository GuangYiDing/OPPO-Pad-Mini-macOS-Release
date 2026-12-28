#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out=${1:?usage: build-live-text.sh OUT}
mkdir -p "$out"
xcrun --sdk macosx swiftc -parse-as-library -O -target arm64-apple-macos14.0 "$src/LiveText.swift" -o "$out/opd-live-text"
codesign --force --sign - "$out/opd-live-text"
codesign --verify --strict "$out/opd-live-text"
[[ ${2:-} != --probe-only ]] || exit 0
bash "$src/build-count.sh" "$out"
cp "$src/trial.sh" "$src/native-receipt.awk" "$src/service-profile.sh" "$out/"
