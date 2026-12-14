#!/bin/sh
# Lists USB devices + which controller (port) they are on. Read-only. Writes usb_ports.txt.
# (never reads usbc0/usb_host or usb_device: that switches the port and hangs)
D=$(cd "$(dirname "$0")" && pwd)
exec >>"$D/usb_ports.txt" 2>&1
echo "== usb ports $(date)"
echo "otg_role: $(cat /sys/devices/platform/soc/usbc0/otg_role 2>/dev/null | tr -d '\000')"
echo "charger online: $(cat /sys/class/power_supply/axp2202-usb/online 2>/dev/null)"
echo "vbus: $(cat /sys/class/regulator/regulator.20/state 2>/dev/null)"
for d in /sys/bus/usb/devices/*; do
  [ -e "$d/idVendor" ] || continue
  ctl=$(readlink -f $d | grep -o '[0-9a-f]*\.[eo]hci[0-9]-controller' | head -1)
  echo "$(basename $d) $(cat $d/idVendor):$(cat $d/idProduct) speed=$(cat $d/speed) on=$ctl '$(cat $d/manufacturer 2>/dev/null)' '$(cat $d/product 2>/dev/null)'"
done
dmesg 2>/dev/null | grep -i -E 'new .*usb device|usb-storage|otg|vbus|role' | tail -12
echo
sync
exit 0
