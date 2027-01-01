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
    -framework ApplicationServices -framework Carbon -framework AppKit -framework CoreGraphics -framework Foundation Desktop.mm -o "$out/opd-desktop"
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

# A dedicated bundle lets users grant window access to the desktop agent alone.
app="$out/OPDDesktop.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
art=$(mktemp -d)
trap 'rm -rf "$art"' EXIT
mkdir "$art/AppIcon.iconset"
xcrun --sdk macosx clang++ -std=c++17 -fobjc-arc -framework AppKit -framework CoreGraphics Icon.mm -o "$art/draw"
"$art/draw" "$art/AppIcon.iconset"
iconutil -c icns "$art/AppIcon.iconset" -o "$app/Contents/Resources/AppIcon.icns"
cp "$out/opd-desktop" "$app/Contents/MacOS/opd-desktop"
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>opd-desktop</string>
<key>CFBundleIdentifier</key><string>local.opd2515.opd-desktop</string>
<key>CFBundleName</key><string>OPDDesktop</string>
<key>CFBundleIconFile</key><string>AppIcon</string>
<key>CFBundleVersion</key><string>4</string>
<key>CFBundleShortVersionString</key><string>2.1.1</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>LSUIElement</key><true/>
<key>NSAccessibilityUsageDescription</key><string>键盘展开时将内屏应用窗口移到外屏，并辅助拖动窗口标题栏。</string>
</dict></plist>
PLIST
codesign --force -s - "$app"
codesign --verify --strict "$app"
