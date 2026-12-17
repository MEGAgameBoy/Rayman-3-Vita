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

typedef struct { int *v; int n, cap; } ivec;
static void ipush(ivec *a, int x) {
    for (int k = 0; k < a->n; k++) if (a->v[k] == x) return;
    if (a->n == a->cap) { a->cap = a->cap ? a->cap * 2 : 8; a->v = realloc(a->v, (size_t)a->cap * sizeof *a->v); }
    a->v[a->n++] = x;
}

void xs_clobbers(const xs_input *in, uint32_t *clob) {
    const xa_result *r = in->ana;
    int n = r->nfuncs;
    uint32_t *saved = calloc((size_t)n + 1, 4);
    ivec *calls = calloc((size_t)n + 1, sizeof *calls), *tails = calloc((size_t)n + 1, sizeof *tails);
    for (int k = 0; k < n; k++) {
        const xa_func *f = &r->funcs[k];
        uint32_t w = 0, sv = 0;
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
            w |= gpr_writes(&i);
            sv |= gpr_saves(&i);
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
        clob[k] = (special || (in->hooked && in->hooked(in->user, f->start))) ? XS_NONVOL_GPR : (w & ~sv) & XS_NONVOL_GPR;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (int k = 0; k < n; k++) {
            uint32_t c0 = clob[k];
            if (c0 == XS_NONVOL_GPR) continue;
            for (int q = 0; q < calls[k].n; q++) {
                int g = calls[k].v[q];
                int tail = 0;
                for (int t = 0; t < tails[k].n; t++) if (tails[k].v[t] == g) tail = 1;
                c0 |= tail ? clob[g] : (clob[g] & ~saved[k]);
            }
            c0 &= XS_NONVOL_GPR;
            if (c0 != clob[k]) { clob[k] = c0; changed = 1; }
        }
    }
    for (int k = 0; k < n; k++) { free(calls[k].v); free(tails[k].v); }
    free(calls); free(tails); free(saved);
}
