#!/usr/bin/env python3
"""Convert a 32-bit big-endian PowerPC ELF (linked for 0x8000xxxx) to a DOL."""
import struct
import sys


def elf2dol(elf_path, dol_path):
    raw = open(elf_path, 'rb').read()
    entry = struct.unpack_from('>I', raw, 24)[0]
    shoff = struct.unpack_from('>I', raw, 32)[0]
    shentsize, shnum = struct.unpack_from('>HH', raw, 46)
    text, data, bss_lo, bss_hi = [], [], None, None
    for i in range(shnum):
        name, typ, flags, addr, off, size = struct.unpack_from('>6I', raw, shoff + i * shentsize)
        if not (flags & 2) or size == 0:
            continue
        if typ == 8:
            bss_lo = addr if bss_lo is None else min(bss_lo, addr)
            bss_hi = addr + size if bss_hi is None else max(bss_hi, addr + size)
            continue
        (text if flags & 4 else data).append((addr, raw[off:off + size]))
    if len(text) > 7 or len(data) > 11:
        raise SystemExit('too many sections for a DOL')
    out = bytearray(0x100)
    pos = 0x100
    for idx, (addr, blob) in enumerate(text + data):
        slot = idx if idx < len(text) else 7 + (idx - len(text))
        blob = blob + b'\0' * (-len(blob) % 32)
        struct.pack_into('>I', out, 4 * slot, pos)
        struct.pack_into('>I', out, 0x48 + 4 * slot, addr)
        struct.pack_into('>I', out, 0x90 + 4 * slot, len(blob))
        out += blob
        pos += len(blob)
    struct.pack_into('>III', out, 0xD8, bss_lo or 0, (bss_hi - bss_lo) if bss_lo else 0, entry)
    open(dol_path, 'wb').write(out)


if __name__ == '__main__':
    elf2dol(sys.argv[1], sys.argv[2])
