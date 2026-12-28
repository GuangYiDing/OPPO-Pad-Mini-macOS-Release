#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the opt-in OPD2515 Live Text service without touching launchd.
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash build-aned.sh OUT" >&2; exit 2; fi
src="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$src/../../../.." && pwd)"
mkdir -p "$1"
out="$(cd "$1" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/client.o"; rmdir "$tmp"' EXIT
flags=(-std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -iquote "$root/board/opd2515/package")
xcrun --sdk macosx clang++ "${flags[@]}" -c "$src/../client/opd_npu_client.cpp" -o "$tmp/client.o"
xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc -DACCELERATE_NEW_LAPACK -Wno-deprecated-declarations \
    "$src/opd-aned.mm" "$tmp/client.o" -framework Foundation -framework IOSurface -framework IOKit \
    -framework CoreFoundation -framework Accelerate -o "$out/opd-aned"
codesign --force --sign - "$out/opd-aned"
codesign --verify --strict "$out/opd-aned"
plutil -lint "$src/org.opd2515.aned.plist"
cp "$src/org.opd2515.aned.plist" "$src/../LICENSE.sqlsec" "$root/LICENSES/BSD-2-Clause-Patent.txt" "$out/"
echo "Live Text: $out/opd-aned"
