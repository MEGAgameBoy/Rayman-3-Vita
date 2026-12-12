"""C code generator: one guest function -> one host C function.

The generated code targets the runtime API in runtime/include/gekko.h:
  CPU state  : c->r[32], c->f[32].ps0/.ps1, c->cr[8] (4-bit fields),
               c->lr, c->ctr, c->xer_{so,ov,ca,bc}, c->fpscr, c->gqr[8], ...
  memory     : MR8/16/32/64(ea), MW8/16/32/64(ea, v)  (big-endian guest)
  runtime    : gk_call(c, addr) indirect call, gk_sc, gk_rfi, gk_trap, ...
"""

from .ppc import bo_always, SPR_NAMES


def mask32(mb, me):
    m1 = 0xFFFFFFFF >> mb
    m2 = (0xFFFFFFFF << (31 - me)) & 0xFFFFFFFF
    return (m1 & m2) if mb <= me else (m1 | m2)


def h(v):
    return f'0x{v & 0xFFFFFFFF:08X}u'


def simm(v):
    return f'(uint32_t){v}' if v >= 0 else f'(uint32_t)({v})'


import os
import re as _re

# Runtime calls that take the CPU but never touch the GPRs: no sync needed.
_NO_GPR = {'GK_CMPU', 'GK_CMPS', 'GK_SETCR0', 'gk_fcmp', 'gk_psq_st', 'gk_psq_l', 'GK_CRBIT_SET',
           'gk_fctiw', 'gk_cr_pack', 'gk_cr_unpack', 'gk_xer_pack', 'gk_xer_unpack', 'gk_get_tb',
           'gk_set_tb', 'gk_set_dec', 'gk_set_fpscr', 'gk_dcbz', 'gk_dcbi', 'GK_SETCR1', 'gk_fcmpv', 'gk_psq_stv'}
_CALL = _re.compile(r'\b(f_[0-9A-F]{8}|gk_[a-z_0-9]+|hle_[A-Za-z_0-9]+|GK_IDLE)\(c([,)])')
_GPR = _re.compile(r'c->r\[(\d+)\]')
_FPR = _re.compile(r'c->f\[(\d+)\]\.ps([01])')
_FWRITE = _re.compile(r'c->f\[(\d+)\]\.ps([01])\s*(?:=(?!=)|\+=|-=|\*=|/=)')
_PSQL = _re.compile(r'gk_psq_l\(c, (\d+), ')
_PSQS = _re.compile(r'gk_psq_st\(c, (\d+), ')

# --- which registers a call can change -------------------------------------
# Bit masks: bit n = GPR n, bit 32+n = FPR n (ps0), bit 64+n = CR field n. The
# ABI keeps r2, r13, r14-r31, f14-f31 (ps0) and cr2-cr4 across calls; a callee
# "clobbers" one of those only if it (or a callee of it) writes it without
# saving it first, which compiled code never does but helpers such as
# _restgpr_N do on purpose. After a call only volatile registers and the
# callee's clobbers are reloaded into the locals.
NONVOL = (sum(1 << n for n in [2, 13] + list(range(14, 32))) | sum(1 << (32 + n) for n in range(14, 32)) |
          sum(1 << (64 + n) for n in (2, 3, 4)))
_FWRITE0 = _re.compile(r'c->f\[(\d+)\]\.ps0\s*(?:=(?!=)|\+=|-=|\*=|/=)')
_PSQL_RAW = _re.compile(r'gk_psq_l\(c, (\d+),')
_CRW = _re.compile(r'\b(?:GK_CMPU|GK_CMPS|gk_fcmp)\(c, (\d+),|\bGK_CRBIT_SET\(c, (0x[0-9A-Fa-f]+|\d+),|c->cr\[(\d)\]\s*=(?!=)')
_CRUNPACK = _re.compile(r'gk_cr_unpack\(c, [^,]+, (\d+)\)')
_SAVE_GPR = _re.compile(r'MW32\([^;]*,\s*c->r\[(\d+)\]\);')
_SAVE_FPR = _re.compile(r'MW64\([^;]*GK_D2U\(c->f\[(\d+)\]\.ps0\)\)|gk_psq_st\(c, (\d+),')
_DCALL = _re.compile(r'\b(f_[0-9A-F]{8})\(c\)')
_TAIL = _re.compile(r'\b(f_[0-9A-F]{8})\(c\); return;')


def reg_facts(body):
    """(written, saved, callees, tail callees, special) of a function body
    before register caching"""
    w = sv = 0
    special = False
    for l in body:
        if 'c->' not in l and 'gk_' not in l and 'GK_' not in l:
            continue
        for m in _WRITE.finditer(l):
            w |= 1 << int(m.group(1))
        for m in _FWRITE0.finditer(l):
            w |= 1 << (32 + int(m.group(1)))
        for m in _PSQL_RAW.finditer(l):
            w |= 1 << (32 + int(m.group(1)))
        for m in _CRW.finditer(l):
            if m.group(1):
                w |= 1 << (64 + int(m.group(1)))
            elif m.group(2):
                w |= 1 << (64 + (int(m.group(2), 0) >> 2))
            else:
                w |= 1 << (64 + int(m.group(3)))
        for m in _CRUNPACK.finditer(l):
            crm = int(m.group(1))
            for f in range(8):
                if crm & (0x80 >> f):
                    w |= 1 << (64 + f)
        for m in _SAVE_GPR.finditer(l):
            sv |= 1 << int(m.group(1))
        for m in _SAVE_FPR.finditer(l):
            sv |= 1 << (32 + int(m.group(1) or m.group(2)))
        if 'gk_cr_pack(c)' in l:
            sv |= sum(1 << (64 + n) for n in (2, 3, 4))
        if 'gk_lswi' in l or 'GK_SAVEPOINT' in l or 'gk_jump(' in l or 'gk_stswi' in l:
            special = True
    text = '\n'.join(body)
    return w, sv, set(_DCALL.findall(text)), set(_TAIL.findall(text)), special


def clobber_sets(facts, hooked):
    """facts: name -> reg_facts(); hooked: names replaced by HLE code.
    Returns name -> mask of preserved-by-ABI registers the function may change."""
    clob, saved, calls, tails = {}, {}, {}, {}
    for name, (w, sv, cl, tl, special) in facts.items():
        saved[name], calls[name], tails[name] = sv, cl, tl
        clob[name] = NONVOL if special or name in hooked else (w & ~sv) & NONVOL
    changed = True
    while changed:
        changed = False
        for name in facts:
            c0 = clob[name]
            if c0 == NONVOL:
                continue
            for g in calls[name]:
                cg = clob.get(g, NONVOL)
                c0 |= cg if g in tails[name] else (cg & ~saved[name])
            c0 &= NONVOL
            if c0 != clob[name]:
                clob[name] = c0
                changed = True
    return clob
_WRITE = _re.compile(r'c->r\[(\d+)\]\s*(?:=(?!=)|\+=|-=|\|=|&=|\^=|<<=|>>=|\+\+|--)')


# --- what a call can read and change ----------------------------------------
# Per function: U = registers it or anything it calls may read or write, W =
# registers it may leave changed. Bit n = GPR n, 32+n = FPR n ps0, 64+n = CR
# field n, 96+n = FPR n ps1. At a call site only the locals in U(callee) are
# written back to the CPU struct and only those in W(callee) are reloaded; the
# rest stay in host registers across the call. Unknown targets (indirect calls),
# HLE hooks, savepoints and the like count as touching everything. An
# interrupt taken inside a callee is transparent: the exception saves the
# context and its return restores the same values (every guest thread has its
# own CPU struct), so registers a caller left only in its locals stay right.
# Except r1: the exception handler builds its frames below the interrupted
# r1, so a stale r1 in the struct lets it overwrite the caller's frame. r1
# (and the small-data anchors r2, r13) are always written back before a call.
PS1 = sum(1 << (96 + n) for n in range(32))
ALLREG = ((1 << 32) - 1) | (((1 << 32) - 1) << 32) | (0xFF << 64) | PS1
SAVEABLE = NONVOL | sum(1 << (96 + n) for n in range(14, 32))   # ps1 of f14-f31: saved with psq_st
_UNKNOWN = _re.compile(r'\b(?:gk_jump|gk_trap|gk_illegal|gk_ls[a-z]*|gk_sts[a-z]*|hle_[A-Za-z_0-9]+)\(')
# An indirect call (gk_call) reaches compiled code that keeps the ABI: it may
# read and change the volatile registers (and any ps1), reads r1, r2 and r13,
# and only saves and restores the other preserved registers, whose values it
# does not use: a stale copy in the struct is saved and restored unchanged.
ABI_U = (ALLREG & ~NONVOL) | (1 << 2) | (1 << 13)
ABI_W = ALLREG & ~NONVOL & ~2
# What an indirect call can read: the argument registers (r3-r10, f1-f8 with
# their ps1 halves, cr1 for varargs), the glue registers r11/r12, r1, r2, r13.
# Compiled code writes every other volatile register before reading it.
ABI_ARGS = (sum(1 << n for n in [1, 2, 13] + list(range(3, 13))) | sum((1 << (32 + n)) | (1 << (96 + n)) for n in range(1, 9)) |
            (1 << (64 + 1)))
