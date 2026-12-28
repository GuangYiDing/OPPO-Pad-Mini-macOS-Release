#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Constructed records exercise rejection only; no device result is produced.
set -euo pipefail
cd "$(dirname "$0")"
first='NPU finished=3 errors=0 started=3 hmx=1 module=0x1001d sim=0'
last='NPU finished=4 errors=0 started=4 hmx=1 module=0x1001d sim=0'
job='OPD_ANE done request=42 model=cr_td proc=0 graph=2 sim=0 backend=1 dsp_us=291180 total_us=296248 card=6374'
answer='[opd-aned] eval request=42 model=cr_td proc=0 width=0 served=NPU ok=1'
ack='[opd-aned] accepted request=42 pid=318 model=cr_td served=NPU source=system binding=hwx'
test_log() {
    printf '%s\n' "$@" | awk -v profile="${profile:-provider}" -v app=Preview -v card=6374 -v first="$first" -v last="$last" -f native-receipt.awk >/dev/null
}
reject() { if test_log "$@"; then echo "unexpected acceptance: $*" >&2; exit 1; fi; }
test_log "$job" "$answer" "$ack"
reject "$job" "$answer"
reject "$job" "$answer" "${ack/hwx/xpc}"
reject "$job" "$answer" "${ack/ binding=hwx/}"
profile=isolated test_log "$job" "$answer" "${ack/hwx/xpc}"
profile=isolated reject "$job" "$answer" "$ack"
reject "$job" "${answer/NPU/CPU}" "$ack"
reject "${job/sim=0/sim=1}" "$answer" "$ack"
reject "${job/backend=1/backend=0}" "$answer" "$ack"
reject "${job/6374/6378}" "$answer" "$ack"
reject "$job" "$answer" "${ack/system/selftest}"
reject "$job" "$answer" "${ack/42/41}"
reject "$job" "$answer" "${ack/cr_td/cr_tr}"
reject "$job" "$ack" "$answer"
reject "$job" "$answer" "$ack" '[opd-aned] complete request=42 error=1'
last="${last/errors=0/errors=1}" reject "$job" "$answer" "$ack"
last="${last/started=4/started=5}" reject "$job" "$answer" "$ack"
last="$first" reject "$job" "$answer" "$ack"
first="" reject "$job" "$answer" "$ack"
trial() {
    printf '%s\n' "$@" | awk -v profile=isolated -v app=VisionKit -v first="$first" -v last="$last" -f native-receipt.awk >/dev/null
}
if trial "$job" "$answer"; then echo "trial accepted a missing callback" >&2; exit 1; fi
trial "$job" "$answer" "${ack/hwx/xpc}"
echo "Native receipt parser: PASS (constructed controls)"
