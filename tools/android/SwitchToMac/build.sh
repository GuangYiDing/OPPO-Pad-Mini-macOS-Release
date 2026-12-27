#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

SDK_ROOT="$HOME/.local/share/android-sdk"
BT="$SDK_ROOT/build-tools/35.0.0"
PLATFORM="$SDK_ROOT/platforms/android-35/android.jar"
PROJ="$(cd "$(dirname "$0")" && pwd)"
BUILD="$PROJ/build"

rm -rf "$BUILD" && mkdir -p "$BUILD/gen" "$BUILD/obj" "$BUILD/res-flat" "$BUILD/dex"

# 1. Compile resources with aapt2
"$BT/aapt2" compile --dir "$PROJ/res" -o "$BUILD/res-flat/res.zip"

# 2. Link resources & generate R.java + base APK
"$BT/aapt2" link \
  -I "$PLATFORM" \
  --manifest "$PROJ/AndroidManifest.xml" \
  -o "$BUILD/unaligned.apk" \
  --java "$BUILD/gen" \
  "$BUILD/res-flat/res.zip"

# 3. Compile Java sources (Java 11 bytecode for d8)
javac --release 11 -cp "$PLATFORM" -d "$BUILD/obj" \
  "$PROJ/src/com/opd2515/switchtomac/EfispStore.java" \
  "$PROJ/src/com/opd2515/switchtomac/MainActivity.java" \
  "$BUILD/gen/com/opd2515/switchtomac/R.java"

# 4. Dex with d8
"$BT/d8" --lib "$PLATFORM" --min-api 29 --output "$BUILD/dex" \
  $(find "$BUILD/obj" -name '*.class')

# 5. Add classes.dex to APK
(cd "$BUILD/dex" && zip -q "$BUILD/unaligned.apk" classes.dex)

# 6. Align APK
"$BT/zipalign" -f -p 4 "$BUILD/unaligned.apk" "$BUILD/aligned.apk"

# 7. Sign APK (generate persistent local keystore if missing)
KS="$PROJ/switchtomac.jks"
if [ ! -f "$KS" ]; then
  keytool -genkeypair -v -keystore "$KS" -storepass opd2515pass -keypass opd2515pass \
    -alias switchtomac -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=OPD2515 SwitchToMac,O=Local,C=CN" >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:opd2515pass --key-pass pass:opd2515pass \
  --ks-key-alias switchtomac --out "$PROJ/SwitchToMac.apk" "$BUILD/aligned.apk"
"$BT/apksigner" verify "$PROJ/SwitchToMac.apk"

ls -lh "$PROJ/SwitchToMac.apk"
echo "BUILD_APK_SUCCESS: $PROJ/SwitchToMac.apk"