_PSQS_RAW = _re.compile(r'gk_psq_st\(c, (\d+),')
_SETCR = _re.compile(r'\bGK_SETCR([01])\(c')


def reg_refs(body):
    """(referenced, written, saved, unknown) of a function body before register
    caching, as masks in the layout above"""
    ref = wr = sv = 0
    unknown = False
    for l in body:
        if 'c->' not in l and 'gk_' not in l and 'GK_' not in l and 'hle_' not in l:
            continue
        if _UNKNOWN.search(l):
            unknown = True
        if (('gk_sc(c' in l and os.environ.get('GK_SUMM_SC') == '0') or ('gk_rfi(c' in l and os.environ.get('GK_SUMM_RFI') == '0') or
                ('GK_SAVEPOINT' in l and os.environ.get('GK_SUMM_CTX') == '0')):
            unknown = True
        if 'gk_sc(c' in l or 'gk_rfi(c' in l:
            # rfi: back from an exception (a record, like an interrupt) or a
            # transfer to a function (an indirect call)
            # sc goes through the exception path (context saved and restored,
            # like an interrupt); the handler itself may change volatile ones
            ref |= ABI_U; wr |= ABI_W
        elif 'gk_call(c' in l:
            ref |= ABI_U if os.environ.get('GK_OLD_ABI_U') else ABI_ARGS
            wr |= ABI_W
        # GK_SAVEPOINT (OSSaveContext): the context saved there is only ever
        # restored into this same thread at this same point, and the call site
        # syncs this function's own locals around it: transparent like an
        # interrupt.
        for m in _GPR.finditer(l):
            ref |= 1 << int(m.group(1))
        for m in _WRITE.finditer(l):
            wr |= 1 << int(m.group(1))
        for m in _FPR.finditer(l):
            ref |= 1 << ((32 if m.group(2) == '0' else 96) + int(m.group(1)))
        for m in _FWRITE.finditer(l):
            wr |= 1 << ((32 if m.group(2) == '0' else 96) + int(m.group(1)))
        for m in _PSQL_RAW.finditer(l):
            n = int(m.group(1))
            ref |= (1 << (32 + n)) | (1 << (96 + n)); wr |= (1 << (32 + n)) | (1 << (96 + n))
        for m in _PSQS_RAW.finditer(l):
            n = int(m.group(1))
            ref |= (1 << (32 + n)) | (1 << (96 + n))
        for m in _CRF.finditer(l):
            ref |= 1 << (64 + int(m.group(1)))
        for m in _CRW.finditer(l):
            n = int(m.group(1)) if m.group(1) else (int(m.group(2), 0) >> 2) if m.group(2) else int(m.group(3))
            ref |= 1 << (64 + n); wr |= 1 << (64 + n)
        for m in _SETCR.finditer(l):
            ref |= 1 << (64 + int(m.group(1))); wr |= 1 << (64 + int(m.group(1)))
        if 'gk_cr_pack(c)' in l:
            ref |= 0xFF << 64
        for m in _CRUNPACK.finditer(l):
            crm = int(m.group(1))
            for f in range(8):
                if crm & (0x80 >> f):
                    ref |= 1 << (64 + f); wr |= 1 << (64 + f)
        if 'gk_cr_unpack(c' in l and not _CRUNPACK.search(l):
            ref |= 0xFF << 64; wr |= 0xFF << 64
        for m in _SAVE_GPR.finditer(l):
            sv |= 1 << int(m.group(1))
        for m in _SAVE_FPR.finditer(l):
            if m.group(1):
                sv |= 1 << (32 + int(m.group(1)))
            else:                                       # psq_st keeps both halves
                sv |= (1 << (32 + int(m.group(2)))) | (1 << (96 + int(m.group(2))))
    return ref, wr, sv, unknown


CTX_U = (1 << 1) | (1 << 2) | (1 << 3) | (1 << 13)    # r3 = the context, plus the stack and the anchors

# HLE hooks whose registers are known exactly (runtime/src/gc/hle_*.c): what
# they read and what they leave changed. Without an entry an '@abi' hook counts
# as touching every volatile register, and that spreads to every caller of
# memset or memcpy: all their FPR locals written back and reloaded per call.
def _gprs(*ns):
    return sum(1 << n for n in ns)
HLE_EXACT = {
    'hle_memmove': (_gprs(3, 4, 5, 6), _gprs(4, 5, 6)),     # leaves r4, r5, r6 as the byte loop did
    'hle_fill_mem': (_gprs(3, 4, 5), 0),
    # the film decoder's motion compensation (hle_vid.c): r3-r6 in, nothing changed
    'hle_vid_mc_copy': (_gprs(3, 4, 5, 6), 0),
    'hle_vid_mc_h': (_gprs(3, 4, 5, 6), 0),
    'hle_vid_mc_v': (_gprs(3, 4, 5, 6), 0),
    'hle_vid_mc_hv': (_gprs(3, 4, 5, 6), 0),
    'hle_vid_mc_blocks': (_gprs(3, 4, 5, 6), 0),
}


def call_summaries(rfacts, calls, tails, hooked, abi_hooked, ctx_funcs=(), ctx_load=(), exact=None):
    """rfacts: name -> reg_refs(); calls/tails: name -> direct callees / tail
    callees. Returns (U, W, UC): name -> mask (see above), over the call graph
    to a fixed point. UC is what a call site writes back: U without the
    registers the ABI preserves, unless the callee may change them (W) or reads
    one it never saves (hand-written code with its own conventions). Compiled
    code only saves and restores the preserved registers it uses, so a stale
    copy in the struct goes into its frame and comes back unchanged while the
    caller keeps the real value in its local, as for indirect calls (ABI_U)."""
    exact = exact or {}
    U, W, sv, GU = {}, {}, {}, {}
    for name, (ref, wr, saved, unknown) in rfacts.items():
        sv[name] = saved & SAVEABLE
        GU[name] = ref & NONVOL & ~sv[name]             # preserved registers read without being saved
        if name in exact:
            U[name], W[name] = exact[name]
            GU[name] = 0
        elif name in ctx_funcs:                         # OSSaveContext: stores the registers for a later resume here
            U[name], W[name] = CTX_U, 1 << 3
        elif name in ctx_load:                          # OSLoadContext: reads r3, never returns to its caller,
            U[name], W[name] = CTX_U, 0                 # so nothing after the call sees a change
        elif unknown or name in hooked:
            U[name], W[name] = ALLREG, ALLREG
        elif name in abi_hooked:                        # HLE code keeping the ABI ('@abi')
            U[name], W[name] = ABI_U, ABI_W
        else:
            U[name] = ref
            W[name] = wr & ~sv[name] & ~2              # r1: every compiled function restores it
    for name in U:
        U[name] |= (1 << 1) | (1 << 2) | (1 << 13)
    changed = True
    while changed:
        changed = False
        for name in rfacts:
            u0, w0 = U[name], W[name]
            if (u0 == ALLREG and w0 == ALLREG) or name in ctx_funcs or name in ctx_load:
                continue
            u, w = u0, w0
            for g in calls[name]:
                u |= U.get(g, ALLREG)
                wg = W.get(g, ALLREG)
                w |= wg if g in tails[name] else (wg & ~sv[name])
            if u != u0 or w != w0:
                U[name], W[name] = u, w
                changed = True
    # A call may only change what it touches: a register reloaded after the call
    # must have been written back before it (the callee may "restore" it from
    # the struct). Holds by construction; kept as a guard.
    for name in W:
        W[name] &= U[name]
    if os.environ.get('GK_GU_DUMP'):
        with open(os.environ['GK_GU_DUMP'], 'w') as d:
            for name, g in sorted(GU.items()):
                g &= ~((1 << 2) | (1 << 13))
                if g:
                    d.write(name + ' ' + ' '.join([f'r{n}' for n in range(32) if (g >> n) & 1] + [f'f{n}' for n in range(32) if (g >> (32 + n)) & 1] +
                                                  [f'cr{n}' for n in range(8) if (g >> (64 + n)) & 1]) + '\n')
    # genuine reads of preserved registers, through the callees (minus what a
    # function saves itself: its callees then see its own values)
    changed = True
    while changed:
        changed = False
        for name in rfacts:
            g0 = GU[name]
            g = g0
            for c in calls[name]:
                gc = GU.get(c, NONVOL) if c in U else NONVOL
                g |= gc if c in tails[name] else (gc & ~sv[name])
            g &= NONVOL
            if g != g0:
                GU[name] = g
                changed = True
    ANCHORS = (1 << 1) | (1 << 2) | (1 << 13)
    UC = {}
    for name in U:
        u = U[name]
        if u == ALLREG or name in ctx_funcs or name in ctx_load or name in hooked or os.environ.get('GK_NO_UC'):
            UC[name] = u
        else:
            UC[name] = (u & ~NONVOL) | W[name] | (GU[name] & u) | ANCHORS
    return U, W, UC


