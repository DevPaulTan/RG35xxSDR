#!/bin/sh
# RG35XX Plus system probe for the SDR app project.
# Copy to the SD card's APPS folder (stock: Roms/APPS), run it from App Center,
# then copy sdr_probe.txt (written next to this script) back to the PC.
# Read-only: it only collects information, it changes nothing.

OUT="$(dirname "$0")/sdr_probe.txt"
exec > "$OUT" 2>&1

sec() { echo; echo "===== $1 ====="; }

sec "date / script dir"
date; echo "$0"; pwd

sec "kernel / arch"
uname -a
cat /etc/os-release 2>/dev/null
cat /etc/issue 2>/dev/null
grep -m4 -E "model name|Hardware|Features|CPU part" /proc/cpuinfo

sec "libc"
ldd --version 2>/dev/null | head -n1
ls -l /lib/ld-linux* /lib64/ld-linux* /lib/aarch64-linux-gnu/libc.so* /lib/arm-linux-gnueabihf/libc.so* 2>/dev/null

sec "binary format of a system program"
od -A x -t x1 -N 20 /bin/busybox 2>/dev/null || od -A x -t x1 -N 20 /bin/ls

sec "SDL / audio / GL libraries"
find / -xdev \( -name "libSDL2*" -o -name "libasound*" -o -name "libEGL*" -o -name "libGLES*" -o -name "libmali*" -o -name "libssl*" -o -name "libcrypto*" \) 2>/dev/null | head -n 60

sec "display"
ls -l /dev/fb* /dev/dri 2>/dev/null
cat /sys/class/graphics/fb0/virtual_size /sys/class/graphics/fb0/bits_per_pixel 2>/dev/null

sec "input"
ls -l /dev/input 2>/dev/null
cat /proc/bus/input/devices 2>/dev/null

sec "audio"
cat /proc/asound/cards 2>/dev/null
ls /dev/snd 2>/dev/null
which aplay amixer 2>/dev/null

sec "network"
ip addr 2>/dev/null || ifconfig 2>/dev/null
cat /etc/resolv.conf 2>/dev/null
ping -c 2 -W 3 8.8.8.8 2>/dev/null
which wget curl python3 2>/dev/null

sec "usb (for the RTL-SDR later)"
lsusb 2>/dev/null
ls /sys/bus/usb/devices 2>/dev/null
lsmod 2>/dev/null | head -n 40

sec "memory / storage"
free 2>/dev/null
df -h 2>/dev/null

sec "running processes"
ps 2>/dev/null | head -n 60

sec "APPS folder contents"
ls -la "$(dirname "$0")"

sync
