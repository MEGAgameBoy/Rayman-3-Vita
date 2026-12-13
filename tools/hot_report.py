#!/usr/bin/env python3
"""Names the hot loops of a device log.

The runtime logs, every 5 seconds, where the game thread was found at loop
back-edges ("perf:   game loops (N samples): +OFFSET PCT% ..."), as offsets
from the runtime function gk_irq. Given the binary that produced the log (the
Vita build's r3vita.velf, or the desktop executable), this turns each offset
into the recompiled function it falls in (f_XXXXXXXX = the game's address) and
sums the shares over the whole log.

    python3 tools/hot_report.py build-vita/r3vita.velf log.txt [--from LINE]
"""
import bisect
import re
import subprocess
import sys


def symbols(binary):
    nm = 'arm-vita-eabi-nm' if binary.endswith('.velf') else 'nm'
    out = subprocess.run([nm, '-n', binary], capture_output=True, text=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[1] in 'tTwW':
            addrs.append(int(p[0], 16) & ~1)
            names.append(p[2])
    return addrs, names


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    binary, log = sys.argv[1], sys.argv[2]
    start = int(sys.argv[sys.argv.index('--from') + 1]) if '--from' in sys.argv else 0
    addrs, names = symbols(binary)
    base = addrs[names.index('gk_irq')]
    total = {}
    reports = 0
    for n, line in enumerate(open(log, errors='replace'), 1):
        if n < start or 'game loops' not in line:
            continue
        reports += 1
        for off, pct in re.findall(r' ([+-]\d+) (\d+)%', line.split('):', 1)[1]):
            a = base + int(off)
            i = bisect.bisect_right(addrs, a) - 1
            name = names[i] if i >= 0 else '?'
            total[name] = total.get(name, 0) + int(pct)
    if not reports:
        sys.exit('no "game loops" lines in the log')
    print(f'{reports} reports; average share of the samples:')
    for name, pct in sorted(total.items(), key=lambda kv: -kv[1])[:30]:
        print(f'  {pct / reports:5.1f}%  {name}')


if __name__ == '__main__':
    main()
