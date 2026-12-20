/* Gekko -> ARM (A32) function translator, first stage: integer code.
 *
 * Covers what leaf integer functions use: arithmetic, logical, rotate and
 * shift, compare and CR operations, loads and stores (checked and
 * unchecked), LR/CTR moves, local branches (with the generated C's
 * interrupt check on back-edges) and returns. Anything else refuses the
 * function, with ctx->error naming the instruction. Semantics follow
 * tools/gekkorecomp/codegen.py exactly, so the generated C is the reference
 * in tests (xlate/test). */
#include "xlate.h"
#include "a32.h"
#include "ppc.h"
#include "gekko.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define OFF_R(n)   ((int)offsetof(CPU, r) + 4 * (n))
#define OFF_CR(n)  ((int)offsetof(CPU, cr) + (n))
#define OFF_LR     ((int)offsetof(CPU, lr))
#define OFF_CTR    ((int)offsetof(CPU, ctr))
#define OFF_CA     ((int)offsetof(CPU, xer_ca))
#define OFF_SO     ((int)offsetof(CPU, xer_so))
#define OFF_OV     ((int)offsetof(CPU, xer_ov))
#define OFF_F0(n)  ((int)offsetof(CPU, f) + 16 * (n))
#define OFF_F1(n)  ((int)offsetof(CPU, f) + 16 * (n) + 8)
#define OFF_FPSCR  ((int)offsetof(CPU, fpscr))
#define OFF_GQR(n) ((int)offsetof(CPU, gqr) + 4 * (n))
#define OFF_MSR    ((int)offsetof(CPU, msr))
#define OFF_SRR0   ((int)offsetof(CPU, srr0))
#define OFF_SRR1   ((int)offsetof(CPU, srr1))
#define OFF_PC     ((int)offsetof(CPU, pc))
#define OFF_RES    ((int)offsetof(CPU, reserve))
#define OFF_RESA   ((int)offsetof(CPU, reserve_addr))
#define OFF_SR(n)  ((int)offsetof(CPU, sr) + 4 * (n))
#define OFF_SPR(n) ((int)offsetof(CPU, spr) + 4 * (n))

enum { RC = R11, RMEM = R10 };      /* CPU *c, guest RAM base */
#define CACHE_FIRST R4
#define CACHE_N 6

/* kind 0: branch to insn's label, 1: branch to the epilogue, 2: data word of
 * a jump table = byte offset of insn's label from word `base` */
typedef struct { size_t at; int insn; int kind; size_t base; } fixup;

typedef struct {
    xl_ctx *x;
    const xl_func *f;
    ppc_insn *ins;
    int n;
    int8_t host[32];                /* guest GPR -> cached host register, -1 = in memory */
    uint32_t written;               /* guest GPRs the function writes (bit mask) */
    long *label;                    /* code word index per instruction, -1 if none yet */
    uint8_t *is_target;
    fixup *fx; int nfx, capfx;
    int fail;
    /* FPR lanes (ps0, ps1) cached in VFP registers: d8-d15 (callee-saved, pushed
     * in the prologue) then d16-d31 (saved around host calls while in use) */
    int8_t fh[32][2];
    uint64_t fwritten;              /* bit 2n + lane: lanes the function writes */
    int nlo;                        /* d8 .. d8+nlo-1 in use (pushed in the prologue) */
    int nhi;                        /* d16 .. d16+nhi-1 in use (functions without calls only) */
    int scratch;                    /* sp offset of the scratch word */
    uint16_t pushed;                /* core registers the prologue pushes (lr included) */
    /* FPRs whose ps1 a single-precision result has set equal to ps0 but that
     * is still to be written (each such write deferred to the next reader,
     * call, branch or label: most are overwritten before) */
    uint32_t mir;
    /* the ARM flags still hold the compare that set CR field fl_field (kind 0:
     * signed, 1: unsigned, 2: floating point): a branch on that field right
     * after it tests the flags instead of the CR byte */
    int fl_ok, fl_field, fl_kind;
    /* CR fields live after each instruction (bit f: field f), not counting a
     * read a branch makes through the flags (fuse[k]: the branch at k tests
     * the flags of the compare at k - 1); NULL: every CR write is stored */
    uint8_t *crout, *fuse;
    int cur;                        /* index of the instruction being translated */
    int ea;                         /* register holding the next access's ea (R0, or a cached base) */
    /* out-of-line code (slow paths), placed after the epilogue */
    struct cold_stub { size_t br, back; int cond; size_t off, len; int inl; } *cs;
    int ncs, capcs;
    uint32_t *cbuf; size_t ncbuf, capcbuf;
} T;

/* ------------------------------------------------------------ emission */

/* does this A32 instruction change the APSR flags (conservatively)? */
static int clobbers_flags(uint32_t w) {
    if (w >> 28 == 0xF) return 1;
    if ((w & 0x0FFFFFD0u) == 0x012FFF10u) return 1;           /* blx / bx reg: host code runs (before the
                                                                 S-bit test below, which reads them as 0) */
    uint32_t op1 = (w >> 25) & 7;
    if (op1 <= 1) return (w >> 20) & 1;                       /* S bit (or a halfword load: kept conservative) */
    if (op1 == 5) return (w >> 24) & 1;                       /* bl */
    if ((w & 0x0FFFFFFFu) == 0x0EF1FA10u) return 1;           /* vmrs APSR_nzcv, fpscr */
    return 0;
}
static void emit(T *t, uint32_t w) {
    if (clobbers_flags(w)) t->fl_ok = 0;
    xl_ctx *x = t->x;
    if (x->n == x->cap) {
        x->cap = x->cap ? x->cap * 2 : 4096;
        x->code = realloc(x->code, x->cap * 4);
    }
    x->code[x->n++] = w;
}
static void refuse(T *t, const char *why, uint32_t addr) {
    if (!t->fail) { t->fail = 1; t->x->error = why; t->x->error_addr = addr; }
}
static void mov32(T *t, int rd, uint32_t v) {
    int imm = a32_imm(v);
    if (imm >= 0) { emit(t, a32_dp_i(C_AL, DP_MOV, 0, rd, 0, imm)); return; }
    imm = a32_imm(~v);
    if (imm >= 0) { emit(t, a32_dp_i(C_AL, DP_MVN, 0, rd, 0, imm)); return; }
    emit(t, a32_movw(C_AL, rd, v & 0xFFFF));
    if (v >> 16) emit(t, a32_movt(C_AL, rd, v >> 16));
}
/* rd = rn OP imm, using r12 when imm does not encode (rd, rn != r12) */
static void dp_imm(T *t, int op, int s, int rd, int rn, uint32_t v) {
    int imm = a32_imm(v);
    if (imm >= 0) { emit(t, a32_dp_i(C_AL, op, s, rd, rn, imm)); return; }
    if (op == DP_ADD || op == DP_SUB) {
        int neg = a32_imm((uint32_t)-v);
        if (neg >= 0) { emit(t, a32_dp_i(C_AL, op == DP_ADD ? DP_SUB : DP_ADD, s, rd, rn, neg)); return; }
    }
    if (op == DP_AND) {
        int inv = a32_imm(~v);
        if (inv >= 0) { emit(t, a32_dp_i(C_AL, DP_BIC, s, rd, rn, inv)); return; }
    }
    mov32(t, R12, v);
    emit(t, a32_dp_r(C_AL, op, s, rd, rn, R12, SH_LSL, 0));
}
static void ldr_c(T *t, int rd, int off) { emit(t, a32_ldst_i(C_AL, 1, 0, rd, RC, off)); }
static void str_c(T *t, int rd, int off) { emit(t, a32_ldst_i(C_AL, 0, 0, rd, RC, off)); }
static void ldrb_c(T *t, int rd, int off) { emit(t, a32_ldst_i(C_AL, 1, 1, rd, RC, off)); }
static void strb_c(T *t, int rd, int off) { emit(t, a32_ldst_i(C_AL, 0, 1, rd, RC, off)); }
/* Out-of-line code: what is emitted between cold_begin() and cold_end() runs
 * when cond holds at the branch cold_begin() leaves in its place. It moves
 * after the function's epilogue, so the common path falls through, and it
 * ends with a branch back to where cold_end() was called, or to the point
 * cold_join() marks later. It must not contain branches of its own. */
typedef struct { size_t br, start, nrel; int nfx, cond; } cold_mark;
static cold_mark cold_begin(T *t, int cond) {
    cold_mark m = { t->x->n, 0, t->x->nrelocs, t->nfx, cond };
    emit(t, 0);
    m.start = t->x->n;
    return m;
}
static int cold_end(T *t, cold_mark m) {
    xl_ctx *x = t->x;
    if (t->nfx != m.nfx || x->nrelocs != m.nrel) refuse(t, "internal: branch in out-of-line code", 0);
    if (x->no_cold) {                         /* inline: skipped unless cond, then a branch to the join */
        size_t j = x->n; emit(t, 0);
        x->code[m.br] = a32_b(m.cond ^ 1, (int32_t)(x->n - m.br - 2));
        if (t->ncs == t->capcs) { t->capcs = t->capcs ? t->capcs * 2 : 32; t->cs = realloc(t->cs, (size_t)t->capcs * sizeof *t->cs); }
        t->cs[t->ncs] = (struct cold_stub){ j, x->n, m.cond, 0, 0, 1 };
        t->fl_ok = 0;
        return t->ncs++;
    }
    size_t len = x->n - m.start;
    if (t->ncbuf + len > t->capcbuf) {
        t->capcbuf = (t->ncbuf + len) * 2 + 256;
        t->cbuf = realloc(t->cbuf, t->capcbuf * 4);
    }
    memcpy(t->cbuf + t->ncbuf, x->code + m.start, len * 4);
    if (t->ncs == t->capcs) { t->capcs = t->capcs ? t->capcs * 2 : 32; t->cs = realloc(t->cs, (size_t)t->capcs * sizeof *t->cs); }
    t->cs[t->ncs] = (struct cold_stub){ m.br, m.start, m.cond, t->ncbuf, len, 0 };
    t->ncbuf += len;
    x->n = m.start;
    t->fl_ok = 0;
    return t->ncs++;
}
static void cold_join(T *t, int stub) { t->cs[stub].back = t->x->n; }

/* a host call that must leave the cached FPR lanes alone (d16+ are caller-saved) */
static void call_abs(T *t, uint32_t fn) {
    mov32(t, R12, fn);
    if (t->nhi) emit(t, a32_vpush(16, t->nhi));
    emit(t, a32_blx_r(C_AL, R12));
    if (t->nhi) emit(t, a32_vpop(16, t->nhi));
}
/* device profile: the running function's id at guest RAM base - 40 */
static void prof_mark(T *t) {
    if (!t->x->profile_marks) return;
    emit(t, a32_movw(C_AL, R12, (uint32_t)t->f->id & 0xFFFF));
    emit(t, a32_ldst_i(C_AL, 0, 0, R12, RMEM, -40));
}
/* a host call after which the cached registers are reloaded anyway */
static void call_raw(T *t, uint32_t fn) { mov32(t, R12, fn); emit(t, a32_blx_r(C_AL, R12)); }

/* ------------------------------------------------- guest register access */

/* host register holding guest r[g]; loads it into tmp when not cached */
static int rd_g(T *t, int g, int tmp) {
    if (t->host[g] >= 0) return t->host[g];
    ldr_c(t, tmp, OFF_R(g));
    return tmp;
}
/* register to compute guest r[g] into: its cache register or tmp */
static int dst_g(T *t, int g, int tmp) { return t->host[g] >= 0 ? t->host[g] : tmp; }
static void commit_g(T *t, int g, int reg) {
    if (!(t->written >> g & 1)) refuse(t, "internal: write to a register outside the written set", 0);
    if (t->host[g] >= 0) { if (reg != t->host[g]) emit(t, a32_dp_r(C_AL, DP_MOV, 0, t->host[g], 0, reg, SH_LSL, 0)); }
    else str_c(t, reg, OFF_R(g));
}

/* cr[f] = (v < 0 ? 8 : v > 0 ? 4 : 2) from the flags of a compare already done
 * (signed: lt/gt; unsigned: lo/hi); GK_NO_SO: SO is never set */
static int cr_needed(T *t, int f) { return !t->crout || (t->crout[t->cur] >> f & 1); }
static void cr_from_flags(T *t, int f, int sign) {
    if (cr_needed(t, f)) {                    /* else nothing reads this value from the struct */
        emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 2));
        emit(t, a32_dp_i(sign ? C_LT : C_CC, DP_MOV, 0, R3, 0, 8));
        emit(t, a32_dp_i(sign ? C_GT : C_HI, DP_MOV, 0, R3, 0, 4));
        strb_c(t, R3, OFF_CR(f));
    }
    t->fl_ok = 1; t->fl_field = f; t->fl_kind = sign ? 0 : 1;
}
static void cr0_of(T *t, int reg) {
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, reg, 0));
    cr_from_flags(t, 0, 1);
}

/* --------------------------------------------------------- memory access */

/* the generated C's accessor choice: S (unchecked) in functions listed as
 * unchecked, and for D-form accesses based on r1 (stack), r2 or r13 (small data) */
static int unchk_d(T *t, const ppc_insn *i) { return t->f->unchecked || i->a == 1 || i->a == 2 || i->a == 13; }

/* ea = (rA|0) + d into R0 */
static void ea_d(T *t, const ppc_insn *i) {
    if (i->a == 0) { mov32(t, R0, (uint32_t)i->imm); return; }
    int ra = rd_g(t, i->a, R0);
    if (i->imm == 0) { if (ra != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, ra, SH_LSL, 0)); return; }
    dp_imm(t, i->imm >= 0 ? DP_ADD : DP_SUB, 0, R0, ra, (uint32_t)(i->imm >= 0 ? i->imm : -i->imm));
}
/* ea of a D-form access without update: the cached rA itself when d is 0
 * (for load_to / store_v), else R0 */
static void ea_d_nu(T *t, const ppc_insn *i) {
    if (i->a != 0 && i->imm == 0 && t->host[i->a] >= 0 && !t->x->no_direct) { t->ea = t->host[i->a]; return; }
    ea_d(t, i);
}
/* ea = (rA|0) + rB into R0 */
static void ea_x(T *t, const ppc_insn *i) {
    int rb = rd_g(t, i->b, R1);
    if (i->a == 0) { if (rb != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, rb, SH_LSL, 0)); return; }
    int ra = rd_g(t, i->a, R0);
    emit(t, a32_dp_r(C_AL, DP_ADD, 0, R0, ra, rb, SH_LSL, 0));
}

/* GK_FAST test: ((ea & 0x3FFFFFFF) < 0x01800000), flags CC when fast.
 * Leaves the offset GK_HOSTL uses (ea & 0x3FFFFFFF) in R2. */
static void fast_test(T *t) {
    emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, t->ea, a32_imm(0xC0000000u)));
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R2, a32_imm(0x01800000u)));
}
/* load size bytes at the RAM offset in R2 into rd (zero- or sign-extended) */
static void ram_load(T *t, int size, int sign, int rd) {
    if (size == 4) { emit(t, a32_ldst_r(C_AL, 1, 0, rd, RMEM, R2)); emit(t, a32_rev(C_AL, rd, rd)); }
    else if (size == 2) {
        emit(t, a32_ldsth_r(C_AL, 1, 0xB, rd, RMEM, R2));
        emit(t, sign ? a32_revsh(C_AL, rd, rd) : a32_rev16(C_AL, rd, rd));   /* the upper half is zero */
    } else emit(t, a32_ldst_r(C_AL, 1, 1, rd, RMEM, R2));
}
/* load size bytes from ea (R0) into rd, zero- or sign-extended (GMR / SMR) */
static void load_to(T *t, int size, int sign, int unchk, int rd) {
    int ea = t->ea; t->ea = R0;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, ea, a32_imm(0xFE000000u)));   /* GK_HOSTS: & 0x01FFFFFF */
        ram_load(t, size, sign, rd);
        return;
    }
    const xl_env *e = t->x->env;
    t->ea = ea; fast_test(t); t->ea = R0;
    cold_mark m = cold_begin(t, C_CS);
    if (ea != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, ea, SH_LSL, 0));
    call_abs(t, size == 4 ? e->fn_slow_r32 : size == 2 ? e->fn_slow_r16 : e->fn_slow_r8);
    if (sign) emit(t, a32_sxth(C_AL, R0, R0));
    if (rd != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, rd, 0, R0, SH_LSL, 0));
    int s = cold_end(t, m);
    ram_load(t, size, sign, rd);
    cold_join(t, s);
}
static void load(T *t, int size, int sign, int unchk) { load_to(t, size, sign, unchk, R0); }
/* store the low size bytes of register v (not r0, r2 or r3) to ea (R0) (GMW / SMW) */
/* in out-of-line code: a branch to patch later with patch_here (relative,
 * so it stays right when the code moves after the epilogue) */
static size_t br_later(T *t, int cond) { size_t at = t->x->n; emit(t, a32_b(cond, 0)); return at; }
static void patch_here(T *t, size_t at) {
    t->x->code[at] = (t->x->code[at] & 0xFF000000u) | ((uint32_t)(t->x->n - at - 2) & 0xFFFFFF);
}
/* the write-gather pipe inline, as GK_GP_PUT: R2 = ea & 0x3FFFFFFF; when
 * (R2 & 0x3FFF8000) == 0x0C008000, append v (byte-swapped) to gk_gp and
 * flush when the limit is passed; otherwise branch to the returned
 * placeholder. Uses r3, r12, lr (lr is saved by every frame). */
