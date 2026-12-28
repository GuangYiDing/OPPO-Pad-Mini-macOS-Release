#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

PROJ="$(cd "$(dirname "$0")" && pwd)"

# 1. Resolve output directory OUTSIDE the git-tracked source tree
if [ -z "${OUT_DIR:-}" ]; then
  if REPO_ROOT="$(git -C "$PROJ" rev-parse --show-toplevel 2>/dev/null)"; then
    OUT_DIR="$REPO_ROOT/out/SwitchToMac"
  else
    OUT_DIR="/tmp/switchtomac-out"
  fi
fi
BUILD="$OUT_DIR/build"
APK_OUT="$OUT_DIR/SwitchToMac.apk"

# 2. Resolve Android SDK root (env var first, then common default locations)
SDK_ROOT="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}"
if [ -z "$SDK_ROOT" ]; then
  for cand in "$HOME/Library/Android/sdk" "$HOME/.local/share/android-sdk" "/opt/android-sdk"; do
    if [ -d "$cand" ]; then
      SDK_ROOT="$cand"
      break
    fi
  done
fi
if [ -z "$SDK_ROOT" ] || [ ! -d "$SDK_ROOT" ]; then
  echo "ERROR: Android SDK not found. Set ANDROID_SDK_ROOT or ANDROID_HOME." >&2
  exit 1
fi

# 3. Resolve build-tools and android.jar (env var override or highest installed version)
BT="${BUILD_TOOLS_DIR:-}"
if [ -z "$BT" ]; then
  BT="$(find "$SDK_ROOT/build-tools" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort -V | tail -n 1 || true)"
fi
PLATFORM="${ANDROID_JAR:-}"
if [ -z "$PLATFORM" ]; then
  PLATFORM="$(find "$SDK_ROOT/platforms" -mindepth 2 -maxdepth 2 -name "android.jar" 2>/dev/null | sort -V | tail -n 1 || true)"
fi
if [ -z "$BT" ] || [ ! -x "$BT/aapt2" ] || [ -z "$PLATFORM" ] || [ ! -f "$PLATFORM" ]; then
  echo "ERROR: Missing Android build-tools (aapt2/d8/zipalign/apksigner) or platforms/android-*/android.jar under $SDK_ROOT" >&2
  echo "       You can override via BUILD_TOOLS_DIR and ANDROID_JAR." >&2
  exit 1
fi

echo "Using SDK:        $SDK_ROOT"
echo "Using build-tools:$BT"
echo "Using platform:   $PLATFORM"
echo "Output directory: $OUT_DIR"

rm -rf "$BUILD" && mkdir -p "$BUILD/gen" "$BUILD/obj" "$BUILD/res-flat" "$BUILD/dex" "$OUT_DIR"

# 4. Run host unit tests first when present
if [ -f "$PROJ/test/EfispStoreTest.java" ]; then
  mkdir -p "$BUILD/test-obj"
  javac --release 11 -d "$BUILD/test-obj" \
    "$PROJ/src/com/opd2515/switchtomac/EfispStore.java" \
    "$PROJ/test/EfispStoreTest.java"
  java -cp "$BUILD/test-obj" EfispStoreTest
fi

# 5. Compile resources with aapt2
"$BT/aapt2" compile --dir "$PROJ/res" -o "$BUILD/res-flat/res.zip"

# 6. Link resources & generate R.java + base APK
"$BT/aapt2" link \
  -I "$PLATFORM" \
  --manifest "$PROJ/AndroidManifest.xml" \
  -o "$BUILD/unaligned.apk" \
  --java "$BUILD/gen" \
  "$BUILD/res-flat/res.zip"

# 7. Compile Java sources (Java 11 bytecode for d8)
javac --release 11 -cp "$PLATFORM" -d "$BUILD/obj" \
  "$PROJ/src/com/opd2515/switchtomac/EfispStore.java" \
  "$PROJ/src/com/opd2515/switchtomac/MainActivity.java" \
  "$BUILD/gen/com/opd2515/switchtomac/R.java"

# 8. Dex with d8
"$BT/d8" --lib "$PLATFORM" --min-api 29 --output "$BUILD/dex" \
  $(find "$BUILD/obj" -name '*.class')

# 9. Add classes.dex to APK
(cd "$BUILD/dex" && zip -q "$BUILD/unaligned.apk" classes.dex)

# 10. Align APK
"$BT/zipalign" -f -p 4 "$BUILD/unaligned.apk" "$BUILD/aligned.apk"

# 11. Sign APK (custom keystore via KEYSTORE_PATH/KEYSTORE_PASS/KEY_ALIAS, or ephemeral debug keystore in $OUT_DIR)
KS="${KEYSTORE_PATH:-$OUT_DIR/debug.jks}"
KS_ALIAS="${KEY_ALIAS:-switchtomac}"
if [ -n "${KEYSTORE_PATH:-}" ]; then
  if [ ! -f "$KS" ]; then
    echo "ERROR: KEYSTORE_PATH does not exist: $KS" >&2
    exit 1
  fi
  KS_PASS="${KEYSTORE_PASS:?Set KEYSTORE_PASS when using custom KEYSTORE_PATH}"
  K_PASS="${KEY_PASS:-$KS_PASS}"
else
  KS_PASS="${KEYSTORE_PASS:-android}"
  K_PASS="${KEY_PASS:-$KS_PASS}"
  if [ ! -f "$KS" ]; then
    echo "Generating ephemeral local debug keystore at $KS (outside source tree)..."
    keytool -genkeypair -keystore "$KS" -storepass "$KS_PASS" -keypass "$K_PASS" \
      -alias "$KS_ALIAS" -keyalg RSA -keysize 2048 -validity 365 \
      -dname "CN=OPD2515 SwitchToMac Debug,O=Local,C=CN" >/dev/null 2>&1
  fi
fi

"$BT/apksigner" sign --ks "$KS" --ks-pass "pass:$KS_PASS" --key-pass "pass:$K_PASS" \
  --ks-key-alias "$KS_ALIAS" --out "$APK_OUT" "$BUILD/aligned.apk"
"$BT/apksigner" verify "$APK_OUT"

ls -lh "$APK_OUT"
echo "BUILD_APK_SUCCESS: $APK_OUT"
