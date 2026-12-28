#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
mkdir -p "${1:?usage: build-xpc-check.sh OUT}"
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/client.o"; rmdir "$tmp"' EXIT
flags=(-std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O1 -Wall -Wextra -Werror -iquote ../../../../board/opd2515/package)
flags+=("-DOPD_NPU_SIMULATOR=${OPD_NPU_SIMULATOR:-0}" "-DOPD_ANE_HARDWARE_CHECK=${OPD_ANE_HARDWARE_CHECK:-0}")
xcrun --sdk macosx clang++ "${flags[@]}" -c ../client/opd_npu_client.cpp -o "$tmp/client.o"
xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc -DACCELERATE_NEW_LAPACK -Wno-deprecated-declarations \
    XpcCheck.mm "$tmp/client.o" -framework Foundation -framework CoreFoundation -framework IOKit \
    -framework IOSurface -framework Accelerate -framework CoreText -framework CoreGraphics -framework ImageIO -o "$out/xpc-check"
codesign --force --sign - "$out/xpc-check"
if [[ ${OPD_ANE_HARDWARE_CHECK:-0} == 1 ]]; then
    bash build-count.sh "$out"
    bash build-cards.sh "$out"
    cp check-hwx-hardware.sh "$out/"
    xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc CompileHwx.mm -framework Foundation -o "$out/compile-hwx"
    codesign --force --sign - "$out/compile-hwx"
fi
