#!/usr/bin/env python3
"""Sanity checks on the linked Vita ELF, before it becomes eboot.bin.

A Vita module can be loaded at any address, so everything that holds an
absolute address needs a relocation. ld's long-branch veneers (needed once the
code is bigger than the 16 MB reach of a Thumb branch) hold the target address
as a literal word without one, unless the link used --pic-veneer (VitaSDK's
binutils makes that the default). A module with such veneers jumps to the
wrong place as soon as it is loaded anywhere but its link address; the first
r3vita VPK crashed in _start that way.

Checks:
  - no veneer loads an absolute literal into pc
  - load segments start on 64 KiB boundaries

usage: check_vita_elf.py r3vita.elf
"""
import struct
import sys

try:
    from elftools.elf.elffile import ELFFile
except ImportError:
    sys.exit("check_vita_elf.py needs pyelftools: sudo apt-get install python3-pyelftools "
             "(or pip install pyelftools)")

ARM_LDR_PC_LIT = 0xE51FF004            # ldr pc, [pc, #-4]
THUMB2_LDR_PC_LIT = (0xF85F, 0xF000)   # ldr.w pc, [pc, #-0]


def main(path):
    bad = []
    with open(path, 'rb') as f:
        elf = ELFFile(f)
        text = elf.get_section_by_name('.text')
        base, data = text['sh_addr'], text.data()
        symtab = elf.get_section_by_name('.symtab')
        nstubs = 0
        for sym in symtab.iter_symbols():
            n = sym.name
            if not (n.endswith('_veneer') or n.endswith('_from_thumb') or n.endswith('_from_arm')):
                continue
            nstubs += 1
            off = (sym['st_value'] & ~1) - base
            if off < 0 or off + 16 > len(data):
                continue
            chunk = data[off:off + 16]
            words = struct.unpack('<4I', chunk)
            halves = struct.unpack('<8H', chunk)
            if ARM_LDR_PC_LIT in words or any(halves[i:i + 2] == THUMB2_LDR_PC_LIT for i in range(0, 7)):
                bad.append(n)
        for seg in elf.iter_segments():
            if seg['p_type'] == 'PT_LOAD' and seg['p_vaddr'] % 0x10000:
                print(f'error: load segment at {seg["p_vaddr"]:08x} is not 64 KiB aligned')
                bad.append('segment')
    if bad:
        print(f'error: {len(bad)} absolute-address veneers or misaligned segments '
              f'(link with -Wl,--pic-veneer): ' + ', '.join(bad[:8]))
        return 1
    print(f'{path}: {nstubs} veneers, all position-independent; segments aligned')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1]))
