#!/usr/bin/env python3
"""Turn R3V_PROF samples into a function profile.
usage: prof_report.py <executable> <samples-file> [top] [--tag 0|1|2|12]
tags: 0 other threads (GX, sound), 1 game thread, 2 game thread in an interrupt handler"""
import bisect, subprocess, sys, collections
args = sys.argv[1:]
want = None
if '--tag' in args:
    k = args.index('--tag'); want = set(int(ch) for ch in args[k + 1]); del args[k:k + 2]
exe, samples = args[0], args[1]
top = int(args[2]) if len(args) > 2 else 40
syms = []
for line in subprocess.run(['nm', '-n', '--defined-only', '-C', exe], capture_output=True, text=True).stdout.splitlines():
    parts = line.split(None, 2)
    if len(parts) == 3 and parts[1] in 'tTwW' and not parts[2].startswith('$'):
        syms.append((int(parts[0], 16), parts[2]))
# nm gives absolute addresses; samples are offsets from __executable_start
base = next((a for a, n in syms if n == '__executable_start'), None)
if base is None:
    out = subprocess.run(['nm', exe], capture_output=True, text=True).stdout
    base = next(int(l.split()[0], 16) for l in out.splitlines() if l.endswith(' __executable_start'))
addrs = [a for a, _ in syms]
out = subprocess.run(['nm', exe], capture_output=True, text=True).stdout
etext = next((int(l.split()[0], 16) for l in out.splitlines() if l.endswith(' etext') or l.endswith(' _etext')), addrs[-1])
import os
maps = []                                   # (lo, hi, path) from <samples>.maps, offsets from the executable base
if os.path.exists(samples + '.maps'):
    ml = open(samples + '.maps').read().splitlines()
    mbase = int(ml[0].split()[1], 16)
    for l in ml[1:]:
        f = l.split()
        lo, hi = (int(x, 16) for x in f[0].split('-'))
        if len(f) >= 6 and 'x' in f[1]:
            maps.append((lo - mbase, hi - mbase, f[5]))
_lscache = {}
def libsyms(path, lo):
    if path not in _lscache:
        out = subprocess.run(['nm', '-D', '-n', '--defined-only', path], capture_output=True, text=True).stdout
        _lscache[path] = [(int(l.split()[0], 16), l.split()[2]) for l in out.splitlines() if len(l.split()) == 3 and l.split()[1] in 'tTwWiI']
    return _lscache[path]
def ls_off(path, lo):
    # the executable mapping of the library starts at file offset given in maps; first mapping of the lib = its base
    first = min(l for l, h, p in maps if p == path)
    allm = [l for l in open(samples + '.maps').read().splitlines()[1:] if l.endswith(path)]
    base = min(int(l.split()[0].split('-')[0], 16) for l in allm) - mbase
    return lo - base
cnt = collections.Counter()
total = 0
tags = collections.Counter()
for l in open(samples):
    f = l.split()
    tag = int(f[1]) if len(f) > 1 else 0
    tags[tag] += 1
    if want is not None and tag not in want: continue
    off = int(f[0], 16)
    pc = off + base
    if pc < base or pc >= etext:
        hit = next(((lo, p) for lo, hi, p in maps if lo <= off < hi), None)
        lib = os.path.basename(hit[1]) if hit else None
        name = '(outside: %s)' % lib if lib else '(outside the executable: GL driver, libc)'
        if hit and '--libsyms' in sys.argv:
            ls = libsyms(hit[1], hit[0])
            if ls:
                a = [x for x, _ in ls]; j = bisect.bisect_right(a, off - hit[0] + ls_off(hit[1], hit[0])) - 1
                if j >= 0: name = '%s:%s' % (lib, ls[j][1])
        cnt[name] += 1; total += 1; continue
    i = bisect.bisect_right(addrs, pc) - 1
    cnt[syms[i][1] if i >= 0 else '?'] += 1
    total += 1
groups = collections.Counter()
for name, c in cnt.items():
    g = 'game code (f_*)' if name.startswith('f_') else ('outside' if name.startswith('(outside') else 'runtime')
    groups[g] += c
nt = sum(tags.values())
print(f'{total} samples' + ('' if not nt else '  (all: ' + ', '.join(f"{['other threads','game thread','game in interrupts'][t]} {100.0 * c / nt:.1f}%" for t, c in sorted(tags.items())) + ')'))
for g, c in groups.most_common(): print(f'  {g}: {100.0 * c / total:.1f}%')
for name, c in cnt.most_common(top): print(f'{100.0 * c / total:6.2f}%  {name}')
