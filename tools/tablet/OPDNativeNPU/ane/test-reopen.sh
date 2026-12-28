#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run on the tablet in an exclusive desktop test session. Three separate
# processes retire more than one 61 MiB DSP arena; looping in one won't.
set -euo pipefail
cd "${1:?usage: bash test-reopen.sh KIT}"
log=$(mktemp)
trap 'rm -f "$log"' EXIT
for run in 1 2 3; do
    echo "run=$run"
    ./opd-region-check fixtures 1 2>&1 | tee "$log"
    [[ $(grep -c '^OPD_ANE done .*model=cr_td .*sim=0 ' "$log") == 2 ]]
    [[ $(grep -c '^MATCH meeting trial=1 ' "$log") == 1 ]]
    [[ $(grep -c '^MATCH travel trial=1 ' "$log") == 1 ]]
    ./opd-ane-count
done
