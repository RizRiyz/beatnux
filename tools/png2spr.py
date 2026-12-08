#!/usr/bin/env python3
"""A PNG to a Mainframe sprite (.spr) for Lua games (gfx.load).

  tools/png2spr.py IN.png OUT.spr

Pixels more than half transparent become see-through.  8-bit PNGs (grey,
RGB, palette, with or without alpha), not interlaced; plain Python, nothing
to install.

.spr: "BSPR", then little-endian u16 width, height, flags (1: keyed), key
colour, then width x height RGB565 pixels, row by row.
"""
import struct
import sys
import zlib

KEY = 0xF81F


def read_png(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        sys.exit(f"{path}: not a PNG")
    pos, idat, plte, trns = 8, b"", None, None
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            plte = body
        elif kind == b"tRNS":
            trns = body
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    if depth != 8 or interlace:
        sys.exit(f"{path}: only 8-bit, not interlaced PNGs")
    chans = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(idat)
    stride, prev, rows, i = w * chans, bytearray(w * chans), [], 0
    for _ in range(h):
        f, line = raw[i], bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - chans] if x >= chans else 0
            b = prev[x]
            c = prev[x - chans] if x >= chans else 0
            if f == 1:
                line[x] = (line[x] + a) & 255
            elif f == 2:
                line[x] = (line[x] + b) & 255
            elif f == 3:
                line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    px = []
    for line in rows:
        for x in range(w):
            v = line[x * chans:(x + 1) * chans]
            if ctype == 0:
                r = g = b = v[0]; al = 255
            elif ctype == 4:
                r = g = b = v[0]; al = v[1]
            elif ctype == 2:
                r, g, b = v; al = 255
            elif ctype == 6:
                r, g, b, al = v
            else:
                r, g, b = plte[v[0] * 3:v[0] * 3 + 3]
                al = trns[v[0]] if trns and v[0] < len(trns) else 255
            px.append(None if al < 128 else (r, g, b))
    return w, h, px


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    w, h, px = read_png(sys.argv[1])
    out = bytearray(b"BSPR" + struct.pack("<HHHH", w, h, 1, KEY))
    for p in px:
        if p is None:
            c = KEY
        else:
            c = (p[0] & 0xF8) << 8 | (p[1] & 0xFC) << 3 | p[2] >> 3
            if c == KEY:
                c ^= 0x20    # the see-through colour, one step off
        out += struct.pack("<H", c)
    open(sys.argv[2], "wb").write(out)
    print(f"{sys.argv[2]}: {w}x{h}, {len(out)} bytes")


if __name__ == "__main__":
    main()
