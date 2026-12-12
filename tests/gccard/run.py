#!/usr/bin/env python3
"""Build and run the memory card protocol test (see card.c)."""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = '/tmp/r3v_tests/gccard'
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tests', 'gcdemo'))
from elf2dol import elf2dol  # noqa: E402
from mkgcm import build as mkgcm  # noqa: E402
from run import run, read_ppm, build_runtime  # noqa: E402


def main():
    os.makedirs(WORK, exist_ok=True)
    elf, dol, iso = (os.path.join(WORK, n) for n in ('c.elf', 'main.dol', 'c.iso'))
    run(['powerpc-linux-gnu-gcc', '-O2', '-mcpu=750', '-nostdlib', '-ffreestanding', '-fno-pic', '-no-pie',
         '-mno-sdata', '-fno-stack-protector', '-fno-asynchronous-unwind-tables',
         '-Wl,-T,' + os.path.join(ROOT, 'tests', 'gcdemo', 'link.ld'), os.path.join(HERE, 'card.c'), '-lgcc', '-o', elf])
    elf2dol(elf, dol)
    mkgcm('R3VT03', iso, dol, [])
    gen = os.path.join(WORK, 'gen')
    env = dict(os.environ, PYTHONPATH=os.path.join(ROOT, 'tools'))
    run([sys.executable, '-m', 'gekkorecomp.recomp', dol, gen, '--quiet'], env=env)
    exe = os.path.join(WORK, 'card_headless')
    build_runtime(gen, exe)
    out = os.path.join(WORK, 'out')
    os.makedirs(out, exist_ok=True)
    card = os.path.join(out, 'MemoryCardA.raw')
    if os.path.exists(card):
        os.remove(card)
    r = subprocess.run([exe, iso], capture_output=True, text=True, timeout=60,
                       env=dict(os.environ, R3V_FRAMES='1', R3V_OUT=out))
    if r.returncode:
        print(f'FAIL gccard: rc={r.returncode}\n{r.stderr[-2000:]}')
        return 1
    c = read_ppm(os.path.join(out, 'frame000.ppm'))[2](320, 240)
    ok = c == (0x20, 0xC0, 0x00)
    if not ok:
        print(f'FAIL gccard: result colour {c} (failed step {c[2]})')
    img = open(card, 'rb').read() if os.path.exists(card) else b''
    want = bytes((i * 7 + 3) & 0xFF for i in range(128))
    def header_ok(h):          # a new card is formatted: CARDFormat header with valid checksums
        c = ci = 0
        for i in range(0, 0x1FC, 2):
            w = h[i] << 8 | h[i + 1]
            c = (c + w) & 0xFFFF
            ci = (ci + (~w & 0xFFFF)) & 0xFFFF
        c, ci = (0 if c == 0xFFFF else c), (0 if ci == 0xFFFF else ci)
        return h[0x22:0x24] == b'\x00\x04' and h[0x1FC:0x200] == bytes([c >> 8, c & 255, ci >> 8, ci & 255])
    disk_ok = (len(img) == 512 * 1024 and img[0x2000:0x2080] == want and img[0x2080:0x2100] == want
               and img[0x2100:0x4000] == b'\xff' * (0x4000 - 0x2100) and header_ok(img[0:0x200]))
    if not disk_ok:
        print('FAIL gccard: card image on disk does not hold the written pages')
    if ok and disk_ok:
        print('PASS gccard: ID, status, interrupts, erase, program, read back, saved to the card image')
    return 0 if ok and disk_ok else 1


if __name__ == '__main__':
    sys.exit(main())
