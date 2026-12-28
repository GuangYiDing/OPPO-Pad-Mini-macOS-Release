#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# OPD2515 isolated development images only. Never evict Apple jobs, write
# launchd overrides, change SIP or open/switch a user's Photos library.
set -euo pipefail
cd "$(dirname "$0")"
source ./service-profile.sh
blocked() { echo "BLOCKED: $*" >&2; exit 2; }
loaded() { launchctl print "system/$1" >/dev/null 2>&1; }
mode=${1:-measure}
[[ $# -le 1 && ( $mode == check || $mode == register || $mode == vision || $mode == measure ) ]] ||
    blocked "usage: native-session.sh [check|register|vision|measure]"
[[ $EUID == 0 ]] || blocked "administrator required on the tablet"
info=$(sysctl -n kern.opd2515.build_info) || blocked "OPD2515 only"
id=$(cat build-id)
ane_build_id_valid "$id" && [[ " $info " == *" model=OPD2515 "* &&
    " $info " == *" boot=ramdisk "* && " $info " == *" build_id=$id "* ]] ||
    blocked "expected OPD2515 RAM build $id"
[[ $(sw_vers -buildVersion) == 26C5035r ]] || blocked "untested OS build"
ioreg -r -c Opd2515AneBridge -d 1 | grep 'class Opd2515AneBridge' >/dev/null || blocked "ANE bridge missing"
target=/usr/local/libexec/opd-ane
log=$target/measurement.log
loaded org.opd2515.npud || blocked "OPDNativeNPU not provisioned"
for job in org.opd2515.aned org.opd2515.ane-provider; do
    loaded "$job" && blocked "another compatibility session is registered"
done
aned=0
aneuserd=0
loaded com.apple.aned && aned=1
loaded com.apple.aneuserd && aneuserd=1
profile=$(ane_profile "$aned" "$aneuserd") || blocked "incomplete registration of Apple ANE jobs"
label=org.opd2515.aned
if [[ $profile == provider ]]; then
    label=org.opd2515.ane-provider
    check_provider_plists /System/Library/LaunchDaemons "$label.plist" || blocked "ANE launch event mismatch"
fi
resource_state() {
    ioreg -r -n IOResources -d 1 -l | awk '
        /<class IOResources,/ { found=1 }
        /"aned" = / { a=$NF }
        /"aneuserd" = / { b=$NF }
        END { if (!found) exit 1; print "aned=" (a ? a : "-") " aneuserd=" (b ? b : "-") }'
}
apple_status() {
    local job
    for job in com.apple.aned com.apple.aneuserd; do
        launchctl print "system/$job" | awk -v job="$job" '
            /^[ \t]*(runs|pid|state|last exit code) = / { print job, $0 }' || return 1
    done
}
if [[ $profile == provider ]]; then
    previous=$(resource_state) || blocked "IOResources unreadable"
    echo "Before registration: $previous"
    apple_status || blocked "Apple job registration changed"
fi
jobfile=/Library/LaunchDaemons/$label.plist
[[ ! -e $jobfile && ! -L $jobfile ]] || blocked "an installation already owns $jobfile"
[[ ! -e $target && ! -L $target ]] || blocked "existing trial directory"
for dir in /usr/local /usr/local/libexec /Library/LaunchDaemons; do
    [[ -d $dir && ! -L $dir && $(stat -f %u "$dir") == 0 ]] && (( (8#$(stat -f %Lp "$dir") & 0022) == 0 )) ||
        blocked "unsafe parent: $dir"
done
for file in opd-aned opd-ane-count opd-ane-cards; do codesign --verify --strict "$file"; done
plutil -lint "$label.plist"
uid=$(stat -f %u /dev/console)
(( uid >= 501 )) || blocked "log into the tablet desktop first"
run_user() { launchctl asuser "$uid" sudo -u "#$uid" -- "$@"; }
ask() {
    local reply
    echo "$1" >&2
    read -r -t 240 reply && [[ $reply == "$2" ]] || blocked "cancelled or timed out"
}
if [[ $mode == check ]]; then
    echo "RAM $id: available profile=$profile label=$label. Activation has not been tested."
    exit 0
fi
if [[ $mode == vision || ( $mode == measure && $profile == provider ) ]]; then
    [[ $profile == provider ]] || blocked "VisionKit needs the original Apple services"
    codesign --verify --strict opd-live-text
fi
run_user "$PWD/opd-ane-count"
if [[ $mode == measure ]]; then
    ask "Confirm an isolated, non-system Photos test library is open and contains no personal photos. Type TEST." TEST
    cards=$(run_user mktemp -d /Users/Shared/OPD-ANE.XXXXXXXX)
    base=$(run_user "$PWD/opd-ane-cards" generate "$cards")
    [[ $base =~ ^[1-9][0-9][0-9][0-9]$ ]] || blocked "invalid card set"
    echo "Synthetic inputs: $cards"
fi
staged=0
restore() {
    local rc=$?
    trap - EXIT HUP TERM INT
    set +e
    if [[ "$jobfile" -ef "$target/$label.plist" ]]; then unlink "$jobfile" || rc=3; fi
    if (( staged )) && launchctl print "system/$label" 2>/dev/null | grep -F "path = $jobfile" >/dev/null; then
        launchctl bootout "system/$label"
        # bootout may return while the exiting provider is still listed.
        # Keep its directory until launchd has finished the removal.
        wait_unloaded "$label"
    fi
    if (( staged )) && loaded "$label"; then
        echo "CLEANUP FAILED: $label still registered; keep $target and reboot the RAM test." >&2
        exit 3
    fi
    rm -f "$target/$label.plist" "$target/opd-aned" "$log"
    rmdir "$target" || rc=3
    if [[ $profile == provider ]]; then
        for ((i=0; i<50; ++i)); do
            [[ $(resource_state) == "$previous" ]] && break
            sleep 0.1
        done
        if (( i == 50 )) || ! apple_status; then
            echo "CLEANUP FAILED: check IOResources and original jobs" >&2
            rc=3
        else
            echo "Original IOResources and Apple registrations verified"
        fi
    fi
    if [[ $mode == measure ]]; then echo "Restore the original Photos library. Keep the test library separate."; fi
    exit "$rc"
}
mkdir -m 755 "$target"
trap restore EXIT
trap 'exit 1' HUP TERM INT
install -o root -g wheel -m 755 opd-aned "$target/"
install -o root -g wheel -m 644 "$label.plist" "$target/"
codesign --verify --strict "$target/opd-aned"
plutil -replace StandardErrorPath -string "$log" "$target/$label.plist"
if [[ $mode == measure ]]; then
    plutil -insert EnvironmentVariables -dictionary "$target/$label.plist"
    plutil -insert EnvironmentVariables.OPD_ANE_TEST_CARDS -string "$base" "$target/$label.plist"
fi
if [[ $profile == provider ]]; then
    check_provider_plists /System/Library/LaunchDaemons "$target/$label.plist" || blocked "staged profile mismatch"
fi
# Register the job from the system domain's LaunchDaemons directory.
# Link without replacing another installation, then remove the temporary
# directory entry immediately: launchd retains the loaded job in memory.
plutil -lint "$target/$label.plist"
ln "$target/$label.plist" "$jobfile"
staged=1
launchctl bootstrap system "$jobfile" || blocked "provider bootstrap failed"
unlink "$jobfile"
for ((i=0; i<100; ++i)); do
    if [[ -f $log ]] && grep -q "XPC listeners active bridge=Opd2515AneBridge .*profile=$profile$" "$log"; then break; fi
    sleep 0.1
done
if (( i == 100 )); then
    [[ ! -f $log ]] || cat "$log"
    blocked "no system ANE listener"
fi
workers() {
    local name pid
    for name in opd-aned opd-npud; do
        pid=$(pgrep -x "$name") || return 1
        [[ $pid =~ ^[0-9]+$ ]] || return 1
        echo "$name=$pid"
    done
}
initial=$(workers) || blocked "expected one instance of each worker"
launchctl print "system/$label" | grep -F "path = $jobfile" || blocked "unexpected job path"
if [[ $profile == provider ]]; then
    [[ $(resource_state) == 'aned=Yes aneuserd=Yes' ]] || blocked "kernel launch resources not published"
    apple_status || blocked "Apple jobs unavailable"
fi
echo "Registered $label on RAM $id; $initial"
# Apple keeps prepared recognition handles between calls. Keep one
# provider alive across cold, warm and UI requests. Never adopt a handle
# from an earlier provider, even for the same PID.
vision_passes() {
    local status=0 offset=0
    if [[ $1 == 1 ]]; then offset=$(stat -f %z "$log"); fi
    run_user "$PWD/opd-ane-count"
    run_user /bin/bash -se -- "$PWD/opd-live-text" "$1" <<'VISION' || status=$?
fixtures=$(mktemp -d /private/tmp/opd-ane-fixtures.XXXXXXXX)
trap 'rm -f "$fixtures/meeting.png" "$fixtures/travel.png"; rmdir "$fixtures"' EXIT
"$1" "$fixtures" generate
"$1" "$fixtures" "$2"
VISION
    run_user "$PWD/opd-ane-count"
    tail -c "+$((offset + 1))" "$log"
    [[ $(workers) == "$initial" ]] || blocked "daemon PID changed"
    if (( status )); then
        echo "VisionKit failed (status=$status, passes=$1)"
        failures=$status
    fi
}
failures=0
if [[ $profile == provider && ( $mode == vision || $mode == measure ) ]]; then
    echo "VisionKit: four passes on two synthetic images; app receipts measured separately"
    vision_passes 4
    if [[ $mode == vision ]]; then exit "$failures"; fi
fi
if [[ $mode == register ]]; then
    # Give the original jobs time to open the device. No OCR or Photos
    # access and no synthesized requests: an idle provider is not inference.
    for ((i=0; i<100; ++i)); do
        grep -q '^\[opd-aned\] iokit ' "$log" && break
        sleep 0.1
    done
    [[ $(workers) == "$initial" ]] || blocked "daemon PID changed"
    grep -E '^\[opd-aned\] ' "$log" | tail -32
    if [[ $profile == provider ]]; then
        apple_status || blocked "Apple jobs unavailable"
        if (( i == 100 )); then echo "No IOKit call observed during registration"; fi
    fi
    exit 0
fi
for app in Preview Photos; do
    if [[ $app == Preview ]]; then
        code=$((base + 4))
        ask "Open Preview-1, 2, 3 individually in Preview. Use Live Text on each. Leave 4 unopened. Type READY." READY
    else
        code=$((base + 8))
        ask "In the isolated Photos library import only Photos-1, 2, 3. Use Live Text on each, then type READY." READY
    fi
    echo "Warm-up receipts for $app:"
    grep -E '^OPD_ANE done |^\[opd-aned\] (iokit|bound|gate|reject|fallback|accepted) ' "$log" | tail -15 || true
    before=$(run_user "$PWD/opd-ane-count")
    offset=$(stat -f %z "$log")
    mark=$(run_user "$PWD/opd-ane-cards" mark)
    echo "$before"
    ask "Now open $app-4-$code.png in $app (import only that file for Photos). Check the displayed number is $code before selecting and copying the middle line. Keep $app in front and type COPY here." COPY
    ok=1
    run_user "$PWD/opd-ane-cards" verify "$app" "$code" "$mark" || ok=0
    after=$(run_user "$PWD/opd-ane-count")
    echo "$after"
    [[ $(workers) == "$initial" ]] || blocked "daemon PID changed"
    if ! tail -c "+$((offset + 1))" "$log" | awk -v trace=1 -v profile="$profile" -v app="$app" -v card="$code" \
        -v first="$before" -v last="$after" -f native-receipt.awk; then
        echo "$app: detector receipt or NPU counter check failed"
        ok=0
    fi
    if (( ok )); then echo "$app: Copy + detector receipt matched"
    else echo "$app: FAIL (native Copy or detector receipt missing)"; failures=1; fi
done
if [[ $profile == provider ]]; then
    echo "VisionKit: fresh client after both apps, same provider"
    vision_passes 1
fi
exit "$failures"
