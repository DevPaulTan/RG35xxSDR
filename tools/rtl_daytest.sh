#!/bin/sh
# Delivery-day RTL-SDR test (RG35XX Plus / H). Plug the dongle in first, then run from
# Files+FTP (X -> Run script). Writes rtl_daytest.txt next to itself.
# Steps: detect dongle -> rtl_test (tuner + sample drops at 2.4 / 2.048 / 1.024 MS/s)
# -> FM band scan -> plays the strongest FM station for 15 s on the speaker.
D=$(cd "$(dirname "$0")" && pwd)
OUT="$D/rtl_daytest.txt"
B="$D/rtlsdr/bin"
export LD_LIBRARY_PATH="$D/rtlsdr/lib"
exec >"$OUT" 2>&1
sec() { echo; echo "== $1"; }
bat() { for p in /sys/class/power_supply/*battery*; do echo "battery: $(cat $p/capacity 2>/dev/null)% $(cat $p/voltage_now 2>/dev/null)uV current=$(cat $p/current_now 2>/dev/null) status=$(cat $p/status 2>/dev/null)"; done; }
temps() { for z in /sys/class/thermal/thermal_zone*; do printf "%s=%s " "$(cat $z/type)" "$(cat $z/temp)"; done; echo; }

echo "== rtl daytest $(date)"
uname -n
bat; temps

sec "otg role"
cat /sys/devices/platform/soc/usbc*/otg_role 2>/dev/null

sec "usb devices"
FOUND=0
for d in /sys/bus/usb/devices/*; do
  [ -e "$d/idVendor" ] || continue
  v=$(cat $d/idVendor):$(cat $d/idProduct)
  echo "$(basename $d) $v speed=$(cat $d/speed) '$(cat $d/manufacturer 2>/dev/null)' '$(cat $d/product 2>/dev/null)'"
  [ "$v" = "0bda:2838" ] && FOUND=1
done
dmesg 2>/dev/null | grep -i -E 'usb|otg|vbus|rtl|dvb' | tail -25
if [ $FOUND = 0 ]; then
  echo "!! dongle (0bda:2838) NOT detected. Check cable / try a USB-A OTG adapter."
  sync; exit 1
fi

sec "rtl_test -t (tuner check)"
timeout 15 "$B/rtl_test" -t

for sr in 2400000 2048000 1024000; do
  sec "rtl_test -s $sr for 12 s (look for 'lost')"
  timeout -s INT 12 "$B/rtl_test" -s $sr 2>&1 | tail -6
  bat; temps
done

sec "FM band scan 88-108 MHz"
timeout 40 "$B/rtl_power" -f 87.5M:108.5M:25k -i 4 -g 30 -1 "$D/rtl_fmscan.csv"
if [ -s "$D/rtl_fmscan.csv" ]; then
  # power per 0.1 MHz FM channel (max of the 25 kHz bins within +-50 kHz), top 5
  awk -F, '{lo=$3; step=$5; for(i=7;i<=NF;i++){ f=lo+(i-7)*step+step/2; ch=int(f/100000+0.5); v=$i+0; if(!(ch in p) || v>p[ch]) p[ch]=v } }
       END{ for(c in p) printf "%.1f %.1f\n", c/10, p[c] }' "$D/rtl_fmscan.csv" | sort -k2 -n -r > /tmp/fmtop.txt
  # median = noise floor
  FLOOR=$(sort -k2 -n /tmp/fmtop.txt | awk '{a[NR]=$2} END{print a[int(NR/2)+1]}')
  echo "noise floor ~ $FLOOR dB; strongest channels (MHz dB):"
  head -5 /tmp/fmtop.txt
  F=$(head -1 /tmp/fmtop.txt | awk '{printf "%.0f", $1*1000000}')
  sec "playing $F Hz for 15 s on the speaker"
  timeout 15 "$B/rtl_fm" -M wbfm -f $F -s 200000 -r 48000 -g 30 - 2>&1 >/tmp/rtl_fm.raw | tail -5
  ls -l /tmp/rtl_fm.raw
  which aplay && aplay -q -r 48000 -f S16_LE -c 1 -t raw /tmp/rtl_fm.raw
  rm -f /tmp/rtl_fm.raw
else
  echo "no scan data"
fi

sec "end"
bat; temps
echo "== done"
sync
