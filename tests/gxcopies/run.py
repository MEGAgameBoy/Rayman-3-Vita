#!/usr/bin/env python3
"""Copies of the EFB to textures made at once and made later must give the same frames.

Usage: run.py path/to/r3vita_headless   (a desktop build with the GL renderer)

Makes the stream of make_stream.py, replays it with R3V_DEFER_COPIES=0 (each copy
at once) and =1 (small copies wait, made before anything that could change what
they copy), and compares the frames. With =2 (they also wait past draws over
their area) the corner of the EFB used three times must come out differently:
that is what the setting trades for speed. With R3V_COPY_EVERY=2 a copy repeated
from the frame before is left out every other frame; the areas this stream copies
do not change, so the frames stay the same.
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = '/tmp/r3v_tests/gxcopies'


def replay(exe, mode, every=1):
    out = os.path.join(WORK, 'mode%d_every%d' % (mode, every))
    os.makedirs(out, exist_ok=True)
    env = dict(os.environ, R3V_GL='1', R3V_DEFER_COPIES=str(mode), R3V_COPY_EVERY=str(every), R3V_OUT=out,
               R3V_GXREPLAY=os.path.join(WORK, 'copies.gxd'))
    log = subprocess.run([exe], env=env, capture_output=True, text=True, timeout=120).stderr
    if 'GL renderer' not in log:
        sys.exit('no GL renderer in this build (EGL/GLESv2 missing?)')
    frames = [open(os.path.join(out, 'frame%03d.ppm' % i), 'rb').read() for i in range(2)]
    later = [l for l in log.splitlines() if 'copies made later' in l]
    return frames, later[0] if later else ''


def main():
    exe = sys.argv[1]
    os.makedirs(WORK, exist_ok=True)
    subprocess.run([sys.executable, os.path.join(HERE, 'make_stream.py'), os.path.join(WORK, 'copies.gxd')], check=True)
    f0, _ = replay(exe, 0)
    f1, l1 = replay(exe, 1)
    f2, l2 = replay(exe, 2)
    f3, l3 = replay(exe, 1, every=2)
    ok = True
    # the area copied twice in a row: both copies wait together
    m = re.search(r'copies made later: (\d+), in (\d+) groups', l1)
    if not m or int(m.group(2)) >= int(m.group(1)):
        print('FAIL: with R3V_DEFER_COPIES=1 no two copies were made together'); ok = False
    # R3V_COPY_EVERY=2: repeated copies are left out on the second frame; the
    # copied areas hold the same picture in both frames, so the frames stay the same
    if not re.search(r'; [1-9]\d* left out', l3):
        print('FAIL: with R3V_COPY_EVERY=2 no copy was left out'); ok = False
    if f3 != f0:
        print('FAIL: R3V_COPY_EVERY=2 changed the frames of this stream'); ok = False
    if not l1:
        print('FAIL: with R3V_DEFER_COPIES=1 no copy waited'); ok = False
    if f1 != f0:
        print('FAIL: copies made later (1) changed the frames'); ok = False
    if f2 == f0:
        print('FAIL: R3V_DEFER_COPIES=2 should change the frames of this stream'); ok = False
    print(l1.replace('[r3vita] ', '  1: '))
    print(l2.replace('[r3vita] ', '  2: '))
    print(l3.replace('[r3vita] ', '  1, every 2: '))
    print('ok' if ok else 'FAILED')
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
