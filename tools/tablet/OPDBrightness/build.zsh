#!/bin/zsh -f
# SPDX-License-Identifier: BSD-2-Clause-Patent
# No automatic install, signing identity lookup, startup registration or in-tree build.
set -euo pipefail
umask 077
src=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$src/../../.." && pwd -P)
dest=""
if (( $# == 2 )) && [[ $1 == --output ]]; then
    dest=$(cd "$2" && pwd -P)
    if [[ -e "$root/.git" && ( "$dest" == "$root" || "$dest" == "$root/"* ) ]]; then
        echo "请指定仓库外的输出目录。" >&2
        exit 2
    fi
    if [[ -e "$dest/OPDBrightness.app" || -L "$dest/OPDBrightness.app" ]]; then
        echo "输出应用已存在，请选用空目录。" >&2
        exit 2
    fi
elif (( $# != 0 )) && [[ $# != 1 || $1 != --self-test ]]; then
    echo "用法：./build.zsh [--self-test | --output 已存在的目录]" >&2
    exit 2
fi

scratch=$(mktemp -d /tmp/opd-brightness.XXXXXXXX)
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch/"
export CLANG_MODULE_CACHE_PATH="$scratch/clang-cache"
export SWIFT_MODULE_CACHE_PATH="$scratch/swift-cache"
app="$scratch/OPDBrightness.app"
mkdir -p "$app/Contents/MacOS"
cd "$src"
cp Info.plist "$app/Contents/Info.plist"
plutil -lint "$app/Contents/Info.plist"
xcrun swiftc -parse-as-library -swift-version 6 -O -target arm64-apple-macos26.0 \
    -sdk "$(xcrun --sdk macosx --show-sdk-path)" -module-cache-path "$SWIFT_MODULE_CACHE_PATH" \
    BrightnessCore.swift BrightnessApp.swift BrightnessMain.swift BrightnessTests.swift \
    NativeTrajectory.swift NativeBrightnessMonitor.swift -o "$app/Contents/MacOS/OPDBrightness"
codesign --force --sign - --timestamp=none "$app"
codesign --verify --strict "$app"
"$app/Contents/MacOS/OPDBrightness" --self-test
if [[ -n "$dest" ]]; then
    mkdir "$dest/OPDBrightness.app"
    cp -R "$app/Contents" "$dest/OPDBrightness.app/"
    codesign --verify --strict "$dest/OPDBrightness.app"
    echo "已生成 $dest/OPDBrightness.app"
fi
