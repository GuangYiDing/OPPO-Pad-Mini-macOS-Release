#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build on a Mac. No device, administrator access or running GUI session required.
set -euo pipefail
cd "$(dirname "$0")"
out=${1:-../../../out/OPDDesktop}
mkdir -p "$out"
common=(-std=c++17 -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall
        -I../../../board/opd2515/package -framework IOKit -framework CoreFoundation)
xcrun --sdk macosx clang++ "${common[@]}" LoginTouch.cpp -o "$out/opd2515-login-touch"
xcrun --sdk macosx clang++ "${common[@]}" -fobjc-arc -framework AVFoundation \
    -framework Carbon -framework AppKit -framework CoreGraphics -framework Foundation Desktop.mm -o "$out/opd-desktop"
for binary in opd-desktop opd2515-login-touch; do
    codesign --force -s - --identifier "local.opd2515.$binary" "$out/$binary"
    codesign --verify --strict "$out/$binary"
done
for file in *.plist; do
    plutil -lint "$file"
    cp "$file" "$out/"
done
cp boot-otg.sh "$out/"
if [[ $(uname -m) == arm64 ]]; then "$out/opd-desktop" --test; fi
