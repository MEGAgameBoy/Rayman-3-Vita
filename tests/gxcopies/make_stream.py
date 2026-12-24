#!/usr/bin/env python3
"""Make a frame dump (.gxd) that tests copies of the EFB to textures.

A made-up GX command stream (no game data), replayed by the desktop build with
R3V_GXREPLAY. Two frames, each with:
  - a textured quad (checkerboard), then a copy of a 64x64 part of it to a
    texture, a triangle elsewhere, and a quad drawn with the copy;
  - the same corner of the EFB used three times: a coloured square drawn, then
    copied, three times over (red, green, blue), and the three copies drawn
    side by side afterwards;
  - one area copied twice in a row with nothing drawn in between, both drawn with;
  - a 16x16 copy that nothing draws with;
  - the copy to the XFB with a clear.
tests/gxcopies/run.py replays it with copies made at once and made later
(R3V_DEFER_COPIES) and checks that the frames are the same.

Usage: make_stream.py out.gxd
"""
import struct
import sys

MEM = 0x01800000
TEX, COPY1, COPY2, COPY3, COPY4, COPY5, XFB = 0x100000, 0x200000, 0x210000, 0x220000, 0x230000, 0x240000, 0x400000
COPY6, COPY7 = 0x250000, 0x260000


class Stream:
    def __init__(self):
        self.b = bytearray()

    def u8(self, v): self.b += struct.pack('>B', v & 0xFF)
    def u16(self, v): self.b += struct.pack('>H', v & 0xFFFF)
    def u32(self, v): self.b += struct.pack('>I', v & 0xFFFFFFFF)
    def f32(self, v): self.b += struct.pack('>f', v)
    def bp(self, v): self.u8(0x61); self.u32(v)
    def cp(self, reg, v): self.u8(0x08); self.u8(reg); self.u32(v)
    def xf(self, addr, v): self.u8(0x10); self.u32(addr); self.u32(v)
    def xff(self, addr, v): self.u8(0x10); self.u32(addr); self.f32(v)


def setup(s):
    """the same state as tests/gcdemo: pos xyz f32, colour rgba8, tex0 st f32"""
    s.cp(0x50, (1 << 9) | (1 << 13))
    s.cp(0x60, 1)
    s.cp(0x70, 1 | (4 << 1) | (1 << 13) | (5 << 14) | (1 << 21) | (4 << 22) | (1 << 30))
    s.cp(0x30, 0 | (60 << 6))
    s.u8(0x10); s.u32((11 << 16) | 0)
    for v in (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0):
        s.f32(v)
    s.xff(0x1020, 2.0 / 640); s.xff(0x1021, -1.0); s.xff(0x1022, -2.0 / 480)
    s.xff(0x1023, 1.0); s.xff(0x1024, -1.0); s.xff(0x1025, -1.0); s.xf(0x1026, 1)
    s.xff(0x101A, 320); s.xff(0x101B, -240); s.xff(0x101C, 16777215.0)
    s.xff(0x101D, 320 + 342); s.xff(0x101E, 240 + 342); s.xff(0x101F, 16777215.0)
    s.xf(0x1009, 1)
    s.xf(0x100E, 1); s.xf(0x1010, 1)
    s.xf(0x103F, 1)
    s.xf(0x1040, (5 << 7))
    s.bp((0x20 << 24) | 342 | (342 << 12))
    s.bp((0x21 << 24) | (479 + 342) | ((639 + 342) << 12))
    s.bp((0x40 << 24) | 0)
    s.bp((0x41 << 24) | 0x18)
    s.bp((0xF3 << 24) | (7 << 16) | (7 << 19))
    s.bp((0x80 << 24) | 1 | (1 << 2))


def texture(s, addr, w, h):
    """texture map 0: RGB565 at addr"""
    s.bp((0x88 << 24) | (w - 1) | ((h - 1) << 10) | (4 << 20))
    s.bp((0x94 << 24) | (addr >> 5))


def tev_textured(s):
    s.bp((0x00 << 24) | 1 | (1 << 4) | (0 << 10) | (0 << 14))
    s.bp((0xC0 << 24) | 15 | (10 << 4) | (8 << 8) | (15 << 12) | (1 << 19))
    s.bp((0xC1 << 24) | (7 << 4) | (5 << 7) | (4 << 10) | (7 << 13) | (1 << 19))
    s.bp((0x28 << 24) | (1 << 6))


def tev_colour(s):
    s.bp((0x00 << 24) | 1 | (1 << 4) | (0 << 10) | (0 << 14))
    s.bp((0xC0 << 24) | 10 | (15 << 4) | (15 << 8) | (15 << 12) | (1 << 19))
    s.bp((0xC1 << 24) | 5 | (7 << 4) | (7 << 7) | (7 << 10) | (1 << 19))
    s.bp((0x28 << 24) | 0)


