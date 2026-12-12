#!/usr/bin/env python3
"""Locate the OS context-switch routines in a DOL by structure.

The runtime needs two addresses in the game's main.dol:
  OSSaveContext  - marked as a savepoint ([hle] savepoints)
  OSLoadContext  - replaced by the runtime ([hooks] -> hle_OSLoadContext)

Both follow from the documented OSContext layout (r13..r31 at 0x34, srr0 at
0x198, srr1 at 0x19C), so they are recognised by what they do rather than by
byte signatures:
  save: stmw r13,0x34(r3), stores to 0x198(r3), returns r3 = 0
  load: lmw r13,0x34(r3), mtsrr0/mtsrr1 from 0x198/0x19C(r3), ends in rfi

Games that load REL modules (OSLink) also need OSLink/OSUnlink hooked, so the
runtime can place each module at the address it was recompiled for. Both use
the module list in low memory (0x800030C8/0x800030CC) and the documented
OSModuleInfo layout (next/prev at 4/8, version at 0x1C):
  link:   reads the version (0x1C(r3)) and compares it with 2 near the start
  unlink: reads next/prev (4(r3), 8(r3)) near the start, no version check

It also looks for the C library's byte copy and fill routines (memmove-style
copy and __fill_mem in .init), which the runtime replaces with host versions
for speed; they are optional and only listed when exactly one match is found.

usage: find_os_symbols.py main.dol   -> prints a TOML snippet for the config
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gekkorecomp.binfile import load  # noqa: E402
from gekkorecomp.analyze import Analysis  # noqa: E402


def classify(ana, f):
    ins = [ana.ins(a) for a in f.addrs]
    ops = [(i.op, i.f) for i in ins]
    has = lambda pred: any(pred(op, fl) for op, fl in ops)
    stmw = has(lambda op, fl: op == 'stmw' and fl.get('d') == 13 and fl.get('a') == 3 and fl.get('imm') == 0x34)
    lmw = has(lambda op, fl: op == 'lmw' and fl.get('d') == 13 and fl.get('a') == 3 and fl.get('imm') == 0x34)
    st198 = has(lambda op, fl: op == 'stw' and fl.get('a') == 3 and fl.get('imm') == 0x198)
    ld198 = has(lambda op, fl: op == 'lwz' and fl.get('a') == 3 and fl.get('imm') == 0x198)
    srr0 = has(lambda op, fl: op == 'mtspr' and fl.get('spr') == 26)
    srr1 = has(lambda op, fl: op == 'mtspr' and fl.get('spr') == 27)
    rfi = has(lambda op, fl: op == 'rfi')
    ret0 = any(i.op == 'addi' and i.d == 3 and i.a == 0 and i.imm == 0 for i in ins[-4:])
    if stmw and st198 and ret0 and not rfi:
        return 'save'
    if lmw and ld198 and srr0 and srr1 and rfi:
        return 'load'
    # The C library's byte copy and fill (in .init, called for every memcpy/
    # memset): replaced by host versions. Copy: compares source with
    # destination (cmplw r4,r3), then copies bytes forward or backward with
    # lbzu/stbu through r4/r6. Fill: memset(r3, r4, r5) storing r7 through r6
    # (bytes) and r4 (words, 32 bytes per round).
    if len(ins) <= 24 and ins and ins[0].op == 'cmpl' and ins[0].f.get('a') == 4 and ins[0].f.get('b') == 3:
        if all(has(lambda op, fl, o=o, r=r, k=k: op == o and fl.get('a') == r and fl.get('imm') == k)
               for o, r in (('lbzu', 4), ('stbu', 6)) for k in (1, -1)):
            return 'memmove'
    if len(ins) <= 64 and ins and ins[0].op == 'cmpli' and ins[0].f.get('a') == 5 and ins[0].f.get('imm') == 32:
        if (has(lambda op, fl: op == 'stbu' and fl.get('d') == 7 and fl.get('a') == 6 and fl.get('imm') == 1) and
                has(lambda op, fl: op == 'stwu' and fl.get('d') == 7 and fl.get('a') == 4 and fl.get('imm') == 32)):
            return 'fill'
    modlist = any(i.op in ('lwz', 'stw', 'addi') and i.f.get('imm') in (0x30C8, 0x30CC) for i in ins)
    if modlist:
        head = ins[:16]
        ver = any(i.op == 'lwz' and i.f.get('a') == 3 and i.f.get('imm') == 0x1C for i in head)
        cmp2 = any(i.op in ('cmpli', 'cmplwi') and i.f.get('imm') == 2 for i in head)
        nextprev = (any(i.op == 'lwz' and i.f.get('a') == 3 and i.f.get('imm') == 4 for i in head) and
                    any(i.op == 'lwz' and i.f.get('a') == 3 and i.f.get('imm') == 8 for i in head))
        if ver and cmp2:
            return 'link'
        if nextprev and not ver:
            return 'unlink'
    return None


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    img = load(sys.argv[1])
    ana = Analysis(img, {}, lambda *a: None)
    funcs = ana.run()
    found = {'save': [], 'load': [], 'link': [], 'unlink': [], 'memmove': [], 'fill': []}
    for a in sorted(funcs):
        k = classify(ana, funcs[a])
        if k:
            found[k].append(a)
    for k, name in (('save', 'OSSaveContext'), ('load', 'OSLoadContext')):
        if len(found[k]) != 1:
            print(f'# warning: {len(found[k])} candidates for {name}: ' + ', '.join(f'0x{a:08X}' for a in found[k]))
    print('[hle]')
    print('savepoints = [' + ', '.join(f'0x{a:08X}' for a in found['save']) + ']')
    print('[hooks]')
    for a in found['load']:
        print(f'0x{a:08X} = "hle_OSLoadContext"')
    # Optional speed-ups: only when exactly one candidate is found.
    if len(found['memmove']) == 1:
        print(f'0x{found["memmove"][0]:08X} = "hle_memmove@abi"')
    if len(found['fill']) == 1:
        print(f'0x{found["fill"][0]:08X} = "hle_fill_mem@abi"')
    if found['link'] or found['unlink']:
        if len(found['unlink']) != 1:
            print(f'# warning: {len(found["unlink"])} candidates for OSUnlink: ' + ', '.join(f'0x{a:08X}' for a in found['unlink']))
        for a in found['link']:
            print(f'0x{a:08X} = "hle_OSLink@orig"')
        for a in found['unlink']:
            print(f'0x{a:08X} = "hle_OSUnlink@orig"')
    return 0 if len(found['save']) == 1 and len(found['load']) == 1 else 1


if __name__ == '__main__':
    sys.exit(main())
