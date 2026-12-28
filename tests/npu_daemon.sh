#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Native macOS bootstrap registration requires an unsandboxed user session.
set -euo pipefail
cd "$(dirname "$0")"/..
src=tools/tablet/OPDNativeNPU
tmp=$(mktemp -d)
pid=
stop() {
    if [[ -n "$pid" ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
        pid=
    fi
}
start() {
    OPD_NPU_FAULT="$1" "$tmp/opd-npud" --simulate 2>"$tmp/log" &
    pid=$!
    for i in {1..150}; do
        grep -q 'opd-npud ready' "$tmp/log" && break
        kill -0 "$pid" 2>/dev/null || { cat "$tmp/log"; exit 1; }
        sleep .02
    done
}
trap 'stop; rm -rf "$tmp"' EXIT
# job_test checks the default hardware budget, not the OCR simulator override.
unset OPD_NPU_SIM_BUDGET_MS
export UBSAN_OPTIONS=halt_on_error=1 TSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=abort_on_error=1
for sanitizer in address,undefined thread; do
    echo "Testing $sanitizer"
    SANITIZE="$sanitizer" bash "$src/daemon/build-sim.sh" "$tmp"
    flags=(-std=c++17 -DOPD_NPU_SIMULATOR=1 -I"$src" -iquote board/opd2515/package -fno-exceptions
           -O1 -g -Wall -Wextra -Werror -fno-omit-frame-pointer "-fsanitize=$sanitizer")
    clang++ "${flags[@]}" tests/npu_daemon_test.cpp -o "$tmp/test"
    clang++ "${flags[@]}" "$src/daemon/job_test.cpp" "$src/client/opd_npu_client.cpp" -o "$tmp/job"
    echo 'int opd_npu_stress(); int main() { return opd_npu_stress(); }' >"$tmp/main.cpp"
    clang++ "${flags[@]}" "$tmp/main.cpp" "$src/Stress.cpp" -o "$tmp/stress"
    for phase in cold paused1s; do
        export OPD_NPU_SERVICE="org.opd2515.npud.$phase.$$.$RANDOM"
        start "$phase"
        "$tmp/test" "$phase" || { cat "$tmp/log"; exit 1; }
        stop
        if grep -Ei 'sanitizer|runtime error:' "$tmp/log"; then exit 1; fi
    done
    export OPD_NPU_SERVICE="org.opd2515.npud.transient.$$.$RANDOM"
    start cold
    "$tmp/test" touch
    for i in {1..100}; do
        grep -q 'simulator: module ready' "$tmp/log" && break
        sleep .02
    done
    grep -q 'simulator: module ready' "$tmp/log" || { cat "$tmp/log"; exit 1; }
    echo "PASS one Open without Info or a retained client finishes startup"
    stop
    if grep -Ei 'sanitizer|runtime error:' "$tmp/log"; then exit 1; fi
    export OPD_NPU_SERVICE="org.opd2515.npud.test.$$.$RANDOM"
    start ""
    "$tmp/test" && "$tmp/stress" && "$tmp/job" && kill -0 "$pid" || { cat "$tmp/log"; exit 1; }
    stop
    if grep -Ei 'sanitizer|runtime error:' "$tmp/log"; then exit 1; fi
    export OPD_NPU_SERVICE="org.opd2515.npud.retry.$$.$RANDOM"
    start retry3
    "$tmp/test" 10 || { cat "$tmp/log"; exit 1; }
    stop
    if grep -Ei 'sanitizer|runtime error:' "$tmp/log"; then exit 1; fi
    export OPD_NPU_SERVICE="org.opd2515.npud.timeout.$$.$RANDOM"
    start delay
    "$tmp/test" 8 || { cat "$tmp/log"; exit 1; }
    "$tmp/test" 9 && kill -0 "$pid" || { cat "$tmp/log"; exit 1; }
    stop
    if grep -Ei 'sanitizer|runtime error:' "$tmp/log"; then exit 1; fi
done
