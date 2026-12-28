#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read the shipped launch event contracts; never start or stop any service.
set -euo pipefail
cd "$(dirname "$0")"
source ./service-profile.sh
[[ $(ane_profile 1 1) == provider && $(ane_profile 0 0) == isolated ]]
for pair in '1 0' '0 1'; do
    if ane_profile $pair 2>/dev/null; then exit 1; fi
done
root=/System/Library/LaunchDaemons
check_provider_plists "$root" org.opd2515.ane-provider.plist
if check_provider_plists "$root" org.opd2515.aned.plist; then exit 1; fi
tmp=$(mktemp -d)
trap 'rm -f "$tmp/com.apple.aned.plist" "$tmp/com.apple.aneuserd.plist"; rmdir "$tmp"' EXIT
cp "$root/com.apple.aned.plist" "$root/com.apple.aneuserd.plist" "$tmp/"
chmod u+w "$tmp/com.apple.aned.plist"
/usr/libexec/PlistBuddy -c 'Set :LaunchEvents:com.apple.iokit.matching:com.apple.aned.launch:IOPropertyMatch:aned false' "$tmp/com.apple.aned.plist"
if check_provider_plists "$tmp" org.opd2515.ane-provider.plist; then exit 1; fi
echo "Provider profile PASS: $(sw_vers -buildVersion) Apple launch contracts, ownership, no overlapping Mach services"
