/* DOL and REL images for the on-device translator: C ports of
 * tools/gekkorecomp/binfile.py's load_dol and link_rel. A REL module is linked
 * at a fixed address exactly as OSLink would link it there, the way the PC
 * builder links it before recompiling. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "analyze.h"

/* Adds the DOL's sections to `in` (data pointers into dol) and sets the entry. */
int xl_dol_sections(const uint8_t *dol, size_t size, xa_input *in, uint32_t *bss_addr, uint32_t *bss_size);

typedef struct {
    uint32_t id, base, bss, size, bss_size;
    uint32_t entries[3];          /* prolog, epilog, unresolved (0 if none) */
    uint8_t *linked;              /* the file linked at base (malloc'd) */
    xa_section sec[16];           /* sections at their linked addresses (bss: data = zeros) */
    int nsec;
    const char *error;
} xl_rel;

int xl_link_rel(const uint8_t *raw, size_t size, uint32_t base, uint32_t bss, xl_rel *out);
void xl_rel_free(xl_rel *r);
