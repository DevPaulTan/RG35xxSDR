#!/usr/bin/env python3
"""Builds package/stt/unifont.bin (caption font) from GNU Unifont's .hex file.

Usage: python3 tools/make_unifont.py unifont-15.1.05.hex.gz package/stt/unifont.bin

Layout (all little-endian):
  "UFN1"                      4 bytes magic
  u16 index[65536]            glyph number for each BMP code point, 0xFFFF = none
  u8  wide[8192]              bit set = 16 pixels wide (else 8)
  glyphs[n][16] u16           16 rows, bit 15 = leftmost pixel
Private-use and surrogate ranges are left out.
"""
import gzip
import struct
import sys

src, dst = sys.argv[1], sys.argv[2]
op = gzip.open if src.endswith(".gz") else open
index = [0xFFFF] * 65536
wide = bytearray(8192)
glyphs = []
with op(src, "rt", encoding="ascii") as f:
    for line in f:
        line = line.strip()
        if not line or ":" not in line:
            continue
        cp_s, bits = line.split(":", 1)
        cp = int(cp_s, 16)
        if cp > 0xFFFF or 0xD800 <= cp <= 0xF8FF:
            continue
        if len(bits) == 32:      # 8x16
            rows = [int(bits[i * 2:i * 2 + 2], 16) << 8 for i in range(16)]
        elif len(bits) == 64:    # 16x16
            rows = [int(bits[i * 4:i * 4 + 4], 16) for i in range(16)]
            wide[cp >> 3] |= 1 << (cp & 7)
        else:
            continue
        index[cp] = len(glyphs)
        glyphs.append(struct.pack("<16H", *rows))
with open(dst, "wb") as f:
    f.write(b"UFN1")
    f.write(struct.pack("<65536H", *index))
    f.write(bytes(wide))
    for g in glyphs:
        f.write(g)
print(f"{len(glyphs)} glyphs -> {dst}")
