#!/bin/bash
# Cross-build the RTL-SDR Blog librtlsdr (V4 / R828S support) for aarch64 (RG35XX Plus/H).
# Run in Ubuntu 22.04 (e.g. WSL) as root:  sudo bash tools/build_rtlsdr.sh
# Output: package/rtlsdr/{lib,bin,include} (COPYING, COPYING.LGPL-2.1 and SOURCE.txt there are kept)
set -e
APP=$(cd "$(dirname "$0")/.." && pwd)
WORK=/root/rtlsdr-build
OUT=$APP/package/rtlsdr

dpkg --add-architecture arm64 || true
need=""
for p in cmake git pkg-config libusb-1.0-0-dev:arm64; do dpkg -s "$p" >/dev/null 2>&1 || need="$need $p"; done
if [ -n "$need" ]; then apt-get update -qq || true; apt-get install -y -qq $need; fi

mkdir -p $WORK && cd $WORK
if [ ! -d rtl-sdr-blog ]; then git clone --depth 1 https://github.com/rtlsdrblog/rtl-sdr-blog.git; fi
cd rtl-sdr-blog && git log -1 --format='source commit %h %cd' > $WORK/commit.txt

cat > $WORK/aarch64.cmake <<'EOF'
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
set(CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu /usr/lib/aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
EOF

rm -rf build && mkdir build && cd build
PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=/usr/lib/aarch64-linux-gnu/pkgconfig \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$WORK/aarch64.cmake -DCMAKE_BUILD_TYPE=Release \
  -DINSTALL_UDEV_RULES=OFF -DDETACH_KERNEL_DRIVER=ON -DCMAKE_INSTALL_PREFIX=$WORK/install
make -j8
make install

rm -rf $OUT/lib $OUT/bin $OUT/include && mkdir -p $OUT/lib $OUT/bin $OUT/include
# plain files only: the device SD card is exFAT (no symlinks)
cp -L $WORK/install/lib/librtlsdr.so.0 $OUT/lib/librtlsdr.so.0
cp -a $WORK/install/include/* $OUT/include/
for t in rtl_test rtl_sdr rtl_fm rtl_tcp rtl_power rtl_eeprom rtl_biast; do
  [ -f $WORK/install/bin/$t ] && cp $WORK/install/bin/$t $OUT/bin/
done
# bundle libusb too, in case the device lacks it
cp -aL /usr/lib/aarch64-linux-gnu/libusb-1.0.so.0 $OUT/lib/
cp $WORK/commit.txt $OUT/
aarch64-linux-gnu-strip $OUT/bin/* $OUT/lib/*.so* 2>/dev/null || true
file $OUT/bin/rtl_test $OUT/lib/librtlsdr.so.0
aarch64-linux-gnu-readelf -d $OUT/bin/rtl_test | grep NEEDED
aarch64-linux-gnu-objdump -T $OUT/lib/librtlsdr.so.0 $OUT/lib/libusb-1.0.so.0 | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1
ls -la $OUT/bin $OUT/lib
echo BUILD OK
