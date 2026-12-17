/* Compares the C saved-register clobbers (summary.c) with the Python ones
 * (recomp.py with GK_CLOB_DUMP=file):
 *   clob_test main.dol clob.txt REL BASE BSS HOOK,HOOK,... SAVEPOINT,... */
#include "analyze.h"
#include "rel.h"
#include "summary.h"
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
static uint32_t hooks[16], saves[16]; static int nh, ns;
static int hooked(void *u, uint32_t a) { (void)u; for (int k = 0; k < nh; k++) if (hooks[k] == a) return 1; return 0; }
static int savepoint(void *u, uint32_t a) { (void)u; for (int k = 0; k < ns; k++) if (saves[k] == a) return 1; return 0; }
static void parse_list(const char *s, uint32_t *out, int *n) { char *e; while (*s) { out[(*n)++] = (uint32_t)strtoul(s, &e, 16); s = *e ? e + 1 : e; } }

int main(int argc, char **argv) {
    size_t n; uint8_t *dol = slurp(argv[1], &n);
    xl_dol_sections(dol, n, &in, NULL, NULL);
    size_t rn; uint8_t *raw = slurp(argv[3], &rn);
    static xl_rel rel; xl_link_rel(raw, rn, (uint32_t)strtoul(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), &rel);
    static uint32_t funcs[4]; int nf = 0;
    for (int k = 0; k < rel.nsec; k++) in.sec[in.nsec++] = rel.sec[k];
    for (int e = 0; e < 3; e++) if (rel.entries[e]) funcs[nf++] = rel.entries[e];
    in.functions = funcs; in.nfunctions = nf;
    parse_list(argv[6], hooks, &nh); parse_list(argv[7], saves, &ns);
    xa_result r; xa_run(&in, &r);
    uint64_t *clob = calloc((size_t)r.nfuncs, 8);
    xs_input xi = { &r, gp, hooked, savepoint, NULL };
    xs_clobbers(&xi, clob);
    /* python: name regs... or ALL; functions not listed have 0 */
    uint64_t *py = calloc((size_t)r.nfuncs, 8);
    FILE *f = fopen(argv[2], "r"); char line[2048];
    while (fgets(line, sizeof line, f)) {
        unsigned a; if (sscanf(line, "f_%x", &a) != 1) continue;
        const xa_func *fn = xa_find(&r, a);
        if (!fn) { printf("python has %08X, C does not\n", a); continue; }
        int k = (int)(fn - r.funcs);
        if (strstr(line, " ALL")) { py[k] = XS_NONVOL; continue; }
        for (char *p = strchr(line, ' '); p && *p; ) {
            while (*p == ' ') p++;
            if (*p == 'r') py[k] |= 1ull << atoi(p + 1);
            if (*p == 'f') py[k] |= 1ull << (32 + atoi(p + 1));
            while (*p && *p != ' ' && *p != '\n') p++;
            if (*p == '\n') break;
        }
    }
    int bad = 0;
    for (int k = 0; k < r.nfuncs; k++) if (py[k] != clob[k] && bad++ < 10)
        printf("%08X: python %016llX C %016llX\n", r.funcs[k].start, (unsigned long long)py[k], (unsigned long long)clob[k]);
    int nall = 0; for (int k = 0; k < r.nfuncs; k++) nall += clob[k] == XS_NONVOL;
    printf("clobbers: %d functions, %d differ, %d clobber all saved registers\n", r.nfuncs, bad, nall);
    return bad != 0;
}