static size_t pipe_inline(T *t, int size, int v) {
    const xl_env *e = t->x->env;
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R3, 0, R2, SH_LSR, 15));
    emit(t, a32_dp_i(C_AL, DP_SUB, 0, R3, R3, a32_imm(0x1800)));
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R3, 1));
    size_t other = br_later(t, C_NE);
    mov32(t, R12, e->gp_ptrs);
    emit(t, a32_ldst_i(C_AL, 1, 0, R3, R12, 0));                    /* wp */
    if (size == 4) { emit(t, a32_rev(C_AL, LR, v)); emit(t, 0xE4800004u | (uint32_t)R3 << 16 | (uint32_t)LR << 12); }   /* str lr, [r3], #4 */
    else if (size == 2) { emit(t, a32_rev16(C_AL, LR, v)); emit(t, 0xE0C000B2u | (uint32_t)R3 << 16 | (uint32_t)LR << 12); }   /* strh lr, [r3], #2 */
    else emit(t, 0xE4C00001u | (uint32_t)R3 << 16 | (uint32_t)v << 12);   /* strb v, [r3], #1 */
    emit(t, a32_ldst_i(C_AL, 0, 0, R3, R12, 0));
    emit(t, a32_ldst_i(C_AL, 1, 0, LR, R12, 4));                    /* lim */
    emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, R3, LR, SH_LSL, 0));
    size_t ok = br_later(t, C_CC);
    call_abs(t, e->fn_fifo_flush);
    patch_here(t, ok);
    return other;
}
static void store_v(T *t, int size, int unchk, int v) {
    int s = -1, ea = t->ea; t->ea = R0;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, ea, a32_imm(0xFE000000u)));
    } else {
        const xl_env *e = t->x->env;
        t->ea = ea; fast_test(t); t->ea = R0;
        cold_mark m = cold_begin(t, C_CS);
        size_t other = (size_t)-1, done = (size_t)-1;
        if (e->gp_ptrs && !t->x->no_pipe_inline) {
            if (v == R3 || v == R12 || v == LR) { emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, v, SH_LSL, 0)); v = R1; }
            other = pipe_inline(t, size, v);
            done = br_later(t, C_AL);
            patch_here(t, other);
        }
        if (ea != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, ea, SH_LSL, 0));
        if (v != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, v, SH_LSL, 0));
        call_abs(t, size == 4 ? e->fn_slow_w32 : size == 2 ? e->fn_slow_w16 : e->fn_slow_w8);
        if (done != (size_t)-1) patch_here(t, done);
        s = cold_end(t, m);
    }
    if (size == 4) { emit(t, a32_rev(C_AL, R3, v)); emit(t, a32_ldst_r(C_AL, 0, 0, R3, RMEM, R2)); }
    else if (size == 2) { emit(t, a32_rev16(C_AL, R3, v)); emit(t, a32_ldsth_r(C_AL, 0, 0xB, R3, RMEM, R2)); }
    else emit(t, a32_ldst_r(C_AL, 0, 1, v, RMEM, R2));
    if (s >= 0) cold_join(t, s);
}
/* store the low size bytes of R1 */
static void store(T *t, int size, int unchk) { store_v(t, size, unchk, R1); }
static void to_r1(T *t, int reg) { if (reg != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, reg, SH_LSL, 0)); }

/* ------------------------------------------------------------- branches */

static void add_fixup(T *t, int insn, int kind) {
    if (t->nfx == t->capfx) { t->capfx = t->capfx ? t->capfx * 2 : 64; t->fx = realloc(t->fx, (size_t)t->capfx * sizeof *t->fx); }
    t->fx[t->nfx++] = (fixup){ t->x->n, insn, kind, 0 };
}
/* index of a guest address among the function's instructions, -1 if outside */
static int insn_index(T *t, uint32_t addr) {
    if (!t->f->addrs) {
        if (addr < t->f->start || addr >= t->f->end || (addr & 3)) return -1;
        return (int)((addr - t->f->start) >> 2);
    }
    int lo = 0, hi = t->n - 1;
    while (lo <= hi) {
        int m = (lo + hi) >> 1;
        if (t->ins[m].addr == addr) return m;
        if (t->ins[m].addr < addr) lo = m + 1; else hi = m - 1;
    }
    return -1;
}
/* condition of a bc on the CR (bo & 0x10 clear): test bit, leave flags so that
 * "taken" is C_NE (bit set wanted) or C_EQ */
static int cr_cond(T *t, int bo, int bi) {
    int bit = bi & 3;
    if (t->fuse && t->fuse[t->cur] && !(t->fl_ok && t->fl_field == bi >> 2))
        refuse(t, "internal: flags lost before a fused branch", t->ins[t->cur].addr);
    if (t->fl_ok && !t->x->no_flag_fusion && t->fl_field == bi >> 2 && (bit != 3 || t->fl_kind == 2)) {
        static const int sc[3] = { C_LT, C_GT, C_EQ }, uc[3] = { C_CC, C_HI, C_EQ }, fc[4] = { C_MI, C_GT, C_EQ, C_VS };
        int c = t->fl_kind == 0 ? sc[bit] : t->fl_kind == 1 ? uc[bit] : fc[bit];
        return (bo & 8) ? c : c ^ 1;
    }
    ldrb_c(t, R3, OFF_CR(bi >> 2));
    emit(t, a32_dp_i(C_AL, DP_TST, 1, 0, R3, a32_imm(1u << (3 - (bi & 3)))));
    return (bo & 8) ? C_NE : C_EQ;
}
/* the generated C's is_poll_loop: lwz/lhz/lbz rX,d(r2|r13); cmp(l)i rX,0; a
 * branch back to the load from the instruction right after them */
static uint32_t word_at(T *t, uint32_t addr) {
    const uint8_t *p = t->x->guest_ptr(addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int is_poll_loop(T *t, int k, int tk) {
    uint32_t target = t->ins[tk].addr;
    if (t->ins[k].addr != target + 8) return 0;
    ppc_insn a, b;
    ppc_decode(word_at(t, target), target, &a);
    ppc_decode(word_at(t, target + 4), target + 4, &b);
    if ((a.op != OP_lwz && a.op != OP_lhz && a.op != OP_lbz) || (a.a != 2 && a.a != 13)) return 0;
    return (b.op == OP_cmpli || b.op == OP_cmpi) && b.a == a.d && b.imm == 0;
}
/* A cache maintenance loop: "L: dcbf/dcbi/dcbst/dcbt/icbi ...; addi rX,rX,n;
 * bdnz L" (DCFlushRange, DCInvalidateRange ...). The cache operations do
 * nothing here, so at the bdnz the remaining CTR - 1 rounds only add to the
 * pointers: done at once, and the loop is left. */
static int cacheop_loop(T *t, int k, int tk) {
    int bo = t->ins[k].bo, ops = 0;
    if (!(bo & 0x10) || (bo & 0x06) || tk >= k) return 0;
    for (int j = tk; j < k; j++) {
        const ppc_insn *b = &t->ins[j];
        if (b->addr != t->ins[tk].addr + 4u * (uint32_t)(j - tk)) return 0;
        if (j > tk && t->is_target[j]) return 0;
        if (b->op == OP_dcbf || b->op == OP_dcbi || b->op == OP_dcbst || b->op == OP_dcbt || b->op == OP_dcbtst || b->op == OP_icbi) ops++;
        else if (!(b->op == OP_addi && b->d == b->a && b->a != 0)) return 0;
    }
    return ops > 0 && t->ins[k].addr == t->ins[tk].addr + 4u * (uint32_t)(k - tk) && !t->is_target[k];
}
static void cacheop_collapse(T *t, int k, int tk) {
    int32_t step[32] = {0};
    for (int j = tk; j < k; j++) if (t->ins[j].op == OP_addi) step[t->ins[j].d] += t->ins[j].imm;
    ldr_c(t, R12, OFF_CTR);
    emit(t, a32_dp_i(C_AL, DP_SUB, 0, R12, R12, 1));          /* rounds still to go (CTR 0: 2^32 - 1) */
    for (int g = 1; g < 32; g++) {
        int32_t st = step[g];
        if (!st) continue;
        int h = t->host[g], v = h >= 0 ? h : R0;
        if (h < 0) ldr_c(t, R0, OFF_R(g));
        uint32_t m = st > 0 ? (uint32_t)st : (uint32_t)-st;
        if ((m & (m - 1)) == 0) emit(t, a32_dp_r(C_AL, st > 0 ? DP_ADD : DP_SUB, 0, v, v, R12, SH_LSL, __builtin_ctz(m)));
        else { mov32(t, R1, (uint32_t)st); emit(t, a32_mul(C_AL, R2, R12, R1)); emit(t, a32_dp_r(C_AL, DP_ADD, 0, v, v, R2, SH_LSL, 0)); }
        if (h < 0) str_c(t, R0, OFF_R(g));
    }
    emit(t, a32_dp_i(C_AL, DP_MOV, 0, R12, 0, 0));
    str_c(t, R12, OFF_CTR);
}
static int foff(int n, int lane) { return lane ? OFF_F1(n) : OFF_F0(n); }
static void spill_all(T *t) {
    if (t->mir) refuse(t, "internal: spill with ps1 pending", 0);
    for (int g = 0; g < 32; g++) if (t->host[g] >= 0 && (t->written >> g & 1)) str_c(t, t->host[g], OFF_R(g));
    for (int n = 0; n < 32; n++) for (int l = 0; l < 2; l++)
        if (t->fh[n][l] >= 0 && (t->fwritten >> (2 * n + l) & 1)) emit(t, a32_vstr_d(C_AL, t->fh[n][l], RC, foff(n, l)));
}
static void reload_fprs(T *t, uint32_t keep_ps0) {   /* keep_ps0: FPRs whose ps0 in d8-d15 is still right */
    for (int n = 0; n < 32; n++) for (int l = 0; l < 2; l++) {
        int h = t->fh[n][l];
        if (h < 0 || (h < 16 && l == 0 && (keep_ps0 >> n & 1))) continue;
        emit(t, a32_vldr_d(C_AL, h, RC, foff(n, l)));
    }
}
static void reload_all(T *t) {
    for (int g = 0; g < 32; g++) if (t->host[g] >= 0) ldr_c(t, t->host[g], OFF_R(g));
    reload_fprs(t, 0);
}
/* lanes cached in d16-d31 (not kept across calls) */
static uint64_t hi_lanes(T *t) {
    uint64_t m = 0;
    for (int n = 0; n < 32; n++) for (int l = 0; l < 2; l++) if (t->fh[n][l] >= 16) m |= 1ull << (2 * n + l);
    return m;
}
/* store the written cached registers among g / lanes l */
static void spill_mask(T *t, uint32_t g, uint64_t l) {
    if (t->mir) refuse(t, "internal: spill with ps1 pending", 0);
    for (int r = 0; r < 32; r++) if (t->host[r] >= 0 && (t->written & g) >> r & 1) str_c(t, t->host[r], OFF_R(r));
    for (int n = 0; n < 32; n++) for (int q = 0; q < 2; q++)
        if (t->fh[n][q] >= 0 && ((t->fwritten & l) >> (2 * n + q) & 1)) emit(t, a32_vstr_d(C_AL, t->fh[n][q], RC, foff(n, q)));
}
/* reload the cached registers among g / lanes l */
static void reload_mask(T *t, uint32_t g, uint64_t l) {
    for (int r = 0; r < 32; r++) if (t->host[r] >= 0 && (g >> r & 1)) ldr_c(t, t->host[r], OFF_R(r));
    for (int n = 0; n < 32; n++) for (int q = 0; q < 2; q++)
        if (t->fh[n][q] >= 0 && (l >> (2 * n + q) & 1)) emit(t, a32_vldr_d(C_AL, t->fh[n][q], RC, foff(n, q)));
}
static void idle_call(T *t) {
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_raw(t, t->x->env->fn_idle);
    prof_mark(t);
    reload_all(t);
}
static void irq_check(T *t) {
    emit(t, a32_ldst_i(C_AL, 1, 0, R3, RMEM, -4));          /* gk_irq_flag: the word below guest RAM */
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R3, 0));
    cold_mark m = cold_begin(t, C_NE);
    /* gk_irq(c) with the guest registers in memory */
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_raw(t, t->x->env->fn_irq);
    prof_mark(t);
    reload_all(t);
    cold_end(t, m);
}

/* ----------------------------------------------- runtime helpers, FP */

/* far struct fields (c->spr[]) */
static void ldr_far(T *t, int rd, int off) {
    if (off < 4096) { ldr_c(t, rd, off); return; }
    mov32(t, R12, (uint32_t)off); emit(t, a32_ldst_r(C_AL, 1, 0, rd, RC, R12));
}
/* call a runtime helper that takes the CPU (r0) and may read or change the
 * guest GPRs: they go to the struct first and come back after. Arguments in
 * r1-r3 must be set before (spilling only stores r4-r9). */
static void rt_call_gpr(T *t, int h) {
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_raw(t, t->x->env->helper[h]);
    reload_all(t);
}
/* a helper that takes the CPU but leaves the GPRs alone (the generated C's _NO_GPR) */
static void rt_call(T *t, int h) {
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_abs(t, t->x->env->helper[h]);
}
static void vld(T *t, int d, int off) { emit(t, a32_vldr_d(C_AL, d, RC, off)); }
static void vst(T *t, int d, int off) { emit(t, a32_vstr_d(C_AL, d, RC, off)); }
/* GK_FS: round a double to single precision (s14 is a temporary in d7) */
static void round_s(T *t, int d) { emit(t, a32_vcvt_s_d(C_AL, 14, d)); emit(t, a32_vcvt_d_s(C_AL, d, 14)); }
/* gk_neg_nonnan */
static void neg_nonnan(T *t, int d) { emit(t, a32_vcmp(C_AL, d, d)); emit(t, a32_vmrs_apsr(C_AL)); emit(t, a32_vneg(C_VC, d, d)); }
/* an FPR lane's value: its cache register, or loaded into tmp */
static int fr(T *t, int n, int lane, int tmp) {
    if (t->fh[n][lane] >= 0) return t->fh[n][lane];
    vld(t, tmp, foff(n, lane));
    return tmp;
}
/* where to compute a lane's new value: its cache register, or tmp (then fput) */
static int fdst(T *t, int n, int lane, int tmp) { return t->fh[n][lane] >= 0 ? t->fh[n][lane] : tmp; }
static void fput(T *t, int n, int lane, int reg) {
    if (!(t->fwritten >> (2 * n + lane) & 1)) refuse(t, "internal: FPR lane outside the written set", 0);
    if (t->mir >> n & 1) refuse(t, "internal: FPR write with ps1 pending", 0);
    int h = t->fh[n][lane];
    if (h >= 0) { if (h != reg) emit(t, a32_vmov(C_AL, h, reg)); }
    else vst(t, reg, foff(n, lane));
}
/* frD lane = (double)s14 (single precision in s14, a temporary in d7) */
static void put_s14(T *t, int n, int lane) {
    int d = fdst(t, n, lane, 6);
    emit(t, a32_vcvt_d_s(C_AL, d, 14));
    fput(t, n, lane, d);
}
/* frD.ps1 = frD.ps0 (a single-precision result): now, or deferred */
static void put_mirror(T *t, int n, int d) {
    if (t->x->no_mirror) fput(t, n, 1, d);
    else t->mir |= 1u << n;
}
/* frD.ps0 and ps1 = GK_FS(src) */
static void put_single(T *t, int n, int src) {
    emit(t, a32_vcvt_s_d(C_AL, 14, src));
    int d = fdst(t, n, 0, 6);
    emit(t, a32_vcvt_d_s(C_AL, d, 14));
    fput(t, n, 0, d);
    put_mirror(t, n, d);
}
/* write a deferred ps1 (d6 is free between instructions) */
static void mir_resolve(T *t, int n) {
    if (!(t->mir >> n & 1)) return;
    t->mir &= ~(1u << n);
    int src = fr(t, n, 0, 6);
    int h = t->fh[n][1];
    if (h >= 0) { if (h != src) emit(t, a32_vmov(C_AL, h, src)); }
    else vst(t, src, foff(n, 1));
}
static void mir_resolve_all(T *t) { for (int n = 0; n < 32; n++) mir_resolve(t, n); }
/* frD lane = GK_FS(src) */
static void put_round(T *t, int n, int lane, int src) {
    emit(t, a32_vcvt_s_d(C_AL, 14, src));
    put_s14(t, n, lane);
}
/* core registers lo/hi -> FPR lane bits */
static void put_bits(T *t, int n, int lane, int rlo, int rhi) {
    if (!(t->fwritten >> (2 * n + lane) & 1)) refuse(t, "internal: FPR lane outside the written set", 0);
    int h = t->fh[n][lane];
    if (h >= 0) emit(t, a32_vmov_d_rr(C_AL, h, rlo, rhi));
    else { str_c(t, rlo, foff(n, lane)); str_c(t, rhi, foff(n, lane) + 4); }
}
/* FPR lane bits -> core registers lo/hi */
static void get_bits(T *t, int n, int lane, int rlo, int rhi) {
    int h = t->fh[n][lane];
    if (h >= 0) emit(t, a32_vmov_rr_d(C_AL, rlo, rhi, h));
    else { ldr_c(t, rlo, foff(n, lane)); ldr_c(t, rhi, foff(n, lane) + 4); }
}

