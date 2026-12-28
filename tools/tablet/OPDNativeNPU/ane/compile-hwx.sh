#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Local reference only: do not package the HWX or its compiler report.
set -euo pipefail
if [[ $# != 2 || -z $1 ]]; then
    echo "usage: bash compile-hwx.sh NEW_DIRECTORY h13s|h13|h14|h15" >&2
    exit 64
fi
if [[ "$(uname -m)" != arm64 ]] || sysctl -n kern.opd2515.build_info >/dev/null 2>&1; then
    echo "Run on an Apple Silicon Mac, not the tablet." >&2
    exit 1
fi
umask 077
src="$(cd "$(dirname "$0")" && pwd)"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/compile-hwx"; rmdir "$tmp"' EXIT
xcrun --sdk macosx clang++ -std=c++17 -arch arm64 -mmacosx-version-min=14.0 -Wall -Wextra -Werror \
    -fobjc-arc "$src/CompileHwx.mm" -framework Foundation -o "$tmp/compile-hwx"
mkdir -p "$(dirname "$1")"
"$tmp/compile-hwx" "$1" "$2"