def _split_args(text, start):
    """text[start] == '(': returns (list of top-level args, index after ')')"""
    depth, k, args, cur = 0, start, [], start + 1
    while k < len(text):
        ch = text[k]
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
            if depth == 0:
                args.append(text[cur:k].strip())
                return args, k + 1
        elif ch == ',' and depth == 1:
            args.append(text[cur:k].strip())
            cur = k + 1
        k += 1
    raise ValueError('unbalanced call: ' + text)


_CRMAC = _re.compile(r'\b(GK_CMPU|GK_CMPS|GK_SETCR0|GK_CRBIT_SET|gk_fcmp)\(c,')


def _cr_rewrite(line):
    """CR-writing macros -> assignments to the CRn locals"""
    out, pos = [], 0
    for m in _CRMAC.finditer(line):
        if m.start() < pos:
            continue
        name = m.group(1)
        args, end = _split_args(line, line.index('(', m.start()))
        if end < len(line) and line[end] == ';':
            end += 1
        a = args[1:]
        if name == 'GK_CMPU':
            rep = f'CR{int(a[0])} = GK_CMPUV(c, {a[1]}, {a[2]});'
        elif name == 'GK_CMPS':
            rep = f'CR{int(a[0])} = GK_CMPSV(c, {a[1]}, {a[2]});'
        elif name == 'GK_SETCR0':
            rep = f'CR0 = GK_SETCR0V(c, {a[0]});'
        elif name == 'GK_CRBIT_SET':
            bt = int(a[0], 0)
            rep = f'GK_CRBIT_SETL(CR{bt >> 2}, {bt}, {a[1]});'
        else:
            rep = f'CR{int(a[0])} = gk_fcmpv(c, {a[1]}, {a[2]});'
        out.append(line[pos:m.start()])
        out.append(rep)
        pos = end
    out.append(line[pos:])
    return ''.join(out)


_CRF = _re.compile(r'c->cr\[(\d)\]')


def cache_gprs(body, clob=None, summ=None):
    """Keep the guest GPRs and CR fields a function uses in C locals (R0..R31,
    CR0..CR7) instead of the CPU struct, so the C compiler can hold them in host
    registers and drop dead stores. The struct is brought up to date before
    anything that may read or change it (calls, interrupt checks, returns,
    savepoints, runtime helpers that take the CPU) and the locals are reloaded
    after it."""
    body = [_cr_rewrite(l) if '(c,' in l else l for l in body]
    # paired-single loads/stores: value forms, so FPRs can live in locals too
    fpsq_w = set()
    for i, l in enumerate(body):
        if 'gk_psq_' not in l:
            continue
        for m in _PSQL.finditer(l):
            fpsq_w |= {(int(m.group(1)), 0), (int(m.group(1)), 1)}
        l = _PSQL.sub(lambda m: f'GK_PSQ_LV(c->f[{m.group(1)}].ps0, c->f[{m.group(1)}].ps1, c, ', l)
        l = _PSQS.sub(lambda m: f'gk_psq_stv(c, c->f[{m.group(1)}].ps0, c->f[{m.group(1)}].ps1, ', l)
        body[i] = l
    crpack = any('gk_cr_pack(c)' in l or 'gk_cr_unpack(c' in l for l in body)
    used = sorted({int(m) for l in body for m in _GPR.findall(l)})
    fused = sorted({(int(a), int(b)) for l in body for a, b in _FPR.findall(l)})
    crs = sorted({int(m) for l in body for m in _re.findall(r'\bCR(\d)\b', l)} |
                 {int(m) for l in body for m in _CRF.findall(l)})
    if crpack:
        crs = list(range(8))
    if not used and not crs and not fused:
        return body, [], [], []
    written = sorted({int(m) for l in body for m in _WRITE.findall(l)})
    fwritten = sorted({(int(a), int(b)) for l in body for a, b in _FWRITE.findall(l)} | fpsq_w)
    so = ' '.join([f'c->r[{n}] = R{n};' for n in written] + [f'c->cr[{n}] = (uint8_t)CR{n};' for n in crs] +
                  [f'c->f[{n}].ps{k} = F{n}_{k};' for n, k in fwritten]) or '(void)0;'
    si = ' '.join([f'R{n} = c->r[{n}];' for n in used] + [f'CR{n} = c->cr[{n}];' for n in crs] +
                  [f'F{n}_{k} = c->f[{n}].ps{k};' for n, k in fused]) or '(void)0;'
    cso = ' '.join(f'c->cr[{n}] = (uint8_t)CR{n};' for n in crs) or '(void)0;'
    csi = ' '.join(f'CR{n} = c->cr[{n}];' for n in crs) or '(void)0;'
    pre = [f'#define GK_SO_ do {{ {so} }} while (0)', f'#define GK_SI_ do {{ {si} }} while (0)']
    post = ['#undef GK_SO_', '#undef GK_SI_']
    if crpack:
        pre += [f'#define GK_CSO_ do {{ {cso} }} while (0)', f'#define GK_CSI_ do {{ {csi} }} while (0)']
        post += ['#undef GK_CSO_', '#undef GK_CSI_']
    decl = []
    if used:
        decl.append('    uint32_t ' + ', '.join(f'R{n} = c->r[{n}]' for n in used) + ';')
    if crs:
        decl.append('    uint32_t ' + ', '.join(f'CR{n} = c->cr[{n}]' for n in crs) + ';')
    if fused:
        decl.append('    double ' + ', '.join(f'F{n}_{k} = c->f[{n}].ps{k}' for n, k in fused) + ';')
    out = []
    for l in body:
        l = _GPR.sub(lambda m: f'R{m.group(1)}', l)
        l = _CRF.sub(lambda m: f'CR{m.group(1)}', l)
        l = _FPR.sub(lambda m: f'F{m.group(1)}_{m.group(2)}', l)
        if 'GK_SAVEPOINT(c)' in l:                       # setjmp: everything in the struct, reload after
            out.append('    { GK_SO_; ' + l.strip() + ' GK_SI_; }')
            continue
        if 'gk_cr_pack(c)' in l:                         # mfcr reads every field
            out.append('    { GK_CSO_; ' + l.strip() + ' }')
            continue
        if 'gk_cr_unpack(c' in l:                        # mtcrf writes fields
            out.append('    { ' + l.strip() + ' GK_CSI_; }')
            continue
        l = l.replace('GK_IRQ_CHECK(c);', 'do { if (GK_UNLIKELY(gk_irq_flag)) { GK_SO_; gk_irq(c); GK_SI_; } } while (0);')
        def wrap_calls(line):
            res, pos = [], 0
            for m in _CALL.finditer(line):
                name = m.group(1)
                if name in _NO_GPR or name in ('gk_irq', 'gk_idle') or m.start() < pos:
                    continue
                start = m.start()
                _, end = _split_args(line, line.index('(', start))
                if end < len(line) and line[end] == ';':
                    end += 1
                stmt = line[start:end]
                if name == 'GK_IDLE':
                    stmt = 'gk_idle(c);'
                res.append(line[pos:start])
                if summ is not None and name.startswith('f_') and name in summ[0]:
                    u, w = (summ[2] if len(summ) > 2 else summ[0])[name], summ[1][name]
                    wb = ([f'c->r[{n}] = R{n};' for n in written if (u >> n) & 1] +
                          [f'c->cr[{n}] = (uint8_t)CR{n};' for n in crs if (u >> (64 + n)) & 1] +
                          [f'c->f[{n}].ps{k} = F{n}_{k};' for n, k in fwritten if (u >> ((32 if k == 0 else 96) + n)) & 1])
                    rl = ([f'R{n} = c->r[{n}];' for n in used if (w >> n) & 1] +
                          [f'CR{n} = c->cr[{n}];' for n in crs if (w >> (64 + n)) & 1] +
                          [f'F{n}_{k} = c->f[{n}].ps{k};' for n, k in fused if (w >> ((32 if k == 0 else 96) + n)) & 1])
                    res.append('{ ' + ' '.join(wb + [stmt] + rl) + ' }')
                elif clob is not None and name.startswith('f_') and name in clob:
                    keep = NONVOL & ~clob[name]          # still valid in the locals after this call
                    rl = ([f'R{n} = c->r[{n}];' for n in used if not (keep >> n) & 1] +
                          [f'CR{n} = c->cr[{n}];' for n in crs if not (keep >> (64 + n)) & 1] +
                          [f'F{n}_{k} = c->f[{n}].ps{k};' for n, k in fused if k == 1 or not (keep >> (32 + n)) & 1])
                    res.append('{ GK_SO_; ' + stmt + ' ' + ' '.join(rl) + ' }')
                else:
                    res.append('{ GK_SO_; ' + stmt + ' GK_SI_; }')
                pos = end
            res.append(line[pos:])
            return ''.join(res)
        if '(c' in l:
            l = wrap_calls(l)
        l = _re.sub(r'\breturn;', '{ GK_SO_; return; }', l)
        out.append(l)
    return out, pre, post, decl