/* cr1 = fpscr >> 28 (the generated C's Rc on FP ops) */
static void cr1_fp(T *t) {
    ldr_c(t, R3, OFF_FPSCR);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R3, 0, R3, SH_LSR, 28));
    strb_c(t, R3, OFF_CR(1));
}
/* gk_fcmp(c, f, da, db) */
static void fcmp(T *t, int f, int da, int db) {
    emit(t, a32_vcmp(C_AL, da, db));
    emit(t, a32_vmrs_apsr(C_AL));
    emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 2));
    emit(t, a32_dp_i(C_MI, DP_MOV, 0, R3, 0, 8));
    emit(t, a32_dp_i(C_GT, DP_MOV, 0, R3, 0, 4));
    emit(t, a32_dp_i(C_VS, DP_MOV, 0, R3, 0, 1));
    if (cr_needed(t, f)) strb_c(t, R3, OFF_CR(f));
    ldr_c(t, R2, OFF_FPSCR);
    emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R2, a32_imm(0xF000u)));
    emit(t, a32_dp_r(C_AL, DP_ORR, 0, R2, R2, R3, SH_LSL, 12));
    str_c(t, R2, OFF_FPSCR);
    t->fl_ok = 1; t->fl_field = f; t->fl_kind = 2;
}
/* 64-bit guest load from ea (R0): R0 = low word, R1 = high word of the value (GMR64 / SMR64) */
static void load64(T *t, int unchk) {
    int s = -1;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xFE000000u)));
    } else {
        fast_test(t);
        cold_mark m = cold_begin(t, C_CS);
        call_abs(t, t->x->env->helper[XH_read64]);
        s = cold_end(t, m);
    }
    emit(t, a32_dp_r(C_AL, DP_ADD, 0, R2, R2, RMEM, SH_LSL, 0));
    emit(t, a32_ldst_i(C_AL, 1, 0, R1, R2, 0));
    emit(t, a32_ldst_i(C_AL, 1, 0, R0, R2, 4));
    emit(t, a32_rev(C_AL, R1, R1));
    emit(t, a32_rev(C_AL, R0, R0));
    if (s >= 0) cold_join(t, s);
}
/* 64-bit guest store of R2 (low) / R3 (high) to ea (R0) (GMW64 / SMW64) */
static void store64(T *t, int unchk) {
    int s = -1;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R12, R0, a32_imm(0xFE000000u)));
    } else {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R12, R0, a32_imm(0xC0000000u)));
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R12, a32_imm(0x01800000u)));
        cold_mark m = cold_begin(t, C_CS);
        call_abs(t, t->x->env->helper[XH_write64]);
        s = cold_end(t, m);
    }
    emit(t, a32_dp_r(C_AL, DP_ADD, 0, R12, R12, RMEM, SH_LSL, 0));
    emit(t, a32_rev(C_AL, R1, R3)); emit(t, a32_ldst_i(C_AL, 0, 0, R1, R12, 0));
    emit(t, a32_rev(C_AL, R1, R2)); emit(t, a32_ldst_i(C_AL, 0, 0, R1, R12, 4));
    if (s >= 0) cold_join(t, s);
}
/* the scratch word at [sp] (the r3 slot of the prologue's push) */
static void save_ea(T *t) { emit(t, a32_ldst_i(C_AL, 0, 0, R0, SP, t->scratch)); }
static void load_ea(T *t, int rd) { emit(t, a32_ldst_i(C_AL, 1, 0, rd, SP, t->scratch)); }

/* ---------------------------------------------------------------- calls */

/* leaves the frame before a tail call (lr = our caller's return address) */
static void frame_pop_tail(T *t) {
    if (t->nlo) emit(t, a32_vpop(8, t->nlo));
    emit(t, a32_pop(t->pushed));
}

static void add_reloc(T *t, uint32_t target) {
    xl_ctx *x = t->x;
    if (x->nrelocs == x->caprelocs) {
        x->caprelocs = x->caprelocs ? x->caprelocs * 2 : 4096;
        x->relocs = realloc(x->relocs, x->caprelocs * sizeof *x->relocs);
    }
    x->relocs[x->nrelocs++] = (struct xl_reloc){ (uint32_t)x->n, target };
}
static uint32_t resolve(T *t, uint32_t target, int *kind) {
    *kind = XR_UNKNOWN;
    return t->x->resolve ? t->x->resolve(t->x->user, target, kind) : 0;
}
/* the call itself, registers already in the struct and r0 = c */
static void emit_call(T *t, uint32_t target, int kind, uint32_t host) {
    if (kind == XR_DEFER) { add_reloc(t, target); emit(t, a32_bl(C_AL, 0)); }
    else if (kind == XR_ABS) call_raw(t, host);
    else { mov32(t, R1, target); call_raw(t, t->x->env->fn_call); }
}
/* call guest function `target` with the registers in the struct; LR set by the caller */
static void call_guest(T *t, uint32_t target) {
    int kind;
    uint32_t host = resolve(t, target, &kind);
    xl_callsum cs = { 0 };
    int known = kind != XR_UNKNOWN && kind != XR_SAVEPOINT && t->x->callsum && t->x->callsum(t->x->user, target, &cs);
    if (!known) spill_all(t);
    else spill_mask(t, cs.uc_g, cs.uc_l | hi_lanes(t));     /* what the callee may read */
    if (!(known && cs.plain && kind == XR_DEFER))           /* (a translated callee's fast entry has r11) */
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    if (kind == XR_SAVEPOINT) {
        /* if (setjmp(*gk_savepoint(c, c->r[3])) == 0) f(c); the context may be
         * resumed later through longjmp, with everything reloaded from the struct */
        ldr_c(t, R1, OFF_R(3));
        call_raw(t, t->x->env->helper[XH_savepoint]);
        call_raw(t, t->x->env->helper[XH_setjmp]);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R0, 0));
        size_t skip = t->x->n; emit(t, 0);
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
        emit_call(t, target, host ? XR_ABS : XR_DEFER, host);
        t->x->code[skip] = a32_b(C_NE, (int32_t)(t->x->n - skip - 2));
        prof_mark(t);
        reload_all(t);
        return;
    }
    emit_call(t, target, kind, host);
    prof_mark(t);
    if (!known) reload_all(t);
    else reload_mask(t, cs.w_g, cs.w_l | hi_lanes(t));       /* what it may have changed */
}
/* transfer to guest function `target` for good (generated C: f(c); return;) */
static void jump_guest(T *t, uint32_t target) {
    mir_resolve_all(t);
    int kind;
    uint32_t host = resolve(t, target, &kind);
    if (kind == XR_SAVEPOINT) { refuse(t, "jump to a savepoint", target); return; }
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    if (kind == XR_DEFER) {
        frame_pop_tail(t);                        /* tail call: the callee returns to our caller */
        add_reloc(t, target);
        emit(t, a32_b(C_AL, 0));
        return;
    }
    if (kind == XR_ABS) mov32(t, R12, host);
    else { mov32(t, R1, target); mov32(t, R12, t->x->env->fn_jump); }
    frame_pop_tail(t);
    emit(t, a32_bx(C_AL, R12));
}
/* gk_call(c, reg) with the target in a host register (r0-r3 are free here) */
static void call_indirect(T *t, int treg) {
    spill_all(t);
    if (treg != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, treg, SH_LSL, 0));
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_raw(t, t->x->env->fn_call);
    prof_mark(t);
    reload_all(t);
}
static void set_lr(T *t, uint32_t v) { mov32(t, R3, v); str_c(t, R3, OFF_LR); }
/* LR for a bl to a guest function: left alone when the callee only saves and
 * restores it (returns go through the host stack) */
static void set_lr_for(T *t, uint32_t v, uint32_t target) {
    int kind;
    resolve(t, target, &kind);
    xl_callsum cs = { 0 };
    if (kind != XR_UNKNOWN && kind != XR_SAVEPOINT && t->x->callsum && t->x->callsum(t->x->user, target, &cs) && cs.lr_free) return;
    set_lr(t, v);
}

/* branch condition of a bc/bclr/bcctr: decrements CTR when asked and returns the
 * ARM condition under which the branch is taken. *skip is set to the index of a
 * placeholder to patch with the inverse CTR test when both tests apply. */
static int bc_cond(T *t, int bo, int bi, size_t *skip) {
    *skip = (size_t)-1;
    if (!(bo & 4)) {
        ldr_c(t, R3, OFF_CTR);
        emit(t, a32_dp_i(C_AL, DP_SUB, 1, R3, R3, 1));
        str_c(t, R3, OFF_CTR);
        if (!(bo & 0x10)) { *skip = t->x->n; emit(t, 0); }
    }
    int cond = C_AL;
    if (!(bo & 4) && (bo & 0x10)) cond = (bo & 2) ? C_EQ : C_NE;
    if (!(bo & 0x10)) cond = cr_cond(t, bo, bi);
    return cond;
}
static void bc_skip_here(T *t, int bo, size_t skip) {
    if (skip != (size_t)-1) t->x->code[skip] = a32_b((bo & 2) ? C_NE : C_EQ, (int32_t)(t->x->n - skip - 2));
}
/* start of code run only when cond holds: returns the placeholder to patch with
 * cond_end() (or -1 when cond is always) */
static size_t cond_begin(T *t, int cond) {
    if (cond == C_AL) return (size_t)-1;
    size_t at = t->x->n; emit(t, 0);
    return at;
}
static void cond_end(T *t, int cond, size_t at) {
    if (at != (size_t)-1) t->x->code[at] = a32_b(cond ^ 1, (int32_t)(t->x->n - at - 2));
}

/* ------------------------------------------------------- the instructions */

static uint32_t mask32(int mb, int me) {
    uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? a & b : a | b;
}

