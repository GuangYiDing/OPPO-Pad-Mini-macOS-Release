#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Build and optionally install OPDTune.app on macOS (Apple Silicon / OPD2515 native macOS).
# Usage:
#   bash tools/tablet/OPDTune/build_and_install.sh                    # builds & installs /Applications/OPDTune.app
#   bash tools/tablet/OPDTune/build_and_install.sh --out /tmp/stage   # builds /tmp/stage/OPDTune.app without touching /Applications

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_PARENT="/Applications"
LAUNCH_AFTER=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out)
            OUT_PARENT="$2"
            shift 2
            ;;
        --launch)
            LAUNCH_AFTER=1
            shift
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

SDK="$(xcrun --sdk macosx --show-sdk-path)"
BUILD_TMP="$(mktemp -d "${TMPDIR:-/tmp}/opdtune-build.XXXXXX")"
trap 'rm -rf "$BUILD_TMP"' EXIT

echo "[OPDTune] Compiling C11 DSP engine..."
clang -std=c11 -O2 -Wall -Wextra -Werror \
    -isysroot "$SDK" \
    -c "$SCRIPT_DIR/dsp_engine.c" \
    -o "$BUILD_TMP/dsp_engine.o"

echo "[OPDTune] Compiling Swift menu-bar host..."
swiftc -O \
    -sdk "$SDK" \
    -import-objc-header "$SCRIPT_DIR/bridge.h" \
    "$SCRIPT_DIR/main.swift" \
    "$BUILD_TMP/dsp_engine.o" \
    -framework AppKit \
    -framework AudioToolbox \
    -framework CoreAudio \
    -framework ApplicationServices \
    -o "$BUILD_TMP/OPDTune"

APP_DIR="$OUT_PARENT/OPDTune.app"
mkdir -p "$OUT_PARENT"
rm -rf "$APP_DIR"
mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"
cp "$BUILD_TMP/OPDTune" "$APP_DIR/Contents/MacOS/OPDTune"
cp "$SCRIPT_DIR/Info.plist" "$APP_DIR/Contents/Info.plist"
chmod +x "$APP_DIR/Contents/MacOS/OPDTune"

codesign --force --deep -s - --identifier org.unixnu.OPDTune "$APP_DIR"
echo "[OPDTune] Built & signed: $APP_DIR"

if [[ "$LAUNCH_AFTER" -eq 1 ]]; then
    open -a "$APP_DIR"
fi
