#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Apply device-scoped HID usage remaps for compact keyboards whose Fn layer
# emits a consumer key instead of Esc. The mapping is written to the HID event
# system for the matched VID/PID; this script is intended to run from a
# LaunchAgent at login and periodically after Bluetooth reconnects.

set -u

PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH

LABEL="org.unixnu.opd-keyboard-fn-esc"
HIDUTIL="${OPD_KEYBOARD_ESC_HIDUTIL:-/usr/bin/hidutil}"

# name|vendor_id|product_id|source_page|source_usage|destination_page|destination_usage
# COOSTART-OP8.8 (Hailuck): Fn+` is firmware-translated to Consumer AC Home.
DEVICES="
COOSTART-OP8.8|0x21ce|0xb907|0x0c|0x223|0x07|0x29
"

usage() {
    cat <<EOF
Usage: $(basename "$0") [apply|remove|status]

  apply   Apply all known mappings for devices currently present (default)
  remove  Clear mappings for known devices currently present
  status  Print whether each device is present and mapped
EOF
}

device_present() {
    vid="$1"
    pid="$2"
    [ -x "$HIDUTIL" ] || [ -f "$HIDUTIL" ] || return 1
    "$HIDUTIL" list 2>/dev/null | awk -v vid="$vid" -v pid="$pid" '
        tolower($1) == tolower(vid) && tolower($2) == tolower(pid) { found = 1 }
        END { exit found ? 0 : 1 }
    '
}

mapping_values() {
    vid="$1"
    pid="$2"
    src_page="$3"
    src_usage="$4"
    dst_page="$5"
    dst_usage="$6"

    vid_dec=$((vid))
    pid_dec=$((pid))
    src_dec=$(( (src_page << 32) | src_usage ))
    dst_dec=$(( (dst_page << 32) | dst_usage ))

    match_json="{\"VendorID\":${vid_dec},\"ProductID\":${pid_dec}}"
    map_json="{\"UserKeyMapping\":[{\"HIDKeyboardModifierMappingSrc\":${src_dec},\"HIDKeyboardModifierMappingDst\":${dst_dec}}]}"
}

is_valid_int() {
    case "$1" in
        ''|0x|0X) return 1 ;;
        0x*[!0-9a-fA-F]*|0X*[!0-9a-fA-F]*) return 1 ;;
        0x*|0X*) return 0 ;;
        *[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

extract_mapping_pairs() {
    output="$1"
    printf '%s\n' "$output" | awk '
        function emit_pair() {
            if (src != "" && dst != "") print src " " dst
            src = ""
            dst = ""
        }
        /\{/ { emit_pair() }
        index($0, "HIDKeyboardModifierMappingSrc") > 0 {
            value = $0
            sub(/^.*=[[:space:]]*/, "", value)
            sub(/;.*$/, "", value)
            gsub(/[[:space:]]/, "", value)
            src = value
        }
        index($0, "HIDKeyboardModifierMappingDst") > 0 {
            value = $0
            sub(/^.*=[[:space:]]*/, "", value)
            sub(/;.*$/, "", value)
            gsub(/[[:space:]]/, "", value)
            dst = value
        }
        /\}/ { emit_pair() }
        END { emit_pair() }
    '
}

mapping_applied() {
    match_json="$1"
    src_dec="$2"
    dst_dec="$3"

    output="$("$HIDUTIL" property --matching "$match_json" --get UserKeyMapping 2>/dev/null || true)"
    matched=1
    while IFS=' ' read -r src_value dst_value; do
        is_valid_int "$src_value" || continue
        is_valid_int "$dst_value" || continue
        if [ "$((src_value))" -eq "$src_dec" ] && [ "$((dst_value))" -eq "$dst_dec" ]; then
            matched=0
            break
        fi
    done <<EOF
$(extract_mapping_pairs "$output")
EOF
    return "$matched"
}

apply_device() {
    name="$1"
    vid="$2"
    pid="$3"
    src_page="$4"
    src_usage="$5"
    dst_page="$6"
    dst_usage="$7"

    device_present "$vid" "$pid" || return 0

    mapping_values "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage"
    if mapping_applied "$match_json" "$src_dec" "$dst_dec"; then
        return 0
    fi

    if "$HIDUTIL" property --matching "$match_json" --set "$map_json" >/dev/null 2>&1; then
        echo "$(date '+%Y-%m-%d %H:%M:%S') applied $name: 0x${src_page#0x}/0x${src_usage#0x} -> 0x${dst_page#0x}/0x${dst_usage#0x}"
    else
        echo "$(date '+%Y-%m-%d %H:%M:%S') failed to apply mapping for $name" >&2
        return 1
    fi
}

remove_device() {
    name="$1"
    vid="$2"
    pid="$3"
    src_page="$4"
    src_usage="$5"
    dst_page="$6"
    dst_usage="$7"

    device_present "$vid" "$pid" || return 0

    mapping_values "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage"
    clear_json='{"UserKeyMapping":[]}'
    if "$HIDUTIL" property --matching "$match_json" --set "$clear_json" >/dev/null 2>&1; then
        echo "$(date '+%Y-%m-%d %H:%M:%S') removed mapping for $name"
    else
        echo "$(date '+%Y-%m-%d %H:%M:%S') failed to remove mapping for $name" >&2
        return 1
    fi
}

status_device() {
    name="$1"
    vid="$2"
    pid="$3"
    src_page="$4"
    src_usage="$5"
    dst_page="$6"
    dst_usage="$7"

    if ! device_present "$vid" "$pid"; then
        printf '%s: absent\n' "$name"
        return 0
    fi

    mapping_values "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage"
    if mapping_applied "$match_json" "$src_dec" "$dst_dec"; then
        printf '%s: present, mapped\n' "$name"
    else
        printf '%s: present, not mapped\n' "$name"
    fi
}

run_all() {
    action="$1"
    failed=0
    while IFS='|' read -r name vid pid src_page src_usage dst_page dst_usage; do
        [ -n "${name:-}" ] || continue
        case "$action" in
            apply)
                apply_device "$name" "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage" || failed=1
                ;;
            remove)
                remove_device "$name" "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage" || failed=1
                ;;
            status)
                status_device "$name" "$vid" "$pid" "$src_page" "$src_usage" "$dst_page" "$dst_usage" || failed=1
                ;;
        esac
    done <<EOF
$DEVICES
EOF
    return "$failed"
}

case "${1:-apply}" in
    apply) run_all apply ;;
    remove) run_all remove ;;
    status) run_all status ;;
    -h|--help|help) usage ;;
    *)
        usage >&2
        exit 2
        ;;
esac
