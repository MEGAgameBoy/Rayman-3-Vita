#!/usr/bin/env python3
"""Gekko-only instruction tests (qemu does not implement these).

1. Decoder cross-check: random words in the Gekko opcode spaces are decoded
   by gekkorecomp and by binutils' objdump -M750cl; mnemonics must agree.
2. Known-answer tests: a program exercising every paired-single op and every
   quantized load/store type is recompiled and run; its output must equal the
   values computed here from the documented semantics.
"""
import math
import os
import random
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
from gekkorecomp.ppc import decode  # noqa: E402
from run_tests import build_subject, CROSS, CFLAGS_PPC  # noqa: E402

WORK = '/tmp/r3v_tests/ps'


def f32(x):
    return struct.unpack('>f', struct.pack('>f', x))[0]


# ---------------------------------------------------------------- decoder

GEKKO_MNEMONICS = {
    'ps_add', 'ps_sub', 'ps_mul', 'ps_div', 'ps_madd', 'ps_msub', 'ps_nmadd', 'ps_nmsub',
    'ps_sum0', 'ps_sum1', 'ps_muls0', 'ps_muls1', 'ps_madds0', 'ps_madds1', 'ps_sel',
    'ps_res', 'ps_rsqrte', 'ps_neg', 'ps_abs', 'ps_nabs', 'ps_mr', 'ps_merge00',
    'ps_merge01', 'ps_merge10', 'ps_merge11', 'ps_cmpu0', 'ps_cmpu1', 'ps_cmpo0',
    'ps_cmpo1', 'psq_l', 'psq_lu', 'psq_st', 'psq_stu', 'psq_lx', 'psq_lux', 'psq_stx',
    'psq_stux', 'dcbz_l'}