def vtx(s, x, y, rgba, u, v):
    s.f32(x); s.f32(y); s.f32(-0.5); s.u32(rgba); s.f32(u); s.f32(v)


def quad(s, x0, y0, x1, y1, rgba=0xFFFFFFFF, rep=1.0):
    s.u8(0x80); s.u16(4)
    vtx(s, x0, y0, rgba, 0, 0)
    vtx(s, x1, y0, rgba, rep, 0)
    vtx(s, x1, y1, rgba, rep, rep)
    vtx(s, x0, y1, rgba, 0, rep)


def copy_tex(s, x, y, w, h, dst, clear=False):
    s.bp((0x49 << 24) | x | (y << 10))
    s.bp((0x4A << 24) | (w - 1) | ((h - 1) << 10))
    s.bp((0x4B << 24) | (dst >> 5))
    s.bp((0x4D << 24) | (w * 2 // 32))
    s.bp((0x52 << 24) | (4 << 4) | ((1 << 11) if clear else 0))


def frame(s, n):
    tev_textured(s)
    texture(s, TEX, 64, 64)
    quad(s, 40, 40, 296, 296, rep=2.0)
    copy_tex(s, 72, 72, 64, 64, COPY1)
    tev_colour(s)
    s.u8(0x90); s.u16(3)
    vtx(s, 360 + n * 8, 60, 0xFF0000FF, 0, 0)
    vtx(s, 600, 300, 0x00FF00FF, 0, 0)
    vtx(s, 360, 300, 0x0000FFFF, 0, 0)
    tev_textured(s)
    texture(s, COPY1, 64, 64)
    quad(s, 400, 320, 528, 448)
    for i, (c, dst) in enumerate(((0xFF2020FF, COPY2), (0x20FF20FF, COPY3), (0x2020FFFF, COPY4))):
        tev_colour(s)
        quad(s, 0, 400, 16, 416, c)
        copy_tex(s, 0, 400, 16, 16, dst)
    tev_textured(s)
    for i, dst in enumerate((COPY2, COPY3, COPY4)):
        texture(s, dst, 16, 16)
        quad(s, 100 + 40 * i, 400, 132 + 40 * i, 432)
    # one area copied twice in a row, nothing drawn in between (as the game does)
    tev_colour(s)
    quad(s, 40, 440, 56, 456, 0xFF20FFFF)
    copy_tex(s, 40, 440, 16, 16, COPY6)
    copy_tex(s, 40, 440, 16, 16, COPY7)
    tev_textured(s)
    texture(s, COPY7, 16, 16)
    quad(s, 240, 440, 272, 472)
    texture(s, COPY6, 16, 16)
    quad(s, 280, 440, 312, 472)
    copy_tex(s, 600, 20, 16, 16, COPY5)
    s.bp((0x49 << 24) | 0)
    s.bp((0x4A << 24) | 639 | (479 << 10))
    s.bp((0x4B << 24) | (XFB >> 5))
    s.bp((0x4D << 24) | (640 * 2 // 32))
    s.bp((0x4F << 24) | (0xFF << 8) | 0x10)
    s.bp((0x50 << 24) | ((0x20 + n * 0x10) << 8) | 0x40)
    s.bp((0x51 << 24) | 0xFFFFFF)
    s.bp((0x52 << 24) | (1 << 14) | (1 << 11))


def checkerboard():
    """64x64 RGB565 (8x8 cells, two colours), in 4x4 tiles"""
    a, b = 0xFC00, 0x0410
    out = bytearray()
    for ty in range(16):
        for tx in range(16):
            for y in range(4):
                for x in range(4):
                    px, py = tx * 4 + x, ty * 4 + y
                    out += struct.pack('>H', a if ((px // 8) + (py // 8)) & 1 else b)
    return bytes(out)


def main():
    mem = bytearray(MEM)
    t = checkerboard()
    mem[TEX:TEX + len(t)] = t
    cpr, xfr, bpr = bytearray(256 * 4), bytearray(0x1100 * 4), bytearray(256 * 4)
    tlut = bytearray(0x2000)
    out = bytearray(struct.pack('<4I', 0x31445847, len(cpr), len(xfr), len(bpr)))
    out += cpr + xfr + bpr + tlut + mem
    for n in range(2):
        s = Stream()
        if n == 0:
            setup(s)
        frame(s, n)
        out += struct.pack('<2I', 1, len(s.b)) + s.b
    with open(sys.argv[1], 'wb') as f:
        f.write(out)


if __name__ == '__main__':
    main()
