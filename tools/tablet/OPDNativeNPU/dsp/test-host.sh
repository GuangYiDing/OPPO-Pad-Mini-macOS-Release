#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -f "$work"/*.o "$work"/{host_test,invoke_test,cases_test,cases.log}; rmdir "$work"' EXIT
flags=(-Wall -Wextra -Werror -O2 -fsanitize=address,undefined -fno-omit-frame-pointer)
export UBSAN_OPTIONS=halt_on_error=1
for file in module graph plan quant scalar divide matrix portable; do
    "${CC:-clang}" -std=c11 "${flags[@]}" -c "$file.c" -o "$work/$file.o"
done
for file in host_test invoke_test; do
    "${CC:-clang}" -std=c11 "${flags[@]}" "$file.c" "$work"/*.o -o "$work/$file"
    "$work/$file"
done
"${CXX:-clang++}" -std=c++17 "${flags[@]}" -I../../../../board/opd2515/package \
    cases_test.cpp "$work"/*.o -o "$work/cases_test"
if ! "$work/cases_test" > "$work/cases.log"; then
    tail -5 "$work/cases.log"
    exit 1
fi
tail -1 "$work/cases.log"
