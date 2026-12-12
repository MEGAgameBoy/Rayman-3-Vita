#!/usr/bin/env python3
"""Build gcdemo -> DOL -> disc image, recompile, run headless, check frames."""
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = '/tmp/r3v_tests/gcdemo'
sys.path.insert(0, os.path.join(ROOT, 'tools'))
from elf2dol import elf2dol  # noqa: E402
from mkgcm import build as mkgcm  # noqa: E402

ORANGE, TEAL = (255, 128, 0), (0, 128, 128)


def rgb565(c):
    r, g, b = c
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def expand565(v):
    r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def make_texture():
    """64x64 RGB565 checkerboard (8x8 cells), GameCube 4x4 tile order."""
    w = h = 64
    px = [[ORANGE if ((x // 8) + (y // 8)) % 2 == 0 else TEAL for x in range(w)] for y in range(h)]
    out = bytearray()
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            for y in range(4):
                for x in range(4):
                    out += struct.pack('>H', rgb565(px[by + y][bx + x]))
    return bytes(out)


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise SystemExit(f'command failed: {" ".join(cmd[:4])}...\n{r.stdout[-3000:]}\n{r.stderr[-3000:]}')
    return r


def read_ppm(path):
    data = open(path, 'rb').read()
    parts = data.split(b'\n', 3)
    w, h = map(int, parts[1].split())
    px = parts[3]
    return w, h, lambda x, y: tuple(px[3 * (y * w + x):3 * (y * w + x) + 3])


def build_runtime(gen, exe, extra_cflags=()):
    srcs = [os.path.join(ROOT, 'runtime', 'src', 'cpu.c')]
    srcs += [os.path.join(ROOT, 'runtime', 'src', 'gc', f) for f in ('hw.c', 'boot.c', 'gx.c', 'threads.c', 'rel.c')]
    srcs += [os.path.join(ROOT, 'platform', 'posix_common.c'), os.path.join(ROOT, 'platform', 'headless', 'host_headless.c')]
    srcs += sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c'))
    run(['gcc', '-O2', '-std=gnu11', '-Wall', '-Wno-unused-label', '-Wno-unused-variable', '-Wno-unused-function',
         '-I', os.path.join(ROOT, 'runtime', 'include'), '-I', gen, *extra_cflags, *srcs, '-lm', '-lpthread', '-o', exe])


def main():
    os.makedirs(WORK, exist_ok=True)
    elf, dol, iso = (os.path.join(WORK, n) for n in ('demo.elf', 'main.dol', 'demo.iso'))
    run(['powerpc-linux-gnu-gcc', '-O2', '-mcpu=750', '-nostdlib', '-ffreestanding', '-fno-pic', '-no-pie',
         '-mno-sdata', '-fno-stack-protector', '-fno-asynchronous-unwind-tables', '-Wl,-T,' + os.path.join(HERE, 'link.ld'),
         os.path.join(HERE, 'demo.c'), '-lgcc', '-o', elf])
    elf2dol(elf, dol)
    tex = os.path.join(WORK, 'tex.bin')
    open(tex, 'wb').write(make_texture())
    mkgcm('R3VT01', iso, dol, [('tex.bin', open(tex, 'rb').read())])
    gen = os.path.join(WORK, 'gen')
    env = dict(os.environ, PYTHONPATH=os.path.join(ROOT, 'tools'))
    r = run([sys.executable, '-m', 'gekkorecomp.recomp', dol, gen], env=env)
    print(r.stderr.strip().splitlines()[0])
    exe = os.path.join(WORK, 'demo_headless')
    build_runtime(gen, exe)

    ok = True
    for pad, label in ((None, 'no input'), ('0100', 'A held')):
        out = os.path.join(WORK, 'frames_' + ('a' if pad else 'none'))
        os.makedirs(out, exist_ok=True)
        e = dict(os.environ, R3V_FRAMES='3', R3V_OUT=out)
        if pad:
            e['R3V_PAD'] = pad
        r = subprocess.run([exe, iso], capture_output=True, text=True, env=e, timeout=120)
        if r.returncode:
            print(f'FAIL run ({label}): rc={r.returncode}\n{r.stderr[-2000:]}')
            return 1
        red = 0xC0 if pad else 0x10
        for k in range(3):
            w, h, px = read_ppm(os.path.join(out, f'frame{k:03d}.ppm'))
            checks = []
            t0 = expand565(rgb565(ORANGE))
            t1 = expand565(rgb565(TEAL))
            checks.append(('texel (0,0) orange', px(50, 50), t0))
            checks.append(('texel (1,0) teal', px(65, 50), t1))
            checks.append(('texel (1,1) orange', px(65, 66), t0))
            bg = (0, 0, 0) if k == 0 else (red, 0x20 + (k - 1) * 0x10, 0x40)
            checks.append(('culled triangle shows background', px(100, 440), bg))
            checks.append(('background', px(620, 460), bg))
            tri = px(400, 250)
            tri_ok = tri != bg and sum(tri) > 60 and tri[0] != tri[1]
            for name, got, want in checks:
                if got != want:
                    ok = False
                    print(f'FAIL frame {k} ({label}) {name}: got {got} want {want}')
            if not tri_ok:
                ok = False
                print(f'FAIL frame {k} ({label}) shaded triangle: got {tri}')
        print(f'{"PASS" if ok else "FAIL"} gcdemo ({label}): 3 frames rendered and checked')
    # scripted input: A held only while frame 1 is being drawn -> its clear
    # colour shows as frame 2's background, frame 3 is back to normal
    out = os.path.join(WORK, 'frames_script')
    os.makedirs(out, exist_ok=True)
    r = subprocess.run([exe, iso], capture_output=True, text=True, timeout=120,
                       env=dict(os.environ, R3V_FRAMES='4', R3V_OUT=out, R3V_PAD_SCRIPT='1:A,2:-'))
    sok = r.returncode == 0
    if sok:
        reds = [read_ppm(os.path.join(out, f'frame{k:03d}.ppm'))[2](620, 460)[0] for k in (2, 3)]
        sok = reds == [0xC0, 0x10]
        if not sok:
            print(f'FAIL scripted pad: frame 2/3 red channel {reds}, want [192, 16]')
    print(f'{"PASS" if sok else "FAIL"} gcdemo (scripted input): A held for exactly one frame')
    return 0 if ok and sok else 1


if __name__ == '__main__':
    sys.exit(main())
