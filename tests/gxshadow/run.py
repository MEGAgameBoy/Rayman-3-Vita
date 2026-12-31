#!/usr/bin/env python3
"""The shadow counter in the EFB's alpha: constant alpha, add, subtract, AND, darken.

Usage: run.py path/to/r3vita_headless   (a desktop build with the GL renderer)

Draws, with a made-up GX command stream (no game data), what the game draws for the
characters' shadows (see dst_alpha_const in runtime/src/gc/gx_gl.inc): a background, a
quad that writes alpha 127 everywhere, a "character" that writes alpha 0, front faces
that add 4 and back faces that subtract 4 in columns with different numbers of each, the
AND with 128 and the darkening quad. The alpha 127 for the next frame is written before
the frame is shown and cleared, and the clear must leave it (vitaGL's clear ignores the
colour mask). The second frame has no shadow at all. Both
renderers must darken exactly the columns with more front faces than back faces,
outside the character, and nothing else.
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'gxcopies'))
import make_stream as ms                                          # noqa: E402

WORK = '/tmp/r3v_tests/gxshadow'
COLUMNS = [(0, 0), (1, 0), (1, 1), (3, 2), (5, 5), (15, 1), (16, 16), (2, 1)]    # front faces, back faces
BACK, CHAR = (200, 100, 60), (90, 160, 220)


def rgba(c, a):
    return c[0] << 24 | c[1] << 16 | c[2] << 8 | a


def column(i):
    return 60 + i * 64, 100 + i * 64


def alpha_from(s, a, d):                                          # the TEV's alpha: a + d
    s.bp((0xC1 << 24) | (d << 4) | (7 << 7) | (7 << 10) | (a << 13) | (1 << 19))


def fill_alpha(s):
    s.bp((0x42 << 24) | 0x17F)
    s.bp((0x41 << 24) | 0x5935)                                   # alpha only, a constant 127
    ms.quad(s, 0, 0, 640, 480, 0xFFFFFFFF)


def frame(s, shadows, first):
    ms.tev_colour(s)
    alpha_from(s, 7, 5)                                           # the vertex alpha
    s.bp((0x43 << 24) | 0x41)                                     # EFB format: 6 bits a channel, with alpha
    if first:
        fill_alpha(s)
    s.bp((0x42 << 24) | 0)
    s.bp((0x41 << 24) | 0x54AC)                                   # colour only
    ms.quad(s, 0, 0, 640, 480, rgba(BACK, 255))
    s.bp((0x42 << 24) | 0x100)
    s.bp((0x41 << 24) | 0x54BC)                                   # colour, and a constant alpha 0
    ms.quad(s, 40, 300, 600, 360, rgba(CHAR, 255))
    s.bp((0x42 << 24) | 0)
    if shadows:
        s.bp((0xE2 << 24) | (4 << 12))                            # a register's alpha: 4
        s.bp((0xE3 << 24) | 0)
        alpha_from(s, 1, 7)
        for mode, which in ((0x5135, 0), (0x5935, 1)):            # all front faces, then all back faces
            s.bp((0x41 << 24) | mode)
            for i, n in enumerate(COLUMNS):
                for _ in range(n[which]):
                    ms.quad(s, column(i)[0], 120, column(i)[1], 400, 255)
        alpha_from(s, 7, 5)
    s.bp((0x41 << 24) | 0x1136)                                   # alpha = alpha AND 128
    ms.quad(s, 0, 0, 640, 480, 128)
    s.bp((0x41 << 24) | 0x56ED)                                   # colour * (1 - alpha)
    ms.quad(s, 0, 0, 640, 480, 0)
    fill_alpha(s)                                                 # for the next frame: the clear below leaves it
    s.bp((0x42 << 24) | 0)
    s.bp((0x41 << 24) | 0x54AC)
    s.bp((0x4F << 24) | 0)
    s.bp((0x50 << 24) | 0)
    s.bp((0x49 << 24) | 0)
    s.bp((0x4A << 24) | 639 | (479 << 10))
    s.bp((0x4B << 24) | (ms.XFB >> 5))
    s.bp((0x4D << 24) | (640 * 2 // 32))
    s.bp((0x51 << 24) | 0xFFFFFF)
    s.bp((0x52 << 24) | (1 << 14) | (1 << 11))                    # to the screen, then clear


def write(path):
    regs = (256 * 4, 0x1100 * 4, 256 * 4)
    out = bytearray(struct.pack('<4I', 0x31445847, *regs)) + bytes(sum(regs) + 0x2000 + ms.MEM)
    for n in range(3):
        s = ms.Stream()
        if n == 0:
            ms.setup(s)
            s.bp((0xF6 << 24) | 4)                                # swap table 0: red, green,
            s.bp((0xF7 << 24) | 14)                               # blue, alpha
        frame(s, n != 1, n == 0)
        out += struct.pack('<2I', 1, len(s.b)) + s.b
    with open(path, 'wb') as f:
        f.write(out)


def picture(path):
    d = open(path, 'rb').read()
    head = d.split(b'\n', 3)
    w, h = map(int, head[1].split())
    px = head[3]
    return w, h, lambda x, y: tuple(px[3 * (y * w + x):3 * (y * w + x) + 3])


def main():
    exe = os.path.abspath(sys.argv[1])
    os.makedirs(WORK, exist_ok=True)
    gxd = os.path.join(WORK, 'shadow.gxd')
    write(gxd)
    bad = 0
    for name, env in (('GL', {'R3V_GL': '1'}), ('GL, GPU transform', {'R3V_GL': '1', 'R3V_GL_XF': '1'}), ('software', {})):
        out = os.path.join(WORK, name.replace(', ', '_').replace(' ', '_'))
        os.makedirs(out, exist_ok=True)
        subprocess.run([exe], env=dict(os.environ, R3V_OUT=out, R3V_GXREPLAY=gxd, **env), cwd=out, capture_output=True, timeout=120, check=True)
        for f in range(3):
            w, h, at = picture(os.path.join(out, 'frame%03d.ppm' % f))
            for y in (60, 200, 330, 380, 440):                    # above, in the volumes, on the character, in the volumes, below
                for i, (n, m) in enumerate(COLUMNS):
                    for x in (column(i)[0] + 20, column(i)[1] + 12):
                        inside = f != 1 and 120 < y < 400 and x < column(i)[1]
                        base = CHAR if 300 < y < 360 else BACK
                        dark = inside and n > m and base is BACK
                        want = [c * 127 / 255 if dark else c for c in base]
                        got = at(x, y * h // 480)
                        if any(abs(a - b) > 2 for a, b in zip(got, want)):
                            bad += 1
                            if bad < 10:
                                print('FAIL %s frame %d at %d,%d (%d front, %d back faces): %s, want %s' % (name, f, x, y, n, m, got, [round(c) for c in want]))
    print('ok' if not bad else 'FAILED (%d points)' % bad)
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
