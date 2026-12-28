#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compare all imports, weak and strong. The shell is a local runtime input.
set -euo pipefail
if [[ $# != 2 ]]; then echo "usage: bash dsp/check-elf.sh MODULE SHELL" >&2; exit 2; fi
cc="${HEXAGON_CLANG:-/opt/homebrew/opt/llvm/bin/clang}"
nm="$(dirname "$cc")/llvm-nm"
exports=$("$nm" --dynamic --defined-only "$2" | awk '{print $NF}')
imports=$("$nm" --dynamic --undefined-only "$1" | awk '{print $NF}')
[[ -n "$exports" && -n "$imports" ]]
printf '%s\n' "$exports" : "$imports" | awk '
    /^:$/ {check=1; next}
    !check {defined[$1]=1; next}
    {n++; if (!($1 in defined)) {print "missing:",$1; missing++}}
    END {print n " DSP imports, " missing+0 " missing"; exit missing!=0}'
