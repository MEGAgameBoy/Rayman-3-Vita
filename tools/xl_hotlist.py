"""The [layout] hot list of a game config from translator profiles.

    python3 tools/xl_hotlist.py profile.txt [profile2.txt ...] > hot.toml

A profile is the XL_PROFILE output of a headless run (one line per guest
instruction: address, function, opcode, ARM words, runs). Every function the
runs entered is listed, the most entered first; the translator places them
first and together in that order, so the code the game runs every frame
spans as few cache lines and TLB pages as it can. Addresses only.
"""
import sys
from collections import defaultdict


def main():
    entries = defaultdict(int)
    for path in sys.argv[1:]:
        for line in open(path):
            p = line.split()
            if len(p) != 5:
                continue
            g, f, n = int(p[0], 16), int(p[1], 16), int(p[4])
            if g == f:
                entries[f] += n
    hot = sorted(entries, key=lambda f: (-entries[f], f))
    out = ['[layout]',
           '# functions placed first in the translated code, most entered first',
           '# (tools/xl_hotlist.py from headless profiles: boot, menus, level 1)',
           'hot = [']
    for k in range(0, len(hot), 8):
        out.append('    ' + ', '.join(f'0x{f:08X}' for f in hot[k:k + 8]) + ',')
    out.append(']')
    print('\n'.join(out))


if __name__ == '__main__':
    main()
