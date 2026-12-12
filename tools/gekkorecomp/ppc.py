"""Gekko (PowerPC 750CXe/CL) instruction decoder.

Decodes one 32-bit big-endian instruction word into an `Insn` with a mnemonic
and the fields the code generator needs. Covers the full 32-bit PowerPC user
and supervisor set used by GameCube software plus the Gekko extensions
(paired singles, quantized loads/stores, dcbz_l).
"""

from dataclasses import dataclass, field


def sext(v, bits):
    m = 1 << (bits - 1)
    return (v ^ m) - m


@dataclass
class Insn:
    addr: int
    word: int
    op: str                 # mnemonic without the '.'/'o' suffixes
    rc: bool = False        # record bit (sets CR0 / CR1)
    oe: bool = False        # overflow enable
    f: dict = field(default_factory=dict)

    def __getattr__(self, k):
        try:
            return self.__dict__['f'][k]
        except KeyError:
            raise AttributeError(k)

    @property
    def is_branch(self):
        return self.op in ('b', 'bc', 'bclr', 'bcctr')

    def __repr__(self):
        return f'{self.addr:08X}: {self.op}{"." if self.rc else ""} {self.f}'


# Opcode-31 XO-form integer arithmetic (9-bit XO + OE)
_XO31_ARITH = {
    8: 'subfc', 10: 'addc', 11: 'mulhwu', 40: 'subf', 75: 'mulhw', 104: 'neg',
    136: 'subfe', 138: 'adde', 200: 'subfze', 202: 'addze', 232: 'subfme',
    234: 'addme', 235: 'mullw', 266: 'add', 459: 'divwu', 491: 'divw',
}

_XO31 = {
    0: 'cmp', 4: 'tw', 19: 'mfcr', 20: 'lwarx', 23: 'lwzx', 24: 'slw',
    26: 'cntlzw', 28: 'and', 32: 'cmpl', 54: 'dcbst', 55: 'lwzux', 60: 'andc',
    83: 'mfmsr', 86: 'dcbf', 87: 'lbzx', 119: 'lbzux', 124: 'nor', 144: 'mtcrf',
    146: 'mtmsr', 150: 'stwcx', 151: 'stwx', 183: 'stwux', 210: 'mtsr',
    215: 'stbx', 242: 'mtsrin', 246: 'dcbtst', 247: 'stbux', 278: 'dcbt',
    279: 'lhzx', 284: 'eqv', 306: 'tlbie', 310: 'eciwx', 311: 'lhzux',
    316: 'xor', 339: 'mfspr', 343: 'lhax', 370: 'tlbia', 371: 'mftb',
    375: 'lhaux', 407: 'sthx', 412: 'orc', 438: 'ecowx', 439: 'sthux',
    444: 'or', 467: 'mtspr', 470: 'dcbi', 476: 'nand', 512: 'mcrxr',
    533: 'lswx', 534: 'lwbrx', 535: 'lfsx', 536: 'srw', 566: 'tlbsync',
    567: 'lfsux', 595: 'mfsr', 597: 'lswi', 598: 'sync', 599: 'lfdx',
    631: 'lfdux', 659: 'mfsrin', 661: 'stswx', 662: 'stwbrx', 663: 'stfsx',
    695: 'stfsux', 725: 'stswi', 727: 'stfdx', 759: 'stfdux', 790: 'lhbrx',
    792: 'sraw', 824: 'srawi', 854: 'eieio', 918: 'sthbrx', 922: 'extsh',
    954: 'extsb', 978: 'tlbld', 982: 'icbi', 983: 'stfiwx', 1010: 'tlbli', 1014: 'dcbz',
}

_XO19 = {
    0: 'mcrf', 16: 'bclr', 50: 'rfi', 33: 'crnor', 129: 'crandc', 150: 'isync',
    193: 'crxor', 225: 'crnand', 257: 'crand', 289: 'creqv', 417: 'crorc',
    449: 'cror', 528: 'bcctr',
}

_A59 = {18: 'fdivs', 20: 'fsubs', 21: 'fadds', 22: 'fsqrts', 24: 'fres',
        25: 'fmuls', 28: 'fmsubs', 29: 'fmadds', 30: 'fnmsubs', 31: 'fnmadds'}

_A63 = {18: 'fdiv', 20: 'fsub', 21: 'fadd', 22: 'fsqrt', 23: 'fsel',
        25: 'fmul', 26: 'frsqrte', 28: 'fmsub', 29: 'fmadd', 30: 'fnmsub',
        31: 'fnmadd'}

_X63 = {0: 'fcmpu', 12: 'frsp', 14: 'fctiw', 15: 'fctiwz', 32: 'fcmpo',
        38: 'mtfsb1', 40: 'fneg', 64: 'mcrfs', 70: 'mtfsb0', 72: 'fmr',
        134: 'mtfsfi', 136: 'fnabs', 264: 'fabs', 583: 'mffs', 711: 'mtfsf'}

