#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash build-detector.sh OUT" >&2; exit 2; fi
mkdir -p "$1"
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")"
flags=(-arch arm64 -std=c++17 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -iquote ../../../../board/opd2515/package)
if [[ "${OPD_NPU_SIMULATOR:-0}" == 1 ]]; then flags+=(-DOPD_NPU_SIMULATOR=1); fi
tmp="$(mktemp -d "$out/.detector.XXXXXX")"
trap 'rm -f "$tmp/Detector.o" "$tmp/client.o" "$tmp/libOpdDetector.a"; rmdir "$tmp"' EXIT
xcrun --sdk macosx clang++ "${flags[@]}" -c ../client/opd_npu_client.cpp -o "$tmp/client.o"
xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc -DACCELERATE_NEW_LAPACK -Wno-deprecated-declarations \
    -c Detector.mm -o "$tmp/Detector.o"
xcrun --sdk macosx libtool -static -o "$tmp/libOpdDetector.a" "$tmp/Detector.o" "$tmp/client.o"
mv "$tmp/libOpdDetector.a" "$out/"
