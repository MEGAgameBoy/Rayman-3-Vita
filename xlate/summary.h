/* Which of the ABI's saved registers each function may leave changed: a C
 * port of the GPR and FPR parts of tools/gekkorecomp/codegen.py's reg_facts and
 * clobber_sets, with the same assumptions (a function that stores a register
 * restores it before it returns). The translator uses it as the generated C
 * does: after a call it reloads only the volatile registers and those the
 * callee may change. */
#pragma once
#include <stdint.h>
#include "analyze.h"

#define XS_NONVOL_GPR (0xFFFFC000u | (1u << 2) | (1u << 13))
#define XS_NONVOL_FPR 0xFFFFC000u                  /* f14-f31 (ps0) */
#define XS_NONVOL ((uint64_t)XS_NONVOL_FPR << 32 | XS_NONVOL_GPR)

typedef struct {
    const xa_result *ana;
    const uint8_t *(*guest_ptr)(uint32_t addr);
    int (*hooked)(void *user, uint32_t start);       /* replaced by host code (not an @abi hook) */
    int (*savepoint)(void *user, uint32_t addr);
    void *user;
} xs_input;

/* clob[k] for ana->funcs[k]: GPRs r2, r13, r14-r31 in the low word, FPRs
 * f14-f31 (ps0) in the high word (XS_NONVOL = all of them) */
void xs_clobbers(const xs_input *in, uint64_t *clob);

/* Call summaries: a C port of codegen.py's reg_refs / call_summaries over
 * GPRs and FPR lanes (CR fields are left out: the translator keeps them in
 * the struct). Per function: U, the registers it or anything it calls may
 * read or write; W, those it may leave changed in the struct; UC, those a
 * call site must have in the struct before the call (U less the preserved
 * registers it saves and restores, plus W and r1, r2, r13). */
typedef struct { uint32_t g, f0, f1; } xs_regs;   /* GPRs, frN.ps0, frN.ps1 */
/* lr: the function (or a function it jumps on to) may use the LR value its
 * caller set for more than saving it in its stack frame and returning, so
 * a bl to it must set LR (the translator returns through the host stack) */
typedef struct { xs_regs u, w, uc; int all; int lr; } xs_summary;
enum { XS_PLAIN, XS_HOOK, XS_HOOK_ABI, XS_EXACT, XS_CTX_SAVE, XS_CTX_LOAD };
typedef struct {
    const xa_result *ana;
    const uint8_t *(*guest_ptr)(uint32_t addr);
    /* XS_*: what replaces the function (XS_EXACT fills *u and *w) */
    int (*kind)(void *user, uint32_t start, xs_regs *u, xs_regs *w);
    void *user;
    xs_regs *gu_local;            /* tests: each function's own reads of preserved registers it does not save */
} xs_sum_input;
void xs_summaries(const xs_sum_input *in, xs_summary *out);
