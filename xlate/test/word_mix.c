/* What kinds of ARM instructions the translated code runs (tests): every
 * function is translated as static_cost does, each emitted word is put in a
 * class (guest register traffic to the CPU struct, guest memory access, byte
 * swaps, constants, VFP, transfers, branches ...), and the classes are
 * weighted with a profile's run counts (XL_PROFILE file).
 *   word_mix main.dol PROFILE REL BASE BSS [options]
 * Prints the dynamic share of each class, overall and for the heaviest
 * functions. */
#include "analyze.h"
#include "rel.h"
#include "summary.h"
#include "xlate.h"
#include "ppc.h"
#include "game_kinds.h"
#include "gekko.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(*n);
    if (fread(d, 1, *n, f) != *n) { fclose(f); return NULL; }
    fclose(f);
    return d;
}
static xa_input in;
static xa_result ana;
static xs_summary *summ;
static const uint8_t *gp(uint32_t a) {
    for (int k = 0; k < in.nsec; k++)
        if (in.sec[k].data && a >= in.sec[k].addr && a - in.sec[k].addr < in.sec[k].size) return in.sec[k].data + (a - in.sec[k].addr);
    static const uint8_t z[4];
    return z;
}
static uint32_t resolve(void *u, uint32_t a, int *kind) { (void)u; *kind = xa_find(&ana, a) ? XR_DEFER : XR_UNKNOWN; return 0; }
static int callsum(void *u, uint32_t a, xl_callsum *o) {
    (void)u; const xa_func *f = xa_find(&ana, a); if (!f || f->start != a) return 0;
    xt_callsum_of(&summ[f - ana.funcs], o);
    xs_regs eu, ew;
    o->plain = xt_game_kind(NULL, a, &eu, &ew) == XS_PLAIN;      /* as on the device (the harness keeps r0 for its C stubs) */
    return 1;
}
static int jumptable(void *u, uint32_t b, const uint32_t **t) { (void)u; const xa_jt *j = xa_jumptable(&ana, b); if (!j) return 0; *t = j->targets; return j->n; }


/* ---- word classes */
static double alu_op[16][2];
static double *s_byop, *s_bicop;          /* register copies / bic, by guest opcode */
static const char *dp_name[16] = { "and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn" };
enum { K_GPR_LD, K_GPR_ST, K_CR, K_SPR, K_FPR_LD, K_FPR_ST, K_MEM_LD, K_MEM_ST, K_REV, K_CONST, K_ALU, K_CMP,
       K_MUL, K_BR, K_BX, K_PUSHPOP, K_VFP_ARITH, K_VCVT, K_VMOV_XFER, K_VMRS, K_VFP_LDST_OTHER, K_LDST_OTHER, K_N };
static const char *k_name[K_N] = { "gpr load (struct)", "gpr store (struct)", "cr byte", "spr/other struct", "fpr load (struct)",
    "fpr store (struct)", "guest mem load", "guest mem store", "byte swap", "movw/movt/mov imm", "alu", "cmp/tst", "mul",
    "branch", "bx/blx", "push/pop/vpush", "vfp arith", "vcvt", "vfp<->arm move", "vmrs", "vfp ld/st other", "ld/st other" };
