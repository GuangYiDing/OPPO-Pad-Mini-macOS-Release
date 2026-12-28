# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read only the daemon log slice bounded by the two real npud snapshots.
function field(line, key, parts, n, i) {
    n = split(line, parts, " ")
    for (i = 1; i <= n; ++i)
        if (index(parts[i], key "=") == 1) return substr(parts[i], length(key) + 2)
    return ""
}
function snapshot(line,    started,finished,errors) {
    started = field(line, "started")
    finished = field(line, "finished")
    errors = field(line, "errors")
    return line ~ /^NPU / && field(line,"sim") == "0" && started ~ /^[0-9]+$/ &&
        finished ~ /^[0-9]+$/ && started == finished && errors ~ /^[0-9]+$/
}
BEGIN {
    trial = (app == "VisionKit" && profile == "isolated")
    if (!snapshot(first) || !snapshot(last) || field(first,"errors") != field(last,"errors") ||
        field(first,"module") !~ /^0x[1-9a-f][0-9a-f]*$/ || field(first,"module") != field(last,"module") ||
        (!trial && (card !~ /^[1-9][0-9][0-9][0-9]$/ || (app != "Preview" && app != "Photos")))) bad = 1
    delta = field(last,"finished") - field(first,"finished")
}
trace && /^(OPD_ANE |\[opd-aned\] )/ { print }
/^\[opd-aned\] (complete .*error=|dequeue error=|XPC listeners active |fail |mismatch )/ { bad = 1 }
{
    ticket = field($0, "request")
    model = field($0, "model")
    if (ticket !~ /^[1-9][0-9]*$/ || (trial ? model !~ /^(cr_td|cj_v3|cr_tr)$/ : model != "cr_td")) next
    id = "t" ticket ":" model
}
/^OPD_ANE done / {
    if (seen[id]++) bad = 1
    if ((trial || field($0,"card") == card) && field($0,"sim") == "0" &&
        (field($0,"backend") ~ /^[12]$/ || (trial && field($0,"backend") == "3")) && field($0,"dsp_us") ~ /^[1-9][0-9]*$/) stage[id] = 1
}
/^\[opd-aned\] eval / && stage[id] == 1 {
    stage[id] = (field($0,"served") == "NPU" && field($0,"ok") == "1") ? 2 : -1
}
/^\[opd-aned\] accepted / && stage[id] == 2 {
    pid = field($0,"pid")
    binding = field($0, "binding")
    if (field($0,"source") == "system" && field($0,"served") == "NPU" && pid ~ /^[1-9][0-9]*$/ &&
        ((profile == "provider" && binding == "hwx") || (profile == "isolated" && binding == "xpc"))) {
        printf "Detector receipt: app=%s card=%s request=%s peer=%s binding=%s\n", app, card, ticket, pid, binding
        served++
    }
    stage[id] = -1
}
END {
    printf "%s card=%s hardware_answers=%d completed=%d\n", app, card, served, delta
    exit (bad || !served || delta < served)
}
