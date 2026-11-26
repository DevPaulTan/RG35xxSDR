#!/bin/sh
# Reads what the system knows about USB-C (OTG) power. Read-only, changes nothing.
cd "$(dirname "$0")"
OUT=otg_power_probe.log
{
echo "== otg power probe $(date)"
echo "== power_supply"
for d in /sys/class/power_supply/*; do
  echo "-- $d"
  for f in type online present status voltage_now voltage_max voltage_min current_now current_max input_current_limit usb_type constant_charge_voltage health; do
    [ -r "$d/$f" ] && echo "$f = $(timeout 2 cat "$d/$f" 2>/dev/null)"
  done
done
echo "== regulators"
for r in /sys/class/regulator/regulator.*; do
  n=$(cat "$r/name" 2>/dev/null)
  case "$n" in *vbus*|*VBUS*|*usb*|*USB*|*boost*|*otg*|*drivevbus*|*5v*|*5V*)
    echo "-- $r name=$n state=$(cat $r/state 2>/dev/null) microvolts=$(cat $r/microvolts 2>/dev/null) max_uA=$(cat $r/max_microamps 2>/dev/null) users=$(cat $r/num_users 2>/dev/null)";;
  esac
done
echo "== all regulator names"
for r in /sys/class/regulator/regulator.*; do echo "$(basename $r) $(cat $r/name 2>/dev/null) $(cat $r/microvolts 2>/dev/null)"; done
echo "== usb role / otg"
for f in /sys/devices/platform/soc/usbc0/otg_role /sys/devices/platform/soc/*usbc*/usb_host /sys/class/typec/*/*role* /sys/class/usb_role/*/role; do
  [ -r "$f" ] && echo "$f = $(timeout 2 cat $f 2>/dev/null)"
done
echo "== axp sysfs (vbus/boost)"
timeout 5 find /sys/devices/platform -maxdepth 6 -iname '*axp*' 2>/dev/null | head -20
for f in $(timeout 5 find /sys/devices/platform -maxdepth 8 \( -iname '*vbus*' -o -iname '*boost*' -o -iname '*otg*' \) 2>/dev/null | head -40); do
  [ -f "$f" ] && echo "$f = $(timeout 2 cat $f 2>/dev/null | head -c 200)" || echo "$f/"
done
echo "== usb devices now (bMaxPower)"
for d in /sys/bus/usb/devices/*; do
  [ -r "$d/idVendor" ] && echo "$(basename $d) $(cat $d/idVendor):$(cat $d/idProduct) $(cat $d/product 2>/dev/null) maxpower=$(cat $d/bMaxPower 2>/dev/null) speed=$(cat $d/speed 2>/dev/null)"
done
echo "== dmesg power/vbus/otg"
timeout 5 dmesg 2>/dev/null | grep -iE 'vbus|otg|boost|axp|over.?current|usbc' | tail -40
echo "== done"
} > "$OUT" 2>&1
sync
