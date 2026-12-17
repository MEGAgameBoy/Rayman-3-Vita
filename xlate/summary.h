/* Which of the ABI's saved registers each function may leave changed: a C
 * port of the GPR part of tools/gekkorecomp/codegen.py's reg_facts and
 * clobber_sets, with the same assumptions (a function that stores a register
 * restores it before it returns). The translator uses it as the generated C
 * does: after a call it reloads only the volatile registers and those the
 * callee may change. */
#pragma once
#include <stdint.h>
#include "analyze.h"

#define XS_NONVOL_GPR (0xFFFFC000u | (1u << 2) | (1u << 13))

typedef struct {
    const xa_result *ana;
    const uint8_t *(*guest_ptr)(uint32_t addr);
    int (*hooked)(void *user, uint32_t start);       /* replaced by host code (not an @abi hook) */
    int (*savepoint)(void *user, uint32_t addr);
    void *user;
} xs_input;

/* clob[k] for ana->funcs[k]: a mask of r2, r13, r14-r31 (XS_NONVOL_GPR = all of them) */
void xs_clobbers(const xs_input *in, uint32_t *clob);
