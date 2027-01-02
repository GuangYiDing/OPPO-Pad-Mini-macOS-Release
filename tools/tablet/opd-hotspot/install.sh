#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# install.sh install <path of the built opd-hotspot> | remove | status      run on the tablet as root
# opd-hotspot is the hotspot of the control centre. After "install" it is off, with a name and a passphrase of its own making. "remove": hotspot off,
# program and settings (name, passphrase) gone. The driver needs kern.opd2515.hotspot; without it the switch says that the system is too old.
L=org.unixnu.opd-hotspot; P=/Library/LaunchDaemons/$L.plist; B=/usr/local/libexec/opd-hotspot; D=/var/db/opd-hotspot; S=/var/run/$L.sock
[ "$(id -u)" = 0 ] || { echo "needs root"; exit 1; }
end() {   # it takes the hotspot down first; launchctl does not always wait for that
    launchctl bootout system/$L 2> /dev/null
    n=0; while launchctl print system/$L > /dev/null 2>&1; do n=$((n + 1)); [ $n -le 25 ] || { echo "it does not end"; exit 1; }; sleep 1; done
}
case "$1" in
install)
    [ -x "$2" ] || { echo "no program at $2"; exit 1; }
    end
    mkdir -p /usr/local/libexec && install -m 755 -o root -g wheel "$2" $B || exit 1
    install -m 644 -o root -g wheel "$(dirname "$0")/$L.plist" $P && plutil -lint $P || exit 1
    launchctl enable system/$L; launchctl bootstrap system $P && sleep 1 && $B status;;
remove)
    end
    need_fallback=0
    if [ -x "$B" ]; then
        "$B" cleanup-pf
        rc=$?
        if [ "$rc" = 2 ]; then
            need_fallback=1
        elif [ "$rc" != 0 ]; then
            echo "WARNING: PF anchor/token cleanup failed; keeping $B and $D/pf-token for recovery" >&2
            exit 1
        fi
    else
        need_fallback=1
    fi
    if [ "$need_fallback" = 1 ]; then
        pf_ok=1
        if ! /sbin/pfctl -a com.apple/org.unixnu.opd-hotspot -f /dev/null; then
            echo "WARNING: failed to flush PF anchor com.apple/org.unixnu.opd-hotspot; keeping $D for recovery" >&2
            pf_ok=0
        fi
        if [ -e "$D/pf-token" ] || [ -L "$D/pf-token" ]; then
            boot_now=$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null || true)
            raw_line=""; extra_line=""; tok_ok=0
            cr=$(printf '\r')
            tok_meta=$(stat -f '%u %Lp %z' "$D/pf-token" 2>/dev/null || true)
            tok_sz=${tok_meta##* }
            if [ ! -L "$D/pf-token" ] && [ -f "$D/pf-token" ] && [ -r "$D/pf-token" ] \
               && printf '%s\n' "$tok_meta" | grep -Eq '^0 [4-7]00 [0-9]+$' \
               && [ "$tok_sz" -ge 38 ] && [ "$tok_sz" -le 70 ] \
               && [ "$(LC_ALL=C tr -d '\0' < "$D/pf-token" | wc -c | tr -d ' ')" = "$tok_sz" ]; then
                {
                    has_nl=0
                    if IFS= read -r raw_line; then has_nl=1; fi
                    if [ "$has_nl" = 1 ]; then
                        raw_line=${raw_line%"$cr"}
                    fi
                    if [ -n "$raw_line" ] && ! IFS= read -r extra_line && [ -z "$extra_line" ]; then
                        tok_ok=1
                    fi
                } < "$D/pf-token" || true
            fi
            if [ "$tok_ok" != 1 ] || ! printf '%s\n' "$boot_now" | grep -Eq '^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$' || ! printf '%s\n' "$raw_line" | grep -Eq '^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12} [0-9]{1,31}$'; then
                echo "WARNING: cannot verify boot UUID or $D/pf-token; keeping $D/pf-token for recovery" >&2
                pf_ok=0
            else
                tok_boot=${raw_line%% *}
                tok_val=${raw_line#* }
                if [ "$tok_boot" != "00000000-0000-0000-0000-000000000000" ] && [ "$tok_boot" = "$boot_now" ]; then
                    if /sbin/pfctl -X "$tok_val" >/dev/null 2>&1; then
                        if ! rm -f "$D/pf-token"; then
                            (umask 077 && printf '00000000-0000-0000-0000-000000000000 0\n' > "$D/pf-token.new" && mv -f "$D/pf-token.new" "$D/pf-token") 2>/dev/null || rm -f "$D/pf-token.new" 2>/dev/null || true
                            echo "WARNING: failed to remove $D/pf-token after release; keeping $D for recovery" >&2
                            pf_ok=0
                        fi
                    else
                        echo "WARNING: failed to release PF token; keeping $D/pf-token for recovery" >&2
                        pf_ok=0
                    fi
                fi
            fi
        fi
        [ "$pf_ok" = 1 ] || exit 1
    fi
    if ! rm -f $P $B $S || ! rm -rf $D; then
        echo "WARNING: failed to remove all hotspot files" >&2
        exit 1
    fi
    echo "removed";;
status) $B status; launchctl print system/$L 2> /dev/null | grep -E 'state =|pid =' | head -2; tail -12 /var/log/opd-hotspot.log 2> /dev/null;;
*) sed -n 3,5p "$0"; exit 2;;
esac