static void insn(T *t, int k) {
    const ppc_insn *i = &t->ins[k];
    int op = i->op;
    switch (op) {                           /* CR writes that keep the flags */
    case OP_crand: case OP_cror: case OP_crxor: case OP_crnand: case OP_crnor: case OP_creqv: case OP_crandc: case OP_crorc:
        if (t->fl_field == i->bt >> 2) t->fl_ok = 0;
        break;
    case OP_mcrf: case OP_mcrxr: case OP_mcrfs:
        if (t->fl_field == i->crfd) t->fl_ok = 0;
        break;
    default: break;
    }
    switch (op) {
    case OP_addi: case OP_addis: {
        uint32_t v = op == OP_addi ? (uint32_t)i->imm : (uint32_t)i->imm << 16;
        int d = dst_g(t, i->d, R2);
        if (i->a == 0) mov32(t, d, v);
        else { int a = rd_g(t, i->a, R0); if (v) dp_imm(t, DP_ADD, 0, d, a, v); else if (d != a) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, a, SH_LSL, 0)); }
        commit_g(t, i->d, d);
        break;
    }
    case OP_addic: case OP_subfic: {
        int a = rd_g(t, i->a, R0);
        if (op == OP_addic) dp_imm(t, DP_ADD, 1, R2, a, (uint32_t)i->imm);          /* C = carry out */
        else { mov32(t, R1, (uint32_t)i->imm); emit(t, a32_dp_r(C_AL, DP_SUB, 1, R2, R1, a, SH_LSL, 0)); } /* imm - a, C = !borrow */
        emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0));
        emit(t, a32_dp_i(C_CS, DP_MOV, 0, R3, 0, 1));
        str_c(t, R3, OFF_CA);
        commit_g(t, i->d, R2);
        if (i->rc) cr0_of(t, R2);
        break;
    }
    case OP_mulli: {
        int a = rd_g(t, i->a, R0);
        mov32(t, R1, (uint32_t)i->imm);
        emit(t, a32_mul(C_AL, R2, a, R1));
        commit_g(t, i->d, R2);
        break;
    }
    case OP_add: case OP_subf: case OP_addc: case OP_subfc: {
        if (i->oe) { refuse(t, "OE form", i->addr); return; }
        int a = rd_g(t, i->a, R0), b = rd_g(t, i->b, R1), d = t->x->no_forms ? R2 : dst_g(t, i->d, R2);
        int s = op == OP_addc || op == OP_subfc;
        if (op == OP_add || op == OP_addc) emit(t, a32_dp_r(C_AL, DP_ADD, s, d, a, b, SH_LSL, 0));
        else emit(t, a32_dp_r(C_AL, DP_SUB, s, d, b, a, SH_LSL, 0));         /* b - a */
        if (s) { emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0)); emit(t, a32_dp_i(C_CS, DP_MOV, 0, R3, 0, 1)); str_c(t, R3, OFF_CA); }
        commit_g(t, i->d, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_adde: case OP_addze: case OP_addme: case OP_subfe: case OP_subfze: case OP_subfme: {
        if (i->oe) { refuse(t, "OE form", i->addr); return; }
        int a = rd_g(t, i->a, R0);
        if (op == OP_subfe || op == OP_subfze || op == OP_subfme) { emit(t, a32_dp_r(C_AL, DP_MVN, 0, R0, 0, a, SH_LSL, 0)); a = R0; }
        int b;
        if (op == OP_adde || op == OP_subfe) b = rd_g(t, i->b, R1);
        else { mov32(t, R1, (op == OP_addze || op == OP_subfze) ? 0u : 0xFFFFFFFFu); b = R1; }
        /* set ARM C from xer_ca: cmp ca, #1 gives C = (ca >= 1) */
        ldr_c(t, R3, OFF_CA);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R3, 1));
        emit(t, a32_dp_r(C_AL, DP_ADC, 1, R2, a, b, SH_LSL, 0));
        emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0)); emit(t, a32_dp_i(C_CS, DP_MOV, 0, R3, 0, 1)); str_c(t, R3, OFF_CA);
        commit_g(t, i->d, R2);
        if (i->rc) cr0_of(t, R2);
        break;
    }
    case OP_neg: {
        if (i->oe) { refuse(t, "OE form", i->addr); return; }
        int a = rd_g(t, i->a, R0);
        emit(t, a32_dp_i(C_AL, DP_RSB, 0, R2, a, 0));
        commit_g(t, i->d, R2);
        if (i->rc) cr0_of(t, R2);
        break;
    }
    case OP_mullw: case OP_mulhw: case OP_mulhwu: {
        if (i->oe) { refuse(t, "OE form", i->addr); return; }
        int a = rd_g(t, i->a, R0), b = rd_g(t, i->b, R1);
        if (op == OP_mullw) emit(t, a32_mul(C_AL, R2, a, b));
        else if (op == OP_mulhw) emit(t, a32_smull(C_AL, R3, R2, a, b));
        else emit(t, a32_umull(C_AL, R3, R2, a, b));
        commit_g(t, i->d, R2);
        if (i->rc) cr0_of(t, R2);
        break;
    }
    case OP_divw: case OP_divwu: {
        if (i->oe) { refuse(t, "OE form", i->addr); return; }
        /* r0 = a, r1 = b; zero divisor (and INT_MIN/-1) as the generated C does */
        int a = rd_g(t, i->a, R0); if (a != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, a, SH_LSL, 0));
        int b = rd_g(t, i->b, R1); if (b != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, b, SH_LSL, 0));
        call_abs(t, op == OP_divw ? t->x->env->fn_idiv : t->x->env->fn_udiv);
        commit_g(t, i->d, R0);
        if (i->rc) cr0_of(t, R0);
        break;
    }
    case OP_cmp: case OP_cmpl: case OP_cmpi: case OP_cmpli: {
        int a = rd_g(t, i->a, R0);
        if (op == OP_cmp || op == OP_cmpl) { int b = rd_g(t, i->b, R1); emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, a, b, SH_LSL, 0)); }
        else dp_imm(t, DP_CMP, 1, 0, a, (uint32_t)i->imm);
        cr_from_flags(t, i->crfd, op == OP_cmp || op == OP_cmpi);
        break;
    }
    case OP_and: case OP_andc: case OP_or: case OP_orc: case OP_xor: case OP_nand: case OP_nor: case OP_eqv: {
        if ((op == OP_or || op == OP_and) && i->d == i->b) {     /* mr: one load or move */
            int d = dst_g(t, i->a, R2);
            if (t->host[i->d] >= 0) { if (d != t->host[i->d]) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, t->host[i->d], SH_LSL, 0)); }
            else ldr_c(t, d, OFF_R(i->d));
            commit_g(t, i->a, d);
            if (i->rc) cr0_of(t, d);
            break;
        }
        int s = rd_g(t, i->d, R0), b = rd_g(t, i->b, R1), d = dst_g(t, i->a, R2);
        switch (op) {
        case OP_and: emit(t, a32_dp_r(C_AL, DP_AND, 0, d, s, b, SH_LSL, 0)); break;
        case OP_andc: emit(t, a32_dp_r(C_AL, DP_BIC, 0, d, s, b, SH_LSL, 0)); break;
        case OP_or: emit(t, a32_dp_r(C_AL, DP_ORR, 0, d, s, b, SH_LSL, 0)); break;
        case OP_xor: emit(t, a32_dp_r(C_AL, DP_EOR, 0, d, s, b, SH_LSL, 0)); break;
        case OP_orc: emit(t, a32_dp_r(C_AL, DP_MVN, 0, R3, 0, b, SH_LSL, 0)); emit(t, a32_dp_r(C_AL, DP_ORR, 0, d, s, R3, SH_LSL, 0)); break;
        case OP_nand: emit(t, a32_dp_r(C_AL, DP_AND, 0, R3, s, b, SH_LSL, 0)); emit(t, a32_dp_r(C_AL, DP_MVN, 0, d, 0, R3, SH_LSL, 0)); break;
        case OP_nor: emit(t, a32_dp_r(C_AL, DP_ORR, 0, R3, s, b, SH_LSL, 0)); emit(t, a32_dp_r(C_AL, DP_MVN, 0, d, 0, R3, SH_LSL, 0)); break;
        case OP_eqv: emit(t, a32_dp_r(C_AL, DP_EOR, 0, R3, s, b, SH_LSL, 0)); emit(t, a32_dp_r(C_AL, DP_MVN, 0, d, 0, R3, SH_LSL, 0)); break;
        }
        commit_g(t, i->a, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_ori: case OP_oris: case OP_xori: case OP_xoris: case OP_andi: case OP_andis: {
        uint32_t v = (op == OP_oris || op == OP_xoris || op == OP_andis) ? (uint32_t)i->imm << 16 : (uint32_t)i->imm;
        int s = rd_g(t, i->d, R0), d = dst_g(t, i->a, R2);
        int dop = (op == OP_ori || op == OP_oris) ? DP_ORR : (op == OP_xori || op == OP_xoris) ? DP_EOR : DP_AND;
        if (v == 0 && dop != DP_AND) { if (d != s) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_LSL, 0)); }
        else dp_imm(t, dop, 0, d, s, v);
        commit_g(t, i->a, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_extsb: case OP_extsh: case OP_cntlzw: {
        int s = rd_g(t, i->d, R0), d = dst_g(t, i->a, R2);
        emit(t, op == OP_extsb ? a32_sxtb(C_AL, d, s) : op == OP_extsh ? a32_sxth(C_AL, d, s) : a32_clz(C_AL, d, s));
        commit_g(t, i->a, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_rlwinm: case OP_rlwimi: case OP_rlwnm: {
        uint32_t m = mask32(i->mb, i->me);
        int s = rd_g(t, i->d, R0);
        if (op == OP_rlwinm && !t->x->no_forms) {   /* one ARM instruction for the usual forms */
            int d = dst_g(t, i->a, R2), sh = i->sh, mb = i->mb, me = i->me;
            if (m == 0xFFFFFFFFu) {                                           /* rotlwi */
                if (sh) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_ROR, 32 - sh));
                else if (d != s) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_LSL, 0));
            } else if (sh == 0) {                                             /* clrlwi, clrrwi, masks */
                if (a32_imm(m) < 0 && a32_imm(~m) < 0 && !(m & (m + 1))) emit(t, a32_ubfx(C_AL, d, s, 0, __builtin_popcount(m)));
                else dp_imm(t, DP_AND, 0, d, s, m);
            }
            else if (mb == 0 && me == 31 - sh) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_LSL, sh));   /* slwi */
            else if (me == 31 && mb == 32 - sh) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_LSR, mb)); /* srwi */
            else if (me == 31 && mb <= me && 32 - mb <= sh) emit(t, a32_ubfx(C_AL, d, s, 32 - sh, 32 - mb)); /* extrwi */
            else {
                emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, s, SH_ROR, 32 - sh));
                dp_imm(t, DP_AND, 0, d, R2, m);
            }
            commit_g(t, i->a, d);
            if (i->rc) cr0_of(t, d);
            break;
        }
        if (op == OP_rlwnm) {
            int b = rd_g(t, i->b, R1);
            emit(t, a32_dp_i(C_AL, DP_AND, 0, R3, b, 31));
            emit(t, a32_dp_i(C_AL, DP_RSB, 0, R3, R3, 32));         /* rotl n = ror (32 - n); ror 32 = ror 0 */
            emit(t, a32_dp_rs(C_AL, DP_MOV, 0, R2, 0, s, SH_ROR, R3));
        } else if (i->sh) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, s, SH_ROR, 32 - i->sh));
        else emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, s, SH_LSL, 0));
        if (op == OP_rlwimi) {
            int a = rd_g(t, i->a, R1);
            dp_imm(t, DP_AND, 0, R2, R2, m);
            dp_imm(t, DP_AND, 0, R3, a, ~m);
            int d = dst_g(t, i->a, R2);
            emit(t, a32_dp_r(C_AL, DP_ORR, 0, d, R2, R3, SH_LSL, 0));
            commit_g(t, i->a, d);
            if (i->rc) cr0_of(t, d);
        } else {
            int d = dst_g(t, i->a, R2);
            if (m != 0xFFFFFFFFu) dp_imm(t, DP_AND, 0, d, R2, m);
            else if (d != R2) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, R2, SH_LSL, 0));
            commit_g(t, i->a, d);
            if (i->rc) cr0_of(t, d);
        }
        break;
    }
    case OP_slw: case OP_srw: {
        int s = rd_g(t, i->d, R0), b = rd_g(t, i->b, R1), d = dst_g(t, i->a, R2);
        emit(t, a32_dp_i(C_AL, DP_AND, 0, R3, b, 0x3F));             /* ARM shifts by >= 32 give 0, as PPC wants for 32..63 */
        emit(t, a32_dp_rs(C_AL, DP_MOV, 0, d, 0, s, op == OP_slw ? SH_LSL : SH_LSR, R3));
        commit_g(t, i->a, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_srawi: {
        int s = rd_g(t, i->d, R0);
        if (i->sh == 0) {
            int d = dst_g(t, i->a, R2);
            if (d != s) emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_LSL, 0));
            mov32(t, R3, 0); str_c(t, R3, OFF_CA);
            commit_g(t, i->a, d);
            if (i->rc) cr0_of(t, d);
            break;
        }
        /* ca = (s < 0) && (s & ((1 << n) - 1)) */
        dp_imm(t, DP_TST, 1, 0, s, (1u << i->sh) - 1);
        emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0));
        emit(t, a32_dp_i(C_NE, DP_MOV, 0, R3, 0, 1));
        emit(t, a32_dp_r(C_AL, DP_AND, 0, R3, R3, s, SH_LSR, 31));
        str_c(t, R3, OFF_CA);
        int d = dst_g(t, i->a, R2);
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, d, 0, s, SH_ASR, i->sh));
        commit_g(t, i->a, d);
        if (i->rc) cr0_of(t, d);
        break;
    }
    case OP_sraw: {
        int s = rd_g(t, i->d, R0), b = rd_g(t, i->b, R1);
        if (s != R0) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, s, SH_LSL, 0));
        emit(t, a32_dp_i(C_AL, DP_AND, 0, R1, b, 0x3F));
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R1, 31));
        emit(t, a32_dp_i(C_GT, DP_MOV, 0, R1, 0, 32));               /* asr by >= 32: all sign bits */
        emit(t, a32_dp_rs(C_AL, DP_MOV, 0, R2, 0, R0, SH_ASR, R1));
        /* ca = s < 0 && (bits shifted out != 0): (s != (r << n)) when n < 32, else s < 0 */
        emit(t, a32_dp_rs(C_AL, DP_MOV, 0, R3, 0, R2, SH_LSL, R1));   /* lsl by 32 gives 0 */
        emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, R3, R0, SH_LSL, 0));
        emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0));
        emit(t, a32_dp_i(C_NE, DP_MOV, 0, R3, 0, 1));
        emit(t, a32_dp_r(C_AL, DP_AND, 0, R3, R3, R0, SH_LSR, 31));
        str_c(t, R3, OFF_CA);
        commit_g(t, i->a, R2);
        if (i->rc) cr0_of(t, R2);
        break;
    }
    /* ---- loads and stores */
    case OP_lwz: case OP_lwzu: case OP_lhz: case OP_lhzu: case OP_lha: case OP_lhau: case OP_lbz: case OP_lbzu:
    case OP_lwzx: case OP_lwzux: case OP_lhzx: case OP_lhzux: case OP_lhax: case OP_lhaux: case OP_lbzx: case OP_lbzux: {
        int x = op >= OP_cmp;   /* the X forms follow cmp in the opcode list */
        int upd = op == OP_lwzu || op == OP_lhzu || op == OP_lhau || op == OP_lbzu || op == OP_lwzux ||
                  op == OP_lhzux || op == OP_lhaux || op == OP_lbzux;
        int size = (op == OP_lwz || op == OP_lwzu || op == OP_lwzx || op == OP_lwzux) ? 4 :
                   (op == OP_lbz || op == OP_lbzu || op == OP_lbzx || op == OP_lbzux) ? 1 : 2;
        int sign = op == OP_lha || op == OP_lhau || op == OP_lhax || op == OP_lhaux;
        if (upd && (i->a == 0 || i->a == i->d)) { refuse(t, "invalid update form", i->addr); return; }
        if (x) ea_x(t, i); else if (upd) ea_d(t, i); else ea_d_nu(t, i);
        if (upd) commit_g(t, i->a, R0);          /* rA = ea first: calls on the slow path keep nothing in r0-r3 */
        int rd = t->x->no_direct ? R0 : dst_g(t, i->d, R0);   /* straight into rD's cache register */
        load_to(t, size, sign, x ? t->f->unchecked : unchk_d(t, i), rd);
        commit_g(t, i->d, rd);
        break;
    }
    case OP_stw: case OP_stwu: case OP_sth: case OP_sthu: case OP_stb: case OP_stbu:
    case OP_stwx: case OP_stwux: case OP_sthx: case OP_sthux: case OP_stbx: case OP_stbux: {
        int x = op >= OP_cmp;
        int upd = op == OP_stwu || op == OP_sthu || op == OP_stbu || op == OP_stwux || op == OP_sthux || op == OP_stbux;
        int size = (op == OP_stw || op == OP_stwu || op == OP_stwx || op == OP_stwux) ? 4 :
                   (op == OP_stb || op == OP_stbu || op == OP_stbx || op == OP_stbux) ? 1 : 2;
        if (upd && i->a == 0) { refuse(t, "invalid update form", i->addr); return; }
        if (op == OP_stwu && t->host[i->a] >= 0 && unchk_d(t, i) && !t->x->no_direct && !t->x->no_forms) {
            /* stwu to RAM with rA cached (stack frames: stwu r1,-n(r1)): swap the
             * old value first, update rA in place, store through it */
            int ah = t->host[i->a], v = rd_g(t, i->d, R1);
            emit(t, a32_rev(C_AL, R3, v));
            if (i->imm) dp_imm(t, i->imm >= 0 ? DP_ADD : DP_SUB, 0, ah, ah, (uint32_t)(i->imm >= 0 ? i->imm : -i->imm));
            emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, ah, a32_imm(0xFE000000u)));
            emit(t, a32_ldst_r(C_AL, 0, 0, R3, RMEM, R2));
            commit_g(t, i->a, ah);
            break;
        }
        if (x) ea_x(t, i); else if (upd) ea_d(t, i); else ea_d_nu(t, i);
        int v = rd_g(t, i->d, R1);
        if ((upd && i->d == i->a) || t->x->no_direct) { to_r1(t, v); v = R1; }   /* the old value (stwu r1,-n(r1) stores the old r1) */
        if (upd) commit_g(t, i->a, R0);
        store_v(t, size, x ? t->f->unchecked : unchk_d(t, i), v);
        break;
    }
    case OP_lmw: case OP_stmw: {
        ea_d(t, i);
        if (unchk_d(t, i)) {
            /* RAM: the host address once in r12, then one load or store per register */
            emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xFE000000u)));
            emit(t, a32_dp_r(C_AL, DP_ADD, 0, R12, RMEM, R2, SH_LSL, 0));
            for (int r = i->d; r < 32; r++) {
                int off = 4 * (r - i->d);
                if (op == OP_lmw) {
                    int rd = dst_g(t, r, R0);
                    emit(t, a32_ldst_i(C_AL, 1, 0, rd, R12, off)); emit(t, a32_rev(C_AL, rd, rd));
                    commit_g(t, r, rd);
                } else {
                    int v = rd_g(t, r, R1);
                    emit(t, a32_rev(C_AL, R3, v)); emit(t, a32_ldst_i(C_AL, 0, 0, R3, R12, off));
                }
            }
            break;
        }
        /* ea computed once (the base may be among the registers loaded), kept
         * in the scratch slot: a checked access's slow path clobbers r0-r3 */
        save_ea(t);
        for (int r = i->d; r < 32; r++) {
            load_ea(t, R0);
            if (r != i->d) dp_imm(t, DP_ADD, 0, R0, R0, (uint32_t)(4 * (r - i->d)));
            if (op == OP_lmw) { int rd = dst_g(t, r, R0); load_to(t, 4, 0, unchk_d(t, i), rd); commit_g(t, r, rd); }
            else store_v(t, 4, unchk_d(t, i), rd_g(t, r, R1));
        }
        break;
    }
    /* ---- SPRs, CR */
    case OP_mfspr: {
        int sp = i->spr, d = dst_g(t, i->d, R2);
        if (sp == 8) ldr_c(t, d, OFF_LR);
        else if (sp == 9) ldr_c(t, d, OFF_CTR);
        else if (sp == 1) { rt_call(t, XH_xer_pack); d = R0; }
        else if (sp >= 912 && sp <= 919) ldr_c(t, d, OFF_GQR(sp - 912));
        else if (sp == 26) ldr_c(t, d, OFF_SRR0);
        else if (sp == 27) ldr_c(t, d, OFF_SRR1);
        else if (sp == 22) { rt_call_gpr(t, XH_get_dec); d = R0; }
        else if (sp == 268 || sp == 284 || sp == 269 || sp == 285) { rt_call(t, XH_get_tb); d = (sp == 269 || sp == 285) ? R1 : R0; }
        else ldr_far(t, d, OFF_SPR(sp));
        commit_g(t, i->d, d);
        break;
    }
    case OP_mtspr: {
        int sp = i->spr;
        if (sp == 8 || sp == 9 || (sp >= 912 && sp <= 919) || sp == 26 || sp == 27) {
            int v = rd_g(t, i->d, R0);
            str_c(t, v, sp == 8 ? OFF_LR : sp == 9 ? OFF_CTR : sp == 26 ? OFF_SRR0 : sp == 27 ? OFF_SRR1 : OFF_GQR(sp - 912));
        } else if (sp == 1) { to_r1(t, rd_g(t, i->d, R1)); rt_call(t, XH_xer_unpack); }
        else if (sp == 22) { to_r1(t, rd_g(t, i->d, R1)); rt_call(t, XH_set_dec); }
        else if (sp == 284 || sp == 285) { int v = rd_g(t, i->d, R2); if (v != R2) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, v, SH_LSL, 0)); mov32(t, R1, sp == 285); rt_call(t, XH_set_tb); }
        else { int v = rd_g(t, i->d, R2); if (v != R2) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, v, SH_LSL, 0)); mov32(t, R1, (uint32_t)sp); rt_call_gpr(t, XH_mtspr); }
        break;
    }
    case OP_mcrf: ldrb_c(t, R3, OFF_CR(i->crfs)); strb_c(t, R3, OFF_CR(i->crfd)); break;
    case OP_crand: case OP_cror: case OP_crxor: case OP_crnand: case OP_crnor: case OP_creqv: case OP_crandc: case OP_crorc: {
        ldrb_c(t, R0, OFF_CR(i->ba >> 2)); emit(t, a32_ubfx(C_AL, R0, R0, 3 - (i->ba & 3), 1));
        ldrb_c(t, R1, OFF_CR(i->bb >> 2)); emit(t, a32_ubfx(C_AL, R1, R1, 3 - (i->bb & 3), 1));
        switch (op) {
        case OP_crand: emit(t, a32_dp_r(C_AL, DP_AND, 0, R2, R0, R1, SH_LSL, 0)); break;
        case OP_cror: emit(t, a32_dp_r(C_AL, DP_ORR, 0, R2, R0, R1, SH_LSL, 0)); break;
        case OP_crxor: emit(t, a32_dp_r(C_AL, DP_EOR, 0, R2, R0, R1, SH_LSL, 0)); break;
        case OP_crnand: emit(t, a32_dp_r(C_AL, DP_AND, 0, R2, R0, R1, SH_LSL, 0)); emit(t, a32_dp_i(C_AL, DP_EOR, 0, R2, R2, 1)); break;
        case OP_crnor: emit(t, a32_dp_r(C_AL, DP_ORR, 0, R2, R0, R1, SH_LSL, 0)); emit(t, a32_dp_i(C_AL, DP_EOR, 0, R2, R2, 1)); break;
        case OP_creqv: emit(t, a32_dp_r(C_AL, DP_EOR, 0, R2, R0, R1, SH_LSL, 0)); emit(t, a32_dp_i(C_AL, DP_EOR, 0, R2, R2, 1)); break;
        case OP_crandc: emit(t, a32_dp_i(C_AL, DP_EOR, 0, R1, R1, 1)); emit(t, a32_dp_r(C_AL, DP_AND, 0, R2, R0, R1, SH_LSL, 0)); break;
        case OP_crorc: emit(t, a32_dp_i(C_AL, DP_EOR, 0, R1, R1, 1)); emit(t, a32_dp_r(C_AL, DP_ORR, 0, R2, R0, R1, SH_LSL, 0)); break;
        }
        ldrb_c(t, R3, OFF_CR(i->bt >> 2));
        emit(t, a32_bfi(C_AL, R3, R2, 3 - (i->bt & 3), 1));
        strb_c(t, R3, OFF_CR(i->bt >> 2));
        break;
    }
    case OP_isync: case OP_sync: case OP_eieio: case OP_dcbt: case OP_dcbtst: case OP_dcbf: case OP_dcbst: case OP_icbi:
        break;                                            /* no effect here, as in the generated C */
    /* ---- branches */
    case OP_b: {
        if (i->lk && i->target == i->addr + 4) { set_lr(t, i->addr + 4); break; }   /* bl $+4 reads the PC */
        if (i->lk) { set_lr_for(t, i->addr + 4, i->target); call_guest(t, i->target); break; }
        int tk = insn_index(t, i->target);
        if (tk < 0) { jump_guest(t, i->target); break; }
        if (tk <= k) { if (is_poll_loop(t, k, tk)) idle_call(t); else irq_check(t); }
        add_fixup(t, tk, 0); emit(t, a32_b(C_AL, 0));
        break;
    }
    case OP_bc: {
        if (i->lk && i->target == i->addr + 4 && ppc_bo_always(i->bo)) { set_lr(t, i->addr + 4); break; }
        if (!i->lk && !t->x->no_loop_collapse) {
            int tk = insn_index(t, i->target);
            if (tk >= 0 && cacheop_loop(t, k, tk)) { cacheop_collapse(t, k, tk); break; }
        }
        size_t skip;
        int cond = bc_cond(t, i->bo, i->bi, &skip);
        int tk = insn_index(t, i->target);
        if (i->lk || tk < 0) {
            size_t at = cond_begin(t, cond);
            if (i->lk) { set_lr_for(t, i->addr + 4, i->target); call_guest(t, i->target); }
            else jump_guest(t, i->target);
            cond_end(t, cond, at);
        } else if (tk <= k) {
            /* back-edge: interrupt check (or idle wait) only when taken */
            size_t at = cond_begin(t, cond);
            if (is_poll_loop(t, k, tk)) idle_call(t); else irq_check(t);
            add_fixup(t, tk, 0); emit(t, a32_b(C_AL, 0));
            cond_end(t, cond, at);
        } else {
            add_fixup(t, tk, 0); emit(t, a32_b(cond, 0));
        }
        bc_skip_here(t, i->bo, skip);
        break;
    }
    case OP_bclr: {
        size_t skip;
        int cond = bc_cond(t, i->bo, i->bi, &skip);
        if (i->lk) {                                   /* blrl: t = lr; lr = next; gk_call(c, t) */
            size_t at = cond_begin(t, cond);
            ldr_c(t, R2, OFF_LR);
            set_lr(t, i->addr + 4);
            call_indirect(t, R2);
            cond_end(t, cond, at);
        } else {
            add_fixup(t, -1, 1); emit(t, a32_b(cond, 0));
        }
        bc_skip_here(t, i->bo, skip);
        break;
    }
    case OP_bcctr: {
        int cond = C_AL;
        if (!(i->bo & 0x10)) cond = cr_cond(t, i->bo, i->bi);   /* bcctr never decrements CTR */
        if (!i->lk) {
            /* switch (c->ctr) { case target: jump; ... default: gk_call(c, c->ctr); return; } */
            const uint32_t *tg = NULL;
            int nt = t->x->jumptable ? t->x->jumptable(t->x->user, i->addr, &tg) : 0;
            size_t at = cond_begin(t, cond);
            uint32_t lo_t = 0xFFFFFFFFu, hi_t = 0;
            for (int j = 0; j < nt; j++) { if (tg[j] < lo_t) lo_t = tg[j]; if (tg[j] > hi_t) hi_t = tg[j]; }
            uint32_t nidx = nt ? ((hi_t - lo_t) >> 2) + 1 : 0;
            int distinct = 0;
            uint8_t *slot_used = nt && nidx <= 1024 ? calloc(nidx, 1) : NULL;
            if (slot_used) for (int j = 0; j < nt; j++) if (!((tg[j] - lo_t) & 3) && !slot_used[(tg[j] - lo_t) >> 2]++) distinct++;
            if (slot_used && distinct >= 4 && !t->x->no_jt_index) {
                /* indexed: (ctr - first) / 4 picks a table word, the byte offset of
                 * the target's code from the table (position independent) */
                ldr_c(t, R2, OFF_CTR);
                mov32(t, R3, lo_t);
                emit(t, a32_dp_r(C_AL, DP_SUB, 0, R3, R2, R3, SH_LSL, 0));
                emit(t, a32_dp_r(C_AL, DP_MOV, 0, R3, 0, R3, SH_LSR, 2));
                mov32(t, R12, nidx - 1);
                emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, R3, R12, SH_LSL, 0));
                size_t to_default = t->x->n; emit(t, 0);
                emit(t, a32_ldst_rs(C_AL, 1, 0, R3, PC, R3, SH_LSL, 2));      /* ldr r3, [pc, r3, lsl #2] */
                emit(t, a32_dp_r(C_AL, DP_ADD, 0, PC, PC, R3, SH_LSL, 0));       /* add pc, pc, r3 */
                size_t tab = t->x->n, base = tab + 1;                            /* the add reads pc = tab + 1 */
                for (uint32_t q = 0; q < nidx; q++) emit(t, 0);
                memset(slot_used, 0, nidx);
                /* each target once: a forward label, or a stub for targets
                 * behind (interrupt check first) or outside the function */
                for (int j = 0; j < nt; j++) {
                    if ((tg[j] - lo_t) & 3) continue;
                    uint32_t q = (tg[j] - lo_t) >> 2;
                    if (slot_used[q]) continue;
                    slot_used[q] = 1;
                    size_t slot = tab + q;
                    int tk = insn_index(t, tg[j]);
                    if (tk >= 0 && tk > k) {
                        size_t keep = t->x->n; t->x->n = slot;
                        add_fixup(t, tk, 0); t->fx[t->nfx - 1].kind = 2; t->fx[t->nfx - 1].base = base;
                        t->x->n = keep;
                        continue;
                    }
                    t->x->code[slot] = (uint32_t)((t->x->n - base) * 4);
                    if (tk >= 0) {
                        if (is_poll_loop(t, k, tk)) idle_call(t); else irq_check(t);
                        add_fixup(t, tk, 0); emit(t, a32_b(C_AL, 0));
                    } else jump_guest(t, tg[j]);
                }
                /* the slots between the targets, and an index out of range: the default */
                t->x->code[to_default] = a32_b(C_HI, (int32_t)(t->x->n - to_default - 2));
                for (uint32_t q = 0; q < nidx; q++) if (!slot_used[q]) t->x->code[tab + q] = (uint32_t)((t->x->n - base) * 4);
                nt = 0;                                                           /* (no compare chain) */
            }
            free(slot_used);
            for (int j = 0; j < nt; j++) {
                if (j && tg[j] == tg[j - 1]) continue;
                ldr_c(t, R2, OFF_CTR);
                mov32(t, R3, tg[j]);
                emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, R2, R3, SH_LSL, 0));
                int tk = insn_index(t, tg[j]);
                if (tk >= 0 && tk > k) { add_fixup(t, tk, 0); emit(t, a32_b(C_EQ, 0)); continue; }
                size_t next = t->x->n; emit(t, 0);
                if (tk >= 0) {
                    if (is_poll_loop(t, k, tk)) idle_call(t); else irq_check(t);
                    add_fixup(t, tk, 0); emit(t, a32_b(C_AL, 0));
                } else jump_guest(t, tg[j]);
                t->x->code[next] = a32_b(C_NE, (int32_t)(t->x->n - next - 2));
            }
            /* default: gk_call(c, ctr), then return (as a tail call) */
            spill_all(t);
            ldr_c(t, R1, OFF_CTR);
            emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
            mov32(t, R12, t->x->env->fn_call);
            frame_pop_tail(t);
            emit(t, a32_bx(C_AL, R12));
            cond_end(t, cond, at);
            break;
        }
        size_t at = cond_begin(t, cond);
        set_lr(t, i->addr + 4);
        ldr_c(t, R2, OFF_CTR);
        call_indirect(t, R2);
        cond_end(t, cond, at);
        break;
    }
    /* ---- FP loads and stores */
    case OP_lfs: case OP_lfsu: case OP_lfsx: case OP_lfsux: case OP_lfd: case OP_lfdu: case OP_lfdx: case OP_lfdux: {
        int x = op == OP_lfsx || op == OP_lfsux || op == OP_lfdx || op == OP_lfdux;
        int upd = op == OP_lfsu || op == OP_lfsux || op == OP_lfdu || op == OP_lfdux;
        int dbl = op == OP_lfd || op == OP_lfdu || op == OP_lfdx || op == OP_lfdux;
        if (upd && i->a == 0) { refuse(t, "invalid update form", i->addr); return; }
        if (x) ea_x(t, i); else ea_d(t, i);
        if (upd) commit_g(t, i->a, R0);
        int unchk = x ? t->f->unchecked : unchk_d(t, i);
        if (dbl) {
            load64(t, unchk);
            put_bits(t, i->d, 0, R0, R1);
        } else {
            load(t, 4, 0, unchk);
            emit(t, a32_vmov_s_r(C_AL, 14, R0));
            int d = fdst(t, i->d, 0, 6);
            emit(t, a32_vcvt_d_s(C_AL, d, 14));
            fput(t, i->d, 0, d);
            put_mirror(t, i->d, d);
        }
        break;
    }
    case OP_stfs: case OP_stfsu: case OP_stfsx: case OP_stfsux: case OP_stfd: case OP_stfdu: case OP_stfdx: case OP_stfdux: {
        int x = op == OP_stfsx || op == OP_stfsux || op == OP_stfdx || op == OP_stfdux;
        int upd = op == OP_stfsu || op == OP_stfsux || op == OP_stfdu || op == OP_stfdux;
        int dbl = op == OP_stfd || op == OP_stfdu || op == OP_stfdx || op == OP_stfdux;
        if (upd && i->a == 0) { refuse(t, "invalid update form", i->addr); return; }
        if (x) ea_x(t, i); else ea_d(t, i);
        if (upd) commit_g(t, i->a, R0);
        int unchk = x ? t->f->unchecked : unchk_d(t, i);
        if (dbl) {
            get_bits(t, i->d, 0, R2, R3);
            store64(t, unchk);
        } else {
            int v = fr(t, i->d, 0, 0);
            emit(t, a32_vcvt_s_d(C_AL, 14, v));
            emit(t, a32_vmov_r_s(C_AL, R1, 14));
            store(t, 4, unchk);
        }
        break;
    }
    case OP_stfiwx:
        ea_x(t, i);
        get_bits(t, i->d, 0, R1, R3);
        store(t, 4, t->f->unchecked);
        break;
    /* ---- FP arithmetic (GK_FAST_FP: plain VFP double operations) */
    case OP_fadd: case OP_fsub: case OP_fmul: case OP_fdiv: case OP_fadds: case OP_fsubs: case OP_fmuls: case OP_fdivs: {
        int single = op == OP_fadds || op == OP_fsubs || op == OP_fmuls || op == OP_fdivs;
        int second = (op == OP_fmul || op == OP_fmuls) ? i->c : i->b;
        int a = fr(t, i->a, 0, 1), b = fr(t, second, 0, 2);
        int d = single ? 0 : fdst(t, i->d, 0, 0);
        switch (op) {
        case OP_fadd: case OP_fadds: emit(t, a32_vadd(C_AL, d, a, b)); break;
        case OP_fsub: case OP_fsubs: emit(t, a32_vsub(C_AL, d, a, b)); break;
        case OP_fmul: case OP_fmuls: emit(t, a32_vmul(C_AL, d, a, b)); break;
        default: emit(t, a32_vdiv(C_AL, d, a, b)); break;
        }
        if (single) put_single(t, i->d, 0); else fput(t, i->d, 0, d);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fsqrt: case OP_fsqrts: {
        int b = fr(t, i->b, 0, 1);
        int d = op == OP_fsqrts ? 0 : fdst(t, i->d, 0, 0);
        emit(t, a32_vsqrt(C_AL, d, b));
        if (op == OP_fsqrts) put_single(t, i->d, 0); else fput(t, i->d, 0, d);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fres: case OP_frsqrte: {
        int b = fr(t, i->b, 0, 0);
        if (b != 0) emit(t, a32_vmov(C_AL, 0, b));
        call_abs(t, t->x->env->helper[op == OP_fres ? XH_fres : XH_frsqrte]);
        if (op == OP_fres) put_single(t, i->d, 0); else fput(t, i->d, 0, 0);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fmadd: case OP_fmsub: case OP_fnmadd: case OP_fnmsub:
    case OP_fmadds: case OP_fmsubs: case OP_fnmadds: case OP_fnmsubs: {
        int single = op == OP_fmadds || op == OP_fmsubs || op == OP_fnmadds || op == OP_fnmsubs;
        int sub = op == OP_fmsub || op == OP_fnmsub || op == OP_fmsubs || op == OP_fnmsubs;
        int neg = op == OP_fnmadd || op == OP_fnmsub || op == OP_fnmadds || op == OP_fnmsubs;
        int a = fr(t, i->a, 0, 1), c = fr(t, i->c, 0, 2), b = fr(t, i->b, 0, 3);
        emit(t, a32_vmul(C_AL, 0, a, c));                       /* GK_FMA = a * c + b, two roundings */
        int dd = fdst(t, i->d, 0, 0);                            /* the result straight into frD's register */
        if (single) {
            emit(t, sub ? a32_vsub(C_AL, 0, 0, b) : a32_vadd(C_AL, 0, 0, b));
            emit(t, a32_vcvt_s_d(C_AL, 14, 0));
            emit(t, a32_vcvt_d_s(C_AL, dd, 14));
        } else emit(t, sub ? a32_vsub(C_AL, dd, 0, b) : a32_vadd(C_AL, dd, 0, b));
        if (neg) neg_nonnan(t, dd);
        fput(t, i->d, 0, dd);
        if (single) put_mirror(t, i->d, dd);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fsel: {
        int a = fr(t, i->a, 0, 1), b = fr(t, i->b, 0, 2), c = fr(t, i->c, 0, 3);
        emit(t, a32_vcmp0(C_AL, a));
        emit(t, a32_vmrs_apsr(C_AL));
        emit(t, a32_vmov(C_AL, 0, b));
        emit(t, a32_vmov(C_GE, 0, c));                           /* a >= 0.0 (false for NaN) */
        fput(t, i->d, 0, 0);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fmr: case OP_fneg: case OP_fabs: case OP_fnabs: {
        /* sign-bit operations: exact for every value, NaNs included */
        int b = fr(t, i->b, 0, 1), d = fdst(t, i->d, 0, 0);
        if (op == OP_fmr) { if (d != b) emit(t, a32_vmov(C_AL, d, b)); }
        else if (op == OP_fneg) emit(t, a32_vneg(C_AL, d, b));
        else { emit(t, a32_vabs(C_AL, d, b)); if (op == OP_fnabs) emit(t, a32_vneg(C_AL, d, d)); }
        fput(t, i->d, 0, d);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_frsp: {
        int b = fr(t, i->b, 0, 0);
        put_single(t, i->d, b);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fctiwz: {
        int b = fr(t, i->b, 0, 0);
        emit(t, a32_vcvt_s32_d(C_AL, 2, b));                     /* truncates, saturates */
        emit(t, a32_vmov_r_s(C_AL, R0, 2));
        emit(t, a32_vcmp(C_AL, b, b));
        emit(t, a32_vmrs_apsr(C_AL));
        emit(t, a32_dp_i(C_VS, DP_MVN, 0, R0, 0, a32_imm(0x80000000u)));   /* NaN: 0x7FFFFFFF */
        emit(t, a32_vmov_rr_d(C_AL, R2, R3, b));
        mov32(t, R1, 0xFFF80000u);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R0, 0));
        emit(t, a32_dp_r(C_EQ, DP_ORR, 0, R1, R1, R3, SH_LSR, 31));        /* -0 result keeps the sign */
        put_bits(t, i->d, 0, R0, R1);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fctiw: {
        int b = fr(t, i->b, 0, 0);
        if (b != 0) emit(t, a32_vmov(C_AL, 0, b));
        mov32(t, R1, 0);
        rt_call(t, XH_fctiw);
        put_bits(t, i->d, 0, R0, R1);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fcmpu: case OP_fcmpo: {
        int a = fr(t, i->a, 0, 0), b = fr(t, i->b, 0, 1);
        fcmp(t, i->crfd, a, b);
        break;
    }
    case OP_mffs:
        ldr_c(t, R0, OFF_FPSCR);
        mov32(t, R1, 0xFFF80000u);
        put_bits(t, i->d, 0, R0, R1);
        if (i->rc) cr1_fp(t);
        break;
    case OP_mtfsf: case OP_mtfsfi: case OP_mtfsb0: case OP_mtfsb1: {
        uint32_t m, v = 0;
        if (op == OP_mtfsf) { m = 0; for (int k2 = 0; k2 < 8; k2++) if (i->fm & (0x80 >> k2)) m |= 0xF0000000u >> (4 * k2); }
        else if (op == OP_mtfsfi) { int sh = 28 - 4 * i->crfd; m = 0xFu << sh; v = (uint32_t)i->imm << sh; }
        else { m = 0x80000000u >> i->bt; v = op == OP_mtfsb1 ? m : 0; }
        if (op == OP_mtfsf) { get_bits(t, i->b, 0, R2, R3); dp_imm(t, DP_AND, 0, R2, R2, m); }
        ldr_c(t, R1, OFF_FPSCR);
        dp_imm(t, DP_AND, 0, R1, R1, ~m);
        if (op == OP_mtfsf) emit(t, a32_dp_r(C_AL, DP_ORR, 0, R1, R1, R2, SH_LSL, 0));
        else if (v) dp_imm(t, DP_ORR, 0, R1, R1, v);
        rt_call(t, XH_set_fpscr);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_mcrfs:
        ldr_c(t, R3, OFF_FPSCR);
        emit(t, a32_ubfx(C_AL, R3, R3, 28 - 4 * i->crfs, 4));
        strb_c(t, R3, OFF_CR(i->crfd));
        break;
    /* ---- paired singles: both lanes computed into temporaries first (the
     * destination may be a source) */
    case OP_ps_add: case OP_ps_sub: case OP_ps_mul: case OP_ps_div: case OP_ps_muls0: case OP_ps_muls1: {
        int second = (op == OP_ps_mul || op == OP_ps_muls0 || op == OP_ps_muls1) ? i->c : i->b;
        int a0 = fr(t, i->a, 0, 1), a1 = fr(t, i->a, 1, 2);
        int b0 = fr(t, second, op == OP_ps_muls1 ? 1 : 0, 3), b1 = fr(t, second, op == OP_ps_muls0 ? 0 : 1, 4);
        uint32_t base = (op == OP_ps_add) ? 0x0E300B00u : (op == OP_ps_sub) ? 0x0E300B40u : (op == OP_ps_div) ? 0x0E800B00u : 0x0E200B00u;
        emit(t, a32_vdp(C_AL, base, 0, a0, b0));
        emit(t, a32_vdp(C_AL, base, 5, a1, b1));
        put_round(t, i->d, 0, 0); put_round(t, i->d, 1, 5);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_madd: case OP_ps_msub: case OP_ps_nmadd: case OP_ps_nmsub: case OP_ps_madds0: case OP_ps_madds1: {
        int sub = op == OP_ps_msub || op == OP_ps_nmsub, neg = op == OP_ps_nmadd || op == OP_ps_nmsub;
        int a0 = fr(t, i->a, 0, 1), a1 = fr(t, i->a, 1, 2);
        int c0 = fr(t, i->c, op == OP_ps_madds1 ? 1 : 0, 3), c1 = fr(t, i->c, op == OP_ps_madds0 ? 0 : 1, 4);
        emit(t, a32_vmul(C_AL, 0, a0, c0));
        emit(t, a32_vmul(C_AL, 5, a1, c1));
        int b0 = fr(t, i->b, 0, 1), b1 = fr(t, i->b, 1, 2);
        emit(t, sub ? a32_vsub(C_AL, 0, 0, b0) : a32_vadd(C_AL, 0, 0, b0));
        emit(t, sub ? a32_vsub(C_AL, 5, 5, b1) : a32_vadd(C_AL, 5, 5, b1));
        round_s(t, 0); round_s(t, 5);
        if (neg) { neg_nonnan(t, 0); neg_nonnan(t, 5); }
        fput(t, i->d, 0, 0); fput(t, i->d, 1, 5);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_sum0: case OP_ps_sum1: {
        int a0 = fr(t, i->a, 0, 1), b1 = fr(t, i->b, 1, 2);
        emit(t, a32_vadd(C_AL, 0, a0, b1));
        round_s(t, 0);
        int cv = fr(t, i->c, op == OP_ps_sum0 ? 1 : 0, 3);
        emit(t, a32_vcvt_s_d(C_AL, 14, cv)); emit(t, a32_vcvt_d_s(C_AL, 5, 14));
        fput(t, i->d, 0, op == OP_ps_sum0 ? 0 : 5);
        fput(t, i->d, 1, op == OP_ps_sum0 ? 5 : 0);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_sel:
        for (int lane = 0; lane < 2; lane++) {
            int a = fr(t, i->a, lane, 1), b = fr(t, i->b, lane, 2), c = fr(t, i->c, lane, 3);
            emit(t, a32_vcmp0(C_AL, a));
            emit(t, a32_vmrs_apsr(C_AL));
            emit(t, a32_vmov(C_AL, lane ? 5 : 0, b));
            emit(t, a32_vmov(C_GE, lane ? 5 : 0, c));
        }
        fput(t, i->d, 0, 0); fput(t, i->d, 1, 5);
        if (i->rc) cr1_fp(t);
        break;
    case OP_ps_res: case OP_ps_rsqrte: {
        int h = op == OP_ps_res ? XH_fres : XH_frsqrte;
        /* lane 1 first: its result goes to its place before lane 0's call, and
         * lane 0's source is not lane 1 of the destination */
        for (int lane = 1; lane >= 0; lane--) {
            int b = fr(t, i->b, lane, 0);
            if (b != 0) emit(t, a32_vmov(C_AL, 0, b));
            call_abs(t, t->x->env->helper[h]);
            put_round(t, i->d, lane, 0);
        }
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_mr: case OP_ps_neg: case OP_ps_abs: case OP_ps_nabs:
        for (int lane = 0; lane < 2; lane++) {
            int b = fr(t, i->b, lane, 1), d = fdst(t, i->d, lane, 0);
            if (op == OP_ps_mr) { if (d != b) emit(t, a32_vmov(C_AL, d, b)); }
            else if (op == OP_ps_neg) emit(t, a32_vneg(C_AL, d, b));
            else { emit(t, a32_vabs(C_AL, d, b)); if (op == OP_ps_nabs) emit(t, a32_vneg(C_AL, d, d)); }
            fput(t, i->d, lane, d);
        }
        if (i->rc) cr1_fp(t);
        break;
    case OP_ps_merge00: case OP_ps_merge01: case OP_ps_merge10: case OP_ps_merge11: {
        int la = op == OP_ps_merge10 || op == OP_ps_merge11, lb = op == OP_ps_merge01 || op == OP_ps_merge11;
        int a = fr(t, i->a, la, 1), b = fr(t, i->b, lb, 2);
        emit(t, a32_vmov(C_AL, 0, a));
        if (!lb) { emit(t, a32_vcvt_s_d(C_AL, 14, b)); emit(t, a32_vcvt_d_s(C_AL, 5, 14)); }   /* ps1 from a ps0: single */
        else emit(t, a32_vmov(C_AL, 5, b));
        fput(t, i->d, 0, 0); fput(t, i->d, 1, 5);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1: {
        int l1 = op == OP_ps_cmpu1 || op == OP_ps_cmpo1;
        int a = fr(t, i->a, l1, 0), b = fr(t, i->b, l1, 1);
        fcmp(t, i->crfd, a, b);
        break;
    }
    /* ---- quantized loads and stores: float GQR types inline (always checked
     * accesses, as GK_PSQ_LV / gk_psq_stv are), the others through the runtime */
    case OP_psq_l: case OP_psq_lu: case OP_psq_lx: case OP_psq_lux:
    case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux: {
        int x = op == OP_psq_lx || op == OP_psq_lux || op == OP_psq_stx || op == OP_psq_stux;
        int upd = op == OP_psq_lu || op == OP_psq_lux || op == OP_psq_stu || op == OP_psq_stux;
        int st = op == OP_psq_st || op == OP_psq_stu || op == OP_psq_stx || op == OP_psq_stux;
        if (upd && i->a == 0) { refuse(t, "invalid update form", i->addr); return; }
        if (x) ea_x(t, i); else ea_d(t, i);
        if (upd) commit_g(t, i->a, R0);
        save_ea(t);
        ldr_c(t, R3, OFF_GQR(i->i));
        emit(t, a32_dp_i(C_AL, DP_TST, 1, 0, R3, a32_imm(st ? 4u : 0x40000u)));
        cold_mark m = cold_begin(t, C_NE);
        /* the runtime reads or writes frD in the struct */
        if (st) for (int l = 0; l < 2; l++) if (t->fh[i->d][l] >= 0) vst(t, t->fh[i->d][l], foff(i->d, l));
        load_ea(t, R1);
        mov32(t, R2, (uint32_t)i->d | (uint32_t)i->w << 8 | (uint32_t)i->i << 16);
        rt_call(t, st ? XH_psq_st : XH_psq_l);
        if (!st) for (int l = 0; l < 2; l++) if (t->fh[i->d][l] >= 0) vld(t, t->fh[i->d][l], foff(i->d, l));
        int slow = cold_end(t, m);
        if (!st) {
            load(t, 4, 0, 0);
            emit(t, a32_vmov_s_r(C_AL, 14, R0));
            put_s14(t, i->d, 0);
            if (i->w) {
                int d1 = fdst(t, i->d, 1, 6);
                emit(t, a32_vmov_imm(C_AL, d1, 0x70));          /* 1.0 */
                fput(t, i->d, 1, d1);
            } else {
                load_ea(t, R0); emit(t, a32_dp_i(C_AL, DP_ADD, 0, R0, R0, 4));
                load(t, 4, 0, 0);
                emit(t, a32_vmov_s_r(C_AL, 14, R0));
                put_s14(t, i->d, 1);
            }
        } else {
            int v0 = fr(t, i->d, 0, 0);
            emit(t, a32_vcvt_s_d(C_AL, 14, v0)); emit(t, a32_vmov_r_s(C_AL, R1, 14));
            store(t, 4, 0);
            if (!i->w) {
                load_ea(t, R0); emit(t, a32_dp_i(C_AL, DP_ADD, 0, R0, R0, 4));
                int v1 = fr(t, i->d, 1, 0);
                emit(t, a32_vcvt_s_d(C_AL, 14, v1)); emit(t, a32_vmov_r_s(C_AL, R1, 14));
                store(t, 4, 0);
            }
        }
        cold_join(t, slow);
        break;
    }
    /* ---- system and the rest of the integer set */
    case OP_mfcr: { rt_call(t, XH_cr_pack); commit_g(t, i->d, R0); break; }
    case OP_mtcrf: to_r1(t, rd_g(t, i->d, R1)); mov32(t, R2, i->crm); rt_call(t, XH_cr_unpack); break;
    case OP_mfmsr: { int d = dst_g(t, i->d, R2); ldr_c(t, d, OFF_MSR); commit_g(t, i->d, d); break; }
    case OP_mtmsr: to_r1(t, rd_g(t, i->d, R1)); rt_call_gpr(t, XH_set_msr); break;
    case OP_mftb: rt_call(t, XH_get_tb); commit_g(t, i->d, i->spr == 269 ? R1 : R0); break;
    case OP_mfsr: { int d = dst_g(t, i->d, R2); ldr_c(t, d, OFF_SR(i->a & 15)); commit_g(t, i->d, d); break; }
    case OP_mtsr: { int v = rd_g(t, i->d, R0); str_c(t, v, OFF_SR(i->a & 15)); break; }
    case OP_mfsrin: case OP_mtsrin: {
        int b = rd_g(t, i->b, R1);
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, b, SH_LSR, 28));
        emit(t, a32_dp_r(C_AL, DP_ADD, 0, R1, RC, R1, SH_LSL, 2));
        if (op == OP_mtsrin) { int v = rd_g(t, i->d, R0); emit(t, a32_ldst_i(C_AL, 0, 0, v, R1, OFF_SR(0))); }
        else { emit(t, a32_ldst_i(C_AL, 1, 0, R0, R1, OFF_SR(0))); commit_g(t, i->d, R0); }
        break;
    }
    case OP_mcrxr:
        ldr_c(t, R0, OFF_SO); ldr_c(t, R1, OFF_OV); ldr_c(t, R2, OFF_CA);
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, R3, 0, R0, SH_LSL, 3));
        emit(t, a32_dp_r(C_AL, DP_ORR, 0, R3, R3, R1, SH_LSL, 2));
        emit(t, a32_dp_r(C_AL, DP_ORR, 0, R3, R3, R2, SH_LSL, 1));
        strb_c(t, R3, OFF_CR(i->crfd));
        mov32(t, R3, 0); str_c(t, R3, OFF_SO); str_c(t, R3, OFF_OV); str_c(t, R3, OFF_CA);
        break;
    case OP_tw: case OP_twi: {
        int to = op == OP_tw ? i->d : i->to;
        if (!to) break;
        int a = rd_g(t, i->a, R0);
        if (op == OP_tw) { int b = rd_g(t, i->b, R1); emit(t, a32_dp_r(C_AL, DP_CMP, 1, 0, a, b, SH_LSL, 0)); }
        else dp_imm(t, DP_CMP, 1, 0, a, (uint32_t)i->imm);
        static const int cc[5] = { C_LT, C_GT, C_EQ, C_CC, C_HI };
        size_t hit[5]; int nh = 0;
        for (int b2 = 0; b2 < 5; b2++) if (to & (16 >> b2)) { hit[nh++] = t->x->n; emit(t, a32_b(cc[b2], 0)); }
        size_t over = t->x->n; emit(t, 0);
        for (int h2 = 0; h2 < nh; h2++) t->x->code[hit[h2]] = (t->x->code[hit[h2]] & 0xFF000000u) | ((uint32_t)(t->x->n - hit[h2] - 2) & 0xFFFFFF);
        mov32(t, R1, i->addr);
        rt_call_gpr(t, XH_trap);
        t->x->code[over] = a32_b(C_AL, (int32_t)(t->x->n - over - 2));
        break;
    }
    case OP_lwbrx: case OP_lhbrx: {
        ea_x(t, i);
        load(t, op == OP_lwbrx ? 4 : 2, 0, 0);
        if (op == OP_lwbrx) emit(t, a32_rev(C_AL, R0, R0));
        else { emit(t, a32_rev16(C_AL, R0, R0)); emit(t, a32_uxth(C_AL, R0, R0)); }
        commit_g(t, i->d, R0);
        break;
    }
    case OP_stwbrx: case OP_sthbrx: {
        ea_x(t, i);
        int v = rd_g(t, i->d, R1);
        if (op == OP_stwbrx) emit(t, a32_rev(C_AL, R1, v)); else emit(t, a32_rev16(C_AL, R1, v));
        store(t, op == OP_stwbrx ? 4 : 2, 0);
        break;
    }
    case OP_lwarx:
        ea_x(t, i);
        save_ea(t);
        load(t, 4, 0, 0);
        commit_g(t, i->d, R0);
        mov32(t, R3, 1); str_c(t, R3, OFF_RES);
        load_ea(t, R3); str_c(t, R3, OFF_RESA);
        break;
    case OP_stwcx: {
        ea_x(t, i);
        ldr_c(t, R2, OFF_RES); ldr_c(t, R3, OFF_RESA);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R2, 0));
        emit(t, a32_dp_r(C_NE, DP_CMP, 1, 0, R3, R0, SH_LSL, 0));
        size_t fail = t->x->n; emit(t, 0);
        to_r1(t, rd_g(t, i->d, R1));
        store(t, 4, 0);
        ldr_c(t, R3, OFF_SO); emit(t, a32_dp_i(C_AL, DP_ORR, 0, R3, R3, 2));
        size_t done = t->x->n; emit(t, 0);
        t->x->code[fail] = a32_b(C_NE, (int32_t)(t->x->n - fail - 2));
        ldr_c(t, R3, OFF_SO);
        t->x->code[done] = a32_b(C_AL, (int32_t)(t->x->n - done - 2));
        strb_c(t, R3, OFF_CR(0));
        mov32(t, R3, 0); str_c(t, R3, OFF_RES);
        break;
    }
    case OP_dcbi: break;                    /* gk_dcbi does nothing */
    case OP_dcbz: case OP_dcbz_l: {
        ea_x(t, i);
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R0, R0, 31));
        to_r1(t, R0);
        rt_call(t, XH_dcbz);
        break;
    }
    case OP_lswi: case OP_stswi: case OP_lswx: case OP_stswx: {
        if (op == OP_lswi || op == OP_stswi) {
            if (i->a == 0) mov32(t, R2, 0); else to_r1(t, rd_g(t, i->a, R1)), emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, R1, SH_LSL, 0));
            mov32(t, R3, i->nb ? i->nb : 32);
        } else {
            ea_x(t, i);
            emit(t, a32_dp_r(C_AL, DP_MOV, 0, R2, 0, R0, SH_LSL, 0));
            ldr_c(t, R3, (int)offsetof(CPU, xer_bc));
        }
        mov32(t, R1, i->d);
        rt_call_gpr(t, (op == OP_lswi || op == OP_lswx) ? XH_lswi : XH_stswi);
        break;
    }
    case OP_eciwx: { int d = dst_g(t, i->d, R2); mov32(t, d, 0); commit_g(t, i->d, d); break; }
    case OP_ecowx: case OP_tlbie: case OP_tlbsync: case OP_tlbia: case OP_tlbld: case OP_tlbli: break;
    case OP_sc:
        mov32(t, R3, i->addr + 4); str_c(t, R3, OFF_PC);
        rt_call_gpr(t, XH_sc);
        break;
    case OP_rfi:
        rt_call_gpr(t, XH_rfi);
        add_fixup(t, -1, 1); emit(t, a32_b(C_AL, 0));
        break;
    case OP_illegal:
        mov32(t, R1, i->addr); mov32(t, R2, i->word);
        rt_call_gpr(t, XH_illegal);
        add_fixup(t, -1, 1); emit(t, a32_b(C_AL, 0));
        break;
    default:
        refuse(t, ppc_op_name(op), i->addr);
        return;
    }
}

/* ------------------------------------------------------------- function */

/* FPR lanes an instruction reads and writes: bit 2n = fn.ps0, 2n+1 = fn.ps1 */
#define L0(n) (1ull << (2 * (n)))
#define L1(n) (1ull << (2 * (n) + 1))
#define LB(n) (L0(n) | L1(n))
void xl_insn_lanes(const ppc_insn *i, uint64_t *rd, uint64_t *wr) {
    *rd = *wr = 0;
    int a = i->a, b = i->b, c = i->c, d = i->d;
    switch (i->op) {
    case OP_lfs: case OP_lfsu: case OP_lfsx: case OP_lfsux: *wr = LB(d); break;
    case OP_lfd: case OP_lfdu: case OP_lfdx: case OP_lfdux: *wr = L0(d); break;
    case OP_stfs: case OP_stfsu: case OP_stfsx: case OP_stfsux: case OP_stfd: case OP_stfdu: case OP_stfdx: case OP_stfdux:
    case OP_stfiwx: *rd = L0(d); break;
    case OP_fadd: case OP_fsub: case OP_fdiv: *rd = L0(a) | L0(b); *wr = L0(d); break;
    case OP_fadds: case OP_fsubs: case OP_fdivs: *rd = L0(a) | L0(b); *wr = LB(d); break;
    case OP_fmul: *rd = L0(a) | L0(c); *wr = L0(d); break;
    case OP_fmuls: *rd = L0(a) | L0(c); *wr = LB(d); break;
    case OP_fsqrt: case OP_frsqrte: case OP_fmr: case OP_fneg: case OP_fabs: case OP_fnabs: case OP_fctiw: case OP_fctiwz:
        *rd = L0(b); *wr = L0(d); break;
    case OP_fsqrts: case OP_fres: case OP_frsp: *rd = L0(b); *wr = LB(d); break;
    case OP_fmadd: case OP_fmsub: case OP_fnmadd: case OP_fnmsub: case OP_fsel: *rd = L0(a) | L0(b) | L0(c); *wr = L0(d); break;
    case OP_fmadds: case OP_fmsubs: case OP_fnmadds: case OP_fnmsubs: *rd = L0(a) | L0(b) | L0(c); *wr = LB(d); break;
    case OP_fcmpu: case OP_fcmpo: *rd = L0(a) | L0(b); break;
    case OP_mffs: *wr = L0(d); break;
    case OP_mtfsf: *rd = L0(b); break;
    case OP_ps_add: case OP_ps_sub: case OP_ps_div: *rd = LB(a) | LB(b); *wr = LB(d); break;
    case OP_ps_mul: *rd = LB(a) | LB(c); *wr = LB(d); break;
    case OP_ps_muls0: *rd = LB(a) | L0(c); *wr = LB(d); break;
    case OP_ps_muls1: *rd = LB(a) | L1(c); *wr = LB(d); break;
    case OP_ps_madd: case OP_ps_msub: case OP_ps_nmadd: case OP_ps_nmsub: case OP_ps_sel: *rd = LB(a) | LB(b) | LB(c); *wr = LB(d); break;
    case OP_ps_madds0: *rd = LB(a) | LB(b) | L0(c); *wr = LB(d); break;
    case OP_ps_madds1: *rd = LB(a) | LB(b) | L1(c); *wr = LB(d); break;
    case OP_ps_sum0: *rd = L0(a) | L1(b) | L1(c); *wr = LB(d); break;
    case OP_ps_sum1: *rd = L0(a) | L1(b) | L0(c); *wr = LB(d); break;
    case OP_ps_res: case OP_ps_rsqrte: case OP_ps_mr: case OP_ps_neg: case OP_ps_abs: case OP_ps_nabs: *rd = LB(b); *wr = LB(d); break;
    case OP_ps_merge00: *rd = L0(a) | L0(b); *wr = LB(d); break;
    case OP_ps_merge01: *rd = L0(a) | L1(b); *wr = LB(d); break;
    case OP_ps_merge10: *rd = L1(a) | L0(b); *wr = LB(d); break;
    case OP_ps_merge11: *rd = L1(a) | L1(b); *wr = LB(d); break;
    case OP_ps_cmpu0: case OP_ps_cmpo0: *rd = L0(a) | L0(b); break;
    case OP_ps_cmpu1: case OP_ps_cmpo1: *rd = L1(a) | L1(b); break;
    case OP_psq_l: case OP_psq_lu: case OP_psq_lx: case OP_psq_lux: *wr = LB(d); break;
    case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux: *rd = LB(d); break;
    default: break;
    }
}

/* guest GPRs an instruction reads and writes (bit masks) */
void xl_insn_gprs(const ppc_insn *i, uint32_t *rd, uint32_t *wr) {
    uint32_t A = 1u << i->a, B = 1u << i->b, D = 1u << i->d;
    int op = i->op;
    *rd = *wr = 0;
    switch (op) {
    case OP_addi: case OP_addis: *rd = i->a ? A : 0; *wr = D; break;
    case OP_mulli: case OP_subfic: case OP_addic: *rd = A; *wr = D; break;
    case OP_cmpi: case OP_cmpli: *rd = A; break;
    case OP_cmp: case OP_cmpl: *rd = A | B; break;
    case OP_add: case OP_subf: case OP_addc: case OP_subfc: case OP_adde: case OP_subfe:
    case OP_mullw: case OP_mulhw: case OP_mulhwu: case OP_divw: case OP_divwu: *rd = A | B; *wr = D; break;
    case OP_addze: case OP_addme: case OP_subfze: case OP_subfme: case OP_neg: *rd = A; *wr = D; break;
    case OP_and: case OP_andc: case OP_or: case OP_orc: case OP_xor: case OP_nand: case OP_nor: case OP_eqv:
    case OP_slw: case OP_srw: case OP_sraw: case OP_rlwnm: *rd = D | B; *wr = A; break;
    case OP_ori: case OP_oris: case OP_xori: case OP_xoris: case OP_andi: case OP_andis: case OP_rlwinm:
    case OP_srawi: case OP_extsb: case OP_extsh: case OP_cntlzw: *rd = D; *wr = A; break;
    case OP_rlwimi: *rd = D | A; *wr = A; break;
    case OP_lmw: *rd = i->a ? A : 0; *wr = 0xFFFFFFFFu << i->d; break;
    case OP_stmw: *rd = (i->a ? A : 0) | 0xFFFFFFFFu << i->d; break;
    case OP_mfspr: case OP_mfcr: case OP_mfmsr: case OP_mftb: case OP_mfsr: *wr = D; break;
    case OP_mtspr: case OP_mtcrf: case OP_mtmsr: case OP_mtsr: *rd = D; break;
    case OP_mfsrin: *rd = B; *wr = D; break;
    case OP_mtsrin: *rd = B | D; break;
    default:
        if (op >= OP_lwz && op <= OP_sthu) {             /* D-form loads and stores */
            int st = op == OP_stw || op == OP_stwu || op == OP_stb || op == OP_stbu || op == OP_sth || op == OP_sthu;
            int up = op == OP_lwzu || op == OP_lbzu || op == OP_lhzu || op == OP_lhau || op == OP_stwu || op == OP_stbu || op == OP_sthu;
            *rd = (i->a ? A : 0) | (st ? D : 0);
            *wr = (st ? 0 : D) | (up ? A : 0);
        } else if (op == OP_lwzx || op == OP_lwzux || op == OP_lbzx || op == OP_lbzux || op == OP_lhzx || op == OP_lhzux ||
                   op == OP_lhax || op == OP_lhaux || op == OP_lwbrx || op == OP_lhbrx || op == OP_lwarx) {
            *rd = (i->a ? A : 0) | B; *wr = D | ((op == OP_lwzux || op == OP_lbzux || op == OP_lhzux || op == OP_lhaux) ? A : 0);
        } else if (op == OP_stwx || op == OP_stwux || op == OP_stbx || op == OP_stbux || op == OP_sthx || op == OP_sthux ||
                   op == OP_stwbrx || op == OP_sthbrx || op == OP_stwcx) {
            *rd = (i->a ? A : 0) | B | D; *wr = (op == OP_stwux || op == OP_stbux || op == OP_sthux) ? A : 0;
        } else if ((op >= OP_lfs && op <= OP_psq_stu) || op == OP_lfsx || op == OP_lfsux || op == OP_lfdx || op == OP_lfdux ||
                   op == OP_stfsx || op == OP_stfsux || op == OP_stfdx || op == OP_stfdux || op == OP_stfiwx ||
                   op == OP_psq_lx || op == OP_psq_stx || op == OP_psq_lux || op == OP_psq_stux) {
            *rd = (i->a ? A : 0) | ((op >= OP_lfs && op <= OP_psq_stu) ? 0 : B); *wr = (op == OP_lfsu || op == OP_lfdu || op == OP_stfsu || op == OP_stfdu ||
                                             op == OP_psq_lu || op == OP_psq_stu || op == OP_lfsux || op == OP_lfdux ||
                                             op == OP_stfsux || op == OP_stfdux || op == OP_psq_lux || op == OP_psq_stux) ? A : 0;
        } else if (op == OP_dcbz || op == OP_dcbz_l) {     /* (the other cache ops do nothing) */
            *rd = (i->a ? A : 0) | B;
        }
        break;
    }
}

/* single-precision results: ps1 = ps0 (put_mirror) */
static int mirror_op(int op) {
    switch (op) {
    case OP_lfs: case OP_lfsu: case OP_lfsx: case OP_lfsux: case OP_fadds: case OP_fsubs: case OP_fmuls: case OP_fdivs:
    case OP_fsqrts: case OP_fres: case OP_frsp: case OP_fmadds: case OP_fmsubs: case OP_fnmadds: case OP_fnmsubs:
        return 1;
    default: return 0;
    }
}
/* instructions a deferred ps1 write may stay pending across: they reach the
 * FPRs only as xl_insn_lanes() says, and call no code that reads the struct's
 * FPRs (integer and FP arithmetic, loads and stores) */
static int mir_safe(const ppc_insn *i) {
    switch (i->op) {
    case OP_b: case OP_bc: case OP_bclr: case OP_bcctr: case OP_sc: case OP_rfi: case OP_tw: case OP_twi:
    case OP_mtmsr: case OP_mfspr: case OP_mtspr: case OP_mftb: case OP_mfcr: case OP_mtcrf: case OP_mcrxr:
    case OP_lswi: case OP_lswx: case OP_stswi: case OP_stswx: case OP_illegal: case OP_mffs: case OP_mtfsf:
    case OP_mtfsfi: case OP_mtfsb0: case OP_mtfsb1: case OP_mcrfs: case OP_psq_l: case OP_psq_lu: case OP_psq_lx:
    case OP_psq_lux: case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux: case OP_dcbz: case OP_dcbz_l:
    case OP_eciwx: case OP_ecowx: case OP_mfsr: case OP_mtsr: case OP_mfsrin: case OP_mtsrin: case OP_lwarx: case OP_stwcx:
        return 0;
    default:
        return 1;
    }
}
static int is_branch_op(int op) { return op == OP_b || op == OP_bc || op == OP_bclr || op == OP_bcctr || op == OP_sc || op == OP_rfi; }

static int falls_through(const ppc_insn *i) {
    switch (i->op) {
    case OP_b: return i->lk;
    case OP_bclr: case OP_bcctr: return i->lk || !ppc_bo_always(i->bo);
    case OP_rfi: return 0;
    default: return 1;
    }
}

/* ------------------------------------------- CR liveness (dead compare stores)
 *
 * A compare's CR field is stored only if something may read it from the
 * struct later: a branch that cannot use the ARM flags, mfcr, a CR logic op,
 * or code outside the function. The ABI's rules: a call leaves cr0, cr1 and
 * cr5-cr7 undefined (callees never read them at entry) and a return hands
 * back only cr2-cr4; any other exit (tail call, jump, rfi, sc, trap) counts
 * as reading every field. */
#define CR_NONVOL 0x1Cu                       /* cr2-cr4 */
static int is_fp_name(int op) {
    const char *n = ppc_op_name(op);
    return n[0] == 'f' || (n[0] == 'p' && n[1] == 's') || !strncmp(n, "mtfs", 4) || !strncmp(n, "mffs", 4);
}
/* the compare whose flags cr_from_flags / fcmp leave behind: its CR field and
 * kind (0 signed, 1 unsigned, 2 floating point), or 0 if none */
static int flag_setter(const ppc_insn *i, int *f, int *kind) {
    switch (i->op) {
    case OP_cmp: case OP_cmpi: *f = i->crfd; *kind = 0; return 1;
    case OP_cmpl: case OP_cmpli: *f = i->crfd; *kind = 1; return 1;
    case OP_fcmpu: case OP_fcmpo: case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1:
        *f = i->crfd; *kind = 2; return 1;
    case OP_stwcx: return 0;
    default:
        if (i->rc && !is_fp_name(i->op)) { *f = 0; *kind = 0; return 1; }
        return 0;
    }
}
/* CR fields an instruction reads (use) and writes whole (def); exits add
 * what the code they leave to may read */
static void cr_use_def(const ppc_insn *i, uint8_t *use, uint8_t *def) {
    uint8_t u = 0, d = 0;
    switch (i->op) {
    case OP_cmp: case OP_cmpi: case OP_cmpl: case OP_cmpli: case OP_fcmpu: case OP_fcmpo:
    case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1:
    case OP_mcrxr: case OP_mcrfs:
        d = (uint8_t)(1u << i->crfd); break;
    case OP_mcrf: u = (uint8_t)(1u << i->crfs); d = (uint8_t)(1u << i->crfd); break;
    case OP_crand: case OP_cror: case OP_crxor: case OP_crnand: case OP_crnor: case OP_creqv: case OP_crandc: case OP_crorc:
        u = (uint8_t)(1u << (i->ba >> 2) | 1u << (i->bb >> 2) | 1u << (i->bt >> 2)); break;
    case OP_mfcr: u = 0xFF; break;
    case OP_mtcrf: for (int f = 0; f < 8; f++) if (i->crm & (0x80 >> f)) d |= (uint8_t)(1u << f); break;
    case OP_bc: case OP_bclr: case OP_bcctr:
        if (!(i->bo & 0x10) && !(i->op == OP_bc && i->lk && i->target == i->addr + 4)) u = (uint8_t)(1u << (i->bi >> 2));
        break;
    case OP_rfi: case OP_sc: case OP_tw: case OP_twi: case OP_illegal: u = 0xFF; break;
    default: break;
    }
    if (i->rc && i->op != OP_stwcx) d |= is_fp_name(i->op) ? 2 : 1;
    else if (i->op == OP_stwcx) d |= 1;
    *use = u; *def = d;
}
static void cr_analyze(T *t) {
    int n = t->n;
    size_t nn = n > 0 ? (size_t)n : 1;
    uint8_t *use = calloc(nn, 1), *def = calloc(nn, 1), *in = calloc(nn, 1);
    uint8_t *exitu = calloc(nn, 1);
    t->crout = calloc(nn, 1); t->fuse = calloc(nn, 1);
    for (int k = 0; k < n; k++) {
        const ppc_insn *i = &t->ins[k];
        cr_use_def(i, &use[k], &def[k]);
        /* a branch right after a compare tests the flags (cr_cond) */
        int f, kind;
        if (k > 0 && !t->x->no_flag_fusion && !t->is_target[k] && t->ins[k - 1].addr + 4 == i->addr &&
            flag_setter(&t->ins[k - 1], &f, &kind) && (i->op == OP_bc || i->op == OP_bclr || i->op == OP_bcctr) &&
            !(i->bo & 0x10) && (i->op == OP_bcctr || (i->bo & 4)) && (i->bi >> 2) == f && ((i->bi & 3) != 3 || kind == 2) &&
            !(i->op == OP_bc && i->lk && i->target == i->addr + 4)) {
            t->fuse[k] = 1;
            use[k] &= (uint8_t)~(1u << f);
        }
        /* what leaving the function at k may read */
        uint8_t e = 0;
        int calls = i->lk && !((i->op == OP_b || i->op == OP_bc) && i->target == i->addr + 4);
        if (calls) e |= CR_NONVOL;
        if ((i->op == OP_b || i->op == OP_bc) && !i->lk && insn_index(t, i->target) < 0) e = 0xFF;
        if (i->op == OP_bclr && !i->lk) e |= CR_NONVOL;
        if (i->op == OP_bcctr && !i->lk) e = 0xFF;             /* jump table default: gk_call, then return */
        if (falls_through(i) && (k + 1 == n || t->ins[k + 1].addr != i->addr + 4)) e = 0xFF;
        exitu[k] = e;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = n - 1; k >= 0; k--) {
            const ppc_insn *i = &t->ins[k];
            uint8_t out = exitu[k];
            if (falls_through(i) && k + 1 < n && t->ins[k + 1].addr == i->addr + 4) out |= in[k + 1];
            if ((i->op == OP_b || i->op == OP_bc) && !i->lk) {
                int tk = insn_index(t, i->target);
                if (tk >= 0) out |= in[tk];
            }
            if (i->op == OP_bcctr && !i->lk && t->x->jumptable) {
                const uint32_t *tg = NULL;
                int nt = t->x->jumptable(t->x->user, i->addr, &tg);
                for (int j = 0; j < nt; j++) { int tk = insn_index(t, tg[j]); if (tk >= 0) out |= in[tk]; }
            }
            uint8_t nin = (uint8_t)(use[k] | (out & ~def[k]));
            t->crout[k] = out;
            if (nin != in[k]) { in[k] = nin; changed = 1; }
        }
    }
    free(use); free(def); free(in); free(exitu);
}

