#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash build-model-check.sh OUT" >&2; exit 2; fi
mkdir -p "$1"
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")"
flags=(-std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -iquote ../../../../board/opd2515/package)
if [[ "${OPD_NPU_SIMULATOR:-0}" == 1 ]]; then flags+=(-DOPD_NPU_SIMULATOR=1); fi
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/client.o"; rmdir "$tmp"' EXIT
xcrun --sdk macosx clang++ "${flags[@]}" -c ../client/opd_npu_client.cpp -o "$tmp/client.o"
xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc -DACCELERATE_NEW_LAPACK -Wno-deprecated-declarations \
    ModelCheck.mm "$tmp/client.o" -framework Foundation -framework CoreFoundation -framework IOKit \
    -framework IOSurface -framework Accelerate -framework CoreText -framework CoreGraphics -o "$out/opd-ane-check"
codesign --force --sign - "$out/opd-ane-check"
codesign --verify --strict "$out/opd-ane-check"
