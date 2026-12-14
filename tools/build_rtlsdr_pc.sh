#!/bin/bash
# Build the RTL-SDR Blog librtlsdr (V4 / R828S support) for the PC build (x86-64, WSL Ubuntu-22.04).
# Run as root:  sudo bash tools/build_rtlsdr_pc.sh
# Output: build/pc/rtlsdr/{lib,bin}  (the app runs rtlsdr/bin/rtl_tcp)
set -e
APP=$(cd "$(dirname "$0")/.." && pwd)
WORK=/root/rtlsdr-build-pc
OUT=$APP/build/pc/rtlsdr

need=""
for p in cmake git pkg-config build-essential libusb-1.0-0-dev:amd64 usbutils; do dpkg -s "$p" >/dev/null 2>&1 || need="$need $p"; done
if [ -n "$need" ]; then apt-get update -qq || true; apt-get install -y -qq $need; fi

mkdir -p $WORK && cd $WORK
if [ ! -d rtl-sdr-blog ]; then git clone --depth 1 https://github.com/rtlsdrblog/rtl-sdr-blog.git; fi
cd rtl-sdr-blog && git log -1 --format='source commit %h %cd' > $WORK/commit.txt
rm -rf build && mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DINSTALL_UDEV_RULES=OFF -DDETACH_KERNEL_DRIVER=ON -DCMAKE_INSTALL_PREFIX=$WORK/install
make -j8
make install

rm -rf $OUT && mkdir -p $OUT/lib $OUT/bin
cp -L $WORK/install/lib/librtlsdr.so.0 $OUT/lib/librtlsdr.so.0
for t in rtl_test rtl_sdr rtl_fm rtl_tcp rtl_power rtl_eeprom; do
  [ -f $WORK/install/bin/$t ] && cp $WORK/install/bin/$t $OUT/bin/
done
cp $WORK/commit.txt $OUT/
strip $OUT/bin/* $OUT/lib/*.so* 2>/dev/null || true
file $OUT/lib/librtlsdr.so.0
ls -la $OUT/bin $OUT/lib
echo BUILD OK
