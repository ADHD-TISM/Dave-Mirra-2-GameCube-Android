"""Convert P6 PPM files to PNG (stdlib only). usage: python -I ppm2png.py a.ppm [b.ppm ...] [--half]"""
import struct, sys, zlib


def ppm(path):
    d = open(path, "rb").read()
    parts, pos = [], 0
    while len(parts) < 4:
        while d[pos:pos + 1].isspace():
            pos += 1
        end = pos
        while not d[end:end + 1].isspace():
            end += 1
        parts.append(d[pos:end]); pos = end
    w, h = int(parts[1]), int(parts[2])
    return w, h, d[pos + 1:pos + 1 + w * h * 3]


def png(path, w, h, rgb):
    raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)  # noqa: E731
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                           + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


half = "--half" in sys.argv
for p in [a for a in sys.argv[1:] if a != "--half"]:
    w, h, rgb = ppm(p)
    if half:
        rgb = b"".join(rgb[(y * w + x) * 3:(y * w + x) * 3 + 3] for y in range(0, h, 2) for x in range(0, w, 2))
        w, h = w // 2, h // 2
    png(p[:-4] + ".png", w, h, rgb)
