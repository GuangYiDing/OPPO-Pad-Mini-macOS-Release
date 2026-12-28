#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build just the native host library and diagnostics and launchd service. Build the DSP ELF separately.
set -euo pipefail
if [[ $# != 1 ]]; then echo "usage: bash build.sh OUT" >&2; exit 2; fi
src="$(cd "$(dirname "$0")" && pwd)"
pkg="$(cd "$src"/../../../board/opd2515/package && pwd)"
mkdir -p "$1"/include/dsp
out="$(cd "$1" && pwd)"
flags=(-std=c++17 -arch arm64 -mmacosx-version-min=13.0 -O2 -Wall -Wextra -Werror -iquote "$pkg")
xcrun --sdk macosx clang++ "${flags[@]}" -dynamiclib "$src/NpuRuntime.cpp" \
    -install_name @rpath/libOPDNativeNPU.dylib -framework IOKit -framework CoreFoundation \
    -Wl,-exported_symbol,'_opd_npu_*' -o "$out/libOPDNativeNPU.dylib"
xcrun --sdk macosx clang++ "${flags[@]}" "$src/opd-npu.cpp" "$src/Stress.cpp" \
    -L"$out" -lOPDNativeNPU -Wl,-rpath,@executable_path -o "$out/opd-npu"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/plan.o"; rmdir "$tmp"' EXIT
xcrun --sdk macosx clang -std=c11 -arch arm64 -mmacosx-version-min=13.0 -O2 -Wall -Wextra -Werror \
    -c "$src/dsp/plan.c" -o "$tmp/plan.o"
xcrun --sdk macosx clang++ "${flags[@]}" "$src/daemon/opd-npud.cpp" "$src/daemon/Hardware.mm" \
    "$tmp/plan.o" -L"$out" -lOPDNativeNPU -framework Foundation -Wl,-rpath,@executable_path -o "$out/opd-npud"
for file in "$out/libOPDNativeNPU.dylib" "$out/opd-npu" "$out/opd-npud"; do
    codesign --force --sign - "$file"
    codesign --verify --strict "$file"
done
cp "$src/opd_npu.h" "$pkg/Opd2515NpuAbi.h" "$out/include/"
cp "$src/dsp/opd_npu_ops.h" "$out/include/dsp/"
cp "$src/daemon/org.opd2515.npud.plist" "$src/install.sh" "$src/uninstall.sh" "$out/"
cp "$src/client/opd_npu_client.h" "$src/client/opd_npu_client.cpp" "$out/include/"
echo "NativeNPU: $out/opd-npu + $out/libOPDNativeNPU.dylib"
