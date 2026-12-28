#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Use the compiler's own result plist as an independent layout oracle.
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash test-metadata.sh PATH/compile-status.plist" >&2; exit 64; fi
src="$(cd "$(dirname "$0")" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/metadata-check"; rmdir "$tmp"' EXIT
xcrun --sdk macosx clang++ -std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O1 \
    -Wall -Wextra -Werror -fobjc-arc -fsanitize=address,undefined \
    -iquote "$src/../../../../board/opd2515/package" "$src/MetadataCheck.mm" \
    -framework Foundation -o "$tmp/metadata-check"
"$tmp/metadata-check" "$1"
