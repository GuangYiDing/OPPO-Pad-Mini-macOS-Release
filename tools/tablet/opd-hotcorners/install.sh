#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install or remove the rounded-corner hot-corners LaunchAgent on the tablet:
#   as root (system-wide): ./install.sh [remove]
#   as user (per-user):    ./install.sh --user [remove]
set -eu
cd "$(dirname "$0")" || exit 1

usage() {
    echo "usage: $0 [--user] [remove]" >&2
    exit 2
}

MODE="system"
ACTION="install"
for arg in "$@"; do
    case "$arg" in
        --user) MODE="user" ;;
        remove) ACTION="remove" ;;
        *) usage ;;
    esac
done

if [ "$MODE" = "user" ]; then
    U=$(id -u)
    BIN_DIR="$HOME/Library/OPDHotCorners"
    BIN_PATH="$BIN_DIR/opd-hotcorners"
    PLIST_DIR="$HOME/Library/LaunchAgents"
    PLIST_PATH="$PLIST_DIR/org.unixnu.opd-hotcorners.plist"
    LOG_DIR="$HOME/Library/Logs"
    LOG_PATH="$LOG_DIR/opd-hotcorners.log"
else
    if [ "$(id -u)" != "0" ]; then
        echo "run as root, or pass --user for per-user LaunchAgent install" >&2
        exit 1
    fi
    U=$(stat -f %u /dev/console)
    if [ "$U" = "0" ]; then
        LAST_USER=$(defaults read /Library/Preferences/com.apple.loginwindow lastUserName 2>/dev/null || true)
        if [ -n "$LAST_USER" ]; then
            U=$(id -u "$LAST_USER" 2>/dev/null || echo 0)
        fi
    fi
    BIN_DIR="/usr/local/libexec"
    BIN_PATH="$BIN_DIR/opd-hotcorners"
    PLIST_DIR="/Library/LaunchAgents"
    PLIST_PATH="$PLIST_DIR/org.unixnu.opd-hotcorners.plist"
fi

bootout_and_wait() {
    svc="gui/$1/org.unixnu.opd-hotcorners"
    if ! launchctl print "$svc" >/dev/null 2>&1; then
        return 0
    fi
    launchctl bootout "$svc" 2>/dev/null || true
    i=0
    while [ "$i" -lt 20 ]; do
        if ! launchctl print "$svc" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
}

if [ "$ACTION" = "remove" ]; then
    if [ "$MODE" = "system" ]; then
        for uid in $(ps -axo uid= | sort -u); do
            if [ "$uid" != "0" ] && launchctl print "gui/$uid" >/dev/null 2>&1; then
                bootout_and_wait "$uid"
            fi
        done
    elif [ "$U" != "0" ] && launchctl print "gui/$U" >/dev/null 2>&1; then
        bootout_and_wait "$U"
    fi
    rm -f "$PLIST_PATH" "$BIN_PATH"
    echo "removed ($MODE)"
    exit 0
fi

# Build and validate inside a private 0700 temp directory before touching any running service:
OLD_UMASK=$(umask)
umask 077
if [ "$MODE" = "system" ]; then
    TMP_DIR=$(mktemp -d /private/tmp/opd-hotcorners.XXXXXX)
else
    TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/opd-hotcorners.XXXXXX")
fi
umask "$OLD_UMASK"
TMP_BIN="$TMP_DIR/opd-hotcorners"
mkdir -p "$BIN_DIR" "$PLIST_DIR"
if [ "$MODE" = "system" ]; then
    chmod 755 "$BIN_DIR" "$PLIST_DIR"
fi
cleanup() {
    rm -rf "$TMP_DIR"
    rm -f "$PLIST_PATH.new" "$BIN_PATH.new"
}
trap 'cleanup' EXIT
trap 'exit 130' INT TERM HUP
clang -O2 -Wall -Wextra -Werror -fobjc-arc -o "$TMP_BIN" opd-hotcorners.m \
    -framework Cocoa -framework ApplicationServices -framework IOKit

if [ "$MODE" = "user" ]; then
    mkdir -p "$LOG_DIR"
    cp org.unixnu.opd-hotcorners.plist "$PLIST_PATH.new"
    plutil -remove ProgramArguments "$PLIST_PATH.new"
    plutil -insert ProgramArguments -json '[]' "$PLIST_PATH.new"
    plutil -insert ProgramArguments.0 -string "$BIN_PATH" "$PLIST_PATH.new"
    plutil -insert StandardOutPath -string "$LOG_PATH" "$PLIST_PATH.new"
    plutil -insert StandardErrorPath -string "$LOG_PATH" "$PLIST_PATH.new"
    chmod 644 "$PLIST_PATH.new"
    plutil -lint "$PLIST_PATH.new" >/dev/null
    install -m 755 "$TMP_BIN" "$BIN_PATH.new"
else
    install -o root -g wheel -m 644 org.unixnu.opd-hotcorners.plist "$PLIST_PATH.new"
    plutil -lint "$PLIST_PATH.new" >/dev/null
    install -o root -g wheel -m 755 "$TMP_BIN" "$BIN_PATH.new"
fi

if [ "$U" != "0" ] && launchctl print "gui/$U" >/dev/null 2>&1; then
    bootout_and_wait "$U"
fi
mv -f "$BIN_PATH.new" "$BIN_PATH"
mv -f "$PLIST_PATH.new" "$PLIST_PATH"
if [ "$U" != "0" ] && launchctl print "gui/$U" >/dev/null 2>&1; then
    launchctl enable "gui/$U/org.unixnu.opd-hotcorners" 2>/dev/null || true
    if ! launchctl bootstrap "gui/$U" "$PLIST_PATH" 2>/dev/null; then
        sleep 0.3
        if ! launchctl print "gui/$U/org.unixnu.opd-hotcorners" >/dev/null 2>&1; then
            launchctl bootstrap "gui/$U" "$PLIST_PATH"
        fi
    fi
    launchctl kickstart -k "gui/$U/org.unixnu.opd-hotcorners"
fi
echo "installed ($MODE) for uid=$U"
