"""Turns timezone-boundary-builder's time zone polygons into tzmap.bin, a small
offline grid the app uses to find the time zone (e.g. "Europe/Rome") of a
receiver from its GPS position. The device's own /usr/share/zoneinfo then gives
the current offset, daylight saving included.

Source: https://github.com/evansiroky/timezone-boundary-builder/releases
        timezones-with-oceans-1970.geojson.zip (data: ODbL, OpenStreetMap)
Needs:  python3-pil
Usage:  python3 -I make_tzmap.py <timezones-with-oceans-1970.geojson.zip> <out tzmap.bin>

Format (little-endian):
  "TZMP1" | u16 width | u16 height | u16 zones | zones * (u8 len, ASCII name)
  then per row (north to south): u16 runs, runs * (u16 length, u16 zone)
  Grid: width cells over longitude -180..180, height over latitude 90..-90.
"""
import io
import json
import struct
import sys
import zipfile

from PIL import Image, ImageDraw

STEP = 10  # cells per degree (0.1 degree, about 11 km)


def main(src, dst):
    z = zipfile.ZipFile(src)
    name = [n for n in z.namelist() if n.endswith(".json") or n.endswith(".geojson")][0]
    data = json.load(io.TextIOWrapper(z.open(name), encoding="utf-8"))
    W, H = 360 * STEP, 180 * STEP
    zones, polys = [], []
    for f in data["features"]:
        tz = f["properties"]["tzid"]
        if tz not in zones:
            zones.append(tz)
        zi = zones.index(tz)
        g = f["geometry"]
        parts = g["coordinates"] if g["type"] == "MultiPolygon" else [g["coordinates"]]
        for p in parts:
            outer = p[0]
            xs = [c[0] for c in outer]
            ys = [c[1] for c in outer]
            area = (max(xs) - min(xs)) * (max(ys) - min(ys))
            # oceans (Etc/GMT...) first, then land from big to small so enclaves win
            polys.append((0 if tz.startswith("Etc/") else 1, -area, zi, outer))
    polys.sort(key=lambda t: (t[0], t[1]))
    img = Image.new("I", (W, H), 0)
    dr = ImageDraw.Draw(img)
    for _, _, zi, ring in polys:
        pts = [((lon + 180) * STEP, (90 - lat) * STEP) for lon, lat in ring]
        if len(pts) >= 3:
            dr.polygon(pts, fill=zi + 1)
    px = img.load()
    if len(zones) > 65534:
        raise SystemExit("too many zones")
    out = bytearray(b"TZMP1")
    out += struct.pack("<3H", W, H, len(zones))
    for tz in zones:
        b = tz.encode("ascii")
        out += struct.pack("<B", len(b)) + b
    total = 0
    for y in range(H):
        runs = []
        cur, n = px[0, y], 0
        for x in range(W):
            v = px[x, y]
            if v == cur:
                n += 1
            else:
                runs.append((n, cur))
                cur, n = v, 1
        runs.append((n, cur))
        out += struct.pack("<H", len(runs))
        for n, v in runs:
            out += struct.pack("<2H", n, v)  # zone 0 = none, else index + 1
        total += len(runs)
    open(dst, "wb").write(out)
    print(f"{len(zones)} zones, {total} runs, {len(out)} bytes")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
