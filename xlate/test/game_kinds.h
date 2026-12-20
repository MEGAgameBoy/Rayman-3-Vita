/* The hooks of config/GRHP41.toml (with the film decoder's speed-ups), as
 * the loader's summary_kind() sees them: for the tests' call summaries. */
#pragma once
#include <stdlib.h>
#include "summary.h"
static int xt_game_kind(void *u, uint32_t a, xs_regs *eu, xs_regs *ew) {
    (void)u;
    if (a == 0x800C0900u) return XS_CTX_SAVE;                       /* savepoint (OSSaveContext) */
    if (a == 0x800C0980u) return XS_CTX_LOAD;                       /* hle_OSLoadContext */
    if (a == 0x800031ECu) { *eu = (xs_regs){ 0x78, 0, 0 }; *ew = (xs_regs){ 0x70, 0, 0 }; return XS_EXACT; }  /* memmove */
    if (a == 0x80003130u) { *eu = (xs_regs){ 0x38, 0, 0 }; *ew = (xs_regs){ 0, 0, 0 }; return XS_EXACT; }     /* fill_mem */
    if (a == 0x800C20E8u || a == 0x800C257Cu || a == 0x817F0818u) return XS_HOOK;   /* OSLink, OSUnlink, yuv2rgba (@orig) */
    if (a == 0x801EF300u || a == 0x801EF39Cu || a == 0x801EF538u || a == 0x801EF6E4u || a == 0x801EF214u) {
        *eu = (xs_regs){ 0x78, 0, 0 }; *ew = (xs_regs){ 0, 0, 0 }; return XS_EXACT;   /* the film decoder's */
    }
    return XS_PLAIN;
}
/* xl_callsum from a summary */
static void xt_callsum_of(const xs_summary *s, xl_callsum *out) {
    out->uc_g = s->uc.g; out->w_g = s->w.g; out->uc_l = out->w_l = 0;
    out->lr_free = !s->lr && !getenv("XT_KEEPLR");
    for (int n = 0; n < 32; n++) {
        out->uc_l |= (uint64_t)(s->uc.f0 >> n & 1) << (2 * n) | (uint64_t)(s->uc.f1 >> n & 1) << (2 * n + 1);
        out->w_l |= (uint64_t)(s->w.f0 >> n & 1) << (2 * n) | (uint64_t)(s->w.f1 >> n & 1) << (2 * n + 1);
    }
}
