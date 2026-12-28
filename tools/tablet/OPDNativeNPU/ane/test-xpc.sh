#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# No named services: the child only gets the parent process's anonymous listener.
set -euo pipefail
cd "$(dirname "$0")"
tmp="$(mktemp -d)"
trap 'rm -f "$tmp/xpc-check"; rmdir "$tmp"' EXIT
bash build-xpc-check.sh "$tmp"
"$tmp/xpc-check"
