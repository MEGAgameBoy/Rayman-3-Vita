#!/usr/bin/env python3
"""Build and run the guest-thread switching test (see threads.c)."""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = '/tmp/r3v_tests/gcthreads'
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tests', 'gcdemo'))
from elf2dol import elf2dol  # noqa: E402
from mkgcm import build as mkgcm  # noqa: E402
from run import run, read_ppm, build_runtime  # noqa: E402


def main():
    os.makedirs(WORK, exist_ok=True)
    elf, dol, iso = (os.path.join(WORK, n) for n in ('t.elf', 'main.dol', 't.iso'))
    run(['powerpc-linux-gnu-gcc', '-O2', '-mcpu=750', '-nostdlib', '-ffreestanding', '-fno-pic', '-no-pie',
         '-mno-sdata', '-fno-stack-protector', '-fno-asynchronous-unwind-tables',
         '-Wl,-T,' + os.path.join(ROOT, 'tests', 'gcdemo', 'link.ld'), os.path.join(HERE, 'threads.c'), '-lgcc', '-o', elf])
    elf2dol(elf, dol)
    mkgcm('R3VT02', iso, dol, [])
    syms = {}
    for line in run(['powerpc-linux-gnu-nm', elf]).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            syms[parts[2]] = int(parts[0], 16)
    cfg = os.path.join(WORK, 'cfg.toml')
    with open(cfg, 'w') as f:
        f.write('[hle]\n')
        f.write(f'savepoints = [0x{syms["OSSaveContext"]:08X}]\n')
        f.write('[hooks]\n')
        f.write(f'0x{syms["OSLoadContext"]:08X} = "hle_OSLoadContext"\n')
    gen = os.path.join(WORK, 'gen')
    env = dict(os.environ, PYTHONPATH=os.path.join(ROOT, 'tools'))
    run([sys.executable, '-m', 'gekkorecomp.recomp', dol, gen, '--config', cfg, '--quiet'], env=env)
    exe = os.path.join(WORK, 'threads_headless')
    build_runtime(gen, exe)
    out = os.path.join(WORK, 'frames')
    os.makedirs(out, exist_ok=True)
    r = subprocess.run([exe, iso], capture_output=True, text=True, timeout=60,
                       env=dict(os.environ, R3V_FRAMES='1', R3V_OUT=out))
    if r.returncode:
        print(f'FAIL gcthreads: rc={r.returncode}\n{r.stderr[-2000:]}')
        return 1
    w, h, px = read_ppm(os.path.join(out, 'frame000.ppm'))
    c = px(320, 240)
    if c == (0x20, 0xC0, 0x00):
        print('PASS gcthreads: cooperative switches, new-thread start, interrupt preemption and resume')
        return 0
    print(f'FAIL gcthreads: result colour {c} (failure code 0x{c[2]:02x})')
    return 1


if __name__ == '__main__':
    sys.exit(main())
