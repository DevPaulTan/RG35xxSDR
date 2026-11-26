"""Converts Natural Earth admin-0 country borders (GeoJSON) into countries.bin,
the compact lookup file the app uses to label receivers with their country.

Usage: python3 -I make_countries.py <ne_50m_admin_0_countries.geojson> <out countries.bin>

Format (little-endian):
  "CTRY1" | u16 count
  per country: u8 name_len, name (ASCII) | i16 minlon, minlat, maxlon, maxlat |
               u16 rings | per ring: u16 n, n * (i16 lon, i16 lat)
  Coordinates are degrees * 100 (about 1 km resolution).
"""
import json
import struct
import sys
import unicodedata

# Shorter display names (the list has room for about 14 characters).
SHORT = {
    "United States of America": "USA",
    "United Kingdom": "UK",
    "Russian Federation": "Russia",
    "Republic of Korea": "South Korea",
    "Dem. Rep. Korea": "North Korea",
    "Czech Rep.": "Czechia",
    "Bosnia and Herz.": "Bosnia",
    "Dominican Rep.": "Dominican Rep",
    "Central African Rep.": "C. African Rep",
    "Dem. Rep. Congo": "DR Congo",
    "United Arab Emirates": "UAE",
    "New Zealand": "New Zealand",
    "Papua New Guinea": "Papua N.Guinea",
    "Trinidad and Tobago": "Trinidad",
    "Saudi Arabia": "Saudi Arabia",
}


def ascii_name(s):
    s = SHORT.get(s, s)
    # fold accents (Côte d'Ivoire -> Cote d'Ivoire, Curaçao -> Curacao); the font is ASCII only
    s = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode("ascii")
    return "".join(c for c in s if 32 <= ord(c) < 127)[:24]


def q(v):
    return max(-32767, min(32767, int(round(v * 100))))


def simplify(ring):
    """Drops consecutive points that land on the same 0.01 degree cell."""
    out = []
    for lon, lat in ring:
        p = (q(lon), q(lat))
        if not out or out[-1] != p:
            out.append(p)
    return out if len(out) >= 4 else None


def main(src, dst):
    data = json.load(open(src, encoding="utf-8"))
    entries = []
    for f in data["features"]:
        props = f["properties"]
        name = ascii_name(props.get("NAME") or props.get("ADMIN") or "?")
        geom = f["geometry"]
        if not geom:
            continue
        polys = geom["coordinates"] if geom["type"] == "MultiPolygon" else [geom["coordinates"]]
        rings = []
        for poly in polys:
            for ring in poly:  # outer ring and holes; even-odd test handles holes
                r = simplify(ring)
                if r:
                    rings.append(r)
        if not rings:
            continue
        xs = [p[0] for r in rings for p in r]
        ys = [p[1] for r in rings for p in r]
        entries.append((name, (min(xs), min(ys), max(xs), max(ys)), rings))

    with open(dst, "wb") as o:
        o.write(b"CTRY1")
        o.write(struct.pack("<H", len(entries)))
        npts = 0
        for name, bbox, rings in entries:
            nb = name.encode("ascii")
            o.write(struct.pack("<B", len(nb)) + nb)
            o.write(struct.pack("<4h", *bbox))
            o.write(struct.pack("<H", len(rings)))
            for r in rings:
                o.write(struct.pack("<H", len(r)))
                o.write(b"".join(struct.pack("<2h", *p) for p in r))
                npts += len(r)
    print(f"{len(entries)} countries, {npts} points")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
