"""Random PowerPC instruction programs for differential testing.

Each program runs N blocks. A block sets fresh random register values, runs
a random instruction sequence, then calls `dump`, which writes r0 and r2-r31
(r1 is the stack pointer and differs between qemu and the harness), CR, XER,
CTR, the FPRs and a 128-byte scratch buffer to stdout as raw big-endian words.

Undefined or implementation-specific results are avoided by construction:
no division by zero or INT_MIN/-1, no reserved XER bits, no NaN-producing FP
inputs, no FPSCR reads, and fctiw results are only observed through stfiwx.
"""
import random
import struct

GPRS = [0] + list(range(2, 30))      # r30 = scratch copy, r31 = scratch base
NBLOCKS = 40
BLOCK_LEN = 28

XO_ARITH = ['add', 'addc', 'adde', 'addze', 'addme', 'subf', 'subfc', 'subfe', 'subfze',
            'subfme', 'neg', 'mullw', 'mulhw', 'mulhwu', 'divw', 'divwu']
UNARY_XO = {'addze', 'addme', 'subfze', 'subfme', 'neg'}
NO_OE = {'mulhw', 'mulhwu'}
LOGIC = ['and', 'andc', 'or', 'orc', 'xor', 'nand', 'nor', 'eqv', 'slw', 'srw', 'sraw']
CROPS = ['crand', 'cror', 'crxor', 'crnand', 'crnor', 'creqv', 'crandc', 'crorc']


def rnd32(r):
    k = r.random()
    if k < 0.15:
        return r.choice([0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0xFFFF, 0x8000, 31, 32, 33])
    if k < 0.3:
        return r.randrange(0, 64)
    return r.getrandbits(32)


def li32(reg, v):
    hi, lo = (v >> 16) & 0xFFFF, v & 0xFFFF
    return [f'lis {reg}, {hi - 0x10000 if hi >= 0x8000 else hi}', f'ori {reg}, {reg}, {lo}']


def int_insn(r):
    g = lambda: r.choice(GPRS)
    k = r.random()
    out = []
    if k < 0.32:
        op = r.choice(XO_ARITH)
        d, a, b = g(), g(), g()
        if op in ('divw', 'divwu'):
            v = r.getrandbits(31) | 1
            if op == 'divw' and r.random() < 0.5:
                v = (-(v & 0x7FFFFFF) - 2) & 0xFFFFFFFF   # negative, never -1
            while b == a and False:
                b = g()
            if b == 0 or b == a:
                b = 29 if a != 29 else 28
            out += li32(f'{b}', v)
        oe = 'o' if op not in NO_OE and r.random() < 0.4 else ''
        rc = '.' if r.random() < 0.5 else ''
        if op in UNARY_XO:
            out.append(f'{op}{oe}{rc} {d}, {a}')
        else:
            out.append(f'{op}{oe}{rc} {d}, {a}, {b}')
    elif k < 0.48:
        op = r.choice(LOGIC)
        rc = '.' if r.random() < 0.5 else ''
        out.append(f'{op}{rc} {g()}, {g()}, {g()}')
    elif k < 0.52:
        op = r.choice(['extsb', 'extsh', 'cntlzw'])
        out.append(f'{op}{"." if r.random() < 0.5 else ""} {g()}, {g()}')
    elif k < 0.56:
        out.append(f'srawi{"." if r.random() < 0.5 else ""} {g()}, {g()}, {r.randrange(32)}')
    elif k < 0.66:
        op = r.choice(['rlwinm', 'rlwimi', 'rlwnm'])
        rc = '.' if r.random() < 0.4 else ''
        mb, me = r.randrange(32), r.randrange(32)
        if op == 'rlwnm':
            out.append(f'{op}{rc} {g()}, {g()}, {g()}, {mb}, {me}')
        else:
            out.append(f'{op}{rc} {g()}, {g()}, {r.randrange(32)}, {mb}, {me}')
    elif k < 0.76:
        op = r.choice(['addi', 'addis', 'addic', 'addic.', 'subfic', 'mulli', 'ori', 'oris',
                       'xori', 'xoris', 'andi.', 'andis.'])
        if op in ('ori', 'oris', 'xori', 'xoris', 'andi.', 'andis.'):
            out.append(f'{op} {g()}, {g()}, {r.randrange(0x10000)}')
        else:
            out.append(f'{op} {g()}, {g()}, {r.randrange(-0x8000, 0x8000)}')
    elif k < 0.84:
        op = r.choice(['cmpw', 'cmplw', 'cmpwi', 'cmplwi'])
        cr = r.randrange(8)
        if op == 'cmpwi':
            out.append(f'cmpwi {cr}, {g()}, {r.randrange(-0x8000, 0x8000)}')
        elif op == 'cmplwi':
            out.append(f'cmplwi {cr}, {g()}, {r.randrange(0x10000)}')
        else:
            out.append(f'{op} {cr}, {g()}, {g()}')
    elif k < 0.90:
        out.append(f'{r.choice(CROPS)} {r.randrange(32)}, {r.randrange(32)}, {r.randrange(32)}')
    elif k < 0.92:
        out.append(f'mcrf {r.randrange(8)}, {r.randrange(8)}')
    elif k < 0.94:
        out.append(f'mfcr {g()}')
        out.append(f'mtcrf {r.randrange(256)}, {g()}')
    elif k < 0.96:
        x = g()
        out += li32(f'{x}', r.getrandbits(32) & 0xE000007F)
        out.append(f'mtxer {x}')
    elif k < 0.97:
        out.append(f'mcrxr {r.randrange(8)}')
    else:
        out.append(f'mtctr {g()}')
        out.append(f'mfctr {g()}')
    return out


