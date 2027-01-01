#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Invoked once by launchd, as nobody. Only use the project's guarded USB2 mode.
i=0
while [ "$i" -lt 45 ]; do
  i=$((i+1))
  if /usr/sbin/sysctl -n kern.opd2515.boot_guard >/dev/null 2>&1;then
    mode=$(/usr/sbin/sysctl -n kern.opd2515.usb_otg 2>/dev/null)
    case "$mode" in
      1|2) exit 0 ;;
      0)
        if [ "$(/usr/sbin/sysctl -n kern.opd2515.usb_vbus_ma)" = 500 ] &&
           [ "$(/usr/sbin/sysctl -n kern.opd2515.usb_idle_timeout)" = 600 ]; then
          /usr/sbin/sysctl -w kern.opd2515.usb_otg=1 >/dev/null &&
          [ "$(/usr/sbin/sysctl -n kern.opd2515.usb_otg)" = 1 ] && exit 0
        fi ;;
    esac
  fi
  /bin/sleep 1
done
exit 1
