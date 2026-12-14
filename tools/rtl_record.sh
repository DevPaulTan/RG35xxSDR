#!/bin/sh
# Raw IQ recordings from the RTL-SDR for building / testing the app's radio DSP on the PC.
# Run from Files+FTP (X -> Run script) with the dongle + antenna plugged in. ~2.5 min.
# Writes iq/*.cu8 (8-bit unsigned I/Q, rtl_sdr format) + rtl_record.txt.
D=$(cd "$(dirname "$0")" && pwd)
B="$D/rtlsdr/bin"
export LD_LIBRARY_PATH="$D/rtlsdr/lib"
mkdir -p "$D/iq"
exec >"$D/rtl_record.txt" 2>&1
echo "== rtl record $(date)"

# 1) FM: 98.7 MHz sits 250 kHz below the centre (keeps it off the dongle's DC spike)
echo "== FM 98.7 MHz, 1.024 MS/s, 10 s"
timeout 20 "$B/rtl_sdr" -f 98950000 -s 1024000 -g 29.7 -n 10240000 "$D/iq/fm_98950k_1024k.cu8"
ls -l "$D/iq/fm_98950k_1024k.cu8"

# 2) airband scan 118-137 MHz for ~50 s: busiest 25 kHz channels (peak hold over 1 s reports)
echo "== airband scan"
timeout 60 "$B/rtl_power" -f 118M:137M:25k -i 1 -g 40.2 -e 50s "$D/iq/air_scan.csv" >/dev/null 2>&1
awk -F, '{lo=$3; step=$5; for(i=7;i<=NF;i++){ f=lo+(i-7)*step+step/2; ch=int(f/25000+0.5); v=$i+0; if(!(ch in p) || v>p[ch]) p[ch]=v } }
     END{ for(c in p) printf "%.3f %.1f\n", c*0.025, p[c] }' "$D/iq/air_scan.csv" | sort -k2 -n -r > "$D/iq/air_top.txt"
FLOOR=$(sort -k2 -n "$D/iq/air_top.txt" | awk '{a[NR]=$2} END{print a[int(NR/2)+1]}')
echo "floor ~ $FLOOR dB; busiest channels (MHz, peak dB):"
head -10 "$D/iq/air_top.txt"
TOP=$(head -1 "$D/iq/air_top.txt" | awk '{print $1}')
# centre 250 kHz above the busiest channel, 1.024 MS/s covers about +-450 kHz around it
C=$(echo "$TOP" | awk '{printf "%.0f", $1*1000000 + 250000}')
echo "== airband recording around $TOP MHz (centre $C Hz), 1.024 MS/s, 40 s"
timeout 50 "$B/rtl_sdr" -f $C -s 1024000 -g 40.2 -n 40960000 "$D/iq/air_${C}_1024k.cu8"
ls -l "$D/iq/"
echo "== done"
sync
exit 0