def mem_insn(r):
    g = lambda: r.choice(GPRS)
    k = r.random()
    off = r.randrange(0, 112)
    if k < 0.45:
        op = r.choice(['lwz', 'lhz', 'lha', 'lbz'])
        al = {'lwz': 4, 'lhz': 2, 'lha': 2, 'lbz': 1}[op]
        off -= off % al
        return [f'{op} {g()}, {off}(31)']
    if k < 0.75:
        op = r.choice(['stw', 'sth', 'stb'])
        al = {'stw': 4, 'sth': 2, 'stb': 1}[op]
        off -= off % al
        return [f'{op} {g()}, {off}(31)']
    if k < 0.85:
        op = r.choice(['lwzu', 'lhzu', 'lbzu', 'stwu', 'sthu', 'stbu'])
        d = g()
        return ['addi 30, 31, 8', f'{op} {d}, {off & ~3}(30)', 'li 30, 0']
    if k < 0.93:
        op = r.choice(['lwbrx', 'lhbrx', 'stwbrx', 'sthbrx', 'lwzx', 'stwx', 'lhax', 'stbx'])
        return [f'li 30, {off & ~3}', f'{op} {g()}, 30, 31', 'li 30, 0']
    first = r.randrange(24, 30)
    n = 32 - first
    reload = ['lis 31, scratch@ha', 'addi 31, 31, scratch@l', 'li 30, 0']
    if r.random() < 0.5:
        return ['mr 2, 31', f'stmw {first}, 0(2)']
    return ['mr 2, 31', f'lmw {first}, {r.randrange(0, 128 - 4 * n) & ~3}(2)'] + reload


def branch_block(r, k):
    """Conditional branches over marker increments, bdnz loops, conditional
    returns and conditional indirect calls."""
    out = []
    for j in range(10):
        lab = f'.Lb{k}_{j}'
        c = r.random()
        if c < 0.5:
            out.append(r.choice([f'cmpw {r.randrange(8)}, {r.choice(GPRS)}, {r.choice(GPRS)}',
                                 f'cmplwi {r.randrange(8)}, {r.choice(GPRS)}, {r.randrange(64)}']))
            bo = r.choice([0, 2, 4, 8, 10, 12, 16, 18, 20])
            bo |= 0 if bo == 20 else r.randrange(2)
            if not (bo & 4):
                out.append(f'li 5, {r.randrange(0, 4)}')
                out.append('mtctr 5')
            out.append(f'bc {bo}, {r.randrange(32)}, {lab}')
            out.append(f'addi {r.choice([6, 7, 8, 9])}, {r.choice([6, 7, 8, 9])}, {r.randrange(1, 100)}')
            out.append(f'{lab}:')
        elif c < 0.7:
            n = r.randrange(1, 9)
            out += [f'li 5, {n}', 'mtctr 5', f'{lab}:', f'addi 10, 10, {r.randrange(1, 50)}',
                    f'rlwinm 11, 10, {r.randrange(32)}, 0, 31', f'add 12, 12, 11', f'bdnz {lab}']
        elif c < 0.85:
            out.append(f'cmpw {r.randrange(8)}, {r.choice(GPRS)}, {r.choice(GPRS)}')
            out.append(f'bl .Lsub_{k}_{j}')
            out.append(f'b {lab}')
            bo = r.choice([4, 12, 20])
            bo |= 0 if bo == 20 else r.randrange(2)
            out += [f'.Lsub_{k}_{j}:', 'addi 13, 13, 1', f'bclr {bo}, {r.randrange(32)}',
                    'addi 14, 14, 3', 'blr', f'{lab}:']
        else:
            out.append(f'cmpw {r.randrange(8)}, {r.choice(GPRS)}, {r.choice(GPRS)}')
            out += [f'lis 15, helper_add@ha', f'addi 15, 15, helper_add@l', 'mtctr 15']
            bo = r.choice([4, 12, 20])
            bo |= 0 if bo == 20 else r.randrange(2)
            out.append(f'bcctrl {bo}, {r.randrange(32)}')
    return out


def fp_values(r, single, n=32):
    vals = []
    for _ in range(n):
        # bounded magnitudes and no zeros: keeps every block free of inf/NaN,
        # whose default-NaN sign is host-specific (x86 negative, ARM/Gekko positive)
        m = r.uniform(1.0, 2.0) * (2.0 ** r.randrange(-4, 5)) * r.choice([1, -1])
        if r.random() < 0.05:
            m = r.choice([1.0, -1.0, 0.5, 2.0])
        vals.append(struct.unpack('>f', struct.pack('>f', m))[0] if single else m)
    return vals