_A4 = {10: 'ps_sum0', 11: 'ps_sum1', 12: 'ps_muls0', 13: 'ps_muls1',
       14: 'ps_madds0', 15: 'ps_madds1', 18: 'ps_div', 20: 'ps_sub',
       21: 'ps_add', 23: 'ps_sel', 24: 'ps_res', 25: 'ps_mul',
       26: 'ps_rsqrte', 28: 'ps_msub', 29: 'ps_madd', 30: 'ps_nmsub',
       31: 'ps_nmadd'}

_X4 = {0: 'ps_cmpu0', 32: 'ps_cmpo0', 40: 'ps_neg', 64: 'ps_cmpu1',
       72: 'ps_mr', 96: 'ps_cmpo1', 136: 'ps_nabs', 264: 'ps_abs',
       528: 'ps_merge00', 560: 'ps_merge01', 592: 'ps_merge10',
       624: 'ps_merge11', 1014: 'dcbz_l'}

_X4Q = {6: 'psq_lx', 7: 'psq_stx', 38: 'psq_lux', 39: 'psq_stux'}

_DFORM = {
    32: 'lwz', 33: 'lwzu', 34: 'lbz', 35: 'lbzu', 36: 'stw', 37: 'stwu',
    38: 'stb', 39: 'stbu', 40: 'lhz', 41: 'lhzu', 42: 'lha', 43: 'lhau',
    44: 'sth', 45: 'sthu', 46: 'lmw', 47: 'stmw', 48: 'lfs', 49: 'lfsu',
    50: 'lfd', 51: 'lfdu', 52: 'stfs', 53: 'stfsu', 54: 'stfd', 55: 'stfdu',
}


