#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Exercise both bindings on the tablet without installing a service or switching libraries.
set -euo pipefail
cd "$(dirname "$0")"
[[ $(sw_vers -buildVersion) == 26C5035r && " $(sysctl -n kern.opd2515.build_info) " == *" model=OPD2515 "* ]] ||
    { echo "Expected OPD2515 on 26C5035r" >&2; exit 1; }
tmp=$(mktemp -d)
cleanup() {
    rm -f "$tmp"/{Preview,Photos}-*.png "$tmp/run.log" "$tmp/h13/model.hwx" "$tmp/h13/compile-status.plist"
    if [[ -d $tmp/h13 ]]; then rmdir "$tmp/h13"; fi
    rmdir "$tmp"
}
trap cleanup EXIT
./compile-hwx "$tmp/h13" h13
base=$(./opd-ane-cards generate "$tmp")
code=$((base + 4))
export OPD_ANE_TEST_HWX="$tmp/h13/model.hwx" OPD_ANE_TEST_CARDS="$base" OPD_ANE_TEST_PNG="$tmp/Preview-4-$code.png"
before=$(./opd-ane-count)
echo "$before"
./xpc-check 2>&1 | tee "$tmp/run.log"
after=$(./opd-ane-count)
echo "$after"
for binding in hwx xpc; do
    grep -qx "isolated route: binding=$binding frame=4 sim=0" "$tmp/run.log"
done
[[ $(grep -Ec "^OPD_ANE done request=[1-4] model=cr_td .* sim=0 backend=[12] dsp_us=[1-9][0-9]* .* card=$code$" "$tmp/run.log") == 8 ]]
printf '%s\n' "$before" "$after" | awk -F '[ =]' '
    $1 != "NPU" || $3 != $7 || $NF != 0 { exit 1 }
    NR == 1 { finished=$3; errors=$5 }
    NR == 2 && ($3-finished != 8 || $5 != errors) { exit 1 }'
echo "Isolated HWX and XPC hardware check PASS: 8 completions, no new errors"
