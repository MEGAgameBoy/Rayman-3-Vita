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

typedef struct { size_t at; int insn; int kind; } fixup;   /* kind 0: to insn label, 1: to epilogue */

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
} T;

/* ------------------------------------------------------------ emission */

static void emit(T *t, uint32_t w) {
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
static void call_abs(T *t, uint32_t fn) { mov32(t, R12, fn); emit(t, a32_blx_r(C_AL, R12)); }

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
static void cr_from_flags(T *t, int f, int sign) {
    emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 2));
    emit(t, a32_dp_i(sign ? C_LT : C_CC, DP_MOV, 0, R3, 0, 8));
    emit(t, a32_dp_i(sign ? C_GT : C_HI, DP_MOV, 0, R3, 0, 4));
    strb_c(t, R3, OFF_CR(f));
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
    emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xC0000000u)));
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R2, a32_imm(0x01800000u)));
}
static void ram_load(T *t, int size, int sign) {
    if (size == 4) { emit(t, a32_ldst_r(C_AL, 1, 0, R0, RMEM, R2)); emit(t, a32_rev(C_AL, R0, R0)); }
    else if (size == 2) {
        emit(t, a32_ldsth_r(C_AL, 1, 0xB, R0, RMEM, R2));
        emit(t, a32_rev16(C_AL, R0, R0));
        emit(t, sign ? a32_sxth(C_AL, R0, R0) : a32_uxth(C_AL, R0, R0));
    } else emit(t, a32_ldst_r(C_AL, 1, 1, R0, RMEM, R2));
}
/* load size bytes from ea (R0) into R0, zero- or sign-extended (GMR / SMR) */
static void load(T *t, int size, int sign, int unchk) {
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xFE000000u)));   /* GK_HOSTS: & 0x01FFFFFF */
        ram_load(t, size, sign);
        return;
    }
    const xl_env *e = t->x->env;
    fast_test(t);
    size_t to_fast = t->x->n; emit(t, 0);
    call_abs(t, size == 4 ? e->fn_slow_r32 : size == 2 ? e->fn_slow_r16 : e->fn_slow_r8);
    if (sign) emit(t, a32_sxth(C_AL, R0, R0));
    size_t to_end = t->x->n; emit(t, 0);
    t->x->code[to_fast] = a32_b(C_CC, (int32_t)(t->x->n - to_fast - 2));
    ram_load(t, size, sign);
    t->x->code[to_end] = a32_b(C_AL, (int32_t)(t->x->n - to_end - 2));
}
/* store the low size bytes of R1 to ea (R0) (GMW / SMW) */
static void store(T *t, int size, int unchk) {
    size_t to_end = (size_t)-1;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xFE000000u)));
    } else {
        const xl_env *e = t->x->env;
        fast_test(t);
        size_t to_fast = t->x->n; emit(t, 0);
        call_abs(t, size == 4 ? e->fn_slow_w32 : size == 2 ? e->fn_slow_w16 : e->fn_slow_w8);
        to_end = t->x->n; emit(t, 0);
        t->x->code[to_fast] = a32_b(C_CC, (int32_t)(t->x->n - to_fast - 2));
    }
    if (size == 4) { emit(t, a32_rev(C_AL, R3, R1)); emit(t, a32_ldst_r(C_AL, 0, 0, R3, RMEM, R2)); }
    else if (size == 2) { emit(t, a32_rev16(C_AL, R3, R1)); emit(t, a32_ldsth_r(C_AL, 0, 0xB, R3, RMEM, R2)); }
    else emit(t, a32_ldst_r(C_AL, 0, 1, R1, RMEM, R2));
    if (to_end != (size_t)-1) t->x->code[to_end] = a32_b(C_AL, (int32_t)(t->x->n - to_end - 2));
}
static void to_r1(T *t, int reg) { if (reg != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, reg, SH_LSL, 0)); }

/* ------------------------------------------------------------- branches */