/* --------------------------------- registers whose entry value is used
 *
 * The prologue loads a cached register only if some path from the entry may
 * read its value before writing it: an instruction's read, a call that stores
 * it for the callee (its UC), or anything that stores every written register
 * (exits, interrupt checks, helpers, unknown calls). */
static void entry_liveness(T *t, uint32_t *live_g, uint64_t *live_l) {
    int n = t->n;
    size_t nn = n > 0 ? (size_t)n : 1;
    uint32_t *ug = calloc(nn, 4), *dg = calloc(nn, 4), *ing = calloc(nn, 4);
    uint64_t *ul = calloc(nn, 8), *dl = calloc(nn, 8), *inl = calloc(nn, 8);
    for (int k = 0; k < n; k++) {
        const ppc_insn *i = &t->ins[k];
        uint32_t rg, wg; uint64_t rl, wl;
        xl_insn_gprs(i, &rg, &wg);
        xl_insn_lanes(i, &rl, &wl);
        ug[k] = rg; ul[k] = rl; dg[k] = wg; dl[k] = wl;
        int all = 0;
        int is_b = i->op == OP_b || i->op == OP_bc;
        if (is_b && i->lk && !(i->target == i->addr + 4 && (i->op == OP_b || ppc_bo_always(i->bo)))) {
            int kind; xl_callsum cs;
            resolve(t, i->target, &kind);
            if (kind != XR_UNKNOWN && kind != XR_SAVEPOINT && t->x->callsum && t->x->callsum(t->x->user, i->target, &cs)) {
                ug[k] |= cs.uc_g; ul[k] |= cs.uc_l;
                dg[k] = 0; dl[k] = 0;            /* (a reload may happen only on the taken path: no kill) */
            } else all = 1;
        } else if (is_b && !i->lk) {
            int tk = insn_index(t, i->target);
            if (tk < 0 || tk <= k) all = 1;    /* out of the function, or a back-edge (interrupt check) */
        } else if (!mir_safe(i)) all = 1;      /* returns, helpers, indirect calls ... */
        if (falls_through(i) && (k + 1 == n || t->ins[k + 1].addr != i->addr + 4)) all = 1;   /* jumps on */
        if (all) { ug[k] = ~0u; ul[k] = ~0ull; dg[k] = 0; dl[k] = 0; }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = n - 1; k >= 0; k--) {
            const ppc_insn *i = &t->ins[k];
            uint32_t og = 0; uint64_t ol = 0;
            if (falls_through(i) && k + 1 < n && t->ins[k + 1].addr == i->addr + 4) { og |= ing[k + 1]; ol |= inl[k + 1]; }
            if ((i->op == OP_b || i->op == OP_bc) && !i->lk) {
                int tk = insn_index(t, i->target);
                if (tk >= 0) { og |= ing[tk]; ol |= inl[tk]; }
            }
            if (i->op == OP_bcctr && !i->lk && t->x->jumptable) {
                const uint32_t *tg = NULL;
                int nt = t->x->jumptable(t->x->user, i->addr, &tg);
                for (int j = 0; j < nt; j++) { int tk = insn_index(t, tg[j]); if (tk >= 0) { og |= ing[tk]; ol |= inl[tk]; } }
            }
            uint32_t ng = ug[k] | (og & ~dg[k]);
            uint64_t nl = ul[k] | (ol & ~dl[k]);
            if (ng != ing[k] || nl != inl[k]) { ing[k] = ng; inl[k] = nl; changed = 1; }
        }
    }
    *live_g = n ? ing[0] : ~0u; *live_l = n ? inl[0] : ~0ull;
    free(ug); free(dg); free(ing); free(ul); free(dl); free(inl);
}

