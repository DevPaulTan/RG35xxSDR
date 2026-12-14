#!/bin/sh
# MW / shortwave check for the RTL-SDR (is it the antenna, the gain, or the handheld's own noise?)
# Dongle + antenna plugged in, SDR app CLOSED. Run from Files+FTP (X -> Run script). ~2.5 min.
# Writes rtl_hfscan.txt (+ hf_*.csv) next to itself.
D=$(cd "$(dirname "$0")" && pwd)
B="$D/rtlsdr/bin"
export LD_LIBRARY_PATH="$D/rtlsdr/lib"
mkdir -p "$D/hfscan"
exec >"$D/rtl_hfscan.txt" 2>&1
echo "== rtl hfscan $(date)"
# summary of one rtl_power csv: noise floor (median) and the strongest bins (kHz, dB)
summ() {
  awk -F, '{lo=$3; step=$5; for(i=7;i<=NF;i++){ f=int((lo+(i-7)*step+step/2)/1000+0.5); v=$i+0; if(!(f in p)||v>p[f]) p[f]=v } }
       END{ for(f in p) printf "%d %.1f\n", f, p[f] }' "$1" | sort -n > /tmp/hf_s.txt
  FLOOR=$(sort -k2 -n /tmp/hf_s.txt | awk '{a[NR]=$2} END{print a[int(NR/2)+1]}')
  echo "  floor ~ $FLOOR dB, bins $(wc -l < /tmp/hf_s.txt); strongest (kHz dB):"
  sort -k2 -n -r /tmp/hf_s.txt | head -12 | tr '\n' ' '; echo
}
for g in 20 40 49.6; do
  echo "== MW 520-1710 kHz, 1 kHz bins, gain $g"
  timeout 30 "$B/rtl_power" -f 520k:1710k:1k -i 5 -g $g -1 "$D/hfscan/mw_g$g.csv" >/dev/null 2>&1
  [ -s "$D/hfscan/mw_g$g.csv" ] && summ "$D/hfscan/mw_g$g.csv" || echo "  no data"
done
echo "== 41M + 31M (7.2-7.45, 9.4-9.9 MHz), gain 40"
timeout 25 "$B/rtl_power" -f 7200k:7450k:1k -i 5 -g 40 -1 "$D/hfscan/sw41.csv" >/dev/null 2>&1; summ "$D/hfscan/sw41.csv"
timeout 25 "$B/rtl_power" -f 9400k:9900k:1k -i 5 -g 40 -1 "$D/hfscan/sw31.csv" >/dev/null 2>&1; summ "$D/hfscan/sw31.csv"
echo "== whole HF 0.5-30 MHz, 10 kHz bins, gain 40 (looks for regular spurs = local interference)"
timeout 40 "$B/rtl_power" -f 500k:30M:10k -i 5 -g 40 -1 "$D/hfscan/hf_all.csv" >/dev/null 2>&1; summ "$D/hfscan/hf_all.csv"
echo "== FM 88-108 (reference: what the same antenna gets on VHF), gain 30"
timeout 30 "$B/rtl_power" -f 87.5M:108.5M:25k -i 5 -g 30 -1 "$D/hfscan/fm.csv" >/dev/null 2>&1; summ "$D/hfscan/fm.csv"
echo "== done"
sync
exit 0
