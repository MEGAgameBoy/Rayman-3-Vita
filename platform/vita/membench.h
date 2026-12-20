/* Start-up memory timings and the choice of code memory (membench.c). */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* a memory for translated code: kind 0 a VM block (block = its UID),
 * kind 1 a kubridge RX block */
typedef struct { int kind; int block; uint8_t *base; size_t size; } vita_codemem;

/* timings of the eboot, the code memories, the heap; returns 1 when the
 * translated code should go in ku (else vm). Before vitaGL starts. */
int vita_membench_early(const vita_codemem *vm, const vita_codemem *ku);
/* guest RAM timings (once it exists) */
void vita_membench_guest(uint8_t *guest_ram);
void vita_code_write(const vita_codemem *m, void *dst, const void *src, size_t n);