def decoder_crosscheck(n=4000, seed=3):
    r = random.Random(seed)
    words = []
    for _ in range(n):
        opc = r.choice([4, 4, 4, 56, 57, 60, 61, 59, 63, 31])
        words.append((opc << 26) | r.getrandbits(26))
    blob = b''.join(struct.pack('>I', w) for w in words)
    os.makedirs(WORK, exist_ok=True)
    binp = os.path.join(WORK, 'words.bin')
    with open(binp, 'wb') as f:
        f.write(blob)
    out = subprocess.run(['powerpc-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'powerpc:750',
                          '-M750cl', '-EB', binp], capture_output=True, text=True).stdout
    bad, checked, lenient = [], 0, 0
    for line in out.splitlines():
        parts = line.split('\t')
        if len(parts) < 3 or ':' not in parts[0]:
            continue
        off = int(parts[0].strip().rstrip(':'), 16)
        ref = parts[2].split()[0] if parts[2].split() else ''
        w = words[off // 4]
        mine = decode(w, off)
        name = mine.op + ('.' if mine.rc and mine.op.startswith('ps_') and not mine.op.startswith('ps_cmp') else '')
        ref_base = ref.rstrip('.')
        if ref_base in GEKKO_MNEMONICS or mine.op in GEKKO_MNEMONICS:
            if ref == '.long':
                lenient += 1     # reserved field set: objdump rejects, decoder ignores it
                continue
            checked += 1
            if ref_base != mine.op:
                bad.append(f'{w:08X}: objdump {ref!r} vs gekkorecomp {name!r}')
    return checked, bad, lenient


def my_name(i):
    """gekkorecomp decode -> objdump -M raw style mnemonic."""
    op = i.op
    if op in ('b', 'bc'):
        return op + ('l' if i.lk else '') + ('a' if i.aa else '')
    if op in ('bclr', 'bcctr'):
        return op + ('l' if i.lk else '')
    if i.oe:
        op += 'o'
    if i.rc and op not in ('stwcx',):
        op += '.'
    if op in ('stwcx', 'andi', 'andis') or (op == 'addic' and i.rc):
        op = op.rstrip('.') + '.'
    return op


def decoder_crosscheck_all(n=30000, seed=11):
    """Whole instruction set: random words vs objdump -M raw (no aliases)."""
    r = random.Random(seed)
    words = [r.getrandbits(32) for _ in range(n)]
    # exhaustive extended-opcode sweep (random operand fields) for 19/31/59/63/4
    for opc, bits in ((19, 10), (31, 10), (63, 10), (59, 5), (4, 10)):
        for xo in range(1 << bits):
            words.append((opc << 26) | (xo << 1))              # all operand fields zero
            for _ in range(3):
                w = (opc << 26) | (r.getrandbits(26) & ~(((1 << bits) - 1) << 1)) | (xo << 1)
                words.append(w)
    os.makedirs(WORK, exist_ok=True)
    binp = os.path.join(WORK, 'all.bin')
    with open(binp, 'wb') as f:
        f.write(b''.join(struct.pack('>I', w) for w in words))
    out = subprocess.run(['powerpc-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'powerpc:750',
                          '-M', 'raw', '-M750cl', '-EB', binp], capture_output=True, text=True).stdout
    bad, checked, lenient, ref_only = [], 0, 0, 0
    for line in out.splitlines():
        parts = line.split('\t')
        if len(parts) < 3 or ':' not in parts[0]:
            continue
        off = int(parts[0].strip().rstrip(':'), 16)
        toks = parts[2].split()
        ref = toks[0].rstrip('+-') if toks else ''
        w = words[off // 4]
        mine = decode(w, off)
        if mine.op == 'illegal':
            if ref != '.long':
                ref_only += 1        # objdump decodes it for the 750 but we don't: a bug
                bad.append(f'{w:08X}: objdump {ref!r} vs gekkorecomp illegal')
            continue
        if ref == '.long':
            lenient += 1
            continue
        checked += 1
        if my_name(mine) != ref:
            bad.append(f'{w:08X}: objdump {ref!r} vs gekkorecomp {my_name(mine)!r}')
    return checked, bad, lenient, ref_only


# ---------------------------------------------------------------- KAT

PAIRS = [(1.5, -2.25), (3.0, 0.5), (-0.75, 4.0), (2.0, -1.0), (0.1, 7.5), (-3.5, 0.25)]


def model_ops():
    """(asm, expected (ps0, ps1)) per test; operands come from f1..f6."""
    P = {i + 1: v for i, v in enumerate(PAIRS)}
    tests = []
    def add(asm, e0, e1):
        tests.append((asm, (f32(e0), f32(e1))))
    a, b, c = P[1], P[2], P[3]
    add('ps_add 10,1,2', a[0] + b[0], a[1] + b[1])
    add('ps_sub 10,1,2', a[0] - b[0], a[1] - b[1])
    add('ps_mul 10,1,3', a[0] * c[0], a[1] * c[1])
    add('ps_div 10,1,2', a[0] / b[0], a[1] / b[1])
    add('ps_madd 10,1,3,2', a[0] * c[0] + b[0], a[1] * c[1] + b[1])
    add('ps_msub 10,1,3,2', a[0] * c[0] - b[0], a[1] * c[1] - b[1])
    add('ps_nmadd 10,1,3,2', -(a[0] * c[0] + b[0]), -(a[1] * c[1] + b[1]))
    add('ps_nmsub 10,1,3,2', -(a[0] * c[0] - b[0]), -(a[1] * c[1] - b[1]))
    # syntax D,A,C,B: ps_sum0 d0 = A.ps0 + B.ps1, d1 = C.ps1 (A=f1, C=f3, B=f2)
    add('ps_sum0 10,1,3,2', a[0] + b[1], c[1])
    add('ps_sum1 10,1,3,2', c[0], a[0] + b[1])
    add('ps_muls0 10,1,3', a[0] * c[0], a[1] * c[0])
    add('ps_muls1 10,1,3', a[0] * c[1], a[1] * c[1])
    add('ps_madds0 10,1,3,2', a[0] * c[0] + b[0], a[1] * c[0] + b[1])
    add('ps_madds1 10,1,3,2', a[0] * c[1] + b[0], a[1] * c[1] + b[1])
    add('ps_sel 10,4,1,2', a[0] if P[4][0] >= 0 else b[0], a[1] if P[4][1] >= 0 else b[1])
    add('ps_neg 10,1', -a[0], -a[1])
    add('ps_abs 10,1', abs(a[0]), abs(a[1]))
    add('ps_nabs 10,3', -abs(c[0]), -abs(c[1]))
    add('ps_mr 10,5', P[5][0], P[5][1])
    add('ps_merge00 10,1,2', a[0], b[0])
    add('ps_merge01 10,1,2', a[0], b[1])
    add('ps_merge10 10,1,2', a[1], b[0])
    add('ps_merge11 10,1,2', a[1], b[1])
    add('ps_res 10,2', 1 / b[0], 1 / b[1])
    add('ps_rsqrte 10,3', 1 / math.sqrt(abs(c[0])) if c[0] > 0 else float('nan'),
        1 / math.sqrt(c[1]))
    tests[-1] = ('ps_rsqrte 10,4', (f32(1 / math.sqrt(P[4][0])), f32(float('nan'))))
    add('fadds 10,1,2', a[0] + b[0], a[0] + b[0])           # scalar single fills both slots
    return tests


def build_kat():
    tests = model_ops()
    L = ['    .text', '    .globl _start', '_start:', '    stwu 1,-64(1)',
         '    li 0,0', '    mtspr 912,0',                      # GQR0 = float/float
         '    lis 3,inp@ha', '    addi 3,3,inp@l']
    for i in range(len(PAIRS)):
        L.append(f'    psq_l {i + 1},{8 * i}(3),0,0')
    L += ['    lis 9,out@ha', '    addi 9,9,out@l']
    expect = b''
    for k, (asm, (e0, e1)) in enumerate(tests):
        L.append(f'    {asm}')
        L.append(f'    psq_st 10,{8 * k}(9),0,0')
        if math.isnan(e1):
            e1b = None
        expect += struct.pack('>ff', e0, e1)
    base = 8 * len(tests)
    # compares -> CR
    L += ['    ps_cmpu0 2,1,2', '    ps_cmpu1 5,1,2', '    mfcr 4', f'    stw 4,{base}(9)']
    a, b = PAIRS[0], PAIRS[1]
    def fld(x, y):
        return 8 if x < y else 4 if x > y else 2
    cr = (fld(a[0], b[0]) << (28 - 8)) | (fld(a[1], b[1]) << (28 - 20))
    expect += struct.pack('>I', cr)
    base += 4
    # quantized loads: GQR1..GQR4 = u8 s0, s16 s8, u16 s2, s8 s(-1)
    gqrs = {1: (4, 0, 4, 0), 2: (7, 8, 7, 8), 3: (5, 2, 5, 2), 4: (6, 63, 6, 63)}
    for i, (lt, ls, st, ss) in gqrs.items():
        v = (ls << 24) | (lt << 16) | (ss << 8) | st
        L += [f'    lis 4,{v >> 16}', f'    ori 4,4,{v & 0xFFFF}', f'    mtspr {912 + i},4']
    L += ['    lis 5,qin@ha', '    addi 5,5,qin@l']
    qin = bytes([0xFF, 0x80, 0x01, 0x00, 0xFE, 0x00, 0x01, 0x80, 0x7F, 0x81, 0x00, 0x10])
    def u8(o): return qin[o]
    def s8(o): return struct.unpack('b', qin[o:o + 1])[0]
    def u16(o): return struct.unpack('>H', qin[o:o + 2])[0]
    def s16(o): return struct.unpack('>h', qin[o:o + 2])[0]
    qcases = [  # (asm, expected pair)
        ('psq_l 11,0(5),0,1', (u8(0) * 1.0, u8(1) * 1.0)),
        ('psq_l 11,4(5),0,2', (s16(4) / 256.0, s16(6) / 256.0)),
        ('psq_l 11,8(5),0,3', (u16(8) / 4.0, u16(10) / 4.0)),
        ('psq_l 11,8(5),0,4', (s8(8) * 2.0, s8(9) * 2.0)),
        ('psq_l 11,0(5),1,1', (u8(0) * 1.0, 1.0)),                 # W=1: ps1 = 1.0
    ]
    k0 = base
    for asm, (e0, e1) in qcases:
        L += [f'    {asm}', f'    psq_st 11,{k0}(9),0,0']
        expect += struct.pack('>ff', e0, e1)
        k0 += 8
    # quantized stores with clamping: value pair from f6 (-3.5, 0.25) and f5 (0.1, 7.5)
    def clamp(x, lo, hi): return max(lo, min(hi, x))
    def trunc(x): return int(x)
    stores = [
        ('psq_st 5,{o}(9),0,1', 'BB', (clamp(trunc(f32(0.1)), 0, 255), clamp(trunc(f32(7.5)), 0, 255)), 2),
        ('psq_st 6,{o}(9),0,1', 'BB', (0, clamp(trunc(f32(0.25)), 0, 255)), 2),
        ('psq_st 5,{o}(9),0,2', '>hh', (trunc(f32(0.1) * 256), trunc(f32(7.5) * 256)), 4),
        ('psq_st 6,{o}(9),0,4', 'bb', (trunc(-3.5 * 0.5), trunc(0.25 * 0.5)), 2),
        ('psq_st 5,{o}(9),1,3', '>H', (trunc(f32(0.1) * 4),), 2),
    ]
    for asm, fmt, vals, size in stores:
        L.append('    ' + asm.format(o=k0))
        expect += struct.pack(fmt, *vals)
        k0 += size
    # update / indexed forms
    L += [f'    addi 6,9,{k0}', '    psq_stu 1,8(6),0,0', '    psq_lu 12,0(6),0,0',
          f'    psq_st 12,{k0 + 16}(9),0,0']
    expect += b'\0' * 8 + struct.pack('>ff', *map(f32, PAIRS[0])) + struct.pack('>ff', *map(f32, PAIRS[0]))
    k0 += 24
    L += [f'    li 7,{k0}', '    psq_stx 2,9,7,0,0', '    psq_lx 13,9,7,0,0',
          f'    li 7,{k0 + 8}', '    psq_stx 13,9,7,1,0']
    expect += struct.pack('>ff', *map(f32, PAIRS[1])) + struct.pack('>f', f32(PAIRS[1][0]))
    k0 += 12
    # lfs fills ps1 (Gekko); stfs reads ps0
    L += ['    lis 8,inp@ha', '    addi 8,8,inp@l', '    lfs 14,0(8)', f'    psq_st 14,{k0}(9),0,0']
    expect += struct.pack('>ff', f32(PAIRS[0][0]), f32(PAIRS[0][0]))
    k0 += 8
    L += ['    li 0,4', '    li 3,1', '    mr 4,9', f'    li 5,{k0}', '    sc',
          '    li 0,1', '    li 3,0', '    sc', '    b .']
    D = ['    .data', '    .align 3', 'inp:']
    for p in PAIRS:
        D.append(f'    .float {p[0]!r}, {p[1]!r}')
    D += ['qin:'] + [f'    .byte {b}' for b in qin]
    D += ['    .align 3', 'out:', f'    .space {k0 + 64}']
    return '\n'.join(L + D) + '\n', expect


def main():
    checked, bad, lenient = decoder_crosscheck()
    print(f'{"PASS" if not bad else "FAIL"} decoder crosscheck vs objdump: {checked} Gekko encodings agree '
          f'({len(bad)} mismatches; {lenient} with reserved bits set accepted leniently)')
    for b in bad[:15]:
        print('   ', b)
    checked2, bad2, len2, ref_only = decoder_crosscheck_all()
    print(f'{"PASS" if not bad2 else "FAIL"} decoder crosscheck vs objdump -M raw, all opcodes: {checked2} encodings agree '
          f'({len(bad2)} mismatches; {len2} reserved-bit encodings accepted; {ref_only} valid encodings decoded as illegal)')
    for b in bad2[:25]:
        print('   ', b)
    bad = bad + bad2
    os.makedirs(WORK, exist_ok=True)
    src, expect = build_kat()
    sp = os.path.join(WORK, 'kat.S')
    with open(sp, 'w') as f:
        f.write(src)
    elf = os.path.join(WORK, 'kat.elf')
    r = subprocess.run([CROSS, *CFLAGS_PPC, '-Wa,-m750cl', sp, '-o', elf], capture_output=True, text=True)
    if r.returncode:
        print('FAIL kat build\n' + r.stderr)
        return 1
    exe, _ = build_subject(elf, WORK)
    out = subprocess.run([exe, elf], capture_output=True).stdout
    nan_slot = None
    tests = model_ops()
    for k, (asm, _) in enumerate(tests):
        if asm.startswith('ps_rsqrte'):
            nan_slot = 8 * k + 4
    ok = len(out) == len(expect)
    first_bad = None
    for o in range(0, min(len(out), len(expect)), 4):
        if o == nan_slot:
            v = struct.unpack('>f', out[o:o + 4])[0]
            if not math.isnan(v):
                first_bad = (o, 'expected NaN')
                ok = False
            continue
        if out[o:o + 4] != expect[o:o + 4]:
            ok = False
            first_bad = first_bad or (o, f'expected {expect[o:o + 4].hex()} got {out[o:o + 4].hex()}')
    where = ''
    if first_bad:
        o = first_bad[0]
        names = [t[0] for t in tests]
        where = f' at byte {o} ({names[o // 8] if o // 8 < len(names) else "quantized section"}): {first_bad[1]}'
    print(f'{"PASS" if ok else "FAIL"} paired-single/quantized KAT: {len(expect)} bytes{where}')
    return 0 if ok and not bad else 1


if __name__ == '__main__':
    sys.exit(main())
