#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cross-process control, ticket, IOSurfaces and reply. No system registration.
set -euo pipefail
cd "$(dirname "$0")"
bash test-provider.sh
bash test-receipt.sh
tmp="$(mktemp -d)"
cleanup() {
    rm -f "$tmp/opd-ane-cards" "$tmp"/*.png "$tmp/run.log" "$tmp/hwx/model.hwx" "$tmp/hwx/compile-status.plist"
    if [[ -d $tmp/hwx ]]; then rmdir "$tmp/hwx"; fi
    rmdir "$tmp"
}
trap cleanup EXIT
bash compile-hwx.sh "$tmp/hwx" h13s
bash test-metadata.sh "$tmp/hwx/compile-status.plist"
export OPD_ANE_TEST_HWX="$tmp/hwx/model.hwx"
bash build-cards.sh "$tmp"
OPD_ANE_TEST_CARDS=$("$tmp/opd-ane-cards" generate "$tmp")
code=$((OPD_ANE_TEST_CARDS + 4))
export OPD_ANE_TEST_CARDS OPD_ANE_TEST_PNG="$tmp/Preview-4-$code.png"
bash with-sim.sh bash test-xpc.sh 2>&1 | tee "$tmp/run.log"
[[ $(grep -Ec "^OPD_ANE done request=4 model=cr_td .* sim=1 .* card=$code$" "$tmp/run.log") == 2 ]]
for source in hwx xpc; do
    grep -q "^isolated route: binding=$source frame=4 sim=1$" "$tmp/run.log"
done
