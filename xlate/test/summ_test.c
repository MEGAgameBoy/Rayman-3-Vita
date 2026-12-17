/* The call summaries (summary.h) against the generated C's (recomp.py with
 * GK_UC_DUMP=file: "f_ADDR U W UC" as hex, GPRs in bits 0-31, ps0 32-63,
 * CR 64-71, ps1 96-127; CR fields are not compared).
 *   summ_test main.dol dump.txt [REL BASE BSS] */
#include "analyze.h"
#include "rel.h"
#include "summary.h"
#include "xlate.h"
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
static const uint8_t *gp(uint32_t a) {
    for (int k = 0; k < in.nsec; k++)
        if (in.sec[k].data && a >= in.sec[k].addr && a - in.sec[k].addr < in.sec[k].size) return in.sec[k].data + (a - in.sec[k].addr);
    static const uint8_t z[4];
    return z;
}
static void parse(const char *h, xs_regs *r) {     /* 128-bit hex */
    char buf[64]; size_t n = strlen(h);
    memset(buf, '0', 32); buf[32] = 0;
    memcpy(buf + 32 - n, h, n);
    uint32_t w[4];
    for (int k = 0; k < 4; k++) { char t[9]; memcpy(t, buf + 8 * (3 - k), 8); t[8] = 0; w[k] = (uint32_t)strtoul(t, NULL, 16); }
    r->g = w[0]; r->f0 = w[1]; r->f1 = w[3];
}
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
    static xa_result ana;
    xa_run(&in, &ana);
    xs_summary *s = calloc((size_t)ana.nfuncs, sizeof *s);
    xs_regs *gl = calloc((size_t)ana.nfuncs, sizeof *gl);
    xs_sum_input si = { &ana, gp, xt_game_kind, NULL, gl };
    xs_summaries(&si, s);
    if (argc > 6) {                       /* GK_GU_DUMP file: "f_ADDR r14 f20 ..." (without r2, r13) */
        FILE *g = fopen(argv[6], "r");
        char line[4096]; int gbad = 0;
        uint8_t *seen = calloc((size_t)ana.nfuncs, 1);
        while (fgets(line, sizeof line, g)) {
            char *tok = strtok(line, " \n");
            const xa_func *af = xa_find(&ana, (uint32_t)strtoul(tok + 2, NULL, 16));
            if (!af) continue;
            xs_regs py = { 0, 0, 0 };
            while ((tok = strtok(NULL, " \n"))) {
                if (tok[0] == 'r') py.g |= 1u << atoi(tok + 1);
                else if (tok[0] == 'f') py.f0 |= 1u << atoi(tok + 1);
            }
            int k = (int)(af - ana.funcs); seen[k] = 1;
            xs_regs c = gl[k]; c.g &= ~((1u << 2) | (1u << 13)); c.f1 = 0;
            if (c.g != py.g || c.f0 != py.f0) { if (gbad < 20) printf("GU %08X: py %08X %08X c %08X %08X\n", af->start, py.g, py.f0, c.g, c.f0); gbad++; }
        }
        for (int k = 0; k < ana.nfuncs; k++) {
            xs_regs c = gl[k]; c.g &= ~((1u << 2) | (1u << 13));
            if (!seen[k] && (c.g || c.f0)) { if (gbad < 20) printf("GU %08X: py none, c %08X %08X\n", ana.funcs[k].start, c.g, c.f0); gbad++; }
        }
        printf("GU: %d differ\n", gbad);
    }
    FILE *f = fopen(argv[2], "r");
    char name[64], hu[64], hw[64], huc[64];
    int seen = 0, bad = 0;
    while (fscanf(f, "%63s %63s %63s %63s", name, hu, hw, huc) == 4) {
        uint32_t a = (uint32_t)strtoul(name + 2, NULL, 16);
        const xa_func *af = xa_find(&ana, a);
        if (!af) { printf("%s: not found\n", name); bad++; continue; }
        const xs_summary *o = &s[af - ana.funcs];
        xs_regs u, w, uc;
        parse(hu, &u); parse(hw, &w); parse(huc, &uc);
        seen++;
        #define D(x, y, what) if (x.g != y.g || x.f0 != y.f0 || x.f1 != y.f1) { \
            if (bad < 30) printf("%s %s: py %08X %08X %08X  c %08X %08X %08X\n", name, what, x.g, x.f0, x.f1, y.g, y.f0, y.f1); bad++; }
        D(u, o->u, "U") else D(w, o->w, "W") else D(uc, o->uc, "UC")
    }
    printf("%d functions compared, %d differ\n", seen, bad);
    return bad != 0;
}
