#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash dsp/build-host.sh OUT" >&2; exit 2; fi
mkdir -p "$1"
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")"
lib=libopd_npu_host.dylib
work="$(mktemp -d "$out/.host.XXXXXX")"
trap 'rm -f "$work/$lib"; rmdir "$work"' EXIT
"${CC:-clang}" -arch arm64 -mmacosx-version-min=13.0 -std=c11 -Wall -Wextra -Werror -O2 \
    -fvisibility=hidden -dynamiclib -install_name "@rpath/$lib" \
    module.c graph.c plan.c scalar.c quant.c matrix.c portable.c -o "$work/$lib"
mv "$work/$lib" "$out/"
echo "arm64 simulator: $out/$lib"
