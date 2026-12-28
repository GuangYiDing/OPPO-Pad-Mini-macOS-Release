#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out=${1:?usage: build-cards.sh OUT}
mkdir -p "$out"
xcrun --sdk macosx clang++ -std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
    -fobjc-arc "$src/NativeCards.mm" -framework AppKit -framework ImageIO -framework CoreText \
    -framework CoreGraphics -o "$out/opd-ane-cards"
codesign --force --sign - "$out/opd-ane-cards"
codesign --verify --strict "$out/opd-ane-cards"
