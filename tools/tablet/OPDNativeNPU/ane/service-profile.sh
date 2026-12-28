#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Kernel build IDs are <commit>-clean or <commit>-<local changes>.
ane_build_id_valid() {
    [[ $1 =~ ^[0-9a-f]+-(clean|[0-9a-f]+)$ ]]
}

# bootout can return while launchd still reports the departing service.
wait_unloaded() {
    local i
    for ((i = 0; i < 100; ++i)); do
        loaded "$1" || return 0
        sleep 0.1
    done
    ! loaded "$1"
}

# A bootout interrupted while waiting can still complete after the trap runs.
restore_ane_job() {
    local job=$1 pending=$2
    if [[ $job == "$pending" ]]; then wait_unloaded "$job" || return 1; fi
    if ! loaded "$job"; then launchctl bootstrap system "/System/Library/LaunchDaemons/$job.plist" || return 1; fi
    loaded "$job"
}

# Selection uses live registration, not PID or a string from csrutil.
ane_profile() {
    case "$1:$2" in
        1:1) echo provider ;;
        0:0) echo isolated ;;
        *) echo 'Inconsistent ANE service ownership' >&2; return 1 ;;
    esac
}

check_provider_plists() {
    local root=$1 plist=$2 job prefix path
    [[ $(plutil -extract Label raw "$plist") == org.opd2515.ane-provider &&
       $(plutil -extract ProgramArguments.0 raw "$plist") == /usr/local/libexec/opd-ane/opd-aned &&
       $(plutil -extract ProgramArguments.1 raw "$plist") == --provider &&
       $(plutil -extract ProgramArguments raw "$plist") == 2 &&
       $(plutil -extract MachServices raw "$plist") == org.opd2515.ane-provider &&
       $(/usr/libexec/PlistBuddy -c 'Print :MachServices:org.opd2515.ane-provider' "$plist") == true ]] || return 1
    for job in aned aneuserd; do
        path="$root/com.apple.$job.plist"
        prefix=":LaunchEvents:com.apple.iokit.matching:com.apple.$job.launch"
        [[ $(plutil -extract Label raw "$path") == "com.apple.$job" &&
           $(/usr/libexec/PlistBuddy -c "Print $prefix:IOProviderClass" "$path") == IOResources &&
           $(/usr/libexec/PlistBuddy -c "Print $prefix:IOPropertyMatch:$job" "$path") == true ]] || return 1
    done
}

prepare_slices() {
    local target=$1 label=$2
    mkdir -m 700 "$target/slices"
    plutil -insert EnvironmentVariables -dictionary "$target/$label.plist"
    plutil -insert EnvironmentVariables.OPD_ANE_SLICE_DIR -string "$target/slices" "$target/$label.plist"
}

remove_slices() {
    local target=$1 dir
    # launchd terminates the worker without running C++ plan destructors.
    # All slice files belong to the new, root-only session directory.
    if [[ -d $target/slices ]]; then
        rm -f "$target"/slices/opd-ane.*/sub.espresso.{net,shape} "$target"/slices/opd-ane.*/*.weights
        for dir in "$target"/slices/opd-ane.*; do
            [[ ! -d $dir ]] || rmdir "$dir" || return 1
        done
        rmdir "$target/slices" || return 1
    fi
}
