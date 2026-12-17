/* ARM words the translator emits per guest instruction, for every function
 * (no code is run): joined with a profile's run counts by
 * tools/xl_profile.py, it gives the dynamic instruction count of a
 * translator version without running the game again.
 *   static_cost main.dol out.txt [REL BASE BSS] [nofpr]
 * out.txt: "guest func op words" per instruction, and "prologue func words"
 * for each function's entry and exit code. */
#include "analyze.h"
#include "rel.h"
#include "summary.h"
#include "xlate.h"
#include "ppc.h"
#include "game_kinds.h"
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
static int callsum(void *u, uint32_t a, xl_callsum *o) { (void)u; const xa_func *f = xa_find(&ana, a); if (!f) return 0; xt_callsum_of(&summ[f - ana.funcs], o); return 1; }
static int jumptable(void *u, uint32_t b, const uint32_t **t) { (void)u; const xa_jt *j = xa_jumptable(&ana, b); if (!j) return 0; *t = j->targets; return j->n; }

int main(int argc, char **argv) {
    size_t n; uint8_t *dol = slurp(argv[1], &n);
    xl_dol_sections(dol, n, &in, NULL, NULL);
    static uint32_t funcs[4]; int nf = 0;
    if (argc > 5) {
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
    /* dummy host addresses: only the code size matters here (two-word constants) */
    xl_env env = { .gk_mem_ptr = 0x81234567u, .irq_flag_ptr = 0x81234568u, .fn_irq = 0x81000001u, .fn_idle = 0x81000003u,
                   .fn_call = 0x81000005u, .fn_jump = 0x81000007u, .fn_idiv = 0x81000009u, .fn_udiv = 0x8100000Bu,
                   .fn_slow_r8 = 0x8100000Du, .fn_slow_r16 = 0x8100000Fu, .fn_slow_r32 = 0x81000011u,
                   .fn_slow_w8 = 0x81000013u, .fn_slow_w16 = 0x81000015u, .fn_slow_w32 = 0x81000017u };
    for (int h = 0; h < XH_COUNT; h++) env.helper[h] = 0x81100001u + 2u * (uint32_t)h;
    xl_ctx x = { .env = &env, .guest_ptr = gp, .resolve = resolve, .callsum = callsum, .jumptable = jumptable };
    x.prof_base = 0x90000000u;
    x.no_fpr_cache = argc > 6 && strstr(argv[6], "nofpr") != NULL;
    x.no_flag_fusion = argc > 6 && strstr(argv[6], "noflags") != NULL;
    x.no_cr_elim = argc > 6 && strstr(argv[6], "nocr") != NULL;
    if (argc > 6 && strstr(argv[6], "nosumm")) x.callsum = NULL;
    FILE *o = fopen(argv[2], "w");
    long total = 0;
    for (int k = 0; k < ana.nfuncs; k++) {
        const xa_func *f = &ana.funcs[k];
        int unchecked = 0;                                   /* XT_UNCHECKED="lo-hi,lo-hi,..." (the config's ranges) */
        for (const char *u = getenv("XT_UNCHECKED"); u && *u;) {
            char *e; uint32_t lo = (uint32_t)strtoul(u, &e, 16), hi = (uint32_t)strtoul(e + 1, &e, 16);
            if (f->start >= lo && f->start < hi) unchecked = 1;
            u = *e ? e + 1 : e;
        }
        xl_func xf = { f->start, f->end, unchecked, f->addrs, f->naddrs };
        size_t n0 = x.n, p0 = x.nprof, c0 = x.cold_words;
        if (xl_translate(&x, &xf) < 0) { fprintf(stderr, "%08x refused: %s\n", f->start, x.error); continue; }
        size_t inner = 0;
        for (size_t j = p0; j < x.nprof; j++) {
            inner += x.prof[j].words;
            fprintf(o, "%08x %08x %s %u\n", x.prof[j].guest, f->start, ppc_op_name(x.prof[j].op), x.prof[j].words);
        }
        /* entry and exit code, minus the block counters (5 words each) */
        uint32_t nb = x.prof[x.nprof - 1].block - x.prof[p0].block + 1;
        long cold = (long)(x.cold_words - c0);                /* out-of-line slow paths: not run normally */
        long extra = (long)(x.n - n0) - (long)inner - 5L * nb - cold - XL_CENTRY_WORDS;   /* calls use the fast entry */
        fprintf(o, "prologue %08x %ld\n", f->start, extra);
        total += (long)(x.n - n0) - 5L * nb;
        x.n = 0;
    }
    fclose(o);
    fprintf(stderr, "%d functions, %ld ARM words without the counters\n", ana.nfuncs, total);
    return 0;
}
