#!/usr/bin/env python3
"""Generate a simple 1024x1024 icon PNG (dark bg, cyan bars) with no deps."""
import struct, sys, zlib

W = H = 1024
rows = []
for y in range(H):
    row = bytearray()
    for x in range(W):
        r, g, b = 16, 18, 28
        # three vertical bars of increasing height (benchmark chart)
        for i, (x0, top) in enumerate([(200, 560), (440, 380), (680, 200)]):
            if x0 <= x < x0 + 150 and top <= y < 840:
                r, g, b = [(90, 200, 250), (250, 200, 90), (120, 250, 160)][i]
        row += bytes((r, g, b, 255))
    rows.append(b"\x00" + bytes(row))
raw = b"".join(rows)

def chunk(tag, data):
    c = struct.pack(">I", len(data)) + tag + data
    return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

png = (b"\x89PNG\r\n\x1a\n"
       + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
       + chunk(b"IDAT", zlib.compress(raw, 6))
       + chunk(b"IEND", b""))
open(sys.argv[1], "wb").write(png)
print(f"icon {sys.argv[1]}: {len(png)} bytes")
