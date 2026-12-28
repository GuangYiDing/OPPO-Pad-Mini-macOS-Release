#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
src="$(cd "$(dirname "$0")" && pwd)"
out=${1:?usage: build-device-check.sh OUT}
mkdir -p "$out"
xcrun --sdk macosx clang++ -std=c++17 -arch arm64 -mmacosx-version-min=14.0 -Wall -Wextra -Werror -fobjc-arc \
    "$src/DeviceCheck.mm" -framework Foundation -framework IOKit -framework CoreML -o "$out/opd-ane-device-check"
codesign --force --sign - "$out/opd-ane-device-check"
codesign --verify --strict "$out/opd-ane-device-check"
