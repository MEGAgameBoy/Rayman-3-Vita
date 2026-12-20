/* Lays out the translated code as xl_boot.c does on the device (every
 * function in analysis order, no thunks), to place a crash address found in
 * a core dump: writes code.bin (the words) and pos.txt ("word guest func"
 * for each instruction's first word).
 *   xl_locate main.dol outdir REL BASE BSS
 * XT_UNCHECKED="lo-hi,..." as for static_cost. */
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


static FILE *s_pos;
static uint32_t s_fn;
static void on_insn(void *u, uint32_t g, size_t pos) { (void)u; if (s_pos) fprintf(s_pos, "%zu %08x %08x\n", pos, g, s_fn); }
int main(int argc, char **argv) {
    size_t n; uint8_t *dol = slurp(argv[1], &n);
    xl_dol_sections(dol, n, &in, NULL, NULL);
    static uint32_t funcs[4]; int nf = 0;
    size_t rn; uint8_t *raw = slurp(argv[3], &rn);
    static xl_rel rel;
    xl_link_rel(raw, rn, (uint32_t)strtoul(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), &rel);
    for (int k = 0; k < rel.nsec; k++) in.sec[in.nsec++] = rel.sec[k];
    for (int e = 0; e < 3; e++) if (rel.entries[e]) funcs[nf++] = rel.entries[e];
    in.functions = funcs; in.nfunctions = nf;
    xa_run(&in, &ana);
    summ = calloc((size_t)ana.nfuncs, sizeof *summ);
    xs_sum_input si = { &ana, gp, xt_game_kind, NULL, NULL };
    xs_summaries(&si, summ);
    xl_env env = { .gk_mem_ptr = 0x81234567u, .fn_irq = 0x81000001u, .fn_idle = 0x81000003u,
                   .fn_call = 0x81000005u, .fn_jump = 0x81000007u, .fn_idiv = 0x81000009u, .fn_udiv = 0x8100000Bu,
                   .fn_slow_r8 = 0x8100000Du, .fn_slow_r16 = 0x8100000Fu, .fn_slow_r32 = 0x81000011u,
                   .fn_slow_w8 = 0x81000013u, .fn_slow_w16 = 0x81000015u, .fn_slow_w32 = 0x81000017u };
    for (int h = 0; h < XH_COUNT; h++) env.helper[h] = 0x81100001u + 2u * (uint32_t)h;
    xl_ctx x = { .env = &env, .guest_ptr = gp, .resolve = resolve, .callsum = callsum, .jumptable = jumptable, .on_insn = getenv("XL_NOPOS") ? NULL : on_insn };
    char path[512];
    snprintf(path, sizeof path, "%s/pos.txt", argv[2]); s_pos = fopen(path, "w");
    const char *un = getenv("XT_UNCHECKED");
    /* the device's code order: XT_HOTFILE lists the [layout] hot functions
     * (one hex address per line), placed first as xl_boot does */
    int *order = malloc(((size_t)ana.nfuncs + 1) * sizeof *order), norder = 0;
    uint8_t *placed = calloc((size_t)ana.nfuncs + 1, 1);
    FILE *hf = getenv("XT_HOTFILE") ? fopen(getenv("XT_HOTFILE"), "r") : NULL;
    unsigned ha;
    while (hf && fscanf(hf, "%x", &ha) == 1)
        for (int k = 0; k < ana.nfuncs; k++) if (ana.funcs[k].start == ha && !placed[k]) { placed[k] = 1; order[norder++] = k; break; }
    if (hf) fclose(hf);
    for (int k = 0; k < ana.nfuncs; k++) if (!placed[k]) order[norder++] = k;
    for (int o = 0; o < ana.nfuncs; o++) {
        int k = order[o];
        const xa_func *f = &ana.funcs[k];
        int unchecked = 0;
        for (const char *p = un; p && *p;) {
            unsigned long lo = strtoul(p, (char **)&p, 16), hi = 0;
            if (*p == '-') hi = strtoul(p + 1, (char **)&p, 16);
            if (f->start >= lo && f->start < hi) unchecked = 1;
            if (*p == ',') p++; else break;
        }
        xl_func xf = { f->start, f->end, unchecked, f->addrs, f->naddrs };
        s_fn = f->start;
        if (s_pos) fprintf(s_pos, "%zu fn %08x\n", x.n, f->start);
        if (xl_translate(&x, &xf) < 0) {
            fprintf(stderr, "%08x refused: %s\n", f->start, x.error);
            for (int w = 0; w < 5; w++) { if (x.n == x.cap) { x.cap = x.cap * 2 + 1024; x.code = realloc(x.code, x.cap * 4); } x.code[x.n++] = 0; }
        }
    }
    snprintf(path, sizeof path, "%s/code.bin", argv[2]);
    FILE *o = fopen(path, "wb"); if (o) { fwrite(x.code, 4, x.n, o); fclose(o); } if (s_pos) fclose(s_pos);
    printf("%zu words\n", x.n);
    return 0;
}
