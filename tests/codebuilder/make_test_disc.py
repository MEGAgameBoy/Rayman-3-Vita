#!/usr/bin/env python3
"""A tiny made-up GameCube disc image for testing the code builder (build_code.py
--test-disc) on machines without the game: a disc header with Rayman 3's ID and a
program of a few functions written by hand below. Nothing in it is from the game.

    python3 make_test_disc.py out.iso [nkit|usa|rvz|pc|gc]    (the variants must be refused)
"""

import struct
import sys

# a few instructions per function, one 32-bit word each
CODE = [
    # 80003100: entry: a stack frame, calls the three others in turn
    0x9421FFF0, 0x7C0802A6, 0x90010014,         # stwu r1,-16(r1); mflr r0; stw r0,20(r1)
    0x3860000A, 0x48000025,                     # li r3,10; bl 80003134
    0x48000041, 0x48000055,                     # bl 80003154; bl 8000316C
    0x80010014, 0x7C0803A6, 0x38210010, 0x4E800020,   # lwz r0,20(r1); mtlr r0; addi r1,r1,16; blr
    0x60000000, 0x60000000,
    # 80003134: sums r3 down to 0
    0x38800000, 0x7C841A14, 0x3463FFFF, 0x4082FFF8, 0x7C832378, 0x4E800020,   # loop; mr r3,r4; blr
    0x60000000, 0x60000000,
    # 80003154: floats: f1 = f1 * f1 + f1, stored and loaded
    0xEC2100B2 & 0xFFFFFFFF, 0xEC21082A, 0xD021FFF8, 0xC021FFF8, 0x4E800020, 0x60000000,
    # 8000316C: calls through a pointer when it isn't zero
    0x9421FFF0, 0x7C0802A6, 0x90010014, 0x2C030000, 0x41820010,
    0x3D808000, 0x618C3134, 0x7D8903A6, 0x80010014, 0x7C0803A6, 0x38210010, 0x4E800020,
]


def dol():
    text = b"".join(struct.pack(">I", w) for w in CODE)
    text += b"\0" * (-len(text) % 32)
    data = b"made up for testing\0".ljust(32, b"\0")
    hdr = bytearray(0x100)
    struct.pack_into(">I", hdr, 0x00, 0x100)                  # text 0: file offset, address, size
    struct.pack_into(">I", hdr, 0x48, 0x80003100)
    struct.pack_into(">I", hdr, 0x90, len(text))
    struct.pack_into(">I", hdr, 0x1C, 0x100 + len(text))      # data 0
    struct.pack_into(">I", hdr, 0x64, 0x80004000)
    struct.pack_into(">I", hdr, 0xAC, len(data))
    struct.pack_into(">I", hdr, 0xD8, 0x80005000)             # bss
    struct.pack_into(">I", hdr, 0xDC, 0x100)
    struct.pack_into(">I", hdr, 0xE0, 0x80003100)             # entry point
    return bytes(hdr) + text + data


def main():
    out, kind = sys.argv[1], (sys.argv[2:] or [""])[0]
    d = dol()
    fst = struct.pack(">III", 0x01000000, 0, 2) + struct.pack(">III", 0, 0x20000, 16) + b"readme.txt\0"
    img = bytearray(0x21000)
    img[0:6] = {"usa": b"GRHE41", "gc": b"GTST01"}.get(kind, b"GRHP41")
    img[0x1C:0x20] = b"\xc2\x33\x9f\x3d"
    img[0x20:0x20 + 14] = b"Made-up game\0\0"
    struct.pack_into(">IIII", img, 0x420, 0x2440, 0x1000, len(fst), len(fst))
    img[0x1000:0x1000 + len(fst)] = fst
    img[0x2440:0x2440 + len(d)] = d
    img[0x20000:0x20010] = b"nothing in here "
    if kind == "nkit":
        img[0x200:0x204] = b"NKIT"
    if kind == "rvz":
        img[0:4] = b"RVZ\x01"
    if kind == "pc":
        img[0:0x440] = bytes(0x440)
        img[0x8001:0x8006] = b"CD001"
    with open(out, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    main()
