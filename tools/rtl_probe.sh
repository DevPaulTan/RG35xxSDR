#!/bin/sh
# RTL-SDR readiness probe for RG35XX Plus / H. Read-only: changes nothing.
# Run from Files+FTP (X -> Run script). Writes rtl_probe.txt next to itself.
D=$(cd "$(dirname "$0")" && pwd)
OUT="$D/rtl_probe.txt"
T="timeout 5"
exec >"$OUT" 2>&1

sec() { sync; echo; echo "== $1"; }

echo "== rtl probe $(date)"
sec "system"
uname -a
cat /etc/os-release 2>/dev/null | head -3
$T cat /sys/firmware/devicetree/base/model 2>/dev/null; echo
echo "nproc: $(nproc)"
grep -m1 -i 'model name\|Processor\|CPU part' /proc/cpuinfo
grep -i -m1 Features /proc/cpuinfo
free -m
for c in /sys/devices/system/cpu/cpu0/cpufreq; do
  echo "governor: $(cat $c/scaling_governor 2>/dev/null)"
  echo "cur: $(cat $c/scaling_cur_freq 2>/dev/null) min: $(cat $c/scaling_min_freq 2>/dev/null) max: $(cat $c/scaling_max_freq 2>/dev/null)"
  echo "avail: $(cat $c/scaling_available_frequencies 2>/dev/null)"
done

sec "thermal"
for z in /sys/class/thermal/thermal_zone*; do echo "$(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)"; done

sec "usb controllers / otg"
# NOTE: never read usbc*/usb_host or usb_device - on sunxi that SWITCHES the role and hangs.
for f in /sys/devices/platform/soc/usbc*/otg_role; do
  [ -e "$f" ] && echo "$f = $($T cat $f 2>/dev/null | tr -d '\000')"
done
ls /sys/devices/platform/soc/usbc0/ 2>/dev/null | tr '\n' ' '; echo
ls /sys/devices/platform/soc/ 2>/dev/null | grep -i -E 'usb|otg|ehci|ohci|xhci'
ls /sys/class/udc 2>/dev/null
ls /sys/class/usb_role 2>/dev/null
echo "-- regulators (vbus)"
for r in /sys/class/regulator/regulator.*; do
  n=$(cat $r/name 2>/dev/null)
  case "$n" in *vbus*|*VBUS*|*usb*) echo "$r $n state=$(cat $r/state 2>/dev/null)";; esac
done
echo "-- power_supply"
for p in /sys/class/power_supply/*; do
  echo "$p type=$(cat $p/type 2>/dev/null) online=$(cat $p/online 2>/dev/null) cur_limit=$(cat $p/input_current_limit 2>/dev/null)"
done

sec "usb devices now"
for d in /sys/bus/usb/devices/*; do
  [ -e "$d/idVendor" ] || continue
  echo "$(basename $d) $(cat $d/idVendor):$(cat $d/idProduct) speed=$(cat $d/speed 2>/dev/null) maxpower=$(cat $d/bMaxPower 2>/dev/null) '$(cat $d/manufacturer 2>/dev/null)' '$(cat $d/product 2>/dev/null)'"
done
which lsusb && $T lsusb
echo "-- /dev/bus/usb"
ls -lR /dev/bus/usb 2>/dev/null | head -30

sec "libusb / librtlsdr"
$T ldconfig -p | grep -i -E 'libusb|rtlsdr'
ls -l /usr/lib/aarch64-linux-gnu/libusb* /lib/aarch64-linux-gnu/libusb* /usr/lib/libusb* 2>/dev/null
which rtl_test rtl_sdr rtl_fm rtl_tcp 2>/dev/null
dpkg -l 2>/dev/null | grep -i -E 'libusb|rtl-sdr|librtlsdr'

sec "kernel dvb / rtl drivers"
lsmod 2>/dev/null
ls /lib/modules/ 2>/dev/null
$T find /lib/modules -maxdepth 6 \( -name '*rtl28*' -o -name '*dvb*' -o -name '*r820t*' -o -name '*rtl2832*' \) 2>/dev/null | head -20
if [ -r /proc/config.gz ]; then
  $T zcat /proc/config.gz | grep -E 'CONFIG_DVB_USB_RTL28XXU|CONFIG_DVB_RTL2832|CONFIG_MEDIA_TUNER_R820T|CONFIG_DVB_CORE|CONFIG_USB_EHCI|CONFIG_USB_OHCI|CONFIG_USB_XHCI|CONFIG_USB_OTG|CONFIG_USB_DEVICEFS|CONFIG_USB='
else
  echo "no /proc/config.gz"
fi
cat /etc/modprobe.d/*.conf 2>/dev/null | grep -i -E 'dvb|rtl'

sec "tools"
for t in timeout python3 wget curl gcc nice taskset; do printf "%s: " $t; which $t || echo missing; done

sec "dmesg usb (last 40)"
$T dmesg 2>/dev/null | grep -i -E 'usb|otg|vbus|ehci|ohci|rtl|dvb' | tail -40

echo
echo "== done"
sync
exit 0