def fp_block(r, k, single):
    out = []
    f = lambda: r.randrange(32)
    for j in range(BLOCK_LEN):
        c = r.random()
        if single:
            if c < 0.55:
                op = r.choice(['fadds', 'fsubs', 'fmuls', 'fdivs'])
                a, b = f(), f()
                out.append(f'{op} {f()}, {a}, {b}')
            elif c < 0.7:
                op = r.choice(['fmadds', 'fmsubs', 'fnmadds', 'fnmsubs'])
                out.append(f'{op} {f()}, {f()}, {f()}, {f()}')
            elif c < 0.8:
                out.append(f'{r.choice(["fneg", "fabs", "fnabs", "fmr", "frsp"])} {f()}, {f()}')
            elif c < 0.87:
                out.append(f'fsel {f()}, {f()}, {f()}, {f()}')
            elif c < 0.94:
                out.append(f'fcmpu {r.randrange(8)}, {f()}, {f()}')
            else:
                off = r.randrange(0, 30) * 4
                out += [f'stfs {f()}, {off}(31)', f'lfs {f()}, {off}(31)']
        else:
            if c < 0.5:
                op = r.choice(['fadd', 'fsub', 'fmul', 'fdiv'])
                out.append(f'{op} {f()}, {f()}, {f()}')
            elif c < 0.65:
                op = r.choice(['fmadd', 'fmsub', 'fnmadd', 'fnmsub'])
                out.append(f'{op} {f()}, {f()}, {f()}, {f()}')
            elif c < 0.75:
                out.append(f'{r.choice(["fneg", "fabs", "fnabs", "fmr"])} {f()}, {f()}')
            elif c < 0.82:
                d = f()
                off = r.randrange(0, 30) * 4
                out += [f'{r.choice(["fctiw", "fctiwz"])} {d}, {f()}', f'li 30, {off}',
                        f'stfiwx {d}, 30, 31', f'fmr {d}, {(d + 1) % 32}', 'li 30, 0']
            elif c < 0.9:
                out.append(f'fcmpu {r.randrange(8)}, {f()}, {f()}')
            else:
                off = r.randrange(0, 15) * 8
                out += [f'stfd {f()}, {off}(31)', f'lfd {f()}, {off}(31)']
    return out


DUMP = """
dump:
    stwu 1, -512(1)
    stw 0, 8(1)
    li 0, 0
    stw 0, 12(1)
""" + ''.join(f'    stw {i}, {8 + 4 * i}(1)\n' for i in range(2, 32)) + """
    mfcr 0
    stw 0, 136(1)
    mfxer 0
    stw 0, 140(1)
    mfctr 0
    stw 0, 144(1)
""" + ''.join(f'    stfd {i}, {152 + 8 * i}(1)\n' for i in range(32)) + """
    li 0, 4
    li 3, 1
    addi 4, 1, 8
    li 5, 400
    sc
    li 0, 4
    li 3, 1
    mr 4, 31
    li 5, 128
    sc
    lwz 0, 136(1)
    mtcrf 255, 0
    lwz 0, 140(1)
    mtxer 0
    lwz 0, 144(1)
    mtctr 0
    lwz 0, 8(1)
""" + ''.join(f'    lwz {i}, {8 + 4 * i}(1)\n' for i in range(2, 32)) + """
    addi 1, 1, 512
    blr

helper_add:
    addi 16, 16, 7
    xor 17, 17, 16
    blr
"""


def program(kind, seed):
    r = random.Random(seed)
    L = ['    .text', '    .globl _start', '_start:', '    stwu 1, -64(1)',
         '    lis 31, scratch@ha', '    addi 31, 31, scratch@l', '    li 30, 0']
    data = ['    .data', '    .align 3', 'scratch:']
    data += [f'    .long {r.getrandbits(32)}' for _ in range(32)]
    for k in range(NBLOCKS):
        L.append(f'# block {k}')
        for reg in GPRS:
            if r.random() < 0.6 or k == 0:
                L += ['    ' + s for s in li32(str(reg), rnd32(r))]
        if kind == 'int':
            for _ in range(BLOCK_LEN):
                ins = mem_insn(r) if r.random() < 0.2 else int_insn(r)
                L += ['    ' + s for s in ins]
        elif kind == 'branch':
            L += ['    ' + s if not s.endswith(':') else s for s in branch_block(r, k)]
        else:
            single = (k % 2 == 0)
            vals = fp_values(r, single)
            tab = f'fpv_{k}'
            data.append('    .align 3')
            data.append(f'{tab}:')
            data += [f'    .double {v!r}' for v in vals]
            L += [f'    lis 30, {tab}@ha', f'    addi 30, 30, {tab}@l']
            L += [f'    lfd {i}, {8 * i}(30)' for i in range(32)]
            L.append('    li 30, 0')
            L += ['    ' + s for s in fp_block(r, k, single)]
        L.append('    bl dump')
    L += ['    li 0, 1', '    li 3, 0', '    sc', '    b .']
    return '\n'.join(L) + '\n' + DUMP + '\n' + '\n'.join(data) + '\n'
