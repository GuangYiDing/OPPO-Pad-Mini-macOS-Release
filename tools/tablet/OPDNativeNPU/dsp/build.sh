#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cross-build the DSP shared object, independent of the Darwin SDK.
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash dsp/build.sh OUT" >&2; exit 2; fi
src="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$1"
out="$(cd "$1" && pwd)"
cc="${HEXAGON_CLANG:-/opt/homebrew/opt/llvm/bin/clang}"
ld="${HEXAGON_LD:-/opt/homebrew/bin/ld.lld}"
work="$(mktemp -d "$out/.hexagon.XXXXXX")"
trap 'rm -f "$work"/{module,ops,graph,quant,plan,scalar,divide,matrix,pool,image_ops,raw}.o "$work"/*.su "$work/libopd_npu_skel.so"; rmdir "$work"' EXIT
flags=(--target=hexagon -mv81 -std=c11 -O2 -fPIC -ffreestanding -nostdlib
       -fstack-usage -fvisibility=hidden -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables
       -Wall -Wextra -Werror)
# Keep entry points and lifecycle code in a non-HVX translation unit so
# LLVM cannot issue vector instructions before QuRT grants the context.
unset SDKROOT MACOSX_DEPLOYMENT_TARGET
for file in module graph quant plan scalar divide matrix pool; do
    "$cc" "${flags[@]}" -c "$src/$file.c" -o "$work/$file.o"
done
# Select IEEE mode: explicit QF32 intrinsics remain available. The driver
# shortcut -mhvx-qfloat passes an unsupported -fast-math=true on LLVM 23.1.7/V81.
for file in ops image_ops raw; do
    "$cc" "${flags[@]}" -mhvx -mhvx-length=128b -mhvx-ieee-fp -c "$src/$file.c" -o "$work/$file.o"
done
"$ld" -shared --hash-style=sysv -soname libopd_npu_skel.so -T "$src/hexagon_skel.lds" \
    "$work"/{module,ops,graph,quant,plan,scalar,divide,matrix,pool,image_ops,raw}.o -o "$work/libopd_npu_skel.so"
# Every local worker path is non-recursive. Conservatively add even mutually
# exclusive vector helpers; system library frame sizes require hardware.
awk -F '\t' '
    $3 != "static" { print "Non-static frame:",$1,$3; bad=1 }
    $2 > max { max=$2; name=$1 }
    { split($1,parts,":"); fn=parts[length(parts)]
      if (fn ~ /Band$/) { if ($2>band) band=$2 }
      else if (FILENAME ~ /(^|\/)(image_ops|ops|raw)\.su$/ || fn ~ /^(workerMain|unary|exp32|sqrt32|__hexagon_.*)$/)
          helpers+=$2
    }
    END { print "Largest static frame:",max,"bytes",name
          print "Conservative worker frames:",band+helpers,"bytes of 32768"
          if (bad || max>8192 || band+helpers>24576) exit 1 }' "$work"/*.su
mv "$work/libopd_npu_skel.so" "$out/"
echo "Hexagon v81 / HVX 128 B: $out/libopd_npu_skel.so"
