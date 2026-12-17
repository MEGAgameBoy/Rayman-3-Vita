/* Function discovery for the on-device translator: a C port of
 * tools/gekkorecomp/analyze.py, kept result-for-result identical to it (the
 * test compares both on the player's main.dol), so the Vita translates
 * exactly the functions the PC builder recompiles. */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t addr, size;
    const uint8_t *data;          /* big-endian bytes */
    int code;
} xa_section;

typedef struct {
    xa_section sec[32];
    int nsec;
    uint32_t entry;
    const uint32_t *functions;    /* config: extra starts (REL entry points too) */
    int nfunctions;
    const uint32_t *not_functions;
    int nnot;
    const uint32_t *jt_override;  /* config jump tables: bctr, n, n targets, bctr, ... */
    int njt_override;             /* words in jt_override */
} xa_input;

typedef struct {
    uint32_t start, end;          /* end: exclusive bound of the main range */
    uint32_t *addrs;              /* reachable instructions, sorted */
    int naddrs;
    int nchunks;
} xa_func;

typedef struct {
    uint32_t bctr;
    uint32_t *targets;            /* in table order */
    int n;
} xa_jt;

typedef struct {
    xa_func *funcs;               /* sorted by start */
    int nfuncs;
    xa_jt *jts;                   /* sorted by bctr */
    int njts;
    int iterations;
    int converged;
} xa_result;

int xa_run(const xa_input *in, xa_result *out);       /* 0 on success */
void xa_free(xa_result *r);
const xa_jt *xa_jumptable(const xa_result *r, uint32_t bctr);
const xa_func *xa_find(const xa_result *r, uint32_t start);
