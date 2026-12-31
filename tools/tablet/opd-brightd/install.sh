#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install or remove the per-Energy-Mode display brightness daemon on the tablet:
#   as root (system-wide): ./install.sh [remove]
#   as user (per-user):    ./install.sh --user [remove]
# Note: remove any prior `--user` install (`./install.sh --user remove`) before switching
# to a system-wide install so `~/Library/LaunchAgents` does not shadow `/Library/LaunchAgents`.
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
    if [ "$(id -u)" = "0" ]; then
        echo "do not run --user as root; omit --user for system-wide install" >&2
        exit 1
    fi
    U=$(id -u)
    BIN_DIR="$HOME/Library/OPDBrightd"
    BIN_PATH="$BIN_DIR/opd-brightd"
    PLIST_DIR="$HOME/Library/LaunchAgents"
    PLIST_PATH="$PLIST_DIR/org.unixnu.opd-brightd.plist"
    LOG_DIR="$HOME/Library/Logs"
    LOG_PATH="$LOG_DIR/opd-brightd.log"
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
    BIN_PATH="$BIN_DIR/opd-brightd"
    PLIST_DIR="/Library/LaunchAgents"
    PLIST_PATH="$PLIST_DIR/org.unixnu.opd-brightd.plist"
fi

bootout_and_wait() {
    svc="gui/$1/org.unixnu.opd-brightd"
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

# Build and validate inside a private 0700 directory before touching any existing running service
# (in system mode, ignore inherited $TMPDIR under `sudo -E` to prevent unprivileged TOCTOU):
if [ "$MODE" = "system" ]; then
    TMP_DIR=$(mktemp -d /private/tmp/opd-brightd.XXXXXX)
else
    TMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/opd-brightd.XXXXXX")
fi
trap 'rm -rf "$TMP_DIR" "$PLIST_PATH.new" "$BIN_PATH.new"' EXIT
trap 'exit 130' INT TERM HUP
chmod 700 "$TMP_DIR"
TMP_BIN="$TMP_DIR/opd-brightd"
mkdir -p "$BIN_DIR" "$PLIST_DIR"
if [ "$MODE" = "system" ]; then
    chmod 755 /usr/local "$BIN_DIR" "$PLIST_DIR"
fi
clang -O2 -Wall -Wextra -Werror -o "$TMP_BIN" opd-brightd.c \
    -framework CoreFoundation -framework CoreGraphics -framework IOKit -framework SystemConfiguration
"$TMP_BIN" --self-test >/dev/null

if [ "$MODE" = "user" ]; then
    mkdir -p "$LOG_DIR"
    cp org.unixnu.opd-brightd.plist "$PLIST_PATH.new"
    plutil -replace ProgramArguments.0 -string "$BIN_PATH" "$PLIST_PATH.new"
    plutil -insert StandardOutPath -string "$LOG_PATH" "$PLIST_PATH.new"
    plutil -insert StandardErrorPath -string "$LOG_PATH" "$PLIST_PATH.new"
    chmod 644 "$PLIST_PATH.new"
    plutil -lint "$PLIST_PATH.new" >/dev/null
    install -m 755 "$TMP_BIN" "$BIN_PATH.new"
else
    install -o root -g wheel -m 644 org.unixnu.opd-brightd.plist "$PLIST_PATH.new"
    plutil -lint "$PLIST_PATH.new" >/dev/null
    install -o root -g wheel -m 755 "$TMP_BIN" "$BIN_PATH.new"
fi

if [ "$U" != "0" ] && launchctl print "gui/$U" >/dev/null 2>&1; then
    bootout_and_wait "$U"
fi
mv -f "$BIN_PATH.new" "$BIN_PATH"
mv -f "$PLIST_PATH.new" "$PLIST_PATH"
if [ "$U" != "0" ] && launchctl print "gui/$U" >/dev/null 2>&1; then
    launchctl enable "gui/$U/org.unixnu.opd-brightd" 2>/dev/null || true
    if ! launchctl bootstrap "gui/$U" "$PLIST_PATH" 2>/dev/null; then
        sleep 0.3
        if ! launchctl print "gui/$U/org.unixnu.opd-brightd" >/dev/null 2>&1; then
            launchctl bootstrap "gui/$U" "$PLIST_PATH"
        fi
    fi
    launchctl kickstart -k "gui/$U/org.unixnu.opd-brightd"
fi
echo "installed ($MODE) for uid=$U"
