# Build inside WSL Ubuntu-22.04 (glibc matches the RG35XX Plus stock firmware).
#   make pc   -> build/pc/rg35xx-sdr   (runs in WSL with a window, for testing)
#   make rg   -> build/rg/rg35xx-sdr   (aarch64 binary for the device)
#   make dist -> dist/APPS/...         (folder to copy onto the SD card)

SRC := src/main.c src/kiwi.c src/owrx.c src/ws.c src/tls.c src/json.c src/directory.c src/country.c src/morse.c src/sstv.c src/nr.c src/netctl.c src/airpods.c src/stt.c src/songid.c src/cover.c src/qrcodegen.c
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

build/pc/rg35xx-sdr: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -o $@ $(SRC) $(LIBS)

build/rg/rg35xx-sdr: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	$(RG_CC) $(RG_CFLAGS) -o $@ $(SRC) $(RG_LDFLAGS) $(LIBS)

build/pc/songid_test: tools/songid_test.c src/songid.c src/ws.c src/tls.c src/json.c $(HDR)
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -o $@ tools/songid_test.c src/songid.c src/ws.c src/tls.c src/json.c -lm -lpthread -ldl

dist: rg
	@mkdir -p dist/APPS/RG35xxSDR
	cp build/rg/rg35xx-sdr dist/APPS/RG35xxSDR/
	cp package/servers.txt dist/APPS/RG35xxSDR/
	cp package/countries.bin dist/APPS/RG35xxSDR/
	cp package/tzmap.bin dist/APPS/RG35xxSDR/
	cp package/RG35xxSDR.sh dist/APPS/
	rm -rf dist/APPS/RG35xxSDR/bt dist/APPS/RG35xxSDR/pulse-bt
	cp -r package/pulse-bt dist/APPS/RG35xxSDR/
	# speech to text: engine + caption font (languages are downloaded in the app into stt/models)
	mkdir -p dist/APPS/RG35xxSDR/stt
	cp -r package/stt/. dist/APPS/RG35xxSDR/stt/
	@echo "dist/APPS is ready to copy into the SD card's Roms/APPS folder"

clean:
	rm -rf build dist