#include <stddef.h>
static int off_r0, off_r31, off_cr0, off_cr7, off_f0, off_f31;
static int classify(uint32_t w) {
    uint32_t op = (w >> 25) & 7;
    if ((w & 0x0FFFFFD0u) == 0x012FFF10u) return K_BX;
    if (op == 5) return K_BR;
    if (op == 4) return K_PUSHPOP;
    if ((w & 0x0FFF0FF0u) == 0x06BF0F30u || (w & 0x0FFF0FF0u) == 0x06BF0FB0u || (w & 0x0FFF0FF0u) == 0x06FF0FB0u) return K_REV;
    if ((w & 0x0FF00000u) == 0x03000000u || (w & 0x0FF00000u) == 0x03400000u) return K_CONST;
    if (op == 2 || (op == 3 && !(w & 0x10))) {                       /* ldr/str (imm / reg) */
        int l = (w >> 20) & 1, rn = (w >> 16) & 15;
        if (rn == 10) return l ? K_MEM_LD : K_MEM_ST;
        if (rn == 11 && op == 2) {
            int off = (w & 0xFFF) * ((w >> 23 & 1) ? 1 : -1);
            if (off >= off_r0 && off <= off_r31) return l ? K_GPR_LD : K_GPR_ST;
            if (off >= off_cr0 && off <= off_cr7) return K_CR;
            return K_SPR;
        }
        return K_LDST_OTHER;
    }
    if (op == 0 && (w & 0x90) == 0x90 && (w & 0x60)) {               /* ldrh/strh/ldrsh/ldrd */
        int l = (w >> 20) & 1, rn = (w >> 16) & 15;
        if (rn == 10) return l ? K_MEM_LD : K_MEM_ST;
        return K_LDST_OTHER;
    }
    if (op == 0 && (w & 0x0FC000F0u) == 0x00000090u) return K_MUL;
    if (op == 0 && (w & 0x0F8000F0u) == 0x00800090u) return K_MUL;
    if ((w & 0x0F000E00u) == 0x0D000A00u) {                          /* vldr / vstr */
        int l = (w >> 20) & 1, rn = (w >> 16) & 15;
        if (rn == 11) {
            int off = (int)(w & 0xFF) * 4 * ((w >> 23 & 1) ? 1 : -1);
            if (off >= off_f0 && off <= off_f31 + 8) return l ? K_FPR_LD : K_FPR_ST;
        }
        return K_VFP_LDST_OTHER;
    }
    if ((w & 0x0E000E00u) == 0x0C000A00u) {                          /* vpush/vpop, vmov rr<->d */
        if ((w & 0x0FE00FD0u) == 0x0C400B10u) return K_VMOV_XFER;
        return K_PUSHPOP;
    }
    if ((w & 0x0F000E10u) == 0x0E000A00u) {                          /* VFP data processing */
        if ((w & 0x0FBF0ED0u) == 0x0EB70AC0u) return K_VCVT;
        if ((w & 0x0FB80E50u) == 0x0EB80A40u || (w & 0x0FBE0E50u) == 0x0EBC0A40u) return K_VCVT;
        return K_VFP_ARITH;
    }
    if ((w & 0x0F000E10u) == 0x0E000A10u) {
        if ((w & 0x0FFF0FFFu) == 0x0EF1FA10u) return K_VMRS;
        return K_VMOV_XFER;
    }
    if (op <= 1) {
        uint32_t dop = (w >> 21) & 15;
        if (dop >= 8 && dop <= 11 && (w >> 20 & 1)) return K_CMP;
        if ((dop == 13 || dop == 15) && op == 1) return K_CONST;
        return K_ALU;
    }
    return K_ALU;
}

/* the profile: runs per guest instruction, entries per function */
#define HSZ (1u << 22)
static uint32_t *h_key, *h_val;
static void hput(uint32_t k, uint32_t v) { uint32_t i = (k * 2654435761u) >> 10 & (HSZ - 1); while (h_key[i] && h_key[i] != k) i = (i + 1) & (HSZ - 1); h_key[i] = k; h_val[i] = v; }
static uint32_t hget(uint32_t k) { uint32_t i = (k * 2654435761u) >> 10 & (HSZ - 1); while (h_key[i]) { if (h_key[i] == k) return h_val[i]; i = (i + 1) & (HSZ - 1); } return 0; }
static size_t *s_pos; static uint32_t *s_g; static int s_npos, s_cappos;
static void on_insn(void *u, uint32_t g, size_t pos) {
    (void)u;
    if (s_npos == s_cappos) { s_cappos = s_cappos * 2 + 1024; s_pos = realloc(s_pos, s_cappos * sizeof *s_pos); s_g = realloc(s_g, s_cappos * 4); }
    s_pos[s_npos] = pos; s_g[s_npos++] = g;
}
struct fstat { uint32_t f; double w[K_N]; double tot; };
static int cmpf(const void *a, const void *b) { double x = ((const struct fstat *)a)->tot, y = ((const struct fstat *)b)->tot; return x < y ? 1 : x > y ? -1 : 0; }

