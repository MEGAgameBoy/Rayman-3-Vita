/* Saved-register clobbers per function: the GPR part of codegen.py's
 * reg_facts / clobber_sets, from the decoded instructions instead of the
 * generated C's text. */
#include "summary.h"
#include "ppc.h"
#include <stdlib.h>
#include <string.h>

static uint32_t word_at(const xs_input *in, uint32_t a) {
    const uint8_t *p = in->guest_ptr(a);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static int find_func(const xa_result *r, uint32_t a) {
    int lo = 0, hi = r->nfuncs - 1;
    while (lo <= hi) {
        int m = (lo + hi) >> 1;
        if (r->funcs[m].start == a) return m;
        if (r->funcs[m].start < a) lo = m + 1; else hi = m - 1;
    }
    return -1;
}
static int in_func(const xa_func *f, uint32_t a) {
    int lo = 0, hi = f->naddrs - 1;
    while (lo <= hi) {
        int m = (lo + hi) >> 1;
        if (f->addrs[m] == a) return 1;
        if (f->addrs[m] < a) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

/* GPRs an instruction writes in the generated C (c->r[n] = ...) */
static uint32_t gpr_writes(const ppc_insn *i) {
    uint32_t A = 1u << i->a, D = 1u << i->d;
    switch (i->op) {
    case OP_addi: case OP_addis: case OP_mulli: case OP_subfic: case OP_addic:
    case OP_add: case OP_subf: case OP_addc: case OP_subfc: case OP_adde: case OP_subfe:
    case OP_mullw: case OP_mulhw: case OP_mulhwu: case OP_divw: case OP_divwu:
    case OP_addze: case OP_addme: case OP_subfze: case OP_subfme: case OP_neg:
    case OP_mfspr: case OP_mfcr: case OP_mfmsr: case OP_mftb: case OP_mfsr: case OP_mfsrin: case OP_eciwx:
    case OP_lwz: case OP_lbz: case OP_lhz: case OP_lha: case OP_lwzx: case OP_lbzx: case OP_lhzx: case OP_lhax:
    case OP_lwbrx: case OP_lhbrx: case OP_lwarx:
        return D;
    case OP_lwzu: case OP_lbzu: case OP_lhzu: case OP_lhau: case OP_lwzux: case OP_lbzux: case OP_lhzux: case OP_lhaux:
        return D | A;
    case OP_and: case OP_andc: case OP_or: case OP_orc: case OP_xor: case OP_nand: case OP_nor: case OP_eqv:
    case OP_slw: case OP_srw: case OP_sraw: case OP_rlwnm: case OP_ori: case OP_oris: case OP_xori: case OP_xoris:
    case OP_andi: case OP_andis: case OP_rlwinm: case OP_srawi: case OP_extsb: case OP_extsh: case OP_cntlzw: case OP_rlwimi:
    case OP_stwu: case OP_stbu: case OP_sthu: case OP_stwux: case OP_stbux: case OP_sthux:
    case OP_lfsu: case OP_lfdu: case OP_stfsu: case OP_stfdu: case OP_lfsux: case OP_lfdux: case OP_stfsux: case OP_stfdux:
    case OP_psq_lu: case OP_psq_stu: case OP_psq_lux: case OP_psq_stux:
        return A;
    case OP_lmw: return 0xFFFFFFFFu << i->d;
    default: return 0;
    }
}
/* GPRs stored with a 32-bit store of the register itself (MW32(..., c->r[n])) */
static uint32_t gpr_saves(const ppc_insn *i) {
    switch (i->op) {
    case OP_stw: case OP_stwu: case OP_stwx: case OP_stwux: case OP_stwcx: return 1u << i->d;
    case OP_stmw: return 0xFFFFFFFFu << i->d;
    default: return 0;
    }
}

/* FPRs whose ps0 an instruction writes (c->f[n].ps0 = ..., gk_psq_l) */
static uint32_t fpr_writes(const ppc_insn *i) {
    switch (i->op) {
    case OP_fcmpu: case OP_fcmpo: case OP_mcrfs: case OP_mtfsf: case OP_mtfsfi: case OP_mtfsb0: case OP_mtfsb1:
    case OP_ps_cmpu0: case OP_ps_cmpo0: case OP_ps_cmpu1: case OP_ps_cmpo1:
    case OP_stfs: case OP_stfsu: case OP_stfsx: case OP_stfsux: case OP_stfd: case OP_stfdu: case OP_stfdx: case OP_stfdux:
    case OP_stfiwx: case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux:
        return 0;
    default: break;
    }
    const char *n = ppc_op_name(i->op);
    if (n[0] == 'f' || (n[0] == 'p' && n[1] == 's') || !strncmp(n, "lf", 2)) return 1u << i->d;
    return 0;
}
/* FPRs stored whole (MW64 of ps0, gk_psq_st) */
static uint32_t fpr_saves(const ppc_insn *i) {
    switch (i->op) {
    case OP_stfd: case OP_stfdu: case OP_stfdx: case OP_stfdux:
    case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux: return 1u << i->d;
    default: return 0;
    }
}

typedef struct { int *v; int n, cap; } ivec;
static void ipush(ivec *a, int x) {
    for (int k = 0; k < a->n; k++) if (a->v[k] == x) return;
    if (a->n == a->cap) { a->cap = a->cap ? a->cap * 2 : 8; a->v = realloc(a->v, (size_t)a->cap * sizeof *a->v); }
    a->v[a->n++] = x;
}

void xs_clobbers(const xs_input *in, uint64_t *clob) {
    const xa_result *r = in->ana;
    int n = r->nfuncs;
    uint64_t *saved = calloc((size_t)n + 1, 8);
    ivec *calls = calloc((size_t)n + 1, sizeof *calls), *tails = calloc((size_t)n + 1, sizeof *tails);
    for (int k = 0; k < n; k++) {
        const xa_func *f = &r->funcs[k];
        uint64_t w = 0, sv = 0;
        int special = 0;
        /* a transfer that leaves the function: f_X(c); return; or gk_jump */
        #define JUMP_OUT(t) do { uint32_t t_ = (t); \
            if (t_ == f->start || in_func(f, t_)) break; \
            int g_ = find_func(r, t_); \
            if (g_ >= 0) { ipush(&calls[k], g_); ipush(&tails[k], g_); } else special = 1; } while (0)
        for (int j = 0; j < f->naddrs; j++) {
            uint32_t a = f->addrs[j];
            ppc_insn i;
            ppc_decode(word_at(in, a), a, &i);
            w |= gpr_writes(&i) | (uint64_t)fpr_writes(&i) << 32;
            sv |= gpr_saves(&i) | (uint64_t)fpr_saves(&i) << 32;
            int falls = 1;
            switch (i.op) {
            case OP_lswi: case OP_stswi: case OP_lswx: case OP_stswx: special = 1; break;
            case OP_b: case OP_bc: {
                int pc_idiom = i.lk && i.target == a + 4 && (i.op == OP_b || ppc_bo_always(i.bo));
                if (pc_idiom) break;
                if (i.lk) {
                    int g = find_func(r, i.target);
                    if (in->savepoint && in->savepoint(in->user, i.target)) special = 1;
                    if (g >= 0) ipush(&calls[k], g);
                } else {
                    JUMP_OUT(i.target);
                    if (i.op == OP_b || ppc_bo_always(i.bo)) falls = 0;
                }
                break;
            }
            case OP_bclr: if (!i.lk && ppc_bo_always(i.bo)) falls = 0; break;
            case OP_bcctr:
                if (!i.lk) {
                    const xa_jt *jt = xa_jumptable(r, a);
                    if (jt) for (int q = 0; q < jt->n; q++) JUMP_OUT(jt->targets[q]);
                    if (ppc_bo_always(i.bo)) falls = 0;
                }
                break;
            case OP_rfi: falls = 0; break;
            case OP_illegal: falls = 0; break;          /* gk_illegal(...); return; */
            default: break;
            }
            /* falling through to an address that is not the function's */
            if (falls && !(j + 1 < f->naddrs && f->addrs[j + 1] == a + 4)) {
                int g = find_func(r, a + 4);
                if (g >= 0) { ipush(&calls[k], g); ipush(&tails[k], g); } else special = 1;
            }
        }
        #undef JUMP_OUT
        saved[k] = sv;
        clob[k] = (special || (in->hooked && in->hooked(in->user, f->start))) ? XS_NONVOL : (w & ~sv) & XS_NONVOL;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = 0; k < n; k++) {
            uint64_t c0 = clob[k];
            if (c0 == XS_NONVOL) continue;
            for (int q = 0; q < calls[k].n; q++) {
                int g = calls[k].v[q];
                int tail = 0;
                for (int t = 0; t < tails[k].n; t++) if (tails[k].v[t] == g) tail = 1;
                c0 |= tail ? clob[g] : (clob[g] & ~saved[k]);
            }
            c0 &= XS_NONVOL;
            if (c0 != clob[k]) { clob[k] = c0; changed = 1; }
        }
    }
    for (int k = 0; k < n; k++) { free(calls[k].v); free(tails[k].v); }
    free(calls); free(tails); free(saved);
}

/* ------------------------------------------------------------ call summaries */

#include "xlate.h"
static xs_regs R_OR(xs_regs a, xs_regs b) { return (xs_regs){ a.g | b.g, a.f0 | b.f0, a.f1 | b.f1 }; }
static xs_regs R_AND(xs_regs a, xs_regs b) { return (xs_regs){ a.g & b.g, a.f0 & b.f0, a.f1 & b.f1 }; }
static xs_regs R_NOT(xs_regs a) { return (xs_regs){ ~a.g, ~a.f0, ~a.f1 }; }
static int R_EQ(xs_regs a, xs_regs b) { return a.g == b.g && a.f0 == b.f0 && a.f1 == b.f1; }
static const xs_regs RS_NONVOL = { XS_NONVOL_GPR, 0xFFFFC000u, 0 };
static const xs_regs RS_SAVEABLE = { XS_NONVOL_GPR, 0xFFFFC000u, 0xFFFFC000u };
static const xs_regs RS_ALL = { ~0u, ~0u, ~0u };
/* gk_call: the argument registers (r3-r10, f1-f8 with ps1), r11, r12, r1, r2, r13 */
static const xs_regs RS_ABI_ARGS = { 0x1FFEu | (1u << 13), 0x1FEu, 0x1FEu };
static const xs_regs RS_ABI_U = { 0x3FFFu, 0x3FFFu, ~0u };      /* every volatile register, r2, r13 */
static const xs_regs RS_ABI_W = { 0x1FF9u, 0x3FFFu, ~0u };      /* every volatile register but r1 */
static const xs_regs RS_CTX_U = { (1u << 1) | (1u << 2) | (1u << 3) | (1u << 13), 0, 0 };
static const xs_regs RS_ANCHORS = { (1u << 1) | (1u << 2) | (1u << 13), 0, 0 };

static uint32_t even_bits(uint64_t x) {          /* bits 0, 2, 4, ... packed into 0..31 */
    x &= 0x5555555555555555ull;
    x = (x | (x >> 1)) & 0x3333333333333333ull;
    x = (x | (x >> 2)) & 0x0F0F0F0F0F0F0F0Full;
    x = (x | (x >> 4)) & 0x00FF00FF00FF00FFull;
    x = (x | (x >> 8)) & 0x0000FFFF0000FFFFull;
    x = (x | (x >> 16)) & 0x00000000FFFFFFFFull;
    return (uint32_t)x;
}
static void lanes_to(xs_regs *r, uint64_t l) { r->f0 |= even_bits(l); r->f1 |= even_bits(l >> 1); }

/* Does the LR value read by the mflr at f->addrs[j0] into rN reach anything
 * but stores into the stack frame (stw rN, d(r1))? Followed through the
 * function's branches until rN is written; r0 also dies at calls and
 * returns (no compiled code reads it there). */
static int lr_escapes(const xs_sum_input *in, const xa_func *f, int j0, int rn) {
    const xa_result *r = in->ana;
    uint8_t *seen = calloc((size_t)f->naddrs + 1, 1);
    int *stack = malloc(((size_t)f->naddrs + 1) * sizeof *stack), sp = 0, esc = 0;
    #define PUSH(jj) do { int q_ = (jj); if (q_ >= 0 && !seen[q_]) { seen[q_] = 1; stack[sp++] = q_; } } while (0)
    #define INDEX(a, out) do { int lo_ = 0, hi_ = f->naddrs - 1; (out) = -1; \
        while (lo_ <= hi_) { int m_ = (lo_ + hi_) >> 1; if (f->addrs[m_] == (a)) { (out) = m_; break; } \
            if (f->addrs[m_] < (a)) lo_ = m_ + 1; else hi_ = m_ - 1; } } while (0)
    if (j0 + 1 < f->naddrs && f->addrs[j0 + 1] == f->addrs[j0] + 4) PUSH(j0 + 1); else esc = 1;
    while (sp && !esc) {
        int j = stack[--sp];
        uint32_t a = f->addrs[j];
        ppc_insn i;
        const uint8_t *p = in->guest_ptr(a);
        ppc_decode((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3], a, &i);
        uint32_t rd, wr;
        xl_insn_gprs(&i, &rd, &wr);
        if (rd >> rn & 1) {
            if (!(i.op == OP_stw && i.d == rn && i.a == 1 && rn != 1)) { esc = 1; break; }
        }
        if (wr >> rn & 1) continue;                    /* dead from here */
        int falls = 1;
        switch (i.op) {
        case OP_b: case OP_bc: {
            if (i.lk && i.target == a + 4 && (i.op == OP_b || ppc_bo_always(i.bo))) break;
            if (i.lk) { if (rn != 0) esc = 1; else falls = 0; break; }
            int tj; INDEX(i.target, tj);
            if (tj >= 0) PUSH(tj); else if (rn != 0) esc = 1;
            if (i.op == OP_b || ppc_bo_always(i.bo)) falls = 0;
            break;
        }
        case OP_bclr:
            if (rn != 0) { esc = 1; break; }
            if (i.lk || ppc_bo_always(i.bo)) falls = 0;
            break;
        case OP_bcctr: {
            if (i.lk) { if (rn != 0) esc = 1; else falls = 0; break; }
            const xa_jt *jt = xa_jumptable(r, a);
            if (jt) for (int q = 0; q < jt->n; q++) { int tj; INDEX(jt->targets[q], tj); if (tj >= 0) PUSH(tj); else if (rn != 0) esc = 1; }
            else if (rn != 0) esc = 1;
            if (ppc_bo_always(i.bo)) falls = 0;
            break;
        }
        case OP_sc: case OP_rfi: case OP_illegal: case OP_tw: case OP_twi: esc = 1; break;
        default: break;
        }
        if (falls && !esc) {
            if (j + 1 < f->naddrs && f->addrs[j + 1] == a + 4) PUSH(j + 1);
            else if (rn != 0) esc = 1;                    /* falls into the next function */
        }
    }
    #undef PUSH
    #undef INDEX
    free(seen); free(stack);
    return esc;
}

