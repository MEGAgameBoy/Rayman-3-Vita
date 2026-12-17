/* Compares the C function discovery with the Python one's output:
 *   analyze_test main.dol functions.txt jumptables.txt [REL BASE BSS]... */
#include "analyze.h"
#include "rel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(*n);
    if (fread(d, 1, *n, f) != *n) { fclose(f); return NULL; }
    fclose(f);
    return d;
}

int main(int argc, char **argv) {
    size_t n;
    uint8_t *dol = slurp(argv[1], &n);
    if (!dol) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    xa_input in; memset(&in, 0, sizeof in);
    xl_dol_sections(dol, n, &in, NULL, NULL);
    uint32_t funcs[16]; int nf = 0;
    xl_rel rels[4]; int nr = 0;
    for (int k = 4; k + 2 < argc; k += 3) {
        size_t rn; uint8_t *raw = slurp(argv[k], &rn);
        if (!raw || xl_link_rel(raw, rn, (uint32_t)strtoul(argv[k + 1], 0, 0), (uint32_t)strtoul(argv[k + 2], 0, 0), &rels[nr])) {
            fprintf(stderr, "REL %s: %s\n", argv[k], raw ? rels[nr].error : "unreadable"); return 2;
        }
        for (int s = 0; s < rels[nr].nsec; s++) in.sec[in.nsec++] = rels[nr].sec[s];
        for (int e = 0; e < 3; e++) if (rels[nr].entries[e]) funcs[nf++] = rels[nr].entries[e];
        nr++;
    }
    in.functions = funcs; in.nfunctions = nf;
    xa_result r;
    clock_t t0 = clock();
    xa_run(&in, &r);
    printf("%d functions, %d jump tables, %d iterations%s, %.2fs\n", r.nfuncs, r.njts, r.iterations,
           r.converged ? "" : " (did not converge)", (double)(clock() - t0) / CLOCKS_PER_SEC);
    /* functions.txt: start end naddrs nchunks unchecked hooked */
    FILE *f = fopen(argv[2], "r");
    char line[256]; int k = 0, bad = 0, total = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned s, e, na, nc, u, h;
        if (sscanf(line, "%x %x %u %u %u %u", &s, &e, &na, &nc, &u, &h) != 6) continue;
        total++;
        const xa_func *fn = xa_find(&r, s);
        if (!fn || fn->end != e || (unsigned)fn->naddrs != na || (unsigned)fn->nchunks != nc) {
            if (bad++ < 10) printf("mismatch %08X: python end %08X n %u chunks %u, C %s %08X n %d chunks %d\n", s, e, na, nc,
                                   fn ? "" : "missing", fn ? fn->end : 0, fn ? fn->naddrs : 0, fn ? fn->nchunks : 0);
        }
        k++;
    }
    fclose(f);
    printf("functions: python %d, C %d, mismatches %d\n", total, r.nfuncs, bad);
    f = fopen(argv[3], "r");
    int jbad = 0, jtotal = 0;
    static char big[1 << 16];
    while (fgets(big, sizeof big, f)) {
        char *p = big; unsigned b = (unsigned)strtoul(p, &p, 16);
        const xa_jt *j = xa_jumptable(&r, b);
        jtotal++;
        int m = 0, okk = j != NULL;
        while (okk) {
            while (*p == ' ') p++;
            if (*p == '\n' || !*p) break;
            unsigned t = (unsigned)strtoul(p, &p, 16);
            if (m >= j->n || j->targets[m] != t) okk = 0;
            m++;
        }
        if (okk && m != j->n) okk = 0;
        if (!okk && jbad++ < 5) printf("jump table mismatch at %08X\n", b);
    }
    printf("jump tables: python %d, C %d, mismatches %d\n", jtotal, r.njts, jbad);
    return bad || jbad;
}