class FuncGen:
    def __init__(self, ana, func, known, hooks=None, savepoints=(), idle_loops=()):
        self.ana = ana
        self.idle = set(idle_loops)  # back-edge targets of idle loops: wait instead of spinning
        self.fn = func
        self.known = known          # set of function start addresses
        self.hooks = hooks or {}
        self.savepoints = set(savepoints)
        self.out = []
        self.need_start_label = False

    # -- small helpers -----------------------------------------------------
    def r(self, n):
        return f'c->r[{n}]'

    def ra0(self, n):
        return '0u' if n == 0 else f'c->r[{n}]'

    def e(self, s):
        self.out.append('    ' + s)

    def cr0(self, v):
        self.e(f'GK_SETCR0(c, {v});')

    def cr1(self):
        self.e('c->cr[1] = (uint8_t)((c->fpscr >> 28) & 0xF);')

    def fps0(self, n):
        return f'c->f[{n}].ps0'

    def fps1(self, n):
        return f'c->f[{n}].ps1'

    def call(self, t, ret_addr):
        self.e(f'c->lr = {h(ret_addr)};')
        if t in self.savepoints:
            # OS context save: the runtime may resume this point later
            self.e(f'if (GK_SAVEPOINT(c) == 0) f_{t:08X}(c);')
            return
        if t in self.known:
            self.e(f'f_{t:08X}(c);')
        else:
            self.e(f'gk_call(c, {h(t)});')

    def jump(self, t):
        """Unconditional transfer to t; returns code string list (no newline)."""
        f = self.fn
        if t == f.start:
            self.need_start_label = True
            return [f'GK_IRQ_CHECK(c); goto L_{t:08X};']
        if t in f.labels:
            back = t <= self.cur
            if back and (t in self.idle or self.is_poll_loop(t)):
                return [f'GK_IDLE(c); goto L_{t:08X};']
            return [('GK_IRQ_CHECK(c); ' if back else '') + f'goto L_{t:08X};']
        if t in self.known:
            return [f'f_{t:08X}(c); return;']
        return [f'gk_jump(c, {h(t)}); return;']

    def is_poll_loop(self, t):
        """A three-instruction loop that polls a small-data variable until it is
        non-zero/zero (load rX, d(r13|r2); cmp rX, 0; branch back): the OS idle loop
        and its like. Only an interrupt can end it, so it may wait for one."""
        if self.cur != t + 8:
            return False
        a, b = self.ana.ins(t), self.ana.ins(t + 4)
        if a is None or b is None or a.op not in ('lwz', 'lhz', 'lbz') or a.f.get('a') not in (2, 13):
            return False
        return b.op in ('cmpli', 'cmpi') and b.f.get('a') == a.f.get('d') and b.f.get('imm') == 0

    def cond(self, bo, bi):
        parts = []
        if not (bo & 4):
            parts.append('(c->ctr == 0)' if bo & 2 else '(c->ctr != 0)')
        if not (bo & 0x10):
            bit = f'((c->cr[{bi >> 2}] >> {3 - (bi & 3)}) & 1)'
            parts.append(bit if bo & 8 else f'!{bit}')
        return ' && '.join(parts) if parts else '1'

    # -- main ----------------------------------------------------------------
    def generate(self):
        self._build()
        return self.finish(None)

    def _build(self):
        f = self.fn
        body = []
        self.out = body
        addrs = f.addrs
        aset = set(addrs)
        for idx, a in enumerate(addrs):
            self.cur = a
            i = self.ana.ins(a)
            if a in f.labels or (a == f.start and False):
                body.append(f'L_{a:08X}:')
            body.append(f'    /* {a:08X}: {i.word:08X} {i.op}{"." if i.rc else ""} */')
            falls = self.insn(i)
            nxt = a + 4
            if falls and nxt not in aset:
                if nxt in self.known:
                    self.e(f'f_{nxt:08X}(c); return;')
                else:
                    self.e(f'gk_jump(c, {h(nxt)}); return;')
        self.raw_body = body

    def raw(self):
        """the body before register caching (for the clobber analysis)"""
        self._build()
        return self.raw_body

    def finish(self, clob, summ=None):
        f = self.fn
        body = list(self.raw_body)
        head = [f'void f_{f.start:08X}(CPU* restrict c) {{', f'    GK_ENTER(0x{f.start:08X}u);']
        if os.environ.get('GK_NO_CACHE_GPRS'):
            pre, post, decl = [], [], []
        else:
            body, pre, post, decl = cache_gprs(body, clob, summ)
        head += decl
        if self.need_start_label:
            head.append(f'L_{f.start:08X}:')
        return '\n'.join(pre + head + body + ['}'] + post + [''])

    # Each handler emits code and returns True if control can fall through.
    def insn(self, i):
        op = i.op
        m = getattr(self, 'op_' + op, None)
        if m is None:
            self.e(f'gk_illegal(c, {h(i.addr)}, {h(i.word)}); return;')
            return False
        res = m(i)
        return True if res is None else res

    # -- branches ------------------------------------------------------------
    def op_b(self, i):
        if self.ana.is_pc_idiom(i):
            self.e(f'c->lr = {h(i.addr + 4)}; /* PC read idiom */')
            return True
        if i.lk:
            self.call(i.target, i.addr + 4)
            return True
        for s in self.jump(i.target):
            self.e(s)
        return False

    def op_bc(self, i):
        if self.ana.is_pc_idiom(i):
            self.e(f'c->lr = {h(i.addr + 4)}; /* PC read idiom */')
            return True
        if not (i.bo & 4):
            self.e('c->ctr--;')
        cnd = self.cond(i.bo, i.bi)
        if i.lk:
            self.e(f'if ({cnd}) {{')
            self.call(i.target, i.addr + 4)
            self.e('}')
            return True
        self.e(f'if ({cnd}) {{ ' + ' '.join(self.jump(i.target)) + ' }')
        return not bo_always(i.bo)

    def op_bclr(self, i):
        if not (i.bo & 4):
            self.e('c->ctr--;')
        cnd = self.cond(i.bo, i.bi)
        if i.lk:
            self.e(f'if ({cnd}) {{ uint32_t t_ = c->lr; c->lr = {h(i.addr + 4)}; gk_call(c, t_); }}')
            return True
        if bo_always(i.bo):
            self.e('return;')
            return False
        self.e(f'if ({cnd}) return;')
        return True

    def op_bcctr(self, i):
        cnd = self.cond(i.bo | 4, i.bi)
        if i.lk:
            self.e(f'if ({cnd}) {{ c->lr = {h(i.addr + 4)}; gk_call(c, c->ctr); }}')
            return True
        jt = self.ana.jumptables.get(i.addr)
        lines = []
        if jt:
            lines.append('switch (c->ctr) {')
            for t in sorted(set(jt.targets)):
                lines.append(f'    case {h(t)}: ' + ' '.join(self.jump(t)))
            lines.append('    default: gk_call(c, c->ctr); return;')
            lines.append('}')
        else:
            lines.append('gk_call(c, c->ctr); return;')
        if bo_always(i.bo):
            for l in lines:
                self.e(l)
            return False
        self.e(f'if ({cnd}) {{')
        for l in lines:
            self.e('    ' + l)
        self.e('}')
        return True

    def op_sc(self, i):
        self.e(f'c->pc = {h(i.addr + 4)}; gk_sc(c);')

    def op_rfi(self, i):
        self.e('gk_rfi(c); return;')
        return False

    def op_isync(self, i): self.e('/* isync */')
    def op_sync(self, i): self.e('/* sync */')
    def op_eieio(self, i): self.e('/* eieio */')

    def _trap_cond(self, to, a, b, ua, ub):
        parts = []
        if to & 16: parts.append(f'((int32_t){a} < (int32_t){b})')
        if to & 8: parts.append(f'((int32_t){a} > (int32_t){b})')
        if to & 4: parts.append(f'({a} == {b})')
        if to & 2: parts.append(f'({ua} < {ub})')
        if to & 1: parts.append(f'({ua} > {ub})')
        return ' || '.join(parts) if parts else '0'

    def op_tw(self, i):
        a, b = self.r(i.a), self.r(i.b)
        self.e(f'if ({self._trap_cond(i.d, a, b, a, b)}) gk_trap(c, {h(i.addr)});')

    def op_twi(self, i):
        a = self.r(i.a)
        self.e(f'if ({self._trap_cond(i.to, a, simm(i.imm), a, simm(i.imm))}) gk_trap(c, {h(i.addr)});')

    # -- integer arithmetic -----------------------------------------------
    def op_addi(self, i):
        self.e(f'{self.r(i.d)} = {self.ra0(i.a)} + {simm(i.imm)};')

    def op_addis(self, i):
        self.e(f'{self.r(i.d)} = {self.ra0(i.a)} + {h(i.imm << 16)};')

    def op_addic(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}; uint32_t r_ = a_ + {simm(i.imm)}; c->xer_ca = r_ < a_; {self.r(i.d)} = r_; }}')
        if i.rc:
            self.cr0(self.r(i.d))

    def op_subfic(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}; uint64_t s_ = (uint64_t)(uint32_t)~a_ + {simm(i.imm)} + 1u; '
               f'{self.r(i.d)} = (uint32_t)s_; c->xer_ca = (uint32_t)(s_ >> 32); }}')

    def op_mulli(self, i):
        self.e(f'{self.r(i.d)} = (uint32_t)((int32_t){self.r(i.a)} * (int32_t){i.imm});')

    def _ov(self, expr):
        self.e(f'c->xer_ov = ({expr}) & 1; c->xer_so |= c->xer_ov;')

    def _arith_tail(self, i):
        if i.rc:
            self.cr0(self.r(i.d))

    def op_add(self, i):
        if i.oe:
            self.e(f'{{ uint32_t a_ = {self.r(i.a)}, b_ = {self.r(i.b)}, r_ = a_ + b_; {self.r(i.d)} = r_;')
            self._ov('((a_ ^ r_) & (b_ ^ r_)) >> 31')
            self.e('}')
        else:
            self.e(f'{self.r(i.d)} = {self.r(i.a)} + {self.r(i.b)};')
        self._arith_tail(i)

    def op_addc(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}, b_ = {self.r(i.b)}, r_ = a_ + b_; c->xer_ca = r_ < a_; {self.r(i.d)} = r_;')
        if i.oe:
            self._ov('((a_ ^ r_) & (b_ ^ r_)) >> 31')
        self.e('}')
        self._arith_tail(i)

    def _add3(self, i, a_expr, b_expr):
        self.e(f'{{ uint32_t a_ = {a_expr}, b_ = {b_expr}; uint64_t s_ = (uint64_t)a_ + b_ + c->xer_ca; '
               f'uint32_t r_ = (uint32_t)s_; c->xer_ca = (uint32_t)(s_ >> 32); {self.r(i.d)} = r_;')
        if i.oe:
            self._ov('((a_ ^ r_) & (b_ ^ r_)) >> 31')
        self.e('}')
        self._arith_tail(i)

    def op_adde(self, i): self._add3(i, self.r(i.a), self.r(i.b))
    def op_addze(self, i): self._add3(i, self.r(i.a), '0u')
    def op_addme(self, i): self._add3(i, self.r(i.a), '0xFFFFFFFFu')
    def op_subfe(self, i): self._add3(i, f'~{self.r(i.a)}', self.r(i.b))
    def op_subfze(self, i): self._add3(i, f'~{self.r(i.a)}', '0u')
    def op_subfme(self, i): self._add3(i, f'~{self.r(i.a)}', '0xFFFFFFFFu')

    def op_subf(self, i):
        if i.oe:
            self.e(f'{{ uint32_t a_ = {self.r(i.a)}, b_ = {self.r(i.b)}, r_ = b_ - a_; {self.r(i.d)} = r_;')
            self._ov('((b_ ^ a_) & (b_ ^ r_)) >> 31')
            self.e('}')
        else:
            self.e(f'{self.r(i.d)} = {self.r(i.b)} - {self.r(i.a)};')
        self._arith_tail(i)

    def op_subfc(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}, b_ = {self.r(i.b)}, r_ = b_ - a_; c->xer_ca = b_ >= a_; {self.r(i.d)} = r_;')
        if i.oe:
            self._ov('((b_ ^ a_) & (b_ ^ r_)) >> 31')
        self.e('}')
        self._arith_tail(i)

    def op_neg(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}; {self.r(i.d)} = 0u - a_;')
        if i.oe:
            self._ov('a_ == 0x80000000u')
        self.e('}')
        self._arith_tail(i)

    def op_mullw(self, i):
        self.e(f'{{ int64_t p_ = (int64_t)(int32_t){self.r(i.a)} * (int32_t){self.r(i.b)}; {self.r(i.d)} = (uint32_t)p_;')
        if i.oe:
            self._ov('p_ != (int64_t)(int32_t)p_')
        self.e('}')
        self._arith_tail(i)

    def op_mulhw(self, i):
        self.e(f'{self.r(i.d)} = (uint32_t)(((int64_t)(int32_t){self.r(i.a)} * (int32_t){self.r(i.b)}) >> 32);')
        self._arith_tail(i)

    def op_mulhwu(self, i):
        self.e(f'{self.r(i.d)} = (uint32_t)(((uint64_t){self.r(i.a)} * {self.r(i.b)}) >> 32);')
        self._arith_tail(i)

    def op_divw(self, i):
        self.e(f'{{ int32_t a_ = (int32_t){self.r(i.a)}, b_ = (int32_t){self.r(i.b)}; '
               f'int ov_ = (b_ == 0) || ((uint32_t)a_ == 0x80000000u && b_ == -1); '
               f'{self.r(i.d)} = ov_ ? (a_ < 0 ? 0xFFFFFFFFu : 0u) : (uint32_t)(a_ / b_);')
        if i.oe:
            self._ov('ov_')
        self.e('}')
        self._arith_tail(i)

    def op_divwu(self, i):
        self.e(f'{{ uint32_t a_ = {self.r(i.a)}, b_ = {self.r(i.b)}; int ov_ = b_ == 0; '
               f'{self.r(i.d)} = ov_ ? 0u : a_ / b_;')
        if i.oe:
            self._ov('ov_')
        self.e('}')
        self._arith_tail(i)

    # -- compare -----------------------------------------------------------
    def op_cmp(self, i):
        self.e(f'GK_CMPS(c, {i.crfd}, {self.r(i.a)}, {self.r(i.b)});')

    def op_cmpl(self, i):
        self.e(f'GK_CMPU(c, {i.crfd}, {self.r(i.a)}, {self.r(i.b)});')

    def op_cmpi(self, i):
        self.e(f'GK_CMPS(c, {i.crfd}, {self.r(i.a)}, {simm(i.imm)});')

    def op_cmpli(self, i):
        self.e(f'GK_CMPU(c, {i.crfd}, {self.r(i.a)}, {h(i.imm)});')

    # -- logical -------------------------------------------------------------
    def _log(self, i, expr):
        self.e(f'{self.r(i.a)} = {expr};')
        if i.rc:
            self.cr0(self.r(i.a))

    def op_and(self, i): self._log(i, f'{self.r(i.s)} & {self.r(i.b)}')
    def op_andc(self, i): self._log(i, f'{self.r(i.s)} & ~{self.r(i.b)}')
    def op_or(self, i): self._log(i, f'{self.r(i.s)} | {self.r(i.b)}')
    def op_orc(self, i): self._log(i, f'{self.r(i.s)} | ~{self.r(i.b)}')
    def op_xor(self, i): self._log(i, f'{self.r(i.s)} ^ {self.r(i.b)}')
    def op_nand(self, i): self._log(i, f'~({self.r(i.s)} & {self.r(i.b)})')
    def op_nor(self, i): self._log(i, f'~({self.r(i.s)} | {self.r(i.b)})')
    def op_eqv(self, i): self._log(i, f'~({self.r(i.s)} ^ {self.r(i.b)})')
    def op_ori(self, i): self._log(i, f'{self.r(i.s)} | {h(i.imm)}')
    def op_oris(self, i): self._log(i, f'{self.r(i.s)} | {h(i.imm << 16)}')
    def op_xori(self, i): self._log(i, f'{self.r(i.s)} ^ {h(i.imm)}')
    def op_xoris(self, i): self._log(i, f'{self.r(i.s)} ^ {h(i.imm << 16)}')
    def op_andi(self, i): self._log(i, f'{self.r(i.s)} & {h(i.imm)}')
    def op_andis(self, i): self._log(i, f'{self.r(i.s)} & {h(i.imm << 16)}')
    def op_extsb(self, i): self._log(i, f'(uint32_t)(int32_t)(int8_t){self.r(i.s)}')
    def op_extsh(self, i): self._log(i, f'(uint32_t)(int32_t)(int16_t){self.r(i.s)}')
    def op_cntlzw(self, i): self._log(i, f'GK_CLZ({self.r(i.s)})')

    # -- shifts / rotates -----------------------------------------------------
    def op_slw(self, i):
        self._log(i, f'(({self.r(i.b)} & 0x20u) ? 0u : ({self.r(i.s)} << ({self.r(i.b)} & 31u)))')

    def op_srw(self, i):
        self._log(i, f'(({self.r(i.b)} & 0x20u) ? 0u : ({self.r(i.s)} >> ({self.r(i.b)} & 31u)))')

    def op_sraw(self, i):
        self.e(f'{{ int32_t s_ = (int32_t){self.r(i.s)}; uint32_t n_ = {self.r(i.b)} & 0x3Fu; uint32_t r_; '
               f'if (n_ > 31) {{ r_ = (uint32_t)(s_ >> 31); c->xer_ca = s_ < 0; }} '
               f'else {{ r_ = (uint32_t)(s_ >> n_); c->xer_ca = (s_ < 0) && n_ && ((uint32_t)s_ & ((1u << n_) - 1u)); }} '
               f'{self.r(i.a)} = r_; }}')
        if i.rc:
            self.cr0(self.r(i.a))

    def op_srawi(self, i):
        n = i.sh
        if n == 0:
            self.e(f'{self.r(i.a)} = {self.r(i.s)}; c->xer_ca = 0;')
        else:
            self.e(f'{{ int32_t s_ = (int32_t){self.r(i.s)}; '
                   f'c->xer_ca = (s_ < 0) && ((uint32_t)s_ & {h((1 << n) - 1)}); '
                   f'{self.r(i.a)} = (uint32_t)(s_ >> {n}); }}')
        if i.rc:
            self.cr0(self.r(i.a))

    def _rot(self, x, n):
        if isinstance(n, int):
            return x if n == 0 else f'(({x} << {n}) | ({x} >> {32 - n}))'
        return f'GK_ROTL({x}, {n})'

    def op_rlwinm(self, i):
        m = mask32(i.mb, i.me)
        rot = self._rot(self.r(i.s), i.sh)
        expr = rot if m == 0xFFFFFFFF else f'({rot} & {h(m)})'
        self._log(i, expr)

    def op_rlwnm(self, i):
        m = mask32(i.mb, i.me)
        rot = self._rot(self.r(i.s), f'({self.r(i.b)} & 31u)')
        self._log(i, rot if m == 0xFFFFFFFF else f'({rot} & {h(m)})')

    def op_rlwimi(self, i):
        m = mask32(i.mb, i.me)
        rot = self._rot(self.r(i.s), i.sh)
        self._log(i, f'(({rot} & {h(m)}) | ({self.r(i.a)} & {h(~m)}))')

    # -- CR ops ------------------------------------------------------------
    def _crbit(self, b):
        return f'((c->cr[{b >> 2}] >> {3 - (b & 3)}) & 1u)'

    def _crop(self, i, expr):
        self.e(f'{{ uint32_t v_ = ({expr}) & 1u; GK_CRBIT_SET(c, {i.bt}, v_); }}')

    def op_crand(self, i): self._crop(i, f'{self._crbit(i.ba)} & {self._crbit(i.bb)}')
    def op_cror(self, i): self._crop(i, f'{self._crbit(i.ba)} | {self._crbit(i.bb)}')
    def op_crxor(self, i): self._crop(i, f'{self._crbit(i.ba)} ^ {self._crbit(i.bb)}')
    def op_crnand(self, i): self._crop(i, f'~({self._crbit(i.ba)} & {self._crbit(i.bb)})')
    def op_crnor(self, i): self._crop(i, f'~({self._crbit(i.ba)} | {self._crbit(i.bb)})')
    def op_creqv(self, i): self._crop(i, f'~({self._crbit(i.ba)} ^ {self._crbit(i.bb)})')
    def op_crandc(self, i): self._crop(i, f'{self._crbit(i.ba)} & ~{self._crbit(i.bb)}')
    def op_crorc(self, i): self._crop(i, f'{self._crbit(i.ba)} | ~{self._crbit(i.bb)}')

    def op_mcrf(self, i):
        self.e(f'c->cr[{i.crfd}] = c->cr[{i.crfs}];')

    def op_mcrxr(self, i):
        self.e(f'c->cr[{i.crfd}] = (uint8_t)((c->xer_so << 3) | (c->xer_ov << 2) | (c->xer_ca << 1)); '
               'c->xer_so = c->xer_ov = c->xer_ca = 0;')

    def op_mfcr(self, i):
        self.e(f'{self.r(i.d)} = gk_cr_pack(c);')

    def op_mtcrf(self, i):
        self.e(f'gk_cr_unpack(c, {self.r(i.s)}, {i.crm});')

    # -- SPRs / system ------------------------------------------------------
    def op_mfspr(self, i):
        s, d = i.spr, self.r(i.d)
        if s == 8: self.e(f'{d} = c->lr;')
        elif s == 9: self.e(f'{d} = c->ctr;')
        elif s == 1: self.e(f'{d} = gk_xer_pack(c);')
        elif 912 <= s <= 919: self.e(f'{d} = c->gqr[{s - 912}];')
        elif s == 26: self.e(f'{d} = c->srr0;')
        elif s == 27: self.e(f'{d} = c->srr1;')
        elif s == 22: self.e(f'{d} = gk_get_dec(c);')
        elif s in (268, 284): self.e(f'{d} = (uint32_t)gk_get_tb(c);')
        elif s in (269, 285): self.e(f'{d} = (uint32_t)(gk_get_tb(c) >> 32);')
        else: self.e(f'{d} = c->spr[{s}]; /* {SPR_NAMES.get(s, "SPR")} */')

    def op_mtspr(self, i):
        s, v = i.spr, self.r(i.d)
        if s == 8: self.e(f'c->lr = {v};')
        elif s == 9: self.e(f'c->ctr = {v};')
        elif s == 1: self.e(f'gk_xer_unpack(c, {v});')
        elif 912 <= s <= 919: self.e(f'c->gqr[{s - 912}] = {v};')
        elif s == 26: self.e(f'c->srr0 = {v};')
        elif s == 27: self.e(f'c->srr1 = {v};')
        elif s == 22: self.e(f'gk_set_dec(c, {v});')
        elif s == 284: self.e(f'gk_set_tb(c, 0, {v});')
        elif s == 285: self.e(f'gk_set_tb(c, 1, {v});')
        else: self.e(f'gk_mtspr(c, {s}, {v}); /* {SPR_NAMES.get(s, "SPR")} */')

    def op_mftb(self, i):
        if i.spr == 269:
            self.e(f'{self.r(i.d)} = (uint32_t)(gk_get_tb(c) >> 32);')
        else:
            self.e(f'{self.r(i.d)} = (uint32_t)gk_get_tb(c);')

    def op_mfmsr(self, i): self.e(f'{self.r(i.d)} = c->msr;')
    def op_mtmsr(self, i): self.e(f'gk_set_msr(c, {self.r(i.d)});')
    def op_mfsr(self, i): self.e(f'{self.r(i.d)} = c->sr[{i.sr}];')
    def op_mtsr(self, i): self.e(f'c->sr[{i.sr}] = {self.r(i.d)};')
    def op_mfsrin(self, i): self.e(f'{self.r(i.d)} = c->sr[{self.r(i.b)} >> 28];')
    def op_mtsrin(self, i): self.e(f'c->sr[{self.r(i.b)} >> 28] = {self.r(i.d)};')

    def _nop(self, i): self.e(f'/* {i.op} */')
    op_dcbf = op_dcbst = op_dcbt = op_dcbtst = op_icbi = op_tlbie = op_tlbsync = op_tlbia = op_tlbld = op_tlbli = _nop

    def op_dcbi(self, i):
        self.e(f'gk_dcbi(c, {self.ra0(i.a)} + {self.r(i.b)});')

    def op_dcbz(self, i):
        self.e(f'gk_dcbz(c, ({self.ra0(i.a)} + {self.r(i.b)}) & ~31u);')

    def op_dcbz_l(self, i):
        self.e(f'gk_dcbz(c, ({self.ra0(i.a)} + {self.r(i.b)}) & ~31u);')

    def op_eciwx(self, i): self.e(f'{self.r(i.d)} = 0; /* eciwx */')
    def op_ecowx(self, i): self.e('/* ecowx */')

    # -- integer loads / stores ---------------------------------------------
    def _ea_d(self, i):
        return f'{self.ra0(i.a)} + {simm(i.imm)}'

    def _ea_x(self, i):
        return f'{self.ra0(i.a)} + {self.r(i.b)}'

    _LD = {'lwz': ('@MR32({})', 'd'), 'lbz': ('(uint32_t)@MR8({})', 'd'),
           'lhz': ('(uint32_t)@MR16({})', 'd'), 'lha': ('(uint32_t)(int32_t)(int16_t)@MR16({})', 'd')}
    _ST = {'stw': '@MW32({}, {})', 'stb': '@MW8({}, (uint8_t){})', 'sth': '@MW16({}, (uint16_t){})'}

    @staticmethod
    def _sp_base(a):
        """r1 (stack), r2 and r13 (small data) always point into MEM1"""
        return a in (1, 2, 13) and not os.environ.get('GK_NO_SPMEM')

    def _acc(self, tmpl, i, form='d'):
        """'@' in a template becomes S (unchecked) for stack / small-data d-form
        accesses, G (checked) otherwise"""
        return tmpl.replace('@', 'S' if form == 'd' and self._sp_base(i.a) else 'G')

    def _load(self, i, base, form, update):
        tmpl = self._acc(self._LD[base][0], i, form)
        ea = self._ea_d(i) if form == 'd' else self._ea_x(i)
        if update:
            self.e(f'{{ uint32_t ea_ = {ea}; {self.r(i.d)} = {tmpl.format("ea_")}; {self.r(i.a)} = ea_; }}')
        else:
            self.e(f'{self.r(i.d)} = {tmpl.format(ea)};')

    def _store(self, i, base, form, update):
        tmpl = self._acc(self._ST[base], i, form)
        ea = self._ea_d(i) if form == 'd' else self._ea_x(i)
        if update:
            self.e(f'{{ uint32_t ea_ = {ea}; {tmpl.format("ea_", self.r(i.d))}; {self.r(i.a)} = ea_; }}')
        else:
            self.e(f'{tmpl.format(ea, self.r(i.d))};')

    def __getattr__(self, name):
        # synthesize integer load/store handlers
        if not name.startswith('op_'):
            raise AttributeError(name)
        op = name[3:]
        for base in ('lwz', 'lbz', 'lhz', 'lha'):
            for suf, form, upd in (('', 'd', False), ('u', 'd', True), ('x', 'x', False), ('ux', 'x', True)):
                if op == base + suf:
                    return lambda i, b=base, f=form, u=upd: self._load(i, b, f, u)
        for base in ('stw', 'stb', 'sth'):
            for suf, form, upd in (('', 'd', False), ('u', 'd', True), ('x', 'x', False), ('ux', 'x', True)):
                if op == base + suf:
                    return lambda i, b=base, f=form, u=upd: self._store(i, b, f, u)
        for base in ('lfs', 'lfd'):
            for suf, form, upd in (('', 'd', False), ('u', 'd', True), ('x', 'x', False), ('ux', 'x', True)):
                if op == base + suf:
                    return lambda i, b=base, f=form, u=upd: self._fload(i, b, f, u)
        for base in ('stfs', 'stfd'):
            for suf, form, upd in (('', 'd', False), ('u', 'd', True), ('x', 'x', False), ('ux', 'x', True)):
                if op == base + suf:
                    return lambda i, b=base, f=form, u=upd: self._fstore(i, b, f, u)
        raise AttributeError(name)

    def op_lhbrx(self, i):
        self.e(f'{self.r(i.d)} = (uint32_t)GK_BSWAP16(GMR16({self._ea_x(i)}));')

    def op_lwbrx(self, i):
        self.e(f'{self.r(i.d)} = GK_BSWAP32(GMR32({self._ea_x(i)}));')

    def op_sthbrx(self, i):
        self.e(f'GMW16({self._ea_x(i)}, GK_BSWAP16((uint16_t){self.r(i.d)}));')

    def op_stwbrx(self, i):
        self.e(f'GMW32({self._ea_x(i)}, GK_BSWAP32({self.r(i.d)}));')

    def op_lmw(self, i):
        self.e(f'{{ uint32_t ea_ = {self._ea_d(i)};')
        m = 'S' if self._sp_base(i.a) else 'G'
        for k, rr in enumerate(range(i.d, 32)):
            self.e(f'    c->r[{rr}] = {m}MR32(ea_ + {4 * k}u);')
        self.e('}')

    def op_stmw(self, i):
        self.e(f'{{ uint32_t ea_ = {self._ea_d(i)};')
        m = 'S' if self._sp_base(i.a) else 'G'
        for k, rr in enumerate(range(i.d, 32)):
            self.e(f'    {m}MW32(ea_ + {4 * k}u, c->r[{rr}]);')
        self.e('}')

    def op_lswi(self, i):
        self.e(f'gk_lswi(c, {i.d}, {self.ra0(i.a)}, {i.nb or 32});')

    def op_stswi(self, i):
        self.e(f'gk_stswi(c, {i.d}, {self.ra0(i.a)}, {i.nb or 32});')

    def op_lswx(self, i):
        self.e(f'gk_lswi(c, {i.d}, {self._ea_x(i)}, c->xer_bc);')

    def op_stswx(self, i):
        self.e(f'gk_stswi(c, {i.d}, {self._ea_x(i)}, c->xer_bc);')

    def op_lwarx(self, i):
        self.e(f'{{ uint32_t ea_ = {self._ea_x(i)}; {self.r(i.d)} = GMR32(ea_); c->reserve = 1; c->reserve_addr = ea_; }}')

    def op_stwcx(self, i):
        self.e(f'{{ uint32_t ea_ = {self._ea_x(i)}; if (c->reserve && c->reserve_addr == ea_) '
               f'{{ GMW32(ea_, {self.r(i.d)}); c->cr[0] = (uint8_t)(2 | c->xer_so); }} '
               f'else c->cr[0] = (uint8_t)c->xer_so; c->reserve = 0; }}')

    # -- FP loads / stores --------------------------------------------------
    def _fload(self, i, base, form, update):
        ea = self._ea_d(i) if form == 'd' else self._ea_x(i)
        m = 'S' if form == 'd' and self._sp_base(i.a) else 'G'
        self.e(f'{{ uint32_t ea_ = {ea};')
        if base == 'lfs':
            self.e(f'    double v_ = GK_U2D(gk_conv_to_double({m}MR32(ea_))); {self.fps0(i.d)} = v_; {self.fps1(i.d)} = v_;')
        else:
            self.e(f'    {self.fps0(i.d)} = GK_U2D({m}MR64(ea_));')
        if update:
            self.e(f'    {self.r(i.a)} = ea_;')
        self.e('}')

    def _fstore(self, i, base, form, update):
        ea = self._ea_d(i) if form == 'd' else self._ea_x(i)
        m = 'S' if form == 'd' and self._sp_base(i.a) else 'G'
        self.e(f'{{ uint32_t ea_ = {ea};')
        if base == 'stfs':
            self.e(f'    {m}MW32(ea_, gk_conv_to_single(GK_D2U({self.fps0(i.d)})));')
        else:
            self.e(f'    {m}MW64(ea_, GK_D2U({self.fps0(i.d)}));')
        if update:
            self.e(f'    {self.r(i.a)} = ea_;')
        self.e('}')

    def op_stfiwx(self, i):
        self.e(f'GMW32({self._ea_x(i)}, (uint32_t)GK_D2U({self.fps0(i.d)}));')

    # -- FP arithmetic ------------------------------------------------------
    def _fd(self, i, expr, single, rc=True):
        if single:
            self.e(f'{{ double t_ = GK_FS({expr}); {self.fps0(i.d)} = t_; {self.fps1(i.d)} = t_; }}')
        else:
            self.e(f'{self.fps0(i.d)} = {expr};')
        if rc and i.rc:
            self.cr1()

    def op_fadd(self, i): self._fd(i, f'{self.fps0(i.a)} + {self.fps0(i.b)}', False)
    def op_fadds(self, i): self._fd(i, f'{self.fps0(i.a)} + {self.fps0(i.b)}', True)
    def op_fsub(self, i): self._fd(i, f'{self.fps0(i.a)} - {self.fps0(i.b)}', False)
    def op_fsubs(self, i): self._fd(i, f'{self.fps0(i.a)} - {self.fps0(i.b)}', True)
    def op_fmul(self, i): self._fd(i, f'{self.fps0(i.a)} * {self.fps0(i.c)}', False)
    def op_fmuls(self, i): self._fd(i, f'{self.fps0(i.a)} * GK_F25({self.fps0(i.c)})', True)
    def op_fdiv(self, i): self._fd(i, f'{self.fps0(i.a)} / {self.fps0(i.b)}', False)
    def op_fdivs(self, i): self._fd(i, f'{self.fps0(i.a)} / {self.fps0(i.b)}', True)
    def op_fsqrt(self, i): self._fd(i, f'sqrt({self.fps0(i.b)})', False)
    def op_fsqrts(self, i): self._fd(i, f'sqrt({self.fps0(i.b)})', True)
    def op_fres(self, i): self._fd(i, f'gk_fres({self.fps0(i.b)})', True)
    def op_frsqrte(self, i): self._fd(i, f'gk_frsqrte({self.fps0(i.b)})', False)

    def _fma(self, i, kind, single):
        a, b, cc = self.fps0(i.a), self.fps0(i.b), self.fps0(i.c)
        if single:
            cc = f'GK_F25({cc})'
        base = {'madd': f'GK_FMA({a}, {cc}, {b})', 'msub': f'GK_FMA({a}, {cc}, -{b})',
                'nmadd': f'GK_FMA({a}, {cc}, {b})', 'nmsub': f'GK_FMA({a}, {cc}, -{b})'}[kind]
        if single:
            base = f'GK_FS({base})'
        if kind.startswith('n'):
            base = f'gk_neg_nonnan({base})'
        if single:
            self.e(f'{{ double t_ = {base}; {self.fps0(i.d)} = t_; {self.fps1(i.d)} = t_; }}')
        else:
            self.e(f'{self.fps0(i.d)} = {base};')
        if i.rc:
            self.cr1()

    def op_fmadd(self, i): self._fma(i, 'madd', False)
    def op_fmsub(self, i): self._fma(i, 'msub', False)
    def op_fnmadd(self, i): self._fma(i, 'nmadd', False)
    def op_fnmsub(self, i): self._fma(i, 'nmsub', False)
    def op_fmadds(self, i): self._fma(i, 'madd', True)
    def op_fmsubs(self, i): self._fma(i, 'msub', True)
    def op_fnmadds(self, i): self._fma(i, 'nmadd', True)
    def op_fnmsubs(self, i): self._fma(i, 'nmsub', True)

    def op_fsel(self, i):
        self._fd(i, f'(({self.fps0(i.a)} >= 0.0) ? {self.fps0(i.c)} : {self.fps0(i.b)})', False)

    def _fbits(self, i, expr):
        self.e(f'{self.fps0(i.d)} = GK_U2D({expr});')
        if i.rc:
            self.cr1()

    def op_fmr(self, i): self._fbits(i, f'GK_D2U({self.fps0(i.b)})')
    def op_fneg(self, i): self._fbits(i, f'GK_D2U({self.fps0(i.b)}) ^ 0x8000000000000000ull')
    def op_fabs(self, i): self._fbits(i, f'GK_D2U({self.fps0(i.b)}) & 0x7FFFFFFFFFFFFFFFull')
    def op_fnabs(self, i): self._fbits(i, f'GK_D2U({self.fps0(i.b)}) | 0x8000000000000000ull')

    def op_frsp(self, i):
        self._fd(i, self.fps0(i.b), True)

    def op_fctiw(self, i):
        self.e(f'{self.fps0(i.d)} = GK_U2D(gk_fctiw(c, {self.fps0(i.b)}, 0));')
        if i.rc:
            self.cr1()

    def op_fctiwz(self, i):
        self.e(f'{self.fps0(i.d)} = GK_U2D(gk_fctiw(c, {self.fps0(i.b)}, 1));')
        if i.rc:
            self.cr1()

    def op_fcmpu(self, i):
        self.e(f'gk_fcmp(c, {i.crfd}, {self.fps0(i.a)}, {self.fps0(i.b)});')

    op_fcmpo = op_fcmpu

    def op_mffs(self, i):
        self.e(f'{self.fps0(i.d)} = GK_U2D(0xFFF8000000000000ull | c->fpscr);')
        if i.rc:
            self.cr1()

    def op_mtfsf(self, i):
        m = 0
        for k in range(8):
            if i.fm & (0x80 >> k):
                m |= 0xF0000000 >> (4 * k)
        self.e(f'gk_set_fpscr(c, (c->fpscr & {h(~m)}) | ((uint32_t)GK_D2U({self.fps0(i.b)}) & {h(m)}));')
        if i.rc:
            self.cr1()

    def op_mtfsfi(self, i):
        sh = 28 - 4 * i.crfd
        self.e(f'gk_set_fpscr(c, (c->fpscr & {h(~(0xF << sh))}) | {h(i.imm << sh)});')
        if i.rc:
            self.cr1()

    def op_mtfsb0(self, i):
        self.e(f'gk_set_fpscr(c, c->fpscr & {h(~(0x80000000 >> i.bt))});')
        if i.rc:
            self.cr1()

    def op_mtfsb1(self, i):
        self.e(f'gk_set_fpscr(c, c->fpscr | {h(0x80000000 >> i.bt)});')
        if i.rc:
            self.cr1()

    def op_mcrfs(self, i):
        sh = 28 - 4 * i.crfs
        self.e(f'c->cr[{i.crfd}] = (uint8_t)((c->fpscr >> {sh}) & 0xF);')

    # -- paired singles -------------------------------------------------------
    def _ps2(self, i, e0, e1, round_=True):
        if round_:
            e0, e1 = f'GK_FS({e0})', f'GK_FS({e1})'
        self.e(f'{{ double t0_ = {e0}, t1_ = {e1}; {self.fps0(i.d)} = t0_; {self.fps1(i.d)} = t1_; }}')
        if i.rc:
            self.cr1()

    def _p(self, n):
        return self.fps0(n), self.fps1(n)

    def op_ps_add(self, i):
        (a0, a1), (b0, b1) = self._p(i.a), self._p(i.b)
        self._ps2(i, f'{a0} + {b0}', f'{a1} + {b1}')

    def op_ps_sub(self, i):
        (a0, a1), (b0, b1) = self._p(i.a), self._p(i.b)
        self._ps2(i, f'{a0} - {b0}', f'{a1} - {b1}')

    def op_ps_mul(self, i):
        (a0, a1), (c0, c1) = self._p(i.a), self._p(i.c)
        self._ps2(i, f'{a0} * GK_F25({c0})', f'{a1} * GK_F25({c1})')

    def op_ps_div(self, i):
        (a0, a1), (b0, b1) = self._p(i.a), self._p(i.b)
        self._ps2(i, f'{a0} / {b0}', f'{a1} / {b1}')

    def _psfma(self, i, sign_b, neg, c_lane=None):
        (a0, a1), (b0, b1), (c0, c1) = self._p(i.a), self._p(i.b), self._p(i.c)
        if c_lane == 0:
            c1 = c0
        elif c_lane == 1:
            c0 = c1
        sb = '-' if sign_b else ''
        e0 = f'GK_FS(GK_FMA({a0}, GK_F25({c0}), {sb}{b0}))'
        e1 = f'GK_FS(GK_FMA({a1}, GK_F25({c1}), {sb}{b1}))'
        if neg:
            e0, e1 = f'gk_neg_nonnan({e0})', f'gk_neg_nonnan({e1})'
        self._ps2(i, e0, e1, round_=False)

    def op_ps_madd(self, i): self._psfma(i, False, False)
    def op_ps_msub(self, i): self._psfma(i, True, False)
    def op_ps_nmadd(self, i): self._psfma(i, False, True)
    def op_ps_nmsub(self, i): self._psfma(i, True, True)
    def op_ps_madds0(self, i): self._psfma(i, False, False, 0)
    def op_ps_madds1(self, i): self._psfma(i, False, False, 1)

    def op_ps_muls0(self, i):
        (a0, a1), (c0, _) = self._p(i.a), self._p(i.c)
        self._ps2(i, f'{a0} * GK_F25({c0})', f'{a1} * GK_F25({c0})')

    def op_ps_muls1(self, i):
        (a0, a1), (_, c1) = self._p(i.a), self._p(i.c)
        self._ps2(i, f'{a0} * GK_F25({c1})', f'{a1} * GK_F25({c1})')

    def op_ps_sum0(self, i):
        (a0, _), (_, b1), (_, c1) = self._p(i.a), self._p(i.b), self._p(i.c)
        self._ps2(i, f'{a0} + {b1}', c1)

    def op_ps_sum1(self, i):
        (a0, _), (_, b1), (c0, _) = self._p(i.a), self._p(i.b), self._p(i.c)
        self._ps2(i, c0, f'{a0} + {b1}')

    def op_ps_sel(self, i):
        (a0, a1), (b0, b1), (c0, c1) = self._p(i.a), self._p(i.b), self._p(i.c)
        self._ps2(i, f'(({a0} >= 0.0) ? {c0} : {b0})', f'(({a1} >= 0.0) ? {c1} : {b1})', round_=False)

    def op_ps_res(self, i):
        b0, b1 = self._p(i.b)
        self._ps2(i, f'gk_fres({b0})', f'gk_fres({b1})')

    def op_ps_rsqrte(self, i):
        b0, b1 = self._p(i.b)
        self._ps2(i, f'gk_frsqrte({b0})', f'gk_frsqrte({b1})')

    def _psbits(self, i, op):
        b0, b1 = self._p(i.b)
        if op == 'mr':
            e0, e1 = b0, b1
        else:
            fx = {'neg': '^ 0x8000000000000000ull', 'abs': '& 0x7FFFFFFFFFFFFFFFull',
                  'nabs': '| 0x8000000000000000ull'}[op]
            e0, e1 = f'GK_U2D(GK_D2U({b0}) {fx})', f'GK_U2D(GK_D2U({b1}) {fx})'
        self._ps2(i, e0, e1, round_=False)

    def op_ps_mr(self, i): self._psbits(i, 'mr')
    def op_ps_neg(self, i): self._psbits(i, 'neg')
    def op_ps_abs(self, i): self._psbits(i, 'abs')
    def op_ps_nabs(self, i): self._psbits(i, 'nabs')

    def _merge(self, i, la, lb):
        a = self._p(i.a)[la]
        b = self._p(i.b)[lb]
        e1 = f'GK_FS({b})' if lb == 0 else b
        self._ps2(i, a, e1, round_=False)

    def op_ps_merge00(self, i): self._merge(i, 0, 0)
    def op_ps_merge01(self, i): self._merge(i, 0, 1)
    def op_ps_merge10(self, i): self._merge(i, 1, 0)
    def op_ps_merge11(self, i): self._merge(i, 1, 1)

    def op_ps_cmpu0(self, i):
        self.e(f'gk_fcmp(c, {i.crfd}, {self.fps0(i.a)}, {self.fps0(i.b)});')

    def op_ps_cmpu1(self, i):
        self.e(f'gk_fcmp(c, {i.crfd}, {self.fps1(i.a)}, {self.fps1(i.b)});')

    op_ps_cmpo0 = op_ps_cmpu0
    op_ps_cmpo1 = op_ps_cmpu1

    def _psq(self, i, store, update, indexed):
        if indexed:
            ea = self._ea_x(i)
        else:
            ea = f'{self.ra0(i.a)} + {simm(i.imm)}'
        fn = 'gk_psq_st' if store else 'gk_psq_l'
        upd = f' {self.r(i.a)} = ea_;' if update else ''
        self.e(f'{{ uint32_t ea_ = {ea}; {fn}(c, {i.d}, ea_, {i.w}, {i.i});{upd} }}')

    def op_psq_l(self, i): self._psq(i, False, False, False)
    def op_psq_lu(self, i): self._psq(i, False, True, False)
    def op_psq_st(self, i): self._psq(i, True, False, False)
    def op_psq_stu(self, i): self._psq(i, True, True, False)
    def op_psq_lx(self, i): self._psq(i, False, False, True)
    def op_psq_lux(self, i): self._psq(i, False, True, True)
    def op_psq_stx(self, i): self._psq(i, True, False, True)
    def op_psq_stux(self, i): self._psq(i, True, True, True)
