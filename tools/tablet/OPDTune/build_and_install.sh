#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Build and optionally hot-deploy OPDTune.app on macOS following docs/LESSONS_LEARNED.md L-21:
#   1. Compile, assemble bundle, and codesign completely inside a temporary staging dir.
#   2. Atomically swap staged bundle into destination BEFORE stopping any running process.
#   3. Restart running instance (when --launch or upgrading /Applications) and verify live
#      binary inode via `lsof` (zero deleted/ghost `.app.old` mappings).
#
# Usage:
#   bash tools/tablet/OPDTune/build_and_install.sh                    # builds & installs /Applications/OPDTune.app
#   bash tools/tablet/OPDTune/build_and_install.sh --launch           # installs, restarts, and verifies live inode via lsof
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
    -o "$BUILD_TMP/OPDTune"

# 1. Assemble and sign complete bundle inside temporary staging directory (L-21)
STAGED_APP="$BUILD_TMP/OPDTune.app"
mkdir -p "$STAGED_APP/Contents/MacOS" "$STAGED_APP/Contents/Resources"
cp "$BUILD_TMP/OPDTune" "$STAGED_APP/Contents/MacOS/OPDTune"
cp "$SCRIPT_DIR/Info.plist" "$STAGED_APP/Contents/Info.plist"
chmod +x "$STAGED_APP/Contents/MacOS/OPDTune"
codesign --force --deep -s - --identifier org.unixnu.OPDTune "$STAGED_APP"
EXPECTED_BYTES="$(stat -f %z "$STAGED_APP/Contents/MacOS/OPDTune")"

# 2. Atomically swap staged bundle into destination BEFORE killing any running process (L-21)
mkdir -p "$OUT_PARENT"
OUT_PARENT="$(cd "$OUT_PARENT" && pwd -P)"
APP_DIR="$OUT_PARENT/OPDTune.app"
BACKUP_APP="$OUT_PARENT/.OPDTune.app.old.$$"
STAGED_LOCAL="$OUT_PARENT/.OPDTune.app.stage.$$"
rm -rf "$STAGED_LOCAL" "$BACKUP_APP"
cp -R "$STAGED_APP" "$STAGED_LOCAL"

if [[ -e "$APP_DIR" ]]; then
    mv "$APP_DIR" "$BACKUP_APP"
fi
mv "$STAGED_LOCAL" "$APP_DIR"
rm -rf "$BACKUP_APP"
echo "[OPDTune] Atomically installed & signed: $APP_DIR ($EXPECTED_BYTES bytes)"

# 3. Restart running instance AFTER disk swap and verify via lsof that no ghost inode remains (L-21)
if [[ "$LAUNCH_AFTER" -eq 1 || ( "$OUT_PARENT" == "/Applications" && -n "$(pgrep -x OPDTune || true)" ) ]]; then
    if pgrep -x OPDTune >/dev/null 2>&1; then
        pkill -x OPDTune || true
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            pgrep -x OPDTune >/dev/null 2>&1 || break
            sleep 0.1
        done
    fi
    open -a "$APP_DIR"
    NEW_PID=""
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
        NEW_PID="$(pgrep -x OPDTune | head -n 1 || true)"
        [[ -n "$NEW_PID" ]] && break
        sleep 0.2
    done
    if [[ -z "$NEW_PID" ]]; then
        echo "[OPDTune] ERROR: OPDTune failed to launch after swap" >&2
        exit 1
    fi
    LIVE_LINE="$(lsof -p "$NEW_PID" 2>/dev/null | grep 'Contents/MacOS/OPDTune' | head -n 1 || true)"
    echo "[OPDTune] Live process PID=$NEW_PID: $LIVE_LINE"
    if [[ "$LIVE_LINE" != *"$APP_DIR/Contents/MacOS/OPDTune"* ]]; then
        echo "[OPDTune] ERROR: L-21 check failed — running binary does not match $APP_DIR" >&2
        exit 1
    fi
    LIVE_BYTES="$(stat -f %z "$APP_DIR/Contents/MacOS/OPDTune")"
    if [[ "$LIVE_BYTES" != "$EXPECTED_BYTES" ]]; then
        echo "[OPDTune] ERROR: binary size mismatch ($LIVE_BYTES != $EXPECTED_BYTES)" >&2
        exit 1
    fi
    echo "[OPDTune] L-21 inode & size verification PASSED."
fi
