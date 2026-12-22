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
  -framework Foundation -framework Security -framework SystemConfiguration -framework CoreWLAN \
  -o "$BIN"

cp "$SCRIPT_DIR/org.unixnu.opd-linkd.plist" "$PLIST_OUT"

echo "==> [2/3] Compiling opd-tun2socks (PL3.1 utun transparent tunnel helper)..."
GO_BIN="$(command -v go 2>/dev/null || true)"
if [ -z "$GO_BIN" ]; then
  for cand in "$HOME/.local/go/bin/go" "/opt/homebrew/bin/go" "/usr/local/go/bin/go" "/usr/local/bin/go"; do
    if [ -x "$cand" ]; then
      GO_BIN="$cand"
      break
    fi
  done
fi
if [ -n "$GO_BIN" ] && [ -f "$SCRIPT_DIR/tun2socks/main.go" ]; then
  (cd "$SCRIPT_DIR/tun2socks" && GOOS=darwin GOARCH=arm64 CGO_ENABLED=0 "$GO_BIN" build -trimpath -ldflags="-s -w" -o "$TUN_BIN" .)
elif [ "${OPD_SKIP_TUN2SOCKS:-0}" = "1" ]; then
  echo "    WARN: OPD_SKIP_TUN2SOCKS=1 set; skipping opd-tun2socks build"
else
  echo "ERROR: go toolchain not found (checked PATH, ~/.local/go/bin, /opt/homebrew/bin, /usr/local/go/bin); cannot build opd-tun2socks" >&2
  exit 1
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
