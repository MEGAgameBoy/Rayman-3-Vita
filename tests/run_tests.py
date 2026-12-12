#!/usr/bin/env python3
"""Differential tests: qemu-ppc (reference) vs gekkorecomp output (subject).

For each tests/ppc/*.c and each generated random-instruction test:
  1. build a PowerPC ELF with powerpc-linux-gnu-gcc
  2. run it under qemu-ppc -cpu 750 -> expected stdout
  3. recompile it with gekkorecomp, build with the host compiler + harness
  4. run it -> actual stdout; the two must be identical

Known-answer tests for the Gekko-only instructions (paired singles,
quantized loads/stores) live in tests/ps and do not use qemu, which does not
implement them.
"""
import argparse
import os
import subprocess
import sys
import shutil

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOLS = os.path.join(ROOT, 'tools')
RUNTIME = os.path.join(ROOT, 'runtime')
CROSS = 'powerpc-linux-gnu-gcc'
CFLAGS_PPC = ['-O2', '-mcpu=750', '-static', '-nostdlib', '-ffreestanding', '-fno-pic', '-no-pie',
              '-fno-stack-protector', '-fno-reorder-blocks-and-partition', '-fno-asynchronous-unwind-tables',
              '-mno-sdata']


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def build_subject(elf, work, opt='-O1'):
    gen = os.path.join(work, 'gen')
    if os.path.exists(gen):
        shutil.rmtree(gen)
    env = dict(os.environ, PYTHONPATH=TOOLS)
    r = run([sys.executable, '-m', 'gekkorecomp.recomp', elf, gen, '--quiet'], env=env)
    if r.returncode:
        raise RuntimeError('recomp failed:\n' + r.stderr)
    exe = os.path.join(work, 'subject')
    srcs = sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c'))
    cmd = ['gcc', opt, '-std=gnu11', '-DGK_FLAT_MEMORY', '-w', '-I', os.path.join(RUNTIME, 'include'), '-I', gen,
           os.path.join(ROOT, 'tests', 'harness.c'), os.path.join(RUNTIME, 'src', 'cpu.c'), *srcs,
           '-lm', '-o', exe]
    r = run(cmd)
    if r.returncode:
        raise RuntimeError('host build failed:\n' + r.stderr[:4000])
    with open(os.path.join(gen, 'report.txt')) as f:
        report = f.read()
    return exe, report


DUMP_NAMES = (['r%d' % i for i in range(32)] + ['cr', 'xer', 'ctr', 'pad'] +
              [f'f{i // 2}{".hi" if i % 2 == 0 else ".lo"}' for i in range(64)] +
              [f'scratch+{4 * i}' for i in range(32)])


def describe_binary_diff(ref, sub):
    import struct
    rec = 400 + 128
    for off in range(0, min(len(ref), len(sub)) - 3, 4):
        if ref[off:off + 4] != sub[off:off + 4]:
            blk, w = divmod(off, rec)
            name = DUMP_NAMES[w // 4] if w // 4 < len(DUMP_NAMES) else f'word{w // 4}'
            a = struct.unpack('>I', ref[off:off + 4])[0]
            b = struct.unpack('>I', sub[off:off + 4])[0]
            return f'block {blk} {name}: expected {a:08x} got {b:08x}'
    return f'length {len(ref)} vs {len(sub)}'


def diff_test(name, elf, work, show=False):
    ref = subprocess.run(['qemu-ppc', '-cpu', '750', elf], capture_output=True, timeout=120)
    if ref.returncode:
        return False, f'qemu failed rc={ref.returncode}: {ref.stderr[:500]!r}'
    exe, report = build_subject(elf, work)
    sub = subprocess.run([exe, elf], capture_output=True, timeout=120)
    if sub.returncode:
        return False, f'subject rc={sub.returncode}: {sub.stderr[:500]!r}'
    if sub.stdout != ref.stdout:
        if name.startswith('rand_'):
            return False, describe_binary_diff(ref.stdout, sub.stdout)
        rl, sl = ref.stdout.decode('latin-1').splitlines(), sub.stdout.decode('latin-1').splitlines()
        bad = [f'  line {k}: expected {a!r} got {b!r}' for k, (a, b) in enumerate(zip(rl, sl)) if a != b]
        if len(rl) != len(sl):
            bad.append(f'  line count {len(rl)} vs {len(sl)}')
        return False, f'{len(bad)} mismatching lines\n' + '\n'.join(bad[:20])
    nfunc = next((l for l in report.splitlines() if l.startswith('functions:')), '')
    njt = next((l for l in report.splitlines() if l.startswith('jump tables:')), '')
    return True, f'{len(ref.stdout)} bytes match ({nfunc}, {njt})'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', default='/tmp/r3v_tests')
    ap.add_argument('--random', type=int, default=6, help='number of random-instruction programs')
    ap.add_argument('--seed', type=int, default=1)
    args = ap.parse_args()
    os.makedirs(args.work, exist_ok=True)
    sys.path.insert(0, os.path.join(ROOT, 'tests'))
    import gen_random

    cases = []
    for f in sorted(os.listdir(os.path.join(ROOT, 'tests', 'ppc'))):
        if f.endswith('.c'):
            cases.append((f[:-2], os.path.join(ROOT, 'tests', 'ppc', f)))
    for k in range(args.random):
        for kind in ('int', 'fp', 'branch'):
            src = os.path.join(args.work, f'rand_{kind}_{k}.S')
            with open(src, 'w') as fh:
                fh.write(gen_random.program(kind, args.seed * 1000 + k))
            cases.append((f'rand_{kind}_{k}', src))

    failed = 0
    for name, src in cases:
        work = os.path.join(args.work, name)
        os.makedirs(work, exist_ok=True)
        elf = os.path.join(work, name + '.elf')
        r = run([CROSS, *CFLAGS_PPC, src, '-lgcc', '-o', elf])
        if r.returncode:
            print(f'FAIL {name}: cross build\n{r.stderr[:2000]}')
            failed += 1
            continue
        try:
            ok, msg = diff_test(name, elf, work)
        except Exception as e:
            ok, msg = False, str(e)
        print(f'{"PASS" if ok else "FAIL"} {name}: {msg}')
        failed += not ok
    print(f'\n{len(cases) - failed}/{len(cases)} passed')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
