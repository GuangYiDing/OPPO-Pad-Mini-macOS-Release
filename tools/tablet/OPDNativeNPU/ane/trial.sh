#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# A one-shot experiment. No launchd disable overrides or automatic boot jobs.
set -euo pipefail
cd "$(dirname "$0")"
source ./service-profile.sh
fail() { echo "ANE: $*" >&2; exit 1; }
loaded() { launchctl print "system/$1" >/dev/null 2>&1; }
[[ $EUID == 0 ]] || fail "run with sudo on the tablet"
build=$(sysctl -n kern.opd2515.build_info)
[[ " $build " == *" model=OPD2515 "* && " $build " == *" boot=ramdisk "* ]] || fail "expected an OPD2515 RAM boot"
[[ $(sw_vers -buildVersion) == 26C5035r ]] || fail "untested OS build"
ioreg -r -c Opd2515AneBridge -d 1 | grep -q 'class Opd2515AneBridge' || fail "missing --npu --ane RAM driver"
if [[ $(LC_ALL=C csrutil status) != "System Integrity Protection status: disabled." ]]; then
    fail "This system protects the Apple services. Use OPDLiveText.app or the isolated I/O test."
fi
uid=$(stat -f %u /dev/console)
(( uid >= 501 )) || fail "log into the tablet desktop first"
label=org.opd2515.aned
target=/usr/local/libexec/opd-ane
log=/var/log/opd-aned.log
[[ ! -e $target && ! -L $target && ! -L $log ]] || fail "existing trial directory or invalid log"
for dir in /usr/local /usr/local/libexec; do
    [[ ! -L $dir && $(stat -f %u "$dir") == 0 ]] && (( (8#$(stat -f %Lp "$dir") & 0022) == 0 )) ||
        fail "unsafe parent: $dir"
done
loaded "$label" && fail "another bridge is running"
loaded org.opd2515.npud || fail "install OPDNativeNPU first"
for file in opd-aned opd-live-text opd-ane-count; do codesign --verify --strict "$file"; done
plutil -lint "$label.plist"
pending=""
before=()
for job in com.apple.aned com.apple.aneuserd; do
    if loaded "$job"; then
        [[ -f "/System/Library/LaunchDaemons/$job.plist" ]] || fail "missing restore plist: $job"
        before+=("$job")
    fi
done
run_user() { launchctl asuser "$uid" sudo -u "#$uid" -- "$@"; }
run_user "$PWD/opd-ane-count"
restore() {
    local rc=$? job
    trap - EXIT HUP TERM INT
    set +e
    if loaded "$label"; then launchctl bootout "system/$label"; fi
    if ! wait_unloaded "$label"; then
        echo "RESTORE FAILED: $label still registered; reboot the tablet" >&2
        exit 2
    fi
    for job in ${before[@]+"${before[@]}"}; do
        restore_ane_job "$job" "$pending" || { echo "RESTORE FAILED: $job; reboot the tablet" >&2; rc=2; }
    done
    if [[ $rc != 2 ]]; then echo "Original ANE job registrations restored"; fi
    rm -f "$target/$label.plist" "$target/opd-aned"
    rmdir "$target"
    exit "$rc"
}
mkdir -m 755 "$target"
trap restore EXIT
trap 'exit 1' HUP TERM INT
install -o root -g wheel -m 755 opd-aned "$target/"
install -o root -g wheel -m 644 "$label.plist" "$target/"
offset=0
if [[ -f $log ]]; then offset=$(stat -f %z "$log"); fi
report() { tail -c "+$((offset + 1))" "$log"; }
for job in ${before[@]+"${before[@]}"}; do
    pending=$job
    launchctl bootout "system/$job"
    wait_unloaded "$job" || fail "timed out waiting for $job to exit"
    pending=""
done
launchctl bootstrap system "$target/$label.plist"
for ((i = 0; i < 100; ++i)); do
    if [[ -f $log ]] && report | grep 'XPC listeners active bridge=Opd2515AneBridge' >/dev/null; then break; fi
    sleep 0.1
done
if (( i == 100 )); then
    launchctl print "system/$label" | head -20
    [[ ! -f $log ]] || report
    fail "no ANE listener"
fi
# A fresh client must see real OCR responses, not just the numerical probes.
result=0
run_user "$PWD/opd-live-text" "$PWD/fixtures" 3 || result=1
if [[ $result == 0 ]]; then
    echo "MEASURE"
    first=$(run_user "$PWD/opd-ane-count")
    echo "$first"
    workers=$(pgrep -x 'mediaanalysisd|opd-aned|opd-npud' | sort)
    measured=$(stat -f %z "$log")
    run_user "$PWD/opd-live-text" "$PWD/fixtures" 1 || result=1
    last=$(run_user "$PWD/opd-ane-count")
    echo "$last"
fi
report
[[ $result == 0 ]] || fail "VisionKit reference mismatch or timeout"
[[ "$workers" == "$(pgrep -x 'mediaanalysisd|opd-aned|opd-npud' | sort)" ]] || fail "worker restart"
# Require a completed, non-simulated graph and the matching served answer in
# this window. A probe-only run also increments finished but serves the CPU.
tail -c "+$((measured + 1))" "$log" | awk -v first="$first" -v last="$last" '
    function value(line, key, a, n, i) {
        n = split(line, a, " ")
        for (i = 1; i <= n; i++) if (index(a[i], key "=") == 1) return substr(a[i], length(key)+2)
        return ""
    }
    /^OPD_ANE done / && / sim=0 / && / dsp_us=[1-9]/ {
        jobs[value($0, "request"), value($0, "model")] = 1
    }
    /\[opd-aned\] eval / && / model=(cr_td|cj_v3|cr_tr) / && / served=NPU ok=1/ {
        if (jobs[value($0, "request"), value($0, "model")]) served++
    }
    /\[opd-aned\] complete .*error=/ { bad = 1 }
    END {
        delta = value(last, "finished") - value(first, "finished")
        errors = value(last, "errors") - value(first, "errors")
        printf "Live Text: NPU answers=%d completed=%d errors=%d\n", served, delta, errors
        exit !(!bad && !errors && served > 0 && delta >= served)
    }
' || fail "no verified NPU-served OCR result during measurement"
