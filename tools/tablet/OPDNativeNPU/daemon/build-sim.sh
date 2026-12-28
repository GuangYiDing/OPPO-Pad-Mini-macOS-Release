#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
mkdir -p "$1"
out="$(cd "$1" && pwd)"
cd "$(dirname "$0")/.."
work="$(mktemp -d "$out/.sim.XXXXXX")"
trap 'rm -f "$work/plan.o"; rmdir "$work"' EXIT
flags=(-arch arm64 -O2 -Wall -Wextra -Werror -DOPD_NPU_SIMULATOR=1 -I../../../board/opd2515/package)
if [[ -n "${SANITIZE:-}" ]]; then flags+=(-g "-fsanitize=$SANITIZE" -fno-omit-frame-pointer); fi
clang -std=c11 "${flags[@]}" -c dsp/plan.c -o "$work/plan.o"
clang++ -std=c++17 "${flags[@]}" daemon/opd-npud.cpp daemon/Simulator.cpp "$work/plan.o" -o "$out/opd-npud"
bash dsp/build-host.sh "$out"
