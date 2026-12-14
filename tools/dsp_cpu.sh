#!/bin/sh
# CPU budget test for the local RTL-SDR radio engine (no dongle needed).
# Run from Files+FTP (X -> Run script). ~1 min. Writes dsp_cpu.txt next to itself.
# Then deletes the iq/ test recordings (already copied to the PC).
D=$(cd "$(dirname "$0")" && pwd)
T="$D/rtlsdr/bin/iq_test"
exec >"$D/dsp_cpu.txt" 2>&1
echo "== dsp cpu $(date)"
uname -n
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null
chmod +x "$T"
for rate in 1024000 2048000; do
  for m in wfm am usb nfm; do
    printf "%-8s %s: " $rate $m
    "$T" noise:10 $rate 100000 $m /tmp/dsp_cpu.wav | head -1
  done
done
if [ -f "$D/iq/fm_98950k_1024k.cu8" ]; then
  echo "== real FM recording"
  "$T" "$D/iq/fm_98950k_1024k.cu8" 1024000 -250000 wfm /tmp/dsp_cpu.wav
fi
rm -f /tmp/dsp_cpu.wav
for z in /sys/class/thermal/thermal_zone*; do printf "%s=%s " "$(cat $z/type)" "$(cat $z/temp)"; done; echo
echo "== removing iq/ test recordings"
rm -rf "$D/iq" "$D/rtl_record.txt"
echo "== done"
sync
exit 0