void xs_summaries(const xs_sum_input *in, xs_summary *out) {
    const xa_result *r = in->ana;
    int n = r->nfuncs;
    xs_regs *sv = calloc((size_t)n + 1, sizeof *sv), *gu = calloc((size_t)n + 1, sizeof *gu);
    int *kind = calloc((size_t)n + 1, sizeof *kind);
    ivec *calls = calloc((size_t)n + 1, sizeof *calls), *tails = calloc((size_t)n + 1, sizeof *tails);
    for (int k = 0; k < n; k++) {
        const xa_func *f = &r->funcs[k];
        xs_regs ref = { 0, 0, 0 }, wr = { 0, 0, 0 }, sav = { 0, 0, 0 };
        int unknown = 0;
        #define JUMP_OUT(t) do { uint32_t t_ = (t); \
            if (t_ == f->start || in_func(f, t_)) break; \
            int g_ = find_func(r, t_); \
            if (g_ >= 0) { ipush(&calls[k], g_); ipush(&tails[k], g_); } else unknown = 1; } while (0)
        #define GK_CALL() do { ref = R_OR(ref, RS_ABI_ARGS); wr = R_OR(wr, RS_ABI_W); } while (0)
        for (int j = 0; j < f->naddrs; j++) {
            uint32_t a = f->addrs[j];
            ppc_insn i;
            const uint8_t *p = in->guest_ptr(a);
            ppc_decode((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3], a, &i);
            uint32_t grd, gwr;
            uint64_t lrd, lwr;
            xl_insn_gprs(&i, &grd, &gwr);
            xl_insn_lanes(&i, &lrd, &lwr);
            ref.g |= grd | gwr; wr.g |= gwr;
            lanes_to(&ref, lrd | lwr); lanes_to(&wr, lwr);
            switch (i.op) {                     /* gk_psq_l / gk_psq_st take the whole register */
            case OP_psq_l: case OP_psq_lu: case OP_psq_lx: case OP_psq_lux:
                ref.f0 |= 1u << i.d; ref.f1 |= 1u << i.d; wr.f0 |= 1u << i.d; wr.f1 |= 1u << i.d; break;
            case OP_psq_st: case OP_psq_stu: case OP_psq_stx: case OP_psq_stux:
                ref.f0 |= 1u << i.d; ref.f1 |= 1u << i.d; sav.f0 |= 1u << i.d; sav.f1 |= 1u << i.d; break;
            case OP_stfd: case OP_stfdu: case OP_stfdx: case OP_stfdux: sav.f0 |= 1u << i.d; break;
            default: break;
            }
            sav.g |= gpr_saves(&i);
            int falls = 1;
            switch (i.op) {
            case OP_lswi: case OP_stswi: case OP_lswx: case OP_stswx: case OP_illegal: unknown = 1; falls = i.op != OP_illegal; break;
            case OP_tw: case OP_twi: if (i.op == OP_tw ? i.d : i.to) unknown = 1; break;
            case OP_sc: case OP_rfi:            /* through the exception path */
                ref = R_OR(ref, RS_ABI_U); wr = R_OR(wr, RS_ABI_W);
                if (i.op == OP_rfi) falls = 0;
                break;
            case OP_b: case OP_bc: {
                int pc_idiom = i.lk && i.target == a + 4 && (i.op == OP_b || ppc_bo_always(i.bo));
                if (pc_idiom) break;
                if (i.lk) {
                    int g = find_func(r, i.target);
                    if (g >= 0) ipush(&calls[k], g); else GK_CALL();
                } else {
                    JUMP_OUT(i.target);
                    if (i.op == OP_b || ppc_bo_always(i.bo)) falls = 0;
                }
                break;
            }
            case OP_bclr:
                if (i.lk) GK_CALL();
                else if (ppc_bo_always(i.bo)) falls = 0;
                break;
            case OP_bcctr:
                GK_CALL();                      /* bctrl, or a switch's default */
                if (!i.lk) {
                    const xa_jt *jt = xa_jumptable(r, a);
                    if (jt) for (int q = 0; q < jt->n; q++) JUMP_OUT(jt->targets[q]);
                    if (ppc_bo_always(i.bo)) falls = 0;
                }
                break;
            default: break;
            }
            if (falls && !(j + 1 < f->naddrs && f->addrs[j + 1] == a + 4)) {
                int g = find_func(r, a + 4);
                if (g >= 0) { ipush(&calls[k], g); ipush(&tails[k], g); } else unknown = 1;
            }
        }
        #undef JUMP_OUT
        #undef GK_CALL
        xs_regs eu = { 0, 0, 0 }, ew = { 0, 0, 0 };
        kind[k] = in->kind ? in->kind(in->user, f->start, &eu, &ew) : XS_PLAIN;
        /* a hooked function keeps the facts of the guest code it replaces (as
         * codegen.py analyses it); its own U and W come from its kind */
        sv[k] = R_AND(sav, RS_SAVEABLE);
        gu[k] = R_AND(R_AND(ref, RS_NONVOL), R_NOT(sv[k]));
        if (in->gu_local) in->gu_local[k] = gu[k];
        xs_summary *o = &out[k];
        o->all = 0;
        switch (kind[k]) {
        case XS_EXACT: o->u = eu; o->w = ew; gu[k] = (xs_regs){ 0, 0, 0 }; break;
        case XS_CTX_SAVE: o->u = RS_CTX_U; o->w = (xs_regs){ 1u << 3, 0, 0 }; break;
        case XS_CTX_LOAD: o->u = RS_CTX_U; o->w = (xs_regs){ 0, 0, 0 }; break;
        case XS_HOOK: o->all = 1; break;
        default:
            if (unknown) { o->all = 1; break; }
            if (kind[k] == XS_HOOK_ABI) { o->u = RS_ABI_U; o->w = RS_ABI_W; break; }
            o->u = ref;
            o->w = R_AND(R_AND(wr, R_NOT(sv[k])), (xs_regs){ ~2u, ~0u, ~0u });
            break;
        }
        if (o->all) { o->u = o->w = RS_ALL; }
        o->u = R_OR(o->u, RS_ANCHORS);
        if (o->all) o->u = RS_ALL;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = 0; k < n; k++) {
            xs_summary *o = &out[k];
            if ((o->all && R_EQ(o->w, RS_ALL)) || kind[k] == XS_CTX_SAVE || kind[k] == XS_CTX_LOAD) continue;
            xs_regs u = o->u, w = o->w;
            int all = o->all;
            for (int q = 0; q < calls[k].n; q++) {
                int g = calls[k].v[q];
                int tail = 0;
                for (int t = 0; t < tails[k].n; t++) if (tails[k].v[t] == g) tail = 1;
                if (out[g].all) all = 1;
                u = R_OR(u, out[g].u);
                w = R_OR(w, tail ? out[g].w : R_AND(out[g].w, R_NOT(sv[k])));
            }
            if (all) u = RS_ALL;
            if (all != o->all || !R_EQ(u, o->u) || !R_EQ(w, o->w)) { o->all = all; o->u = u; o->w = w; changed = 1; }
        }
    }
    for (int k = 0; k < n; k++) out[k].w = R_AND(out[k].w, out[k].u);
    /* genuine reads of preserved registers, through the callees */
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = 0; k < n; k++) {
            xs_regs g = gu[k];
            for (int q = 0; q < calls[k].n; q++) {
                int c = calls[k].v[q];
                int tail = 0;
                for (int t = 0; t < tails[k].n; t++) if (tails[k].v[t] == c) tail = 1;
                g = R_OR(g, tail ? gu[c] : R_AND(gu[c], R_NOT(sv[k])));
            }
            g = R_AND(g, RS_NONVOL);
            if (!R_EQ(g, gu[k])) { gu[k] = g; changed = 1; }
        }
    }
    for (int k = 0; k < n; k++) {
        xs_summary *o = &out[k];
        int full = R_EQ(o->u, RS_ALL);             /* (codegen.py: U == ALLREG, CR included) */
        if (o->all || full || kind[k] == XS_CTX_SAVE || kind[k] == XS_CTX_LOAD || kind[k] == XS_HOOK) o->uc = o->u;
        else o->uc = R_OR(R_OR(R_OR(R_AND(o->u, R_NOT(RS_NONVOL)), o->w), R_AND(gu[k], o->u)), RS_ANCHORS);
    }
    /* LR: a function needs its caller's LR if it reads LR for anything but
     * the prologue's save (mflr rN; stw rN, d(r1)), calls through LR before
     * setting it, jumps through CTR to unknown code, is host code (other than
     * the exact memory hooks), or jumps on to a function that needs it */
    for (int k = 0; k < n; k++) {
        const xa_func *f = &r->funcs[k];
        int need = out[k].all && kind[k] != XS_EXACT, set = 0;
        if (kind[k] != XS_PLAIN && kind[k] != XS_EXACT) need = 1;
        for (int j = 0; j < f->naddrs && !need; j++) {
            ppc_insn i;
            const uint8_t *p = in->guest_ptr(f->addrs[j]);
            ppc_decode((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3], f->addrs[j], &i);
            if (i.op == OP_mtspr && i.spr == 8) set = 1;
            else if (i.op == OP_mfspr && i.spr == 8) need = lr_escapes(in, f, j, i.d);
            else if (i.op == OP_bclr && i.lk && !set) need = 1;
            else if (i.op == OP_bcctr && !i.lk && !xa_jumptable(r, f->addrs[j])) need = 1;
        }
        out[k].lr = need;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = 0; k < n; k++) {
            if (out[k].lr) continue;
            for (int t = 0; t < tails[k].n; t++) if (out[tails[k].v[t]].lr) { out[k].lr = 1; changed = 1; break; }
        }
    }
    for (int k = 0; k < n; k++) { free(calls[k].v); free(tails[k].v); }
    free(calls); free(tails); free(sv); free(gu); free(kind);
}
