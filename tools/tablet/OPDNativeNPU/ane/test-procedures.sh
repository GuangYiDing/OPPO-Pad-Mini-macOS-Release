#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/client.o" "$tmp/procedure-check"; rmdir "$tmp"' EXIT
flags=(-std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O1 -Wall -Wextra -Werror
       -DOPD_NPU_SIMULATOR=1 -iquote ../../../../board/opd2515/package)
xcrun --sdk macosx clang++ "${flags[@]}" -c ../client/opd_npu_client.cpp -o "$tmp/client.o"
# The host test uses the evaluation code but not the hardware listener
# or the detector-only drawing fixture declared in the shared headers.
xcrun --sdk macosx clang++ "${flags[@]}" -fobjc-arc -DACCELERATE_NEW_LAPACK \
    -Wno-deprecated-declarations -Wno-unused-function ProcedureCheck.mm "$tmp/client.o" \
    -framework Foundation -framework CoreFoundation -framework IOSurface -framework IOKit \
    -framework Accelerate -framework CoreText -framework CoreGraphics -o "$tmp/procedure-check"
bash with-sim.sh "$tmp/procedure-check"