void xl_patch(xl_ctx *x, uint32_t *code, uint32_t base, uint32_t (*host_of)(void *user, uint32_t target), void *user) {
    for (size_t k = 0; k < x->nrelocs; k++) {
        uint32_t at = x->relocs[k].at, to = host_of(user, x->relocs[k].target);
        uint32_t site = base + 4 * at;
        int32_t off = (int32_t)(to - (site + 8)) >> 2;
        code[at] = (code[at] & 0xFF000000u) | ((uint32_t)off & 0xFFFFFF);
    }
}

long xl_translate(xl_ctx *x, const xl_func *f) {
    T t; memset(&t, 0, sizeof t);
    t.x = x; t.f = f;
    size_t relocs0 = x->nrelocs;
    t.n = f->addrs ? f->naddrs : (int)((f->end - f->start) >> 2);
    t.ins = calloc((size_t)t.n, sizeof *t.ins);
    t.label = malloc((size_t)t.n * sizeof *t.label);
    x->error = NULL;
    size_t entry = x->n;

    int64_t cnt[32] = {0}, fcnt[64] = {0};
    uint32_t *g_use = malloc((size_t)t.n * 8);           /* GPRs each instruction reads, writes */
    uint64_t *l_use = malloc((size_t)t.n * 16);          /* FPR lanes (deferred ps1 writes left out) */
    for (int k = 0; k < t.n; k++) {
        uint32_t at = f->addrs ? f->addrs[k] : f->start + 4u * (uint32_t)k;
        const uint8_t *p = x->guest_ptr(at);
        uint32_t w = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        ppc_decode(w, at, &t.ins[k]);
        uint32_t rd, wr;
        xl_insn_gprs(&t.ins[k], &rd, &wr);
        t.written |= wr;
        g_use[2 * k] = rd | wr; g_use[2 * k + 1] = 0;
        uint64_t frd, fwr;
        xl_insn_lanes(&t.ins[k], &frd, &fwr);
        t.fwritten |= fwr;
        uint64_t fcw = fwr;
        if (!x->no_mirror && mirror_op(t.ins[k].op)) fcw &= ~(2ull << (2 * t.ins[k].d));   /* ps1 deferred */
        l_use[2 * k] = frd | fcw; l_use[2 * k + 1] = 0;
        t.label[k] = -1;
    }
    {                                       /* branch targets start basic blocks */
        t.is_target = calloc((size_t)t.n + 1, 1);
        for (int k = 0; k < t.n; k++) {
            const ppc_insn *i = &t.ins[k];
            if ((i->op == OP_b || i->op == OP_bc) && !i->lk) { int tk = insn_index(&t, i->target); if (tk >= 0) t.is_target[tk] = 1; }
            if (i->op == OP_bcctr && !i->lk && x->jumptable) {
                const uint32_t *tg = NULL;
                int nt = x->jumptable(x->user, i->addr, &tg);
                for (int j = 0; j < nt; j++) { int tk = insn_index(&t, tg[j]); if (tk >= 0) t.is_target[tk] = 1; }
            }
        }
    }
    if (!x->no_cr_elim) cr_analyze(&t);
    {   /* how often each register is used, weighted by loop nesting: every
         * backward branch inside the function adds a level to the
         * instructions it spans, and a level counts 8 times more, so the
         * registers of inner loops win the cache registers */
        uint8_t *depth = calloc((size_t)t.n, 1);
        if (!x->flat_weights)
            for (int k = 0; k < t.n; k++) {
                const ppc_insn *i = &t.ins[k];
                if ((i->op != OP_b && i->op != OP_bc) || i->lk) continue;
                int tk = insn_index(&t, i->target);
                if (tk >= 0 && tk <= k) for (int j = tk; j <= k; j++) if (depth[j] < 4) depth[j]++;
            }
        for (int k = 0; k < t.n; k++) {
            int64_t wt = (int64_t)1 << (3 * depth[k]);
            for (int h = 0; h < 2; h++) {
                for (uint32_t m = g_use[2 * k + h]; m; m &= m - 1) cnt[__builtin_ctz(m)] += wt;
                for (uint64_t m = l_use[2 * k + h]; m; m &= m - 1) fcnt[__builtin_ctzll(m)] += wt;
            }
        }
        free(depth);
    }
    free(g_use); free(l_use);
    /* cache the most used GPRs (r1 often, r3-r12 in leaf code) */
    memset(t.host, -1, sizeof t.host);
    for (int h = 0; h < CACHE_N; h++) {
        int best = -1;
        for (int g = 0; g < 32; g++) if (t.host[g] < 0 && cnt[g] > 1 && (best < 0 || cnt[g] > cnt[best])) best = g;
        if (best < 0) break;
        t.host[best] = (int8_t)(CACHE_FIRST + h);
    }
    /* cache the most used FPR lanes in d8-d15 (kept across calls), and in a
     * function without direct calls also in d16-d31 */
    int direct_calls = 0;
    for (int k = 0; k < t.n; k++) {
        const ppc_insn *i = &t.ins[k];
        if ((i->op == OP_b || i->op == OP_bc) && i->lk && !(i->target == i->addr + 4 && (i->op == OP_b || ppc_bo_always(i->bo))))
            direct_calls++;
    }
    memset(t.fh, -1, sizeof t.fh);
    if (!x->no_fpr_cache) for (int h = 0; h < (direct_calls ? 8 : 24); h++) {
        int best = -1;
        for (int l = 0; l < 64; l++) if (t.fh[l >> 1][l & 1] < 0 && fcnt[l] > 1 && (best < 0 || fcnt[l] > fcnt[best])) best = l;
        if (best < 0) break;
        t.fh[best >> 1][best & 1] = (int8_t)(8 + h);
        if (h < 8) t.nlo = h + 1; else t.nhi = h - 7;
    }
    t.scratch = 8 * t.nlo;

    /* C entry: r11 = CPU, r10 = guest RAM, then the fast entry below */
    emit(&t, a32_push((1u << R4) | (1u << R10) | (1u << R11) | (1u << LR)));
    emit(&t, a32_dp_r(C_AL, DP_MOV, 0, RC, 0, R0, SH_LSL, 0));
    emit(&t, a32_movw(C_AL, RMEM, x->env->gk_mem_ptr & 0xFFFF));
    emit(&t, a32_movt(C_AL, RMEM, x->env->gk_mem_ptr >> 16));
    emit(&t, a32_ldst_i(C_AL, 1, 0, RMEM, RMEM, 0));
    emit(&t, a32_bl(C_AL, 0));
    emit(&t, a32_pop((1u << R4) | (1u << R10) | (1u << R11) | (1u << PC)));
    /* fast entry: push the cache registers used, r3 (its slot is the scratch
     * word) and lr, and one more of r4-r9 if needed for 8-byte alignment;
     * vpush the d8-d15 used */
    uint16_t m = (uint16_t)((1u << R3) | (1u << LR));
    for (int g = 0; g < 32; g++) if (t.host[g] >= 0) m |= (uint16_t)(1u << t.host[g]);
    if (__builtin_popcount(m) & 1)
        for (int r = R4; r <= R9; r++) if (!(m >> r & 1)) { m |= (uint16_t)(1u << r); break; }
    if (x->old_frame) m = 0x4FF8;
    t.pushed = m;
    emit(&t, a32_push(m));
    if (t.nlo) emit(&t, a32_vpush(8, t.nlo));
    if (x->old_frame) {
        emit(&t, a32_dp_r(C_AL, DP_MOV, 0, RC, 0, R0, SH_LSL, 0));
        mov32(&t, RMEM, x->env->gk_mem_ptr);
        emit(&t, a32_ldst_i(C_AL, 1, 0, RMEM, RMEM, 0));
    }
    prof_mark(&t);
    uint32_t live_g = ~0u; uint64_t live_l = ~0ull;
    if (!x->no_entry_live && !x->old_frame) entry_liveness(&t, &live_g, &live_l);
    for (int g = 0; g < 32; g++) if (t.host[g] >= 0 && (live_g >> g & 1)) ldr_c(&t, t.host[g], OFF_R(g));
    for (int n = 0; n < 32; n++) for (int q = 0; q < 2; q++)
        if (t.fh[n][q] >= 0 && (live_l >> (2 * n + q) & 1)) vld(&t, t.fh[n][q], foff(n, q));

    for (int k = 0; k < t.n && !t.fail; k++) {
        t.cur = k;
        size_t res0 = x->n;                   /* (deferred ps1 writes: counted with the instruction) */
        if (t.mir) {                          /* deferred ps1 writes: see mir_ops() */
            if (t.is_target[k] || (k > 0 && t.ins[k - 1].addr + 4 != t.ins[k].addr) || !mir_safe(&t.ins[k])) mir_resolve_all(&t);
            else {
                uint64_t lr, lw;
                xl_insn_lanes(&t.ins[k], &lr, &lw);
                for (uint32_t pend = t.mir; pend; pend &= pend - 1) {
                    int n = __builtin_ctz(pend);
                    if ((lr >> (2 * n + 1) & 1) || ((lw >> (2 * n) & 1) && !(lw >> (2 * n + 1) & 1))) mir_resolve(&t, n);
                    else if (lw >> (2 * n + 1) & 1) t.mir &= ~(1u << n);   /* both lanes rewritten */
                }
            }
        }
        size_t res1 = x->n;
        t.label[k] = (long)x->n;
        if (x->on_insn) x->on_insn(x->user, t.ins[k].addr, res0);
        if (k == 0 || t.is_target[k] || (k > 0 && t.ins[k - 1].addr + 4 != t.ins[k].addr)) t.fl_ok = 0;
        if (x->prof_base && (k == 0 || t.is_target[k] || is_branch_op(t.ins[k - 1].op))) {
            /* a new basic block: count its runs (r3 and r12 are free between instructions) */
            uint32_t ctr = x->prof_base + 4u * x->nblocks++;
            emit(&t, a32_movw(C_AL, R12, ctr & 0xFFFF));
            emit(&t, a32_movt(C_AL, R12, ctr >> 16));
            emit(&t, a32_ldst_i(C_AL, 1, 0, R3, R12, 0));
            emit(&t, a32_dp_i(C_AL, DP_ADD, 0, R3, R3, 1));
            emit(&t, a32_ldst_i(C_AL, 0, 0, R3, R12, 0));
        }
        size_t at0 = x->n;
        insn(&t, k);
        if (x->prof_base && !t.fail) {
            if (x->nprof == x->capprof) {
                x->capprof = x->capprof ? x->capprof * 2 : 65536;
                x->prof = realloc(x->prof, x->capprof * sizeof *x->prof);
            }
            x->prof[x->nprof++] = (struct xl_prof_ins){ t.ins[k].addr, f->start, x->nblocks - 1, (uint16_t)t.ins[k].op,
                                                        (uint16_t)(x->n - at0 + (res1 - res0)) };
        }
        /* falling through to an address that is not the function's continues
         * in the function there: f_next(c); return; (gk_jump if none) */
        uint32_t nxt = t.ins[k].addr + 4;
        if (!t.fail && falls_through(&t.ins[k]) && (k + 1 == t.n || t.ins[k + 1].addr != nxt)) jump_guest(&t, nxt);
    }
    mir_resolve_all(&t);
    long epi = (long)x->n;
    /* every written cached register: a caller that does not cache one reads
     * it from the struct, which may hold a value spilled along the way */
    spill_all(&t);
    if (t.nlo) emit(&t, a32_vpop(8, t.nlo));
    emit(&t, a32_pop((uint16_t)((t.pushed & ~(1u << LR)) | (1u << PC))));
    for (int j = 0; j < t.ncs && !t.fail; j++) {         /* the out-of-line code */
        struct cold_stub *c = &t.cs[j];
        if (c->inl) { x->code[c->br] = a32_b(C_AL, (int32_t)((long)c->back - (long)c->br - 2)); continue; }
        x->code[c->br] = a32_b(c->cond, (int32_t)(x->n - c->br - 2));
        for (size_t q = 0; q < c->len; q++) emit(&t, t.cbuf[c->off + q]);
        emit(&t, a32_b(C_AL, (int32_t)((long)c->back - (long)x->n - 2)));
        x->cold_words += c->len + 1;
    }

    if (!t.fail) {
        for (int j = 0; j < t.nfx; j++) {
            if (t.fx[j].kind == 2) { x->code[t.fx[j].at] = (uint32_t)((t.label[t.fx[j].insn] - (long)t.fx[j].base) * 4); continue; }
            long to = t.fx[j].kind ? epi : t.label[t.fx[j].insn];
            uint32_t w = x->code[t.fx[j].at];
            x->code[t.fx[j].at] = (w & 0xFF000000u) | ((uint32_t)(to - (long)t.fx[j].at - 2) & 0xFFFFFF);
        }
    }
    if (t.fail && x->prof_base) while (x->nprof && x->prof[x->nprof - 1].func == f->start) x->nprof--;
    free(t.ins); free(t.label); free(t.fx); free(t.is_target); free(t.cs); free(t.cbuf); free(t.crout); free(t.fuse);
    if (t.fail) { x->n = entry; x->nrelocs = relocs0; return -1; }
    return (long)entry;
}
