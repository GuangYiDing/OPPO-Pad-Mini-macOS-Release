#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Install the optional device-scoped Fn+grave -> Esc HID mapping agent.
# Run on the tablet as root:
#   sudo ./install.sh install
#   sudo ./install.sh status
#   sudo ./install.sh remove

set -eu

LABEL="org.unixnu.opd-keyboard-fn-esc"
SCRIPT_NAME="opd-keyboard-fn-esc.sh"
BIN_NAME="opd-keyboard-fn-esc"
PLIST_NAME="${LABEL}.plist"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PLIST_SRC="$SCRIPT_DIR/$PLIST_NAME"
SCRIPT_SRC="$SCRIPT_DIR/$SCRIPT_NAME"

if [ -n "${OPD_KEYBOARD_ESC_TEST_ROOT:-}" ]; then
    ROOT="$OPD_KEYBOARD_ESC_TEST_ROOT"
    TEST_BIN="${OPD_KEYBOARD_ESC_TEST_BIN:-}"
    if [ -n "$TEST_BIN" ]; then
        LAUNCHCTL="$TEST_BIN/launchctl"
        PLUTIL="$TEST_BIN/plutil"
        HIDUTIL="$TEST_BIN/hidutil"
    else
        LAUNCHCTL=launchctl
        PLUTIL=plutil
        HIDUTIL=hidutil
    fi
    [ -x "$LAUNCHCTL" ] || LAUNCHCTL=launchctl
    [ -x "$PLUTIL" ] || PLUTIL=plutil
    [ -x "$HIDUTIL" ] || HIDUTIL=hidutil
    CONSOLE_UID="${OPD_KEYBOARD_ESC_TEST_UID:-501}"
else
    if [ "$(id -u)" != 0 ]; then
        echo "needs root; rerun with sudo" >&2
        exit 1
    fi
    ROOT=""
    LAUNCHCTL=/bin/launchctl
    PLUTIL=/usr/bin/plutil
    HIDUTIL=/usr/bin/hidutil
    CONSOLE_UID=""
fi

PLIST_DIR="$ROOT/Library/LaunchAgents"
LIBEXEC_DIR="$ROOT/usr/local/libexec"
PLIST_DST="$PLIST_DIR/$PLIST_NAME"
BIN_DST="$LIBEXEC_DIR/$BIN_NAME"

console_uid() {
    if [ -n "$CONSOLE_UID" ]; then
        printf '%s\n' "$CONSOLE_UID"
        return
    fi

    uid=$(stat -f %u /dev/console 2>/dev/null || echo 0)
    if [ "$uid" = 0 ]; then
        user=$(defaults read /Library/Preferences/com.apple.loginwindow lastUserName 2>/dev/null || true)
        if [ -n "$user" ]; then
            uid=$(id -u "$user" 2>/dev/null || echo 0)
        fi
    fi
    printf '%s\n' "$uid"
}

bootout() {
    uid="$1"
    "$LAUNCHCTL" bootout "gui/$uid/$LABEL" >/dev/null 2>&1 || true
}

install() {
    uid=$(console_uid)
    if [ -z "$uid" ] || [ "$uid" = 0 ]; then
        echo "could not determine console user UID; login session required" >&2
        exit 1
    fi

    [ -f "$SCRIPT_SRC" ] || { echo "missing $SCRIPT_SRC" >&2; exit 1; }
    [ -f "$PLIST_SRC" ] || { echo "missing $PLIST_SRC" >&2; exit 1; }

    mkdir -p "$PLIST_DIR" "$LIBEXEC_DIR"
    cp "$SCRIPT_SRC" "$BIN_DST"
    chmod 755 "$BIN_DST"
    cp "$PLIST_SRC" "$PLIST_DST"
    chmod 644 "$PLIST_DST"

    "$PLUTIL" -lint "$PLIST_DST" >/dev/null

    bootout "$uid"
    "$LAUNCHCTL" bootstrap "gui/$uid" "$PLIST_DST"
    "$LAUNCHCTL" kickstart -k "gui/$uid/$LABEL" >/dev/null 2>&1 || true

    echo "installed $LABEL for uid $uid"
    echo "binary: $BIN_DST"
    echo "plist:  $PLIST_DST"
}

remove() {
    uid=$(console_uid)
    bootout "$uid"

    if [ -x "$BIN_DST" ]; then
        OPD_KEYBOARD_ESC_HIDUTIL="$HIDUTIL" "$BIN_DST" remove || true
    fi

    rm -f "$PLIST_DST" "$BIN_DST"
    echo "removed $LABEL"
}

status() {
    uid=$(console_uid)
    if [ -n "$uid" ]; then
        "$LAUNCHCTL" print "gui/$uid/$LABEL" 2>/dev/null | sed -n '1,12p' || true
    fi
    if [ -x "$BIN_DST" ]; then
        OPD_KEYBOARD_ESC_HIDUTIL="$HIDUTIL" "$BIN_DST" status || true
    fi
}

case "${1:-install}" in
    install) install ;;
    remove) remove ;;
    status) status ;;
    *)
        echo "usage: $0 [install|remove|status]" >&2
        exit 2
        ;;
esac
