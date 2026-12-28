#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out=${1:?usage: build-count.sh OUT}
mkdir -p "$out"
xcrun --sdk macosx clang++ -O2 -arch arm64 -std=c++17 -Wall -Wextra -Werror "$src/Count.cpp" -o "$out/opd-ane-count"
codesign --force --sign - "$out/opd-ane-count"
codesign --verify --strict "$out/opd-ane-count"
