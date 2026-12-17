#!/usr/bin/env python3
"""Dynamic cost of the translated code (tests under qemu).

    xl_profile.py PROFILE COST [COST ...]

PROFILE: the XL_PROFILE file of a run (guest address, function, opcode, ARM
words, runs per translated instruction). COST: xlate/test/static_cost output
("guest func op words" per instruction, "prologue func words" per function).
Prints, per cost file, the ARM instructions the run would have executed
(words x runs; prologue and epilogue counted once per entry), then the
heaviest opcodes and functions of the first cost file and how the others
differ from it."""
import sys
from collections import defaultdict

def load_prof(path):
    runs, entries = {}, defaultdict(int)
    for l in open(path):
        g, f, op, w, n = l.split()
        g, f, n = int(g, 16), int(f, 16), int(n)
        runs[g] = (f, op, n)
        if g == f:
            entries[f] = n
    return runs, entries

def load_cost(path):
    ins, pro = {}, {}
    for l in open(path):
        p = l.split()
        if p[0] == 'prologue':
            pro[int(p[1], 16)] = int(p[2])
        else:
            ins[int(p[0], 16)] = (p[2], int(p[3]))
    return ins, pro

def totals(runs, entries, cost):
    ins, pro = cost
    by_op, by_fn = defaultdict(int), defaultdict(int)
    for g, (f, op, n) in runs.items():
        if g in ins:
            w = ins[g][1] * n
            by_op[op] += w
            by_fn[f] += w
    for f, n in entries.items():
        w = pro.get(f, 0) * n
        by_op['(prologue)'] += w
        by_fn[f] += w
    return by_op, by_fn

def main():
    runs, entries = load_prof(sys.argv[1])
    guest = sum(n for _, _, n in runs.values())
    print(f'guest instructions run: {guest:,}; function entries: {sum(entries.values()):,}')
    res = []
    for path in sys.argv[2:]:
        by_op, by_fn = totals(runs, entries, load_cost(path))
        tot = sum(by_op.values())
        res.append((path, by_op, by_fn, tot))
        print(f'{path}: {tot:,} ARM instructions ({tot / guest:.2f} per guest instruction)')
    path0, op0, fn0, tot0 = res[0]
    print(f'\nheaviest opcodes in {path0}:')
    gops = defaultdict(int)
    for _, op, n in runs.values():
        gops[op] += n
    for op, w in sorted(op0.items(), key=lambda kv: -kv[1])[:40]:
        extra = ''.join(f'  {r[1].get(op, 0) - w:+,}' for r in res[1:])
        print(f'  {op:12s} {w:14,} {100 * w / tot0:5.1f}%  guest {gops.get(op, 0):12,}  {w / max(1, gops.get(op, 1)):5.2f}/insn{extra}')
    print(f'\nheaviest functions in {path0}:')
    for f, w in sorted(fn0.items(), key=lambda kv: -kv[1])[:40]:
        extra = ''.join(f'  {r[2].get(f, 0) - w:+,}' for r in res[1:])
        print(f'  {f:08X} {w:14,} {100 * w / tot0:5.1f}%  entries {entries.get(f, 0):10,}{extra}')

if __name__ == '__main__':
    main()
