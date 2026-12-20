#!/usr/bin/env python3
"""Checks the merged game code (ld -r output) and writes the game code file.

usage: make_code_file.py r3v_code.elf xl_imports.txt r3v_code.bin

The self-translating program loads this file instead of translating the game
(runtime/src/gc/xl_module.c). It can only link the names listed in
xl_imports.txt and apply the relocation types below, so a file needing anything
else is refused here, on the PC, with the reason. The file is made from your own
disc: keep it to yourself."""
import shutil
import struct
import sys

SUPPORTED = {0: 'NONE', 2: 'ABS32', 3: 'REL32', 10: 'THM_CALL', 28: 'CALL', 29: 'JUMP24', 30: 'THM_JUMP24',
             38: 'TARGET1', 40: 'V4BX', 43: 'MOVW_ABS_NC', 44: 'MOVT_ABS', 47: 'THM_MOVW_ABS_NC',
             48: 'THM_MOVT_ABS', 51: 'THM_JUMP19'}
CODE_LIMIT = 15 << 20      # the program reserves 16 MB of executable memory


def fail(msg):
    sys.exit('make_code_file: ' + msg)


def main():
    elf_path, list_path, out_path = sys.argv[1:4]
    names = set()
    for line in open(list_path):
        line = line.split('#', 1)[0].split()
        if line:
            names.add(line[0])
    d = open(elf_path, 'rb').read()
    if d[:6] != b'\x7fELF\x01\x01':
        fail('%s is not a 32-bit little-endian ELF file' % elf_path)
    etype, machine = struct.unpack_from('<HH', d, 16)
    if etype != 1 or machine != 40:
        fail('%s is not an ARM relocatable object' % elf_path)
    shoff, = struct.unpack_from('<I', d, 32)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 46)
    sh = [struct.unpack_from('<10I', d, shoff + i * shentsize) for i in range(shnum)]
    shstr = sh[shstrndx]

    def secname(i):
        o = shstr[4] + sh[i][0]
        return d[o:d.index(b'\0', o)].decode()

    code = 0
    symtab = None
    for i, s in enumerate(sh):
        if s[1] == 2:
            symtab = i
        if s[2] & 2 and s[2] & 4:          # SHF_ALLOC | SHF_EXECINSTR
            code += s[5]
        if s[2] & 2 and secname(i).startswith('.ARM.ex'):
            fail('unwind tables in %s: compile with -fno-unwind-tables' % secname(i))
    if symtab is None:
        fail('no symbol table')
    st = sh[symtab]
    strs = sh[st[6]]
    syms = []
    for k in range(st[5] // 16):
        name, value, size, info, other, shndx = struct.unpack_from('<IIIBBH', d, st[4] + 16 * k)
        o = strs[4] + name
        syms.append((d[o:d.index(b'\0', o)].decode() if name else '', shndx, info))
    missing = sorted({n for n, shndx, _ in syms if shndx == 0 and n and n not in names})
    if missing:
        fail('the generated code needs names the program does not provide: %s\n'
             '(add them to runtime/src/gc/xl_imports.txt and rebuild the program too)' % ', '.join(missing))
    if any(shndx == 0xFFF2 for _, shndx, _ in syms):
        fail('common symbols: compile with -fno-common')
    bad = {}
    for s in sh:
        if s[1] != 9:                       # SHT_REL
            continue
        if not sh[s[7]][2] & 2:             # relocations of a section that is not loaded
            continue
        for r in range(s[5] // 8):
            _, info = struct.unpack_from('<II', d, s[4] + 8 * r)
            if info & 0xFF not in SUPPORTED:
                bad[info & 0xFF] = bad.get(info & 0xFF, 0) + 1
        if s[1] == 4:
            fail('RELA relocations are not supported')
    if bad:
        fail('relocation types the program cannot apply: %s' % bad)
    if code > CODE_LIMIT:
        fail('%d KB of code: more than the program can load (%d KB)' % (code >> 10, CODE_LIMIT >> 10))
    shutil.copyfile(elf_path, out_path)
    imports = sorted({n for n, shndx, _ in syms if shndx == 0 and n})
    print('make_code_file: %s, %d KB of code, %d runtime links' % (out_path, code >> 10, len(imports)))


if __name__ == '__main__':
    main()
