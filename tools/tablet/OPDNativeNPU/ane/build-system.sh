#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pair the system-only userspace kit with the already built RAM image.
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
image=${1:?usage: build-system.sh PATH/TO/opd2515-ane.img}
[[ -s "$image" && -s "$image.meta.json" ]] || { echo "Need RAM image and metadata" >&2; exit 1; }
out="$(cd "$(dirname "$image")" && pwd)/kit"
mkdir -p "$out"
source "$src/service-profile.sh"
id=$(plutil -extract build_id raw "$image.meta.json")
ane_build_id_valid "$id" && [[ $(plutil -extract expected_boot raw "$image.meta.json") == ramdisk ]] ||
    { echo "Expected an OPD2515 RAM build ID" >&2; exit 1; }
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
for part in aned count io-check cards device-check; do bash "$src/build-$part.sh" "$out"; done
bash "$src/build-live-text.sh" "$out" --probe-only
plutil -lint "$src/org.opd2515.ane-provider.plist"
cp "$src/service-profile.sh" "$src/org.opd2515.ane-provider.plist" "$src/native-session.sh" "$src/native-receipt.awk" "$src/README.md" "$out/"
printf '%s\n' "$id" > "$out/build-id"
echo "OPD system ANE kit: $out (RAM $id)"