static void add_fixup(T *t, int insn, int kind) {
    if (t->nfx == t->capfx) { t->capfx = t->capfx ? t->capfx * 2 : 64; t->fx = realloc(t->fx, (size_t)t->capfx * sizeof *t->fx); }
    t->fx[t->nfx++] = (fixup){ t->x->n, insn, kind };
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
static void spill_all(T *t) { for (int g = 0; g < 32; g++) if (t->host[g] >= 0 && (t->written >> g & 1)) str_c(t, t->host[g], OFF_R(g)); }
static void reload_all(T *t) { for (int g = 0; g < 32; g++) if (t->host[g] >= 0) ldr_c(t, t->host[g], OFF_R(g)); }
/* after a call to a known function: the volatile registers and the callee's clobbers */
#define NONVOL_GPR (0xFFFFC000u | (1u << 2) | (1u << 13))
static void reload_after(T *t, uint32_t target) {
    uint32_t keep = NONVOL_GPR;
    if (t->x->clobbers) keep &= ~t->x->clobbers(t->x->user, target);
    else keep = 0;
    for (int g = 0; g < 32; g++) if (t->host[g] >= 0 && !(keep >> g & 1)) ldr_c(t, t->host[g], OFF_R(g));
}
static void idle_call(T *t) {
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_abs(t, t->x->env->fn_idle);
    reload_all(t);
}
static void irq_check(T *t) {
    mov32(t, R3, t->x->env->irq_flag_ptr);
    emit(t, a32_ldst_i(C_AL, 1, 0, R3, R3, 0));
    emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R3, 0));
    size_t br = t->x->n; emit(t, 0);
    /* gk_irq(c) with the guest registers in memory */
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_abs(t, t->x->env->fn_irq);
    reload_all(t);
    t->x->code[br] = a32_b(C_EQ, (int32_t)(t->x->n - br - 2));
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
    call_abs(t, t->x->env->helper[h]);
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
    strb_c(t, R3, OFF_CR(f));
    ldr_c(t, R2, OFF_FPSCR);
    emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R2, a32_imm(0xF000u)));
    emit(t, a32_dp_r(C_AL, DP_ORR, 0, R2, R2, R3, SH_LSL, 12));
    str_c(t, R2, OFF_FPSCR);
}
/* store the double in d to ps0 and ps1 of FPR n */
static void st_both(T *t, int d, int n) { vst(t, d, OFF_F0(n)); vst(t, d, OFF_F1(n)); }
static void st_one(T *t, int n) {   /* ps1 = 1.0 */
    mov32(t, R3, 0); str_c(t, R3, OFF_F1(n));
    mov32(t, R3, 0x3FF00000u); str_c(t, R3, OFF_F1(n) + 4);
}

/* 64-bit guest load from ea (R0): R0 = low word, R1 = high word of the value (GMR64 / SMR64) */
static void load64(T *t, int unchk) {
    size_t to_end = (size_t)-1;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R2, R0, a32_imm(0xFE000000u)));
    } else {
        fast_test(t);
        size_t to_fast = t->x->n; emit(t, 0);
        call_abs(t, t->x->env->helper[XH_read64]);
        to_end = t->x->n; emit(t, 0);
        t->x->code[to_fast] = a32_b(C_CC, (int32_t)(t->x->n - to_fast - 2));
    }
    emit(t, a32_dp_r(C_AL, DP_ADD, 0, R2, R2, RMEM, SH_LSL, 0));
    emit(t, a32_ldst_i(C_AL, 1, 0, R1, R2, 0));
    emit(t, a32_ldst_i(C_AL, 1, 0, R0, R2, 4));
    emit(t, a32_rev(C_AL, R1, R1));
    emit(t, a32_rev(C_AL, R0, R0));
    if (to_end != (size_t)-1) t->x->code[to_end] = a32_b(C_AL, (int32_t)(t->x->n - to_end - 2));
}
/* 64-bit guest store of R2 (low) / R3 (high) to ea (R0) (GMW64 / SMW64) */
static void store64(T *t, int unchk) {
    size_t to_end = (size_t)-1;
    if (unchk) {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R12, R0, a32_imm(0xFE000000u)));
    } else {
        emit(t, a32_dp_i(C_AL, DP_BIC, 0, R12, R0, a32_imm(0xC0000000u)));
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R12, a32_imm(0x01800000u)));
        size_t to_fast = t->x->n; emit(t, 0);
        call_abs(t, t->x->env->helper[XH_write64]);
        to_end = t->x->n; emit(t, 0);
        t->x->code[to_fast] = a32_b(C_CC, (int32_t)(t->x->n - to_fast - 2));
    }
    emit(t, a32_dp_r(C_AL, DP_ADD, 0, R12, R12, RMEM, SH_LSL, 0));
    emit(t, a32_rev(C_AL, R1, R3)); emit(t, a32_ldst_i(C_AL, 0, 0, R1, R12, 0));
    emit(t, a32_rev(C_AL, R1, R2)); emit(t, a32_ldst_i(C_AL, 0, 0, R1, R12, 4));
    if (to_end != (size_t)-1) t->x->code[to_end] = a32_b(C_AL, (int32_t)(t->x->n - to_end - 2));
}
/* the scratch word at [sp] (the r3 slot of the prologue's push) */
static void save_ea(T *t) { emit(t, a32_ldst_i(C_AL, 0, 0, R0, SP, 0)); }
static void load_ea(T *t, int rd) { emit(t, a32_ldst_i(C_AL, 1, 0, rd, SP, 0)); }

