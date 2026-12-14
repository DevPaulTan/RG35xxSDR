#!/bin/sh
# Launcher for the RG35XX SDR app (shows up in App Center).
# The app lives in the RG35xxSDR folder next to this script.
# log.txt = this run, log.prev.txt = the run before (kept so a crash log
# survives starting the app again). The exit code is appended at the end:
# 0 = normal, 139 = crash (segfault), 134 = abort, 137 = killed (SIGKILL / out of memory).
# 42 = restart asked from the live monitor (Settings > Remote access): the app
# is started again here, e.g. after a new rg35xx-sdr was copied over SSH.
DIR="$(cd "$(dirname "$0")" && pwd)/RG35xxSDR"
cd "$DIR" || exit 1
while :; do
    # a new binary sent as rg35xx-sdr.new (can't overwrite a running program) is put in place here
    if [ -f ./rg35xx-sdr.new ]; then
        mv -f ./rg35xx-sdr ./rg35xx-sdr.prev 2>/dev/null
        mv -f ./rg35xx-sdr.new ./rg35xx-sdr
    fi
    chmod +x ./rg35xx-sdr 2>/dev/null
    [ -f "$DIR/log.txt" ] && mv -f "$DIR/log.txt" "$DIR/log.prev.txt"
    ./rg35xx-sdr > "$DIR/log.txt" 2>&1
    code=$?
    echo "[launcher] app exit code $code at $(date '+%Y-%m-%d %H:%M:%S')" >> "$DIR/log.txt"
    sync
    [ "$code" = 42 ] || break
done
