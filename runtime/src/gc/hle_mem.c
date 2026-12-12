/* Host versions of the SDK's byte-copy and fill loops (memmove's core at
 * 0x800031EC and __fill_mem at 0x80003130 in this game): recompiled, they move
 * one byte per iteration with a bounds check on every access; here they are a
 * host memmove / memset when the whole range is in main RAM. Hooked with the
 * '@abi' suffix: like the originals they change only volatile registers. */
#include "gc.h"

static int in_ram(uint32_t ea, uint32_t n) {
    uint32_t p = ea & 0x3FFFFFFFu;
    return p < GK_MEM1_SIZE && n <= GK_MEM1_SIZE - p;
}

/* r3 = destination, r4 = source, r5 = count; overlapping ranges are fine */
void hle_memmove(CPU *restrict c) {
    uint32_t d = c->r[3], s = c->r[4], n = c->r[5];
    if (n) {
        if (in_ram(d, n) && in_ram(s, n)) memmove(gk_mem + (d & 0x3FFFFFFFu), gk_mem + (s & 0x3FFFFFFFu), n);
        else if (s < d) for (uint32_t i = n; i-- > 0; ) MW8(d + i, MR8(s + i));
        else for (uint32_t i = 0; i < n; i++) MW8(d + i, MR8(s + i));
    }
    c->r[4] = s + n - 1; c->r[6] = d + n - 1; c->r[5] = 0;   /* what the loop leaves */
}

/* r3 = destination, r4 = byte value, r5 = count */
void hle_fill_mem(CPU *restrict c) {
    uint32_t d = c->r[3], n = c->r[5];
    uint8_t v = (uint8_t)c->r[4];
    if (n) {
        if (in_ram(d, n)) memset(gk_mem + (d & 0x3FFFFFFFu), v, n);
        else for (uint32_t i = 0; i < n; i++) MW8(d + i, v);
    }
}
