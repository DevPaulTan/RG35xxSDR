"""Generates SSTV test audio (raw signed 16-bit mono) for testing the decoder offline.

Usage: python3 -I sstv_encode.py <mode> <out.raw> [rate=12000] [noise=0.05]
mode: m1 | s1 | r36 | pd120
The test picture has colour bars (top), a grey ramp (bottom) and a white
diagonal line (a slanted decode shows up as a bent line).
"""
import math, random, struct, sys

MODE, OUT = sys.argv[1], sys.argv[2]
RATE = float(sys.argv[3]) if len(sys.argv) > 3 else 12000.0
NOISE = float(sys.argv[4]) if len(sys.argv) > 4 else 0.05

samples = []
phase = 0.0
t_err = 0.0  # carries fractional samples so long pictures keep exact timing


def tone(freq, ms):
    global phase, t_err
    n_f = ms * RATE / 1000.0 + t_err
    n = int(n_f)
    t_err = n_f - n
    for _ in range(n):
        phase += 2 * math.pi * freq / RATE
        samples.append(0.5 * math.sin(phase) + random.gauss(0, NOISE))


def pix(v):
    return 1500 + max(0, min(255, v)) / 255 * 800


def picture(w, h):
    bars = [(255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0), (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0)]
    img = []
    for y in range(h):
        row = []
        for x in range(w):
            if abs(x - y * w / h) < 3:
                row.append((255, 255, 255))
            elif y < h // 2:
                row.append(bars[x * 8 // w])
            else:
                g = x * 255 // (w - 1)
                row.append((g, g, g))
        img.append(row)
    return img


def scan(vals, ms):
    for v in vals:
        tone(pix(v), ms / len(vals))


def yuv(r, g, b):
    y = 0.299 * r + 0.587 * g + 0.114 * b
    return y, 128 + 0.713 * (r - y), 128 + 0.564 * (b - y)


def vis(code):
    tone(1900, 300); tone(1200, 10); tone(1900, 300); tone(1200, 30)
    ones = 0
    for k in range(7):
        bit = (code >> k) & 1
        ones += bit
        tone(1100 if bit else 1300, 30)
    tone(1100 if ones & 1 else 1300, 30)  # even parity
    tone(1200, 30)


tone(1500, 500)  # some silence-ish carrier before
if MODE == "m1":
    img = picture(320, 256); vis(44)
    for row in img:
        tone(1200, 4.862); tone(1500, 0.572)
        for ch in (1, 2, 0):  # G B R
            scan([p[ch] for p in row], 146.432); tone(1500, 0.572)
elif MODE == "s1":
    img = picture(320, 256); vis(60)
    tone(1200, 9.0)
    for row in img:
        tone(1500, 1.5); scan([p[1] for p in row], 138.24)
        tone(1500, 1.5); scan([p[2] for p in row], 138.24)
        tone(1200, 9.0); tone(1500, 1.5); scan([p[0] for p in row], 138.24)
elif MODE == "r36":
    img = picture(320, 240); vis(8)
    for y, row in enumerate(img):
        Y = [yuv(*p)[0] for p in row]
        tone(1200, 9.0); tone(1500, 3.0); scan(Y, 88.0)
        if y % 2 == 0:
            tone(1500, 4.5); tone(1900, 1.5); scan([yuv(*p)[1] for p in row], 44.0)
        else:
            tone(2300, 4.5); tone(1900, 1.5); scan([yuv(*p)[2] for p in row], 44.0)
elif MODE == "pd120":
    img = picture(640, 496); vis(95)
    for y in range(0, 496, 2):
        a, b = img[y], img[y + 1]
        tone(1200, 20.0); tone(1500, 2.08)
        scan([yuv(*p)[0] for p in a], 121.6)
        scan([(yuv(*p)[1] + yuv(*q)[1]) / 2 for p, q in zip(a, b)], 121.6)
        scan([(yuv(*p)[2] + yuv(*q)[2]) / 2 for p, q in zip(a, b)], 121.6)
        scan([yuv(*p)[0] for p in b], 121.6)
else:
    sys.exit("unknown mode")
tone(1500, 500)

with open(OUT, "wb") as f:
    f.write(b"".join(struct.pack("<h", max(-32767, min(32767, int(s * 32767)))) for s in samples))
print(f"{MODE}: {len(samples)} samples, {len(samples) / RATE:.1f} s")
