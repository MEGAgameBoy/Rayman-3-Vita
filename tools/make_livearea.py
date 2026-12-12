#!/usr/bin/env python3
"""Generate original, abstract LiveArea art for the VPK as 8-bit indexed PNGs
(the format the Vita requires): icon0 128x128, bg 840x500, startup 280x158.
No game artwork is used."""
import math
import os
import struct
import zlib

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'platform', 'vita', 'sce_sys')

FONT = {  # 5x7, own glyphs
    'R': [30, 17, 17, 30, 20, 18, 17], '3': [31, 2, 4, 2, 1, 17, 14], 'V': [17, 17, 17, 17, 17, 10, 4],
    'I': [14, 4, 4, 4, 4, 4, 14], 'T': [31, 4, 4, 4, 4, 4, 4], 'A': [14, 17, 17, 31, 17, 17, 17],
    ' ': [0] * 7, 'E': [31, 16, 16, 30, 16, 16, 31], 'C': [14, 17, 16, 16, 16, 17, 14],
    'O': [14, 17, 17, 17, 17, 17, 14], 'M': [17, 27, 21, 21, 17, 17, 17], 'P': [30, 17, 17, 30, 16, 16, 16],
}


def palette():
    pal = []
    for i in range(240):                       # deep violet -> magenta -> amber ramp
        t = i / 239
        r = int(40 + 215 * min(1, t * 1.3))
        g = int(10 + 170 * max(0, t - 0.45) / 0.55)
        b = int(90 + 80 * math.sin(t * math.pi) - 60 * t)
        pal.append((min(255, r), min(255, g), max(0, min(255, b))))
    pal += [(255, 255, 255)] * 16              # 240..255: white for text
    return pal


def scene(w, h, title_scale, text):
    px = bytearray(w * h)
    cx, cy = w * 0.68, h * 0.42
    for y in range(h):
        for x in range(w):
            d = math.hypot(x - cx, (y - cy) * 1.15) / max(w, h)
            ring = 0.5 + 0.5 * math.cos(d * 38.0)
            v = 0.55 * (1 - y / h) + 0.30 * ring * math.exp(-d * 2.2) + 0.15 * (x / w)
            px[y * w + x] = max(0, min(239, int(v * 239)))
    if text:
        s = title_scale
        tw = len(text) * 6 * s
        x0, y0 = (w - tw) // 2, h - 9 * s - h // 10
        for k, ch in enumerate(text):
            g = FONT.get(ch, FONT[' '])
            for r in range(7):
                for c in range(5):
                    if g[r] & (16 >> c):
                        for dy in range(s):
                            for dx in range(s):
                                X, Y = x0 + (6 * k + c) * s + dx, y0 + r * s + dy
                                if 0 <= X < w and 0 <= Y < h:
                                    px[Y * w + X] = 250
    return px


def write_png8(path, w, h, px, pal):
    raw = b''.join(b'\0' + bytes(px[y * w:(y + 1) * w]) for y in range(h))
    def chunk(t, b):
        return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xFFFFFFFF)
    data = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 3, 0, 0, 0))
    data += chunk(b'PLTE', b''.join(bytes(c) for c in pal))
    data += chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b'')
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, 'wb').write(data)


def main():
    pal = palette()
    write_png8(os.path.join(OUT, 'icon0.png'), 128, 128, scene(128, 128, 3, 'R3'), pal)
    write_png8(os.path.join(OUT, 'livearea/contents/bg.png'), 840, 500, scene(840, 500, 0, ''), pal)
    write_png8(os.path.join(OUT, 'livearea/contents/startup.png'), 280, 158, scene(280, 158, 3, 'R3VITA'), pal)
    with open(os.path.join(OUT, 'livearea/contents/template.xml'), 'w') as f:
        f.write('<?xml version="1.0" encoding="utf-8"?>\n'
                '<livearea style="a1" format-ver="01.00" content-rev="1">\n'
                '  <livearea-background>\n    <image>bg.png</image>\n  </livearea-background>\n'
                '  <gate>\n    <startup-image>startup.png</startup-image>\n  </gate>\n'
                '</livearea>\n')


if __name__ == '__main__':
    main()
