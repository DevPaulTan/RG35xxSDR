# Build inside WSL Ubuntu-22.04 (glibc matches the RG35XX Plus stock firmware).
#   make pc   -> build/pc/rg35xx-sdr   (runs in WSL with a window, for testing)
#   make rg   -> build/rg/rg35xx-sdr   (aarch64 binary for the device)
#   make dist -> dist/APPS/...         (folder to copy onto the SD card)

SRC := src/main.c src/kiwi.c src/owrx.c src/ws.c src/tls.c src/json.c src/directory.c src/country.c src/morse.c src/sstv.c src/nr.c src/netctl.c src/airpods.c src/stt.c src/songid.c src/cover.c src/qrcodegen.c src/remote.c src/dsp.c src/rtl.c
HDR := $(wildcard src/*.h) $(wildcard src/*.inc)
CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -std=gnu11 -I/usr/include/SDL2 -D_REENTRANT
LIBS := -lSDL2 -lm -lpthread -ldl

RG_CC := aarch64-linux-gnu-gcc
RG_CFLAGS := $(CFLAGS) -DRG35XX -mcpu=cortex-a53 -I/usr/include/aarch64-linux-gnu
RG_LDFLAGS := -L/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,/usr/lib/aarch64-linux-gnu

.PHONY: all pc rg dist clean
all: pc rg

pc: build/pc/rg35xx-sdr
rg: build/rg/rg35xx-sdr

# live monitor page (remote.c): edit tools/monitor.html
src/monitor_page.h: tools/monitor.html tools/make_monitor_page.py
	python3 tools/make_monitor_page.py

build/pc/rg35xx-sdr: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -o $@ $(SRC) $(LIBS)

build/rg/rg35xx-sdr: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	$(RG_CC) $(RG_CFLAGS) -o $@ $(SRC) $(RG_LDFLAGS) $(LIBS)

build/pc/songid_test: tools/songid_test.c src/songid.c src/ws.c src/tls.c src/json.c $(HDR)
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -o $@ tools/songid_test.c src/songid.c src/ws.c src/tls.c src/json.c -lm -lpthread -ldl

build/pc/iq_test: tools/iq_test.c src/dsp.c src/dsp.h
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -o $@ tools/iq_test.c src/dsp.c -lm -lpthread

build/rg/iq_test: tools/iq_test.c src/dsp.c src/dsp.h
	@mkdir -p $(dir $@)
	$(RG_CC) $(RG_CFLAGS) -o $@ tools/iq_test.c src/dsp.c -lm -lpthread

dist: rg
	@mkdir -p dist/APPS/RG35xxSDR
	cp build/rg/rg35xx-sdr dist/APPS/RG35xxSDR/
	aarch64-linux-gnu-strip dist/APPS/RG35xxSDR/rg35xx-sdr
	cp package/servers.txt dist/APPS/RG35xxSDR/
	cp package/countries.bin dist/APPS/RG35xxSDR/
	cp package/tzmap.bin dist/APPS/RG35xxSDR/
	cp package/RG35xxSDR.sh dist/APPS/
	cp LICENSE NOTICE dist/APPS/RG35xxSDR/
	# menu picture: the stock launcher shows APPS/Imgs/<script name>.png (240x180, icon 170x170 at 35,5)
	mkdir -p dist/APPS/Imgs
	cp package/Imgs/RG35xxSDR.png dist/APPS/Imgs/
	rm -rf dist/APPS/RG35xxSDR/bt dist/APPS/RG35xxSDR/pulse-bt
	cp -r package/pulse-bt dist/APPS/RG35xxSDR/
	# remote access: dropbear SSH server + sftp-server (keys are added by the user: ssh/authorized_keys)
	mkdir -p dist/APPS/RG35xxSDR/ssh
	cp package/ssh/dropbearmulti package/ssh/sftp-server dist/APPS/RG35xxSDR/ssh/
	# speech to text: engine + caption font (languages are downloaded in the app into stt/models)
	mkdir -p dist/APPS/RG35xxSDR/stt
	cp -r package/stt/. dist/APPS/RG35xxSDR/stt/
	# local RTL-SDR dongle: the rtl-sdr-blog driver's own programs + library (GPL-2.0, licence in
	# rtlsdr/COPYING; rtl_tcp has one small change, tools/rtl_tcp_buflen.patch, see rtlsdr/SOURCE.txt).
	# The app runs rtl_tcp as a separate program, never loads the library.
	rm -rf dist/APPS/RG35xxSDR/rtlsdr
	cp -r package/rtlsdr dist/APPS/RG35xxSDR/
	rm -rf dist/APPS/RG35xxSDR/rtlsdr/bin/iq_test dist/APPS/RG35xxSDR/rtlsdr/include
	@echo "dist/APPS is ready to copy into the SD card's Roms/APPS folder"

clean:
	rm -rf build dist
