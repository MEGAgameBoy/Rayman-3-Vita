#!/usr/bin/env python3
"""Pick the functions that can use the unchecked memory accessors.

Every guest load and store in generated code tests whether the address is in
main RAM before using it (GMR/GMW); the alternative path handles hardware
registers, the write-gather pipe and locked cache. Functions that only ever
touch main RAM can drop the test (SMR/SMW: a mask, a byte swap and the
access), which makes them smaller and faster, and frees registers that the
out-of-line slow path keeps busy.

A function stays checked when any of these holds:
  - a census run (GK_CENSUS_ALL build, R3V_MMIO_CENSUS=file) saw it take the
    slow path, the write-gather pipe included;
  - its code builds a hardware address (lis of 0xCC00-0xCDFF or 0xE000-0xE0FF,
    the register blocks, the pipe and the locked cache);
  - it lies in one of the --keep ranges (the SDK's hardware libraries, whose
    register pointers come from memory and are invisible to the scan above).

usage: unchecked_scan.py main.dol census_binary census.txt [census.txt ...]
           [--keep LO-HI ...] [--toml]
The census binary is the desktop build that wrote the census files (its
symbols map the recorded return addresses to functions).
"""
import argparse
import bisect
import struct
import subprocess
import sys


def dol_text(path):
    d = open(path, 'rb').read()
    secs = []
    for i in range(7):
        off, addr, size = (struct.unpack_from('>I', d, 0x00 + 4 * i)[0], struct.unpack_from('>I', d, 0x48 + 4 * i)[0],
                           struct.unpack_from('>I', d, 0x90 + 4 * i)[0])
        if size:
            secs.append((addr, d[off:off + size]))
    return secs


def word_at(secs, a):
    for base, data in secs:
        if base <= a < base + len(data):
            return struct.unpack_from('>I', data, a - base)[0]
    return None


def symbols(binary):
    out = subprocess.run(['nm', '--defined-only', binary], capture_output=True, text=True, check=True).stdout
    host, guest = [], []
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[2].startswith('f_') and len(p[2]) >= 10 and p[1] in 'tT':
            try:
                g = int(p[2][2:10], 16)
            except ValueError:
                continue
            host.append((int(p[0], 16), g))
    host.sort()
    return host


def exec_start(binary):
    out = subprocess.run(['nm', binary], capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[2] == '__executable_start':
            return int(p[0], 16)
    return 0


HW_HI = set(range(0xCC00, 0xCE00)) | set(range(0xE000, 0xE100))


def builds_hw_address(secs, lo, hi):
    for a in range(lo, hi, 4):
        w = word_at(secs, a)
        if w is None:
            break
        if w >> 26 == 15 and (w >> 16) & 31 == 0 and (w & 0xFFFF) in HW_HI:   # lis rD, imm
            return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dol')
    ap.add_argument('binary')
    ap.add_argument('census', nargs='+')
    ap.add_argument('--keep', action='append', default=[], help='LO-HI guest range that stays checked')
    ap.add_argument('--toml', action='store_true', help='print the ranges as a TOML list')
    a = ap.parse_args()

    secs = dol_text(a.dol)
    host = symbols(a.binary)
    hosts = [h for h, _ in host]
    base = exec_start(a.binary)
    starts = sorted({g for _, g in host if g < 0x81000000})          # main.dol functions only
    keep = [tuple(int(x, 16) for x in r.split('-')) for r in a.keep]

    slow = set()
    for path in a.census:
        for line in open(path):
            p = line.split()
            if len(p) != 2:
                continue
            pc = int(p[0], 16) + base
            i = bisect.bisect_right(hosts, pc) - 1
            if i >= 0:
                slow.add(host[i][1])

    eligible, why = {}, {'census': 0, 'hardware address': 0, 'kept range': 0}
    for k, s in enumerate(starts):
        e = starts[k + 1] if k + 1 < len(starts) else s + 4
        if s in slow:
            why['census'] += 1; eligible[s] = False
        elif any(lo <= s < hi for lo, hi in keep):
            why['kept range'] += 1; eligible[s] = False
        elif builds_hw_address(secs, s, e):
            why['hardware address'] += 1; eligible[s] = False
        else:
            eligible[s] = True

    ranges, cur = [], None
    for k, s in enumerate(starts):
        if eligible[s]:
            if cur is None:
                cur = s
        elif cur is not None:
            ranges.append((cur, s)); cur = None
    if cur is not None:
        ranges.append((cur, starts[-1] + 4))

    n_ok = sum(eligible.values())
    print(f'# {len(starts)} functions: {n_ok} unchecked, checked: ' + ', '.join(f'{v} {k}' for k, v in why.items()),
          file=sys.stderr)
    print(f'# {len(slow)} functions seen on the slow path; {len(ranges)} ranges', file=sys.stderr)
    if a.toml:
        print('unchecked = [')
        for lo, hi in ranges:
            print(f'  [0x{lo:08X}, 0x{hi:08X}],')
        print(']')
    else:
        for lo, hi in ranges:
            print(f'{lo:08X}-{hi:08X}')
        for s in sorted(slow):
            print(f'slow {s:08X}', file=sys.stderr)


if __name__ == '__main__':
    main()
