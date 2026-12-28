#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run a host check in its own bootstrap namespace. The deployed npud, driver
# and system ANE endpoints are never opened by this script.
set -euo pipefail
[[ $# -gt 0 ]] || { echo "usage: bash with-sim.sh COMMAND [ARG ...]" >&2; exit 64; }
src="$(cd "$(dirname "$0")" && pwd)"
out="$(mktemp -d)"
pid=
stop() {
    if [[ -n "$pid" ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    rm -f "$out/opd-npud" "$out/libopd_npu_host.dylib" "$out/daemon.log"
    rmdir "$out"
}
trap stop EXIT
bash "$src/../daemon/build-sim.sh" "$out"
export OPD_NPU_SIMULATOR=1 OPD_NPU_SERVICE="org.opd2515.npud.ane.$$.$RANDOM"
OPD_NPU_SIM_BUDGET_MS=29000 "$out/opd-npud" --simulate 2>"$out/daemon.log" &
pid=$!
for i in {1..150}; do
    if grep -q 'opd-npud ready' "$out/daemon.log"; then
        "$@" || { rc=$?; cat "$out/daemon.log" >&2; exit "$rc"; }
        exit 0
    fi
    kill -0 "$pid" 2>/dev/null || break
    sleep .02
done
echo "Isolated npud did not become ready" >&2
cat "$out/daemon.log" >&2
exit 1