/* ---------------------------------------------------------------- calls */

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
    else if (kind == XR_ABS) call_abs(t, host);
    else { mov32(t, R1, target); call_abs(t, t->x->env->fn_call); }
}
/* call guest function `target` with the registers in the struct; LR set by the caller */
static void call_guest(T *t, uint32_t target) {
    int kind;
    uint32_t host = resolve(t, target, &kind);
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    if (kind == XR_SAVEPOINT) {
        /* if (setjmp(*gk_savepoint(c, c->r[3])) == 0) f(c); the context may be
         * resumed later through longjmp, with everything reloaded from the struct */
        ldr_c(t, R1, OFF_R(3));
        call_abs(t, t->x->env->helper[XH_savepoint]);
        call_abs(t, t->x->env->helper[XH_setjmp]);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R0, 0));
        size_t skip = t->x->n; emit(t, 0);
        emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
        emit_call(t, target, host ? XR_ABS : XR_DEFER, host);
        t->x->code[skip] = a32_b(C_NE, (int32_t)(t->x->n - skip - 2));
        reload_all(t);
        return;
    }
    emit_call(t, target, kind, host);
    if (kind == XR_UNKNOWN) reload_all(t);
    else reload_after(t, target);
}
/* transfer to guest function `target` for good (generated C: f(c); return;) */
static void jump_guest(T *t, uint32_t target) {
    int kind;
    uint32_t host = resolve(t, target, &kind);
    if (kind == XR_SAVEPOINT) { refuse(t, "jump to a savepoint", target); return; }
    spill_all(t);
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    if (kind == XR_DEFER) {
        emit(t, a32_pop(0x4FF8));                 /* tail call: the callee returns to our caller */
        add_reloc(t, target);
        emit(t, a32_b(C_AL, 0));
        return;
    }
    if (kind == XR_ABS) mov32(t, R12, host);
    else { mov32(t, R1, target); mov32(t, R12, t->x->env->fn_jump); }
    emit(t, a32_pop(0x4FF8));
    emit(t, a32_bx(C_AL, R12));
}
/* gk_call(c, reg) with the target in a host register (r0-r3 are free here) */
static void call_indirect(T *t, int treg) {
    spill_all(t);
    if (treg != R1) emit(t, a32_dp_r(C_AL, DP_MOV, 0, R1, 0, treg, SH_LSL, 0));
    emit(t, a32_dp_r(C_AL, DP_MOV, 0, R0, 0, RC, SH_LSL, 0));
    call_abs(t, t->x->env->fn_call);
    reload_all(t);
}
static void set_lr(T *t, uint32_t v) { mov32(t, R3, v); str_c(t, R3, OFF_LR); }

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
        int a = rd_g(t, i->a, R0), b = rd_g(t, i->b, R1);
        int s = op == OP_addc || op == OP_subfc;
        if (op == OP_add || op == OP_addc) emit(t, a32_dp_r(C_AL, DP_ADD, s, R2, a, b, SH_LSL, 0));
        else emit(t, a32_dp_r(C_AL, DP_SUB, s, R2, b, a, SH_LSL, 0));        /* b - a */
        if (s) { emit(t, a32_dp_i(C_AL, DP_MOV, 0, R3, 0, 0)); emit(t, a32_dp_i(C_CS, DP_MOV, 0, R3, 0, 1)); str_c(t, R3, OFF_CA); }
        commit_g(t, i->d, R2);
        if (i->rc) cr0_of(t, R2);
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
        if (x) ea_x(t, i); else ea_d(t, i);
        if (upd) commit_g(t, i->a, R0);          /* rA = ea first: calls on the slow path keep nothing in r0-r3 */
        load(t, size, sign, x ? t->f->unchecked : unchk_d(t, i));
        commit_g(t, i->d, R0);
        break;
    }
    case OP_stw: case OP_stwu: case OP_sth: case OP_sthu: case OP_stb: case OP_stbu:
    case OP_stwx: case OP_stwux: case OP_sthx: case OP_sthux: case OP_stbx: case OP_stbux: {
        int x = op >= OP_cmp;
        int upd = op == OP_stwu || op == OP_sthu || op == OP_stbu || op == OP_stwux || op == OP_sthux || op == OP_stbux;
        int size = (op == OP_stw || op == OP_stwu || op == OP_stwx || op == OP_stwux) ? 4 :
                   (op == OP_stb || op == OP_stbu || op == OP_stbx || op == OP_stbux) ? 1 : 2;
        if (upd && i->a == 0) { refuse(t, "invalid update form", i->addr); return; }
        if (x) ea_x(t, i); else ea_d(t, i);
        to_r1(t, rd_g(t, i->d, R1));             /* the old value (stwu r1,-n(r1) stores the old r1) */
        if (upd) commit_g(t, i->a, R0);
        store(t, size, x ? t->f->unchecked : unchk_d(t, i));
        break;
    }
    case OP_lmw: case OP_stmw: {
        /* ea computed once (the base may be among the registers loaded), kept
         * in the scratch slot: a checked access's slow path clobbers r0-r3 */
        ea_d(t, i);
        save_ea(t);
        for (int r = i->d; r < 32; r++) {
            load_ea(t, R0);
            if (r != i->d) dp_imm(t, DP_ADD, 0, R0, R0, (uint32_t)(4 * (r - i->d)));
            if (op == OP_lmw) { load(t, 4, 0, unchk_d(t, i)); commit_g(t, r, R0); }
            else { to_r1(t, rd_g(t, r, R1)); store(t, 4, unchk_d(t, i)); }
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
        if (i->lk) { set_lr(t, i->addr + 4); call_guest(t, i->target); break; }
        int tk = insn_index(t, i->target);
        if (tk < 0) { jump_guest(t, i->target); break; }
        if (tk <= k) { if (is_poll_loop(t, k, tk)) idle_call(t); else irq_check(t); }
        add_fixup(t, tk, 0); emit(t, a32_b(C_AL, 0));
        break;
    }
    case OP_bc: {
        if (i->lk && i->target == i->addr + 4 && ppc_bo_always(i->bo)) { set_lr(t, i->addr + 4); break; }
        size_t skip;
        int cond = bc_cond(t, i->bo, i->bi, &skip);
        int tk = insn_index(t, i->target);
        if (i->lk || tk < 0) {
            size_t at = cond_begin(t, cond);
            if (i->lk) { set_lr(t, i->addr + 4); call_guest(t, i->target); }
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
            emit(t, a32_pop(0x4FF8));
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
            str_c(t, R0, OFF_F0(i->d)); str_c(t, R1, OFF_F0(i->d) + 4);
        } else {
            load(t, 4, 0, unchk);
            emit(t, a32_vmov_s_r(C_AL, 0, R0));
            emit(t, a32_vcvt_d_s(C_AL, 0, 0));
            st_both(t, 0, i->d);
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
            ldr_c(t, R2, OFF_F0(i->d)); ldr_c(t, R3, OFF_F0(i->d) + 4);
            store64(t, unchk);
        } else {
            vld(t, 0, OFF_F0(i->d));
            emit(t, a32_vcvt_s_d(C_AL, 0, 0));
            emit(t, a32_vmov_r_s(C_AL, R1, 0));
            store(t, 4, unchk);
        }
        break;
    }
    case OP_stfiwx:
        ea_x(t, i);
        ldr_c(t, R1, OFF_F0(i->d));
        store(t, 4, t->f->unchecked);
        break;
    /* ---- FP arithmetic (GK_FAST_FP: plain VFP double operations) */
    case OP_fadd: case OP_fsub: case OP_fmul: case OP_fdiv: case OP_fadds: case OP_fsubs: case OP_fmuls: case OP_fdivs: {
        int single = op == OP_fadds || op == OP_fsubs || op == OP_fmuls || op == OP_fdivs;
        int second = (op == OP_fmul || op == OP_fmuls) ? i->c : i->b;
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F0(second));
        switch (op) {
        case OP_fadd: case OP_fadds: emit(t, a32_vadd(C_AL, 0, 1, 2)); break;
        case OP_fsub: case OP_fsubs: emit(t, a32_vsub(C_AL, 0, 1, 2)); break;
        case OP_fmul: case OP_fmuls: emit(t, a32_vmul(C_AL, 0, 1, 2)); break;
        default: emit(t, a32_vdiv(C_AL, 0, 1, 2)); break;
        }
        if (single) { round_s(t, 0); st_both(t, 0, i->d); } else vst(t, 0, OFF_F0(i->d));
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fsqrt: case OP_fsqrts:
        vld(t, 1, OFF_F0(i->b));
        emit(t, a32_vsqrt(C_AL, 0, 1));
        if (op == OP_fsqrts) { round_s(t, 0); st_both(t, 0, i->d); } else vst(t, 0, OFF_F0(i->d));
        if (i->rc) cr1_fp(t);
        break;
    case OP_fres: case OP_frsqrte:
        vld(t, 0, OFF_F0(i->b));
        call_abs(t, t->x->env->helper[op == OP_fres ? XH_fres : XH_frsqrte]);
        if (op == OP_fres) { round_s(t, 0); st_both(t, 0, i->d); } else vst(t, 0, OFF_F0(i->d));
        if (i->rc) cr1_fp(t);
        break;
    case OP_fmadd: case OP_fmsub: case OP_fnmadd: case OP_fnmsub:
    case OP_fmadds: case OP_fmsubs: case OP_fnmadds: case OP_fnmsubs: {
        int single = op == OP_fmadds || op == OP_fmsubs || op == OP_fnmadds || op == OP_fnmsubs;
        int sub = op == OP_fmsub || op == OP_fnmsub || op == OP_fmsubs || op == OP_fnmsubs;
        int neg = op == OP_fnmadd || op == OP_fnmsub || op == OP_fnmadds || op == OP_fnmsubs;
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F0(i->c)); vld(t, 3, OFF_F0(i->b));
        emit(t, a32_vmul(C_AL, 0, 1, 2));                       /* GK_FMA = a * c + b, two roundings */
        emit(t, sub ? a32_vsub(C_AL, 0, 0, 3) : a32_vadd(C_AL, 0, 0, 3));
        if (single) round_s(t, 0);
        if (neg) neg_nonnan(t, 0);
        if (single) st_both(t, 0, i->d); else vst(t, 0, OFF_F0(i->d));
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_fsel:
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F0(i->b)); vld(t, 3, OFF_F0(i->c));
        emit(t, a32_vcmp0(C_AL, 1));
        emit(t, a32_vmrs_apsr(C_AL));
        emit(t, a32_vmov(C_AL, 0, 2));
        emit(t, a32_vmov(C_GE, 0, 3));                           /* a >= 0.0 (false for NaN) */
        vst(t, 0, OFF_F0(i->d));
        if (i->rc) cr1_fp(t);
        break;
    case OP_fmr: case OP_fneg: case OP_fabs: case OP_fnabs:
        ldr_c(t, R0, OFF_F0(i->b)); ldr_c(t, R1, OFF_F0(i->b) + 4);
        if (op == OP_fneg) emit(t, a32_dp_i(C_AL, DP_EOR, 0, R1, R1, a32_imm(0x80000000u)));
        if (op == OP_fabs) emit(t, a32_dp_i(C_AL, DP_BIC, 0, R1, R1, a32_imm(0x80000000u)));
        if (op == OP_fnabs) emit(t, a32_dp_i(C_AL, DP_ORR, 0, R1, R1, a32_imm(0x80000000u)));
        str_c(t, R0, OFF_F0(i->d)); str_c(t, R1, OFF_F0(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    case OP_frsp:
        vld(t, 0, OFF_F0(i->b)); round_s(t, 0); st_both(t, 0, i->d);
        if (i->rc) cr1_fp(t);
        break;
    case OP_fctiwz:
        vld(t, 0, OFF_F0(i->b));
        emit(t, a32_vcvt_s32_d(C_AL, 2, 0));                     /* truncates, saturates */
        emit(t, a32_vmov_r_s(C_AL, R0, 2));
        emit(t, a32_vcmp(C_AL, 0, 0));
        emit(t, a32_vmrs_apsr(C_AL));
        emit(t, a32_dp_i(C_VS, DP_MVN, 0, R0, 0, a32_imm(0x80000000u)));   /* NaN: 0x7FFFFFFF */
        emit(t, a32_vmov_rr_d(C_AL, R2, R3, 0));
        mov32(t, R1, 0xFFF80000u);
        emit(t, a32_dp_i(C_AL, DP_CMP, 1, 0, R0, 0));
        emit(t, a32_dp_r(C_EQ, DP_ORR, 0, R1, R1, R3, SH_LSR, 31));        /* -0 result keeps the sign */
        str_c(t, R0, OFF_F0(i->d)); str_c(t, R1, OFF_F0(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    case OP_fctiw:
        vld(t, 0, OFF_F0(i->b));
        mov32(t, R1, 0);
        rt_call(t, XH_fctiw);
        str_c(t, R0, OFF_F0(i->d)); str_c(t, R1, OFF_F0(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    case OP_fcmpu: case OP_fcmpo:
        vld(t, 0, OFF_F0(i->a)); vld(t, 1, OFF_F0(i->b));
        fcmp(t, i->crfd, 0, 1);
        break;
    case OP_mffs:
        ldr_c(t, R0, OFF_FPSCR); str_c(t, R0, OFF_F0(i->d));
        mov32(t, R1, 0xFFF80000u); str_c(t, R1, OFF_F0(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    case OP_mtfsf: case OP_mtfsfi: case OP_mtfsb0: case OP_mtfsb1: {
        uint32_t m, v = 0;
        if (op == OP_mtfsf) { m = 0; for (int k2 = 0; k2 < 8; k2++) if (i->fm & (0x80 >> k2)) m |= 0xF0000000u >> (4 * k2); }
        else if (op == OP_mtfsfi) { int sh = 28 - 4 * i->crfd; m = 0xFu << sh; v = (uint32_t)i->imm << sh; }
        else { m = 0x80000000u >> i->bt; v = op == OP_mtfsb1 ? m : 0; }
        ldr_c(t, R1, OFF_FPSCR);
        dp_imm(t, DP_AND, 0, R1, R1, ~m);
        if (op == OP_mtfsf) { ldr_c(t, R2, OFF_F0(i->b)); dp_imm(t, DP_AND, 0, R2, R2, m); emit(t, a32_dp_r(C_AL, DP_ORR, 0, R1, R1, R2, SH_LSL, 0)); }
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
    /* ---- paired singles */
    case OP_ps_add: case OP_ps_sub: case OP_ps_mul: case OP_ps_div: case OP_ps_muls0: case OP_ps_muls1: {
        int second = (op == OP_ps_mul || op == OP_ps_muls0 || op == OP_ps_muls1) ? i->c : i->b;
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F1(i->a));
        vld(t, 3, op == OP_ps_muls1 ? OFF_F1(second) : OFF_F0(second));
        vld(t, 4, op == OP_ps_muls0 ? OFF_F0(second) : OFF_F1(second));
        uint32_t base = (op == OP_ps_add) ? 0x0E300B00u : (op == OP_ps_sub) ? 0x0E300B40u : (op == OP_ps_div) ? 0x0E800B00u : 0x0E200B00u;
        emit(t, a32_vdp(C_AL, base, 0, 1, 3));
        emit(t, a32_vdp(C_AL, base, 5, 2, 4));
        round_s(t, 0); round_s(t, 5);
        vst(t, 0, OFF_F0(i->d)); vst(t, 5, OFF_F1(i->d));
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_madd: case OP_ps_msub: case OP_ps_nmadd: case OP_ps_nmsub: case OP_ps_madds0: case OP_ps_madds1: {
        int sub = op == OP_ps_msub || op == OP_ps_nmsub, neg = op == OP_ps_nmadd || op == OP_ps_nmsub;
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F1(i->a));
        vld(t, 3, op == OP_ps_madds1 ? OFF_F1(i->c) : OFF_F0(i->c));
        vld(t, 4, op == OP_ps_madds0 ? OFF_F0(i->c) : OFF_F1(i->c));
        emit(t, a32_vmul(C_AL, 0, 1, 3));
        emit(t, a32_vmul(C_AL, 5, 2, 4));
        vld(t, 1, OFF_F0(i->b)); vld(t, 2, OFF_F1(i->b));
        emit(t, sub ? a32_vsub(C_AL, 0, 0, 1) : a32_vadd(C_AL, 0, 0, 1));
        emit(t, sub ? a32_vsub(C_AL, 5, 5, 2) : a32_vadd(C_AL, 5, 5, 2));
        round_s(t, 0); round_s(t, 5);
        if (neg) { neg_nonnan(t, 0); neg_nonnan(t, 5); }
        vst(t, 0, OFF_F0(i->d)); vst(t, 5, OFF_F1(i->d));
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_sum0: case OP_ps_sum1:
        vld(t, 1, OFF_F0(i->a)); vld(t, 2, OFF_F1(i->b));
        emit(t, a32_vadd(C_AL, 0, 1, 2));
        round_s(t, 0);
        vld(t, 5, op == OP_ps_sum0 ? OFF_F1(i->c) : OFF_F0(i->c));
        round_s(t, 5);
        vst(t, op == OP_ps_sum0 ? 0 : 5, OFF_F0(i->d));
        vst(t, op == OP_ps_sum0 ? 5 : 0, OFF_F1(i->d));
        if (i->rc) cr1_fp(t);
        break;
    case OP_ps_sel:
        for (int lane = 0; lane < 2; lane++) {
            int off_a = lane ? OFF_F1(i->a) : OFF_F0(i->a), off_b = lane ? OFF_F1(i->b) : OFF_F0(i->b), off_c = lane ? OFF_F1(i->c) : OFF_F0(i->c);
            vld(t, 1, off_a); vld(t, 2, off_b); vld(t, 3, off_c);
            emit(t, a32_vcmp0(C_AL, 1));
            emit(t, a32_vmrs_apsr(C_AL));
            emit(t, a32_vmov(C_AL, lane ? 5 : 0, 2));
            emit(t, a32_vmov(C_GE, lane ? 5 : 0, 3));
        }
        vst(t, 0, OFF_F0(i->d)); vst(t, 5, OFF_F1(i->d));
        if (i->rc) cr1_fp(t);
        break;
    case OP_ps_res: case OP_ps_rsqrte: {
        int h = op == OP_ps_res ? XH_fres : XH_frsqrte;
        /* d8 is callee-saved: keep lane 0 in the struct's scratch... use the destination's
         * order: compute lane 1 first into memory only after both calls */
        vld(t, 0, OFF_F1(i->b));
        call_abs(t, t->x->env->helper[h]);
        round_s(t, 0);
        emit(t, a32_vmov_rr_d(C_AL, R0, R1, 0));
        emit(t, a32_push(0x0003));                               /* keep lane 1 (8 bytes: alignment kept) */
        vld(t, 0, OFF_F0(i->b));
        call_abs(t, t->x->env->helper[h]);
        round_s(t, 0);
        emit(t, a32_pop(0x0003));
        vst(t, 0, OFF_F0(i->d));
        str_c(t, R0, OFF_F1(i->d)); str_c(t, R1, OFF_F1(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_mr: case OP_ps_neg: case OP_ps_abs: case OP_ps_nabs:
        for (int lane = 0; lane < 2; lane++) {
            int ob = lane ? OFF_F1(i->b) : OFF_F0(i->b);
            ldr_c(t, lane ? R2 : R0, ob); ldr_c(t, lane ? R3 : R1, ob + 4);
        }
        if (op != OP_ps_mr) {
            int dop = op == OP_ps_neg ? DP_EOR : op == OP_ps_abs ? DP_BIC : DP_ORR;
            emit(t, a32_dp_i(C_AL, dop, 0, R1, R1, a32_imm(0x80000000u)));
            emit(t, a32_dp_i(C_AL, dop, 0, R3, R3, a32_imm(0x80000000u)));
        }
        str_c(t, R0, OFF_F0(i->d)); str_c(t, R1, OFF_F0(i->d) + 4);
        str_c(t, R2, OFF_F1(i->d)); str_c(t, R3, OFF_F1(i->d) + 4);
        if (i->rc) cr1_fp(t);
        break;
    case OP_ps_merge00: case OP_ps_merge01: case OP_ps_merge10: case OP_ps_merge11: {
        int la = op == OP_ps_merge10 || op == OP_ps_merge11, lb = op == OP_ps_merge01 || op == OP_ps_merge11;
        vld(t, 0, la ? OFF_F1(i->a) : OFF_F0(i->a));
        vld(t, 5, lb ? OFF_F1(i->b) : OFF_F0(i->b));
        if (!lb) round_s(t, 5);                                  /* ps1 from a ps0 is rounded to single */
        vst(t, 0, OFF_F0(i->d)); vst(t, 5, OFF_F1(i->d));
        if (i->rc) cr1_fp(t);
        break;
    }
    case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1: {
        int l1 = op == OP_ps_cmpu1 || op == OP_ps_cmpo1;
        vld(t, 0, l1 ? OFF_F1(i->a) : OFF_F0(i->a)); vld(t, 1, l1 ? OFF_F1(i->b) : OFF_F0(i->b));
        fcmp(t, i->crfd, 0, 1);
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
        size_t to_slow = t->x->n; emit(t, 0);
        if (!st) {
            load(t, 4, 0, 0);
            emit(t, a32_vmov_s_r(C_AL, 0, R0)); emit(t, a32_vcvt_d_s(C_AL, 0, 0));
            vst(t, 0, OFF_F0(i->d));
            if (i->w) st_one(t, i->d);
            else {
                load_ea(t, R0); emit(t, a32_dp_i(C_AL, DP_ADD, 0, R0, R0, 4));
                load(t, 4, 0, 0);
                emit(t, a32_vmov_s_r(C_AL, 0, R0)); emit(t, a32_vcvt_d_s(C_AL, 0, 0));
                vst(t, 0, OFF_F1(i->d));
            }
        } else {
            vld(t, 0, OFF_F0(i->d)); emit(t, a32_vcvt_s_d(C_AL, 0, 0)); emit(t, a32_vmov_r_s(C_AL, R1, 0));
            store(t, 4, 0);
            if (!i->w) {
                load_ea(t, R0); emit(t, a32_dp_i(C_AL, DP_ADD, 0, R0, R0, 4));
                vld(t, 0, OFF_F1(i->d)); emit(t, a32_vcvt_s_d(C_AL, 0, 0)); emit(t, a32_vmov_r_s(C_AL, R1, 0));
                store(t, 4, 0);
            }
        }
        size_t to_end = t->x->n; emit(t, 0);
        t->x->code[to_slow] = a32_b(C_NE, (int32_t)(t->x->n - to_slow - 2));
        load_ea(t, R1);
        mov32(t, R2, (uint32_t)i->d | (uint32_t)i->w << 8 | (uint32_t)i->i << 16);
        rt_call(t, st ? XH_psq_st : XH_psq_l);
        t->x->code[to_end] = a32_b(C_AL, (int32_t)(t->x->n - to_end - 2));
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
    case OP_dcbz: case OP_dcbz_l: case OP_dcbi: {
        ea_x(t, i);
        if (op != OP_dcbi) emit(t, a32_dp_i(C_AL, DP_BIC, 0, R0, R0, 31));
        to_r1(t, R0);
        rt_call(t, op == OP_dcbi ? XH_dcbi : XH_dcbz);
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

/* guest GPRs an instruction reads and writes (bit masks) */
static void ins_regs(const ppc_insn *i, uint32_t *rd, uint32_t *wr) {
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
        } else if ((op >= OP_lfs && op <= OP_psq_stu) || (op >= OP_lfsx && op <= OP_stfdux) || op >= OP_psq_lx) {
            *rd = (i->a ? A : 0) | B; *wr = (op == OP_lfsu || op == OP_lfdu || op == OP_stfsu || op == OP_stfdu ||
                                             op == OP_psq_lu || op == OP_psq_stu || op == OP_lfsux || op == OP_lfdux ||
                                             op == OP_stfsux || op == OP_stfdux || op == OP_psq_lux || op == OP_psq_stux) ? A : 0;
        } else if (op == OP_dcbz || op == OP_dcbz_l || op == OP_dcbf || op == OP_dcbst || op == OP_dcbt || op == OP_dcbtst ||
                   op == OP_dcbi || op == OP_icbi) {
            *rd = (i->a ? A : 0) | B;
        }
        break;
    }
}

static int falls_through(const ppc_insn *i) {
    switch (i->op) {
    case OP_b: return i->lk;
    case OP_bclr: case OP_bcctr: return i->lk || !ppc_bo_always(i->bo);
    case OP_rfi: return 0;
    default: return 1;
    }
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

    int cnt[32] = {0};
    for (int k = 0; k < t.n; k++) {
        uint32_t at = f->addrs ? f->addrs[k] : f->start + 4u * (uint32_t)k;
        const uint8_t *p = x->guest_ptr(at);
        uint32_t w = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        ppc_decode(w, at, &t.ins[k]);
        uint32_t rd, wr;
        ins_regs(&t.ins[k], &rd, &wr);
        t.written |= wr;
        for (int g = 0; g < 32; g++) cnt[g] += (int)((rd >> g) & 1) + (int)((wr >> g) & 1);
        t.label[k] = -1;
    }
    /* cache the most used GPRs (r1 often, r3-r12 in leaf code) */
    memset(t.host, -1, sizeof t.host);
    for (int h = 0; h < CACHE_N; h++) {
        int best = -1;
        for (int g = 0; g < 32; g++) if (t.host[g] < 0 && cnt[g] > 1 && (best < 0 || cnt[g] > cnt[best])) best = g;
        if (best < 0) break;
        t.host[best] = (int8_t)(CACHE_FIRST + h);
    }

    /* prologue: push {r3-r11, lr} keeps the stack 8-byte aligned */
    emit(&t, a32_push(0x4FF8));
    emit(&t, a32_dp_r(C_AL, DP_MOV, 0, RC, 0, R0, SH_LSL, 0));
    mov32(&t, RMEM, x->env->gk_mem_ptr);
    emit(&t, a32_ldst_i(C_AL, 1, 0, RMEM, RMEM, 0));
    for (int g = 0; g < 32; g++) if (t.host[g] >= 0) ldr_c(&t, t.host[g], OFF_R(g));

    for (int k = 0; k < t.n && !t.fail; k++) {
        t.label[k] = (long)x->n;
        insn(&t, k);
        /* falling through to an address that is not the function's continues
         * in the function there: f_next(c); return; (gk_jump if none) */
        uint32_t nxt = t.ins[k].addr + 4;
        if (!t.fail && falls_through(&t.ins[k]) && (k + 1 == t.n || t.ins[k + 1].addr != nxt)) jump_guest(&t, nxt);
    }
    long epi = (long)x->n;
    for (int g = 0; g < 32; g++) if (t.host[g] >= 0 && (t.written >> g & 1)) str_c(&t, t.host[g], OFF_R(g));
    emit(&t, a32_pop(0x8FF8));

    if (!t.fail) {
        for (int j = 0; j < t.nfx; j++) {
            long to = t.fx[j].kind ? epi : t.label[t.fx[j].insn];
            uint32_t w = x->code[t.fx[j].at];
            x->code[t.fx[j].at] = (w & 0xFF000000u) | ((uint32_t)(to - (long)t.fx[j].at - 2) & 0xFFFFFF);
        }
    }
    free(t.ins); free(t.label); free(t.fx);
    if (t.fail) { x->n = entry; x->nrelocs = relocs0; return -1; }
    return (long)entry;
}
