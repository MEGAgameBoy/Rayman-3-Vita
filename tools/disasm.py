#!/usr/bin/env python3
"""Disassemble guest code from a DOL by address (needs binutils-powerpc-linux-gnu).

usage: disasm.py main.dol ADDRESS [COUNT]       e.g. dis.py main.dol 0x8006CE94 40
"""
import os
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gekkorecomp.binfile import load  # noqa: E402


def main():
    img = load(sys.argv[1])
    start = int(sys.argv[2], 0)
    n = int(sys.argv[3], 0) if len(sys.argv) > 3 else 32
    words = [img.read32(start + 4 * i) or 0 for i in range(n)]
    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(b''.join(struct.pack('>I', w) for w in words))
        path = f.name
    out = subprocess.run(['powerpc-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'powerpc:750', '-M750cl',
                          '-EB', f'--adjust-vma={start}', path], capture_output=True, text=True).stdout
    os.unlink(path)
    for line in out.splitlines()[7:]:
        p = line.split('\t')
        if len(p) >= 3:
            print(p[0].strip(), p[2])


if __name__ == '__main__':
    main()
