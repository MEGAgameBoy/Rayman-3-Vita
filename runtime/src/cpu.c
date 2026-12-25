/* Generic CPU-side runtime shared by the GameCube runtime and the tests. */
#include "gekko.h"
#include <stdio.h>
#include <stdlib.h>

/* Quantization scales: 6-bit signed exponent. Loads multiply by 2^-s,
 * stores by 2^s. */
#define Q(s) ((s) < 32 ? (float)(1.0 / (double)(1ull << (s))) : (float)(double)(1ull << (64 - (s))))
#define P(s) ((s) < 32 ? (float)(double)(1ull << (s)) : (float)(1.0 / (double)(1ull << (64 - (s)))))
#define R8(M, b) M(b), M(b + 1), M(b + 2), M(b + 3), M(b + 4), M(b + 5), M(b + 6), M(b + 7)
const float gk_dequant[64] = { R8(Q, 0), R8(Q, 8), R8(Q, 16), R8(Q, 24), R8(Q, 32), R8(Q, 40), R8(Q, 48), R8(Q, 56) };
const float gk_quant[64]   = { R8(P, 0), R8(P, 8), R8(P, 16), R8(P, 24), R8(P, 32), R8(P, 40), R8(P, 48), R8(P, 56) };

uint32_t gk_trace_ring[1024];
uint32_t gk_trace_pos;

/* Print the most recent distinct function entries (newest first). */
void gk_trace_dump(void (*out)(const char *fmt, ...), int n) {
    uint32_t pos = gk_trace_pos, last = 0;
    char line[256]; int len = 0, shown = 0;
    for (uint32_t k = 1; k <= 1024 && shown < n; k++) {
        uint32_t a = gk_trace_ring[(pos - k) & 1023];
        if (!a || a == last) continue;
        last = a;
        len += snprintf(line + len, sizeof line - (size_t)len, " %08x", (unsigned)a);
        shown++;
        if (len > 200 || shown == n) { out("calls:%s", line); len = 0; }
    }
}

/* Indirect calls (function pointers, C++ virtual calls) look the target up;
 * a direct-mapped cache in front of the binary search. */
#define LOOKUP_CACHE 4096
static struct { uint32_t addr; gk_func fn; } s_lcache[LOOKUP_CACHE];

gk_func gk_lookup(uint32_t addr) {
#ifndef GK_FLAT_MEMORY
    if (addr < GK_MEM1_SIZE) addr |= 0x80000000u;   /* physical alias of MEM1 code */
#endif
    uint32_t h = (addr >> 2) & (LOOKUP_CACHE - 1);
    if (s_lcache[h].addr == addr && s_lcache[h].fn) return s_lcache[h].fn;
    uint32_t lo = 0, hi = gk_func_count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) >> 1;
        uint32_t a = gk_func_table[mid].addr;
        if (a == addr) { s_lcache[h].addr = addr; s_lcache[h].fn = gk_func_table[mid].fn; return s_lcache[h].fn; }
        if (a < addr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

void gk_unresolved(CPU* restrict c, uint32_t addr, const char *what);

uint32_t gk_icalls;                     /* stats: indirect calls */
extern uint32_t *gc_prof_counts; extern int gc_prof_n;
void gk_call(CPU* restrict c, uint32_t addr) {
    gk_icalls++;
    if (gc_prof_counts) ((volatile uint32_t *)gk_mem)[-10] = (uint32_t)gc_prof_n + 3;   /* time profile: the lookup */
    gk_func fn = gk_lookup(addr);
    if (GK_LIKELY(fn != NULL)) { fn(c); return; }
    gk_unresolved(c, addr, "call");
}

/* Neither of a call site's last two targets matched (gekko.h): look it up and
 * keep it as the newest. */
uint32_t gk_icall_hits;
void gk_call_miss(CPU* restrict c, uint32_t addr, gk_call_site *s) {
    gk_icalls++;
    if (gc_prof_counts) ((volatile uint32_t *)gk_mem)[-10] = (uint32_t)gc_prof_n + 3;
    gk_func f = gk_lookup(addr);
    if (GK_LIKELY(f != NULL)) {
        s->k1 = s->k0; s->f1 = s->f0;
        s->f0 = f; s->k0 = addr;
        f(c);
        return;
    }
    gk_unresolved(c, addr, "call");
}

void gk_jump(CPU* restrict c, uint32_t addr) {
    gk_func fn = gk_lookup(addr);
    if (GK_LIKELY(fn != NULL)) { fn(c); return; }
    gk_unresolved(c, addr, "jump");
}

/* Reciprocal estimates. Hardware returns table-based estimates accurate to
 * ~1/4096 (fres) and ~1/4096 (frsqrte); exact values are a strict
 * improvement for game math and keep the runtime simple. */
double gk_fres(double b) { return GK_FS(1.0 / b); }
double gk_frsqrte(double b) { return 1.0 / sqrt(b); }

void gk_set_fpscr(CPU* c, uint32_t v) {
    c->fpscr = v & ~0x60000000u;   /* FEX/VX are summary bits, recomputed by hw */
}

void gk_dcbz(CPU* restrict c, uint32_t ea) {
    (void)c;
    for (int i = 0; i < 32; i += 8) MW64(ea + i, 0);
}

void gk_dcbi(CPU* restrict c, uint32_t ea) { (void)c; (void)ea; }

void gk_lswi(CPU* restrict c, int rd, uint32_t ea, uint32_t nb) {
    int r = (rd - 1) & 31;
    for (uint32_t i = 0; i < nb; i++) {
        int pos = (int)(i % 4);
        if (pos == 0) { r = (r + 1) & 31; c->r[r] = 0; }
        c->r[r] |= (uint32_t)MR8(ea + i) << (24 - 8 * pos);
    }
}

void gk_stswi(CPU* restrict c, int rs, uint32_t ea, uint32_t nb) {
    int r = rs;
    for (uint32_t i = 0; i < nb; i++) {
        int sh = 24 - 8 * (int)(i % 4);
        if (i && i % 4 == 0) r = (r + 1) & 31;
        MW8(ea + i, (uint8_t)(c->r[r] >> sh));
    }
}