def decode(word, addr):
    """Decode one instruction. Returns an Insn; unknown words get op='illegal'."""
    opcd = word >> 26
    D = (word >> 21) & 31
    A = (word >> 16) & 31
    B = (word >> 11) & 31
    C = (word >> 6) & 31
    rc = bool(word & 1)
    simm = sext(word & 0xFFFF, 16)
    uimm = word & 0xFFFF
    I = lambda op, rc=False, oe=False, **f: Insn(addr, word, op, rc, oe, f)

    if opcd == 18:
        li = sext(word & 0x03FFFFFC, 26)
        aa = (word >> 1) & 1
        tgt = (li if aa else addr + li) & 0xFFFFFFFF
        return I('b', target=tgt, lk=word & 1, aa=aa)
    if opcd == 16:
        bd = sext(word & 0xFFFC, 16)
        aa = (word >> 1) & 1
        tgt = (bd if aa else addr + bd) & 0xFFFFFFFF
        return I('bc', bo=D, bi=A, target=tgt, lk=word & 1, aa=aa)
    if opcd == 19:
        xo = (word >> 1) & 0x3FF
        op = _XO19.get(xo)
        if op in ('bclr', 'bcctr'):
            return I(op, bo=D, bi=A, lk=word & 1)
        if op == 'mcrf':
            return I(op, crfd=D >> 2, crfs=A >> 2)
        if op in ('rfi', 'isync'):
            return I(op)
        if op:
            return I(op, bt=D, ba=A, bb=B)
        return I('illegal')
    if opcd == 14:
        return I('addi', d=D, a=A, imm=simm)
    if opcd == 15:
        return I('addis', d=D, a=A, imm=simm)
    if opcd == 7:
        return I('mulli', d=D, a=A, imm=simm)
    if opcd == 8:
        return I('subfic', d=D, a=A, imm=simm)
    if opcd == 12:
        return I('addic', d=D, a=A, imm=simm)
    if opcd == 13:
        return I('addic', True, d=D, a=A, imm=simm)
    if opcd == 10:
        return I('cmpli', crfd=D >> 2, l=D & 1, a=A, imm=uimm)
    if opcd == 11:
        return I('cmpi', crfd=D >> 2, l=D & 1, a=A, imm=simm)
    if opcd == 3:
        return I('twi', to=D, a=A, imm=simm)
    if opcd == 17:
        return I('sc')
    if opcd in (24, 25, 26, 27, 28, 29):
        op = {24: 'ori', 25: 'oris', 26: 'xori', 27: 'xoris', 28: 'andi', 29: 'andis'}[opcd]
        return I(op, opcd >= 28, s=D, a=A, imm=uimm)
    if opcd == 20:
        return I('rlwimi', rc, s=D, a=A, sh=B, mb=C, me=(word >> 1) & 31)
    if opcd == 21:
        return I('rlwinm', rc, s=D, a=A, sh=B, mb=C, me=(word >> 1) & 31)
    if opcd == 23:
        return I('rlwnm', rc, s=D, a=A, b=B, mb=C, me=(word >> 1) & 31)
    if opcd in _DFORM:
        return I(_DFORM[opcd], d=D, a=A, imm=simm)
    if opcd in (56, 57, 60, 61):
        op = {56: 'psq_l', 57: 'psq_lu', 60: 'psq_st', 61: 'psq_stu'}[opcd]
        return I(op, d=D, a=A, w=(word >> 15) & 1, i=(word >> 12) & 7,
                 imm=sext(word & 0xFFF, 12))
    if opcd == 31:
        xo = (word >> 1) & 0x3FF
        if (xo & 0x1FF) in _XO31_ARITH:
            return I(_XO31_ARITH[xo & 0x1FF], rc, bool(xo & 0x200), d=D, a=A, b=B)
        op = _XO31.get(xo)
        if op is None:
            return I('illegal')
        if op in ('cmp', 'cmpl'):
            return I(op, crfd=D >> 2, l=D & 1, a=A, b=B)
        if op in ('mfspr', 'mtspr', 'mftb'):
            spr = A | (B << 5)
            return I(op, d=D, spr=spr)
        if op == 'mtcrf':
            return I(op, s=D, crm=(word >> 12) & 0xFF)
        if op == 'mcrxr':
            return I(op, crfd=D >> 2)
        if op == 'srawi':
            return I(op, rc, s=D, a=A, sh=B)
        if op in ('mtsr', 'mfsr'):
            return I(op, d=D, sr=A & 15)
        if op in ('lswi', 'stswi'):
            return I(op, d=D, a=A, nb=B)
        if op == 'stwcx':
            return I(op, True, d=D, a=A, b=B)
        # logical/shift ops use (s, a, b) naming; others (d, a, b)
        if op in ('and', 'andc', 'or', 'orc', 'xor', 'nand', 'nor', 'eqv',
                  'slw', 'srw', 'sraw', 'cntlzw', 'extsb', 'extsh'):
            return I(op, rc, s=D, a=A, b=B)
        # loads/stores/cache/system X-forms have no record bit
        return I(op, False, d=D, a=A, b=B)
    if opcd == 59:
        xo = (word >> 1) & 31
        op = _A59.get(xo)
        if op:
            return I(op, rc, d=D, a=A, b=B, c=C)
        return I('illegal')
    if opcd == 63:
        xo5 = (word >> 1) & 31
        xo10 = (word >> 1) & 0x3FF
        if xo5 in _A63 and (xo5 >= 18):
            # A-form only when XO in A table; X-form opcodes all have xo5 < 18
            # except none collide (fsel=23 etc. are A-form).
            return I(_A63[xo5], rc, d=D, a=A, b=B, c=C)
        op = _X63.get(xo10)
        if op is None:
            return I('illegal')
        if op in ('fcmpu', 'fcmpo'):
            return I(op, crfd=D >> 2, a=A, b=B)
        if op == 'mcrfs':
            return I(op, crfd=D >> 2, crfs=A >> 2)
        if op == 'mtfsf':
            return I(op, rc, fm=(word >> 17) & 0xFF, b=B)
        if op == 'mtfsfi':
            return I(op, rc, crfd=D >> 2, imm=(word >> 12) & 15)
        if op in ('mtfsb0', 'mtfsb1'):
            return I(op, rc, bt=D)
        return I(op, rc, d=D, a=A, b=B)
    if opcd == 4:
        xo6 = (word >> 1) & 0x3F
        if xo6 in _X4Q:
            return I(_X4Q[xo6], d=D, a=A, b=B, w=(word >> 10) & 1, i=(word >> 7) & 7)
        xo5 = (word >> 1) & 31
        if xo5 in _A4:
            return I(_A4[xo5], rc, d=D, a=A, b=B, c=C)
        xo10 = (word >> 1) & 0x3FF
        op = _X4.get(xo10)
        if op is None:
            return I('illegal')
        if op.startswith('ps_cmp'):
            return I(op, crfd=D >> 2, a=A, b=B)
        return I(op, rc, d=D, a=A, b=B)
    return I('illegal')


# --- branch helpers -------------------------------------------------------

def bo_always(bo):
    """True if the bc never falls through (CTR not tested, CR not tested)."""
    return (bo & 0x14) == 0x14


SPR_NAMES = {
    1: 'XER', 8: 'LR', 9: 'CTR', 18: 'DSISR', 19: 'DAR', 22: 'DEC', 25: 'SDR1',
    26: 'SRR0', 27: 'SRR1', 268: 'TBL', 269: 'TBU', 272: 'SPRG0', 273: 'SPRG1',
    274: 'SPRG2', 275: 'SPRG3', 282: 'EAR', 284: 'TBL_W', 285: 'TBU_W',
    287: 'PVR', 912: 'GQR0', 913: 'GQR1', 914: 'GQR2', 915: 'GQR3',
    916: 'GQR4', 917: 'GQR5', 918: 'GQR6', 919: 'GQR7', 920: 'HID2',
    921: 'WPAR', 922: 'DMA_U', 923: 'DMA_L', 1008: 'HID0', 1009: 'HID1',
    1017: 'L2CR', 1019: 'ICTC', 1020: 'THRM1', 1021: 'THRM2', 1022: 'THRM3',
}