int main(int argc, char **argv) {
    off_r0 = (int)offsetof(CPU, r); off_r31 = off_r0 + 124; off_cr0 = (int)offsetof(CPU, cr); off_cr7 = off_cr0 + 7;
    off_f0 = (int)offsetof(CPU, f); off_f31 = off_f0 + 16 * 31;
    size_t n; uint8_t *dol = slurp(argv[1], &n);
    xl_dol_sections(dol, n, &in, NULL, NULL);
    static uint32_t funcs[4]; int nf = 0;
    {
        size_t rn; uint8_t *raw = slurp(argv[3], &rn);
        static xl_rel rel;
        xl_link_rel(raw, rn, (uint32_t)strtoul(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), &rel);
        for (int k = 0; k < rel.nsec; k++) in.sec[in.nsec++] = rel.sec[k];
        for (int e = 0; e < 3; e++) if (rel.entries[e]) funcs[nf++] = rel.entries[e];
    }
    in.functions = funcs; in.nfunctions = nf;
    xa_run(&in, &ana);
    summ = calloc((size_t)ana.nfuncs, sizeof *summ);
    xs_sum_input si = { &ana, gp, xt_game_kind, NULL, NULL };
    xs_summaries(&si, summ);
    h_key = calloc(HSZ, 4); h_val = calloc(HSZ, 4);
    FILE *pf = fopen(argv[2], "r");
    char line[256];
    while (fgets(line, sizeof line, pf)) {
        unsigned g, f, w, c; char opn[32];
        if (sscanf(line, "%x %x %31s %u %u", &g, &f, opn, &w, &c) == 5) hput(g, c);
    }
    fclose(pf);
    xl_env env = { .gk_mem_ptr = 0x81234567u, .fn_irq = 0x81000001u, .fn_idle = 0x81000003u,
                   .fn_call = 0x81000005u, .fn_jump = 0x81000007u, .fn_idiv = 0x81000009u, .fn_udiv = 0x8100000Bu,
                   .fn_slow_r8 = 0x8100000Du, .fn_slow_r16 = 0x8100000Fu, .fn_slow_r32 = 0x81000011u,
                   .fn_slow_w8 = 0x81000013u, .fn_slow_w16 = 0x81000015u, .fn_slow_w32 = 0x81000017u };
    for (int h = 0; h < XH_COUNT; h++) env.helper[h] = 0x81100001u + 2u * (uint32_t)h;
    if (getenv("XT_PIPE")) { env.gp_ptrs = 0x81200000u; env.fn_fifo_flush = 0x81200011u; }
    xl_ctx x = { .env = &env, .guest_ptr = gp, .resolve = resolve, .callsum = callsum, .jumptable = jumptable, .on_insn = on_insn };
    const char *opt = argc > 6 ? argv[6] : "";
    x.no_fpr_cache = strstr(opt, "nofpr") != NULL;
    x.flat_weights = strstr(opt, "flat") != NULL;
    x.profile_marks = getenv("XT_MARKS") != NULL;
    double tot[K_N] = { 0 }, pro[K_N] = { 0 };
    if (getenv("XT_BYOP")) { s_byop = calloc(1024, sizeof *s_byop); s_bicop = calloc(1024, sizeof *s_bicop); }
    struct fstat *fs = calloc((size_t)ana.nfuncs, sizeof *fs);
    for (int k = 0; k < ana.nfuncs; k++) {
        const xa_func *f = &ana.funcs[k];
        int unchecked = 0;
        for (const char *u = getenv("XT_UNCHECKED"); u && *u;) {
            char *e; uint32_t lo = (uint32_t)strtoul(u, &e, 16), hi = (uint32_t)strtoul(e + 1, &e, 16);
            if (f->start >= lo && f->start < hi) unchecked = 1;
            u = *e ? e + 1 : e;
        }
        xl_func xf = { f->start, f->end, unchecked, f->addrs, f->naddrs, k };
        s_npos = 0; x.n = 0;
        size_t c0 = x.cold_words;
        if (xl_translate(&x, &xf) < 0) continue;
        size_t end = x.n - (x.cold_words - c0);
        if (getenv("XT_SIZES")) { static FILE *sf; if (!sf) sf = fopen(getenv("XT_SIZES"), "w"); fprintf(sf, "%08x %zu %zu\n", f->start, x.n, end); }
        uint32_t entries = hget(f->start);
        if (getenv("XT_DUMP") && strtoul(getenv("XT_DUMP"), 0, 16) == f->start) {
            FILE *o = fopen("/tmp/xt/dump.bin", "wb"); fwrite(x.code, 4, x.n, o); fclose(o);
            o = fopen("/tmp/xt/dump.map", "w");
            for (int j = 0; j < s_npos; j++) fprintf(o, "%08x %zx %u\n", s_g[j], s_pos[j] * 4, hget(s_g[j]));
            fprintf(o, "end %zx entries %u\n", end * 4, entries); fclose(o);
        }
        fs[k].f = f->start;
        /* prologue: after the C entry up to the first instruction; the last
         * instruction's range also holds the epilogue (weighted by its runs) */
        for (size_t q = XL_CENTRY_WORDS; q < (s_npos ? s_pos[0] : end); q++) { int c = classify(x.code[q]); pro[c] += entries; fs[k].w[c] += entries; }
        if (getenv("XT_LINES")) {             /* executed ARM words: function, word offset, runs (hot part only) */
            static FILE *lf; if (!lf) lf = fopen(getenv("XT_LINES"), "w");
            fprintf(lf, "F %08x %zu %zu %u\n", f->start, x.n, end, entries);
            for (int j = 0; j < s_npos; j++) { uint32_t runs = hget(s_g[j]); if (runs) fprintf(lf, "%zu %zu %u\n", s_pos[j], j + 1 < s_npos ? s_pos[j + 1] : end, runs); }
        }
        for (int j = 0; j < s_npos; j++) {
            uint32_t runs = hget(s_g[j]);
            if (!runs) continue;
            size_t a = s_pos[j], b = j + 1 < s_npos ? s_pos[j + 1] : end;
            for (size_t q = a; q < b; q++) {
                uint32_t w = x.code[q];
                int c = classify(w); tot[c] += runs; fs[k].w[c] += runs;
                if (c == K_ALU && ((w >> 25) & 7) <= 1) {
                    int dop = (w >> 21) & 15, copy = dop == 13 && !(w >> 25 & 1) && (w & 0xFF0) == 0;
                    alu_op[dop][copy] += runs;
                    if (copy && s_byop) { ppc_insn pi; const uint8_t *gp_ = gp(s_g[j]); ppc_decode((uint32_t)gp_[0] << 24 | (uint32_t)gp_[1] << 16 | (uint32_t)gp_[2] << 8 | gp_[3], s_g[j], &pi); s_byop[pi.op] += runs; }
                    if (dop == 14 && s_bicop) { ppc_insn pi; const uint8_t *gp_ = gp(s_g[j]); ppc_decode((uint32_t)gp_[0] << 24 | (uint32_t)gp_[1] << 16 | (uint32_t)gp_[2] << 8 | gp_[3], s_g[j], &pi); s_bicop[pi.op] += runs; }
                }
            }
        }
        for (int c = 0; c < K_N; c++) fs[k].tot += fs[k].w[c];
    }
    double all = 0;
    for (int c = 0; c < K_N; c++) all += tot[c] + pro[c];
    printf("ARM instructions run: %.0f (prologues %.1f%%)\n", all, 100.0 * (all - 0) / all - 100.0 * (all - 0) / all + 0);
    double p = 0; for (int c = 0; c < K_N; c++) p += pro[c];
    printf("  of which in prologues: %.1f%%\n", 100.0 * p / all);
    for (int c = 0; c < K_N; c++) printf("  %-22s %6.2f%%   (prologue %5.2f%%)\n", k_name[c], 100.0 * (tot[c] + pro[c]) / all, 100.0 * pro[c] / all);
    printf("  alu by opcode:");
    for (int d = 0; d < 16; d++) for (int cp = 0; cp < 2; cp++) if (alu_op[d][cp] / all > 0.002) printf(" %s%s %.1f%%", dp_name[d], cp ? "(copy)" : "", 100.0 * alu_op[d][cp] / all);
    printf("\n");
    if (s_byop) for (int w2 = 0; w2 < 2; w2++) {
        double *v = w2 ? s_bicop : s_byop;
        printf("  %s by guest op:", w2 ? "bic" : "copies");
        for (int rep = 0; rep < 12; rep++) {
            int best = -1;
            for (int q = 0; q < 1024; q++) if (v[q] > 0 && (best < 0 || v[q] > v[best])) best = q;
            if (best < 0) break;
            printf(" %s %.2f%%", ppc_op_name(best), 100.0 * v[best] / all);
            v[best] = 0;
        }
        printf("\n");
    }
    qsort(fs, (size_t)ana.nfuncs, sizeof *fs, cmpf);
    int top = argc > 7 ? atoi(argv[7]) : 12;
    for (int k = 0; k < top; k++) {
        printf("%08x %5.2f%%:", fs[k].f, 100.0 * fs[k].tot / all);
        for (int c = 0; c < K_N; c++) if (fs[k].w[c] / fs[k].tot > 0.03) printf(" %s %.0f%%", k_name[c], 100.0 * fs[k].w[c] / fs[k].tot);
        printf("\n");
    }
    return 0;
}
