#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
[[ $EUID == 0 ]] || { echo "Run with sudo" >&2; exit 1; }
label=org.opd2515.npud
target=/usr/local/libexec/opd-npu
plist=/Library/LaunchDaemons/$label.plist
backup=/var/db/$label.previous
[[ -d $backup && ! -L $backup ]] || { echo "No installation backup" >&2; exit 1; }
if [[ -f $backup/staged ]]; then
    if launchctl print "system/$label" >/dev/null 2>&1; then launchctl bootout "system/$label"; fi
    if [[ -e $target ]]; then mv "$target" "$backup/removed"; fi
    if [[ -e $plist ]]; then mv "$plist" "$backup/removed.plist"; fi
    mv "$backup/staged" "$backup/unstaged"
fi
if [[ -e $backup/files || -L $backup/files ]]; then mv "$backup/files" "$target"; fi
if [[ -e $backup/job || -L $backup/job ]]; then mv "$backup/job" "$plist"; fi
if [[ -f $backup/loaded ]]; then launchctl bootstrap system "$plist"; fi
archive=$(mktemp -d /var/db/org.opd2515.npud.removed.XXXXXX)
mv "$backup" "$archive/kit"
echo "Restored previous installation; removed kit retained at $archive/kit"
