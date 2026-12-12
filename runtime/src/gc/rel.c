/* REL modules: code a game loads from disc at run time and links with OSLink.
 *
 * The recompiler links each known REL at a fixed address (config [[rel]]) and
 * recompiles it with the main executable. At run time the game reads the
 * module into a heap buffer of its own and calls OSLink(module, bss). The
 * hook below recognises the module (id, size, FNV-1a hash of the file), copies
 * it to the address it was recompiled for, and runs the game's own OSLink
 * there with the fixed BSS address, so the relocated module in guest memory is
 * byte-identical to what was recompiled. The game keeps using its buffer
 * pointer: the linked header (prolog/epilog addresses and so on) is copied back
 * into it, and OSUnlink on that pointer is redirected to the real module.
 *
 * The fixed area sits just below the FST/BI2 at the top of MEM1; boot.c lowers
 * the arena so the game's heap never reaches it. */

#include "gc.h"
#include <string.h>

#define MOD_HEADER 0x4Cu          /* OSModuleHeader, version 3 */

static struct { uint32_t game, real; } s_redirect[8];

static uint8_t *gptr(uint32_t a) { return gk_mem + (a & 0x01FFFFFFu); }

static uint32_t fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 0x811C9DC5u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

static const gk_rel_entry *rel_match(uint32_t m) {
    if ((m & 0x01FFFFFFu) >= GK_MEM1_SIZE) return NULL;
    uint32_t id = MR32(m);
    for (uint32_t i = 0; i < gk_rel_count; i++) {
        const gk_rel_entry *e = &gk_rel_table[i];
        if (!e->size || e->id != id || (m & 0x01FFFFFFu) + e->size > GK_MEM1_SIZE) continue;
        if (fnv1a(gptr(m), e->size) == e->fnv) return e;
        host_log("REL: module %u at %08x has the right id but not the recompiled contents", (unsigned)id, (unsigned)m);
    }
    return NULL;
}

uint32_t gc_rel_reserved_low(void) {
    uint32_t low = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < gk_rel_count; i++) {
        const gk_rel_entry *e = &gk_rel_table[i];
        if (!e->size) continue;
        if (e->base < low) low = e->base;
        if (e->bss < low) low = e->bss;
    }
    return low;
}

extern volatile int gc_rel_linked;
void hle_OSLink(CPU *restrict c, gk_func orig) {
    uint32_t m = c->r[3];
    const gk_rel_entry *e = rel_match(m);
    if (!e) {
        host_log("REL: OSLink(%08x): module %u is not one that was recompiled; its code cannot run",
                 (unsigned)m, (unsigned)MR32(m));
        orig(c);
        return;
    }
    if (m != e->base) memmove(gptr(e->base), gptr(m), e->size);
    c->r[3] = e->base;
    c->r[4] = e->bss;
    orig(c);
    if (m != e->base) {
        memcpy(gptr(m), gptr(e->base), MOD_HEADER);      /* linked prolog/epilog etc. */
        int slot = -1;
        for (int i = 0; i < 8; i++) {
            if (s_redirect[i].game == m) { slot = i; break; }
            if (slot < 0 && !s_redirect[i].game) slot = i;
        }
        if (slot >= 0) { s_redirect[slot].game = m; s_redirect[slot].real = e->base; }
    }
    if (c->r[3]) gc_rel_linked++;
    host_log("REL: linked %s (module %u) at %08x, bss %08x -> %s", e->name, (unsigned)e->id,
             (unsigned)e->base, (unsigned)e->bss, c->r[3] ? "ok" : "FAILED");
}

volatile int gc_rel_linked;             /* recompiled modules linked now (the video player): 4:3 output */
void hle_OSUnlink(CPU *restrict c, gk_func orig) {
    uint32_t m = c->r[3];
    if (gc_rel_linked > 0) gc_rel_linked--;
    for (int i = 0; i < 8; i++)
        if (s_redirect[i].game && s_redirect[i].game == m) {
            c->r[3] = s_redirect[i].real;
            s_redirect[i].game = 0;
            break;
        }
    orig(c);
}
