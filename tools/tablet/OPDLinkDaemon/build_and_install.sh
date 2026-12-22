#!/bin/bash
# Build & sign standalone `opd-linkd` + `opd-tun2socks` (PL2.1 & PL3.1) for OPD2515.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/out/OPDLinkDaemon}"
BIN="$OUT_DIR/opd-linkd"
TUN_BIN="$OUT_DIR/opd-tun2socks"
PLIST_OUT="$OUT_DIR/org.unixnu.opd-linkd.plist"

unset SDKROOT
if [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TARGET="arm64-apple-macos26.0"

mkdir -p "$OUT_DIR"

echo "==> [1/3] Compiling opd-linkd (root LaunchDaemon + 1s Watchdog)..."
swiftc -parse-as-library -target "$TARGET" -sdk "$SDK" -O \
  "$REPO_ROOT/tools/tablet/OPDTouchControl/PhoneLink/OPDPhoneLinkCore.swift" \
  "$SCRIPT_DIR/OPDLinkDaemonSystem.swift" \
  "$SCRIPT_DIR/main.swift" \
  -framework Foundation -framework Security -framework SystemConfiguration \
  -o "$BIN"

cp "$SCRIPT_DIR/org.unixnu.opd-linkd.plist" "$PLIST_OUT"

echo "==> [2/3] Compiling opd-tun2socks (PL3.1 utun transparent tunnel helper)..."
if command -v go >/dev/null 2>&1 && [ -f "$SCRIPT_DIR/tun2socks/main.go" ]; then
  (cd "$SCRIPT_DIR/tun2socks" && GOOS=darwin GOARCH=arm64 CGO_ENABLED=0 go build -trimpath -ldflags="-s -w" -o "$TUN_BIN" .)
else
  echo "    WARN: go toolchain not found; skipping opd-tun2socks build"
fi

echo "==> [3/3] Signing opd-linkd & opd-tun2socks..."
SIGN_ID="${OPD_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="-"
fi
codesign --force --sign "$SIGN_ID" "$BIN"
if [ -f "$TUN_BIN" ]; then
  codesign --force --sign "$SIGN_ID" "$TUN_BIN"
fi

echo "PASS: Built $BIN ($(du -sh "$BIN" | awk '{print $1}'))"
