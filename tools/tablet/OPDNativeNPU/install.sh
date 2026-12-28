#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Tablet only. Save a complete prior installation and its loaded state.
set -euo pipefail
[[ $EUID == 0 ]] || { echo "Run with sudo" >&2; exit 1; }
cd "$(dirname "$0")"
label=org.opd2515.npud
target=/usr/local/libexec/opd-npu
plist=/Library/LaunchDaemons/$label.plist
backup=/var/db/$label.previous
umask 077
[[ ! -e $backup && ! -L $backup ]] || { echo "Uninstall the previous kit first" >&2; exit 1; }
for f in opd-npud opd-npu libOPDNativeNPU.dylib; do codesign --verify --strict "$f"; done
plutil -lint "$label.plist"
for f in dsp/fastrpc_shell_unsigned_3 dsp/libopd_npu_skel.so; do
    [[ -s $f && ! -L $f ]] || { echo "Missing local input: $f" >&2; exit 1; }
done
if launchctl print "system/$label" >/dev/null 2>&1 && [[ ! -f $plist ]]; then
    echo "Cannot restore an already loaded job without its plist" >&2
    exit 1
fi
(umask 022; mkdir -p /usr/local/libexec)
for parent in /usr/local /usr/local/libexec; do
    [[ ! -L $parent && $(stat -f %u "$parent") == 0 ]] &&
        (( (8#$(stat -f %Lp "$parent") & 0022) == 0 )) ||
        { echo "Unsafe launchd parent: $parent" >&2; exit 1; }
done
mkdir -m 700 "$backup"
trap 'echo "Install interrupted. Run sudo bash uninstall.sh to restore." >&2' ERR
mkdir -m 755 "$backup/new"
mkdir -m 700 "$backup/new/dsp"
install -o root -g wheel -m 755 opd-npu opd-npud libOPDNativeNPU.dylib "$backup/new/"
for f in dsp/*; do
    [[ -f $f && ! -L $f ]] || continue
    install -o root -g wheel -m 600 "$f" "$backup/new/dsp/"
done
install -o root -g wheel -m 644 "$label.plist" "$backup/new.plist"
if launchctl print "system/$label" >/dev/null 2>&1; then
    launchctl bootout "system/$label"
    touch "$backup/loaded"
fi
if [[ -e $target || -L $target ]]; then mv "$target" "$backup/files"; fi
if [[ -e $plist || -L $plist ]]; then mv "$plist" "$backup/job"; fi
touch "$backup/staged"
mv "$backup/new" "$target"
mv "$backup/new.plist" "$plist"
launchctl bootstrap system "$plist"
echo "Installed $label (on demand); backup: $backup"
