/* Differential test of the on-device translator (xlate/) against the
 * generated C, both built for ARM and run under qemu-arm (or on a device).
 *
 * The reference objects come from the player's own build directory (the
 * generated C of their main.dol); nothing from the game is in this file. See
 * run_tests.sh. For each function the translator accepts, both versions run
 * from the same random CPU states on two copies of guest memory; the CPU
 * struct, guest memory, hardware-register writes and write-gather pipe data
 * must come out identical. Loops end through the interrupt check: the irq
 * flag stays raised and gk_irq() leaves the function after a fixed count, so
 * both versions stop at the same point with every register in the struct. */
#include "gekko.h"
#include "xlate.h"
#include "analyze.h"
#include "rel.h"
#include "summary.h"
#include "game_kinds.h"
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <math.h>

#define MEMSZ (0x02000000u + 64)

/* ---- runtime symbols the generated code uses */
uint8_t *gk_mem;                          /* gk_irq_flag is the word below it: always set here */
gk_gp_ptrs gk_gp;

static sigjmp_buf s_jb;
static int s_irqs, s_irq_limit = 64;
void gk_irq(CPU *restrict c) { (void)c; if (++s_irqs >= s_irq_limit) siglongjmp(s_jb, 1); }
void gk_idle(CPU *restrict c) { (void)c; if (++s_irqs >= s_irq_limit) siglongjmp(s_jb, 1); }

typedef struct { uint32_t size, ea, v; } wlog;
typedef struct { wlog w[256]; int nw; uint8_t pipe[4096]; int flushes; } io_rec;
/* calls out of the function under test are logged as size-0 records (ea = target, v = lr) */
static io_rec s_io[2], *s_cur;

static uint32_t hash32(uint32_t x) { x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16; return x; }
uint8_t  gk_mmio_read8(uint32_t ea)  { return (uint8_t)hash32(ea); }
uint16_t gk_mmio_read16(uint32_t ea) { return (uint16_t)hash32(ea); }
uint32_t gk_mmio_read32(uint32_t ea) { return hash32(ea); }
uint64_t gk_mmio_read64(uint32_t ea) { return (uint64_t)hash32(ea) << 32 | hash32(ea + 4); }
static void wl(uint32_t size, uint32_t ea, uint32_t v) {
    if (s_cur->nw < 256) s_cur->w[s_cur->nw++] = (wlog){ size, ea, v };
}
void gk_mmio_write8(uint32_t ea, uint8_t v)   { wl(1, ea, v); }
void gk_mmio_write16(uint32_t ea, uint16_t v) { wl(2, ea, v); }
void gk_mmio_write32(uint32_t ea, uint32_t v) { wl(4, ea, v); }
void gk_mmio_write64(uint32_t ea, uint64_t v) { wl(8, ea, (uint32_t)v); wl(8, ea, (uint32_t)(v >> 32)); }
void gc_fifo_flush(void) { s_cur->flushes++; gk_gp_wp = s_cur->pipe; }

/* Every guest function is a stub here (run_tests.sh renames the generated
 * definitions to ref_*): it logs the call and changes the volatile registers
 * as a function of the target and the state, the same way for both runs. */
/* the call summaries (summary.h) both sides follow: a stub reads only what
 * its target's summary says a call site stores first (UC) and changes only
 * what it says may change (W), so code that keeps the other registers in
 * host registers across the call sees the same as code that does not */
static int stub_masks(uint32_t target, uint32_t *uc, uint32_t *w);
static int stub_lr_free(uint32_t target);
void xt_stub(CPU *c, uint32_t target) {
    wl(0, target, stub_lr_free(target) ? 0 : c->lr);      /* (a bl to an LR-free callee leaves LR alone) */
    uint32_t uc = ~0u, w = ~0u;
    stub_masks(target, &uc, &w);
    uint32_t r3 = uc >> 3 & 1 ? c->r[3] : 0, r4 = uc >> 4 & 1 ? c->r[4] : 0;
    uint32_t h = hash32(target ^ r3 ^ r4 * 3u);
    if (w & 1) c->r[0] = h;
    if (w >> 3 & 1) c->r[3] = hash32(h + 3);
    if (w >> 4 & 1) c->r[4] = hash32(h + 4);
    for (int g = 5; g <= 12; g++) if (w >> g & 1) c->r[g] ^= hash32(h + (uint32_t)g);
    c->cr[0] = (uint8_t)(h & 0xE); c->cr[1] = (uint8_t)(h >> 4 & 0xE);
    c->ctr = hash32(h + 99); c->xer_ca = h >> 31; c->lr = hash32(h + 7);
    /* counted, but runs stop only at interrupt checks (loops always have one):
     * across a call, registers outside UC may still be in host registers only */
    ++s_irqs;
}
void gk_call(CPU *c, uint32_t target) { xt_stub(c, target ^ 0x40000000u); }
void gk_jump(CPU *c, uint32_t target) { xt_stub(c, target ^ 0x20000000u); }
/* runtime services the generated code calls: deterministic stand-ins, the
 * same for both runs (the translated code reaches them through xh_* below) */
#define Q(s) ((s) < 32 ? (float)(1.0 / (double)(1ull << (s))) : (float)(double)(1ull << (64 - (s))))
#define P(s) ((s) < 32 ? (float)(double)(1ull << (s)) : (float)(1.0 / (double)(1ull << (64 - (s)))))
#define R8(M, b) M(b), M(b + 1), M(b + 2), M(b + 3), M(b + 4), M(b + 5), M(b + 6), M(b + 7)
const float gk_dequant[64] = { R8(Q, 0), R8(Q, 8), R8(Q, 16), R8(Q, 24), R8(Q, 32), R8(Q, 40), R8(Q, 48), R8(Q, 56) };
const float gk_quant[64]   = { R8(P, 0), R8(P, 8), R8(P, 16), R8(P, 24), R8(P, 32), R8(P, 40), R8(P, 48), R8(P, 56) };
void gk_set_msr(CPU *restrict c, uint32_t v) { wl(0x100, v, 0); c->msr = v; c->r[3] ^= v; }
void gk_mtspr(CPU *restrict c, uint32_t spr, uint32_t v) { wl(0x101, spr, v); c->spr[spr & 1023] = v; c->r[4] ^= v; }
uint32_t gk_get_dec(CPU *restrict c) { return hash32(c->msr + 1); }
void gk_set_dec(CPU *restrict c, uint32_t v) { (void)c; wl(0x102, v, 0); }
uint64_t gk_get_tb(CPU *restrict c) { return (uint64_t)hash32(c->msr + 2) << 32 | hash32(c->msr + 3); }
void gk_set_tb(CPU *restrict c, int upper, uint32_t v) { (void)c; wl(0x103, (uint32_t)upper, v); }
void gk_trap(CPU *restrict c, uint32_t addr) { xt_stub(c, addr ^ 0x10000000u); }
void gk_sc(CPU *restrict c) { xt_stub(c, c->pc ^ 0x08000000u); }
void gk_rfi(CPU *restrict c) { xt_stub(c, 0x04000000u); }
void gk_illegal(CPU *restrict c, uint32_t addr, uint32_t word) { xt_stub(c, addr ^ word); }
void gk_set_fpscr(CPU *c, uint32_t v) { c->fpscr = v & ~0x60000000u; }
double gk_fres(double b) { return GK_FS(1.0 / b); }
double gk_frsqrte(double b) { return 1.0 / sqrt(b); }
void gk_dcbz(CPU *restrict c, uint32_t ea) { (void)c; for (int k = 0; k < 32; k += 8) MW64(ea + (uint32_t)k, 0); }
void gk_dcbi(CPU *restrict c, uint32_t ea) { (void)c; (void)ea; }   /* a no-op, as in the runtime (cpu.c) */
void gk_lswi(CPU *restrict c, int rd, uint32_t ea, uint32_t nb) {
    int r = (rd - 1) & 31;
    for (uint32_t k = 0; k < nb; k++) {
        int pos = (int)(k % 4);
        if (pos == 0) { r = (r + 1) & 31; c->r[r] = 0; }
        c->r[r] |= (uint32_t)MR8(ea + k) << (24 - 8 * pos);
    }
}
void gk_stswi(CPU *restrict c, int rs, uint32_t ea, uint32_t nb) {
    int r = rs;
    for (uint32_t k = 0; k < nb; k++) {
        if (k && k % 4 == 0) r = (r + 1) & 31;
        MW8(ea + k, (uint8_t)(c->r[r] >> (24 - 8 * (int)(k % 4))));
    }
}
static jmp_buf s_save_jb;
void *gk_savepoint(CPU *restrict c, uint32_t ctx) { wl(0x105, ctx, c->r[1]); return &s_save_jb; }
static uint32_t xh_cr_pack(CPU *c) { return gk_cr_pack(c); }
static void xh_cr_unpack(CPU *c, uint32_t v, uint32_t crm) { gk_cr_unpack(c, v, crm); }
static uint32_t xh_xer_pack(CPU *c) { return gk_xer_pack(c); }
static void xh_xer_unpack(CPU *c, uint32_t v) { gk_xer_unpack(c, v); }
static uint64_t xh_fctiw(CPU *c, double b, int tr) { return gk_fctiw(c, b, tr); }
/* the quantized (non-float) halves of GK_PSQ_LV and gk_psq_stv */
static void xh_psq_l(CPU *c, uint32_t ea, uint32_t dwi) {
    int d = dwi & 31, w = dwi >> 8 & 1, i = dwi >> 16 & 7;
    uint32_t g = c->gqr[i], t = (g >> 16) & 7, sc = (g >> 24) & 0x3F, z = (t == 4 || t == 6) ? 1 : 2;
    double v0 = gk_psq_read1(t, sc, ea);
    double v1 = w ? 1.0 : gk_psq_read1(t, sc, ea + z);
    c->f[d].ps0 = v0; c->f[d].ps1 = v1;
}
static void xh_psq_st(CPU *c, uint32_t ea, uint32_t dwi) {
    int d = dwi & 31, w = dwi >> 8 & 1, i = dwi >> 16 & 7;
    gk_psq_stv(c, c->f[d].ps0, c->f[d].ps1, ea, w, i);
}

typedef struct { uint32_t addr; void (*fn)(CPU *); } stub_ent;
extern const stub_ent xt_stubs[];
extern const int xt_nstubs;
extern const uint32_t xt_savepoints[];
static xa_result s_ana;
static const uint8_t *guest_ptr(uint32_t a);
/* the stubs change only volatile registers: no callee clobbers a saved one */
static xs_summary *s_summ;          /* per function of s_ana (xs_summaries) */
static int callsum(void *user, uint32_t target, xl_callsum *out) {
    (void)user;
    const xa_func *f = s_summ ? xa_find(&s_ana, target) : NULL;
    if (!f) return 0;
    xt_callsum_of(&s_summ[f - s_ana.funcs], out);
    return 1;
}
static int stub_lr_free(uint32_t target) {
    const xa_func *f = s_summ ? xa_find(&s_ana, target) : NULL;
    return f && f->start == target && !s_summ[f - s_ana.funcs].lr && !getenv("XT_KEEPLR");
}
static int stub_masks(uint32_t target, uint32_t *uc, uint32_t *w) {
    const xa_func *f = s_summ ? xa_find(&s_ana, target) : NULL;
    if (!f) return 0;
    *uc = s_summ[f - s_ana.funcs].uc.g; *w = s_summ[f - s_ana.funcs].w.g;
    return 1;
}
static int jumptable(void *user, uint32_t bctr, const uint32_t **targets) {
    (void)user;
    const xa_jt *j = xa_jumptable(&s_ana, bctr);
    if (!j) return 0;
    *targets = j->targets;
    return j->n;
}
static uint32_t resolve(void *user, uint32_t addr, int *kind) {
    (void)user;
    *kind = XR_ABS;
    for (int k = 0; xt_savepoints[k]; k++) if (xt_savepoints[k] == addr) *kind = XR_SAVEPOINT;
    int lo = 0, hi = xt_nstubs - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (xt_stubs[m].addr == addr) return (uint32_t)xt_stubs[m].fn;
        if (xt_stubs[m].addr < addr) lo = m + 1; else hi = m - 1;
    }
    *kind = XR_UNKNOWN;
    return 0;
}

/* ---- what the translator's code calls (the runtime has the same, see xlate/xl_rt.c) */
static uint32_t xl_idiv(uint32_t a, uint32_t b) {
    int32_t a_ = (int32_t)a, b_ = (int32_t)b;
    if (b_ == 0 || (a == 0x80000000u && b_ == -1)) return a_ < 0 ? 0xFFFFFFFFu : 0u;
    return (uint32_t)(a_ / b_);
}
static uint32_t xl_udiv(uint32_t a, uint32_t b) { return b ? a / b : 0u; }
static uint32_t xl_slow_r8(uint32_t ea)  { return gk_mmio_read8(ea); }
static uint32_t xl_slow_r16(uint32_t ea) { return gk_mmio_read16(ea); }
static uint32_t xl_slow_r32(uint32_t ea) { return gk_mmio_read32(ea); }
#define PIPE(e) (((e) & 0x3FFF8000u) == 0x0C008000u)
#define GP_PUT(T, b) do { T b_ = (b); memcpy(gk_gp_wp, &b_, sizeof(T)); gk_gp_wp += sizeof(T); if (gk_gp_wp >= gk_gp_lim) gc_fifo_flush(); } while (0)
static void xl_slow_w8(uint32_t ea, uint32_t v)  { if (PIPE(ea)) GP_PUT(uint8_t, (uint8_t)v); else gk_mmio_write8(ea, (uint8_t)v); }
static void xl_slow_w16(uint32_t ea, uint32_t v) { if (PIPE(ea)) GP_PUT(uint16_t, __builtin_bswap16((uint16_t)v)); else gk_mmio_write16(ea, (uint16_t)v); }
static void xl_slow_w32(uint32_t ea, uint32_t v) { if (PIPE(ea)) GP_PUT(uint32_t, __builtin_bswap32(v)); else gk_mmio_write32(ea, v); }

/* ---- test table (generated by run_tests.sh from functions.txt) */
typedef struct { uint32_t start, end; int unchecked; void (*ref)(CPU *); } test_fn;
extern const test_fn xt_tests[];
extern const int xt_ntests;

static uint8_t *s_img;          /* pristine image: the translator reads code from here */
static const uint8_t *guest_ptr(uint32_t a) { return s_img + (a & 0x01FFFFFFu); }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(*n);
    if (fread(d, 1, *n, f) != *n) { fclose(f); free(d); return NULL; }
    fclose(f);
    return d;
}
/* main.dol and the REL modules (XT_REL="path,base,bss;...") into memory, then
 * the C function discovery over them, as the Vita does it */
static int load_and_analyze(const char *dol_path, uint8_t *mem) {
    static xa_input in;
    static uint32_t funcs[16];
    size_t n;
    uint8_t *dol = slurp(dol_path, &n);
    if (!dol || xl_dol_sections(dol, n, &in, NULL, NULL)) return -1;
    const char *rels = getenv("XT_REL");
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", rels ? rels : "");
    for (char *tok = strtok(buf, ";"); tok; tok = strtok(NULL, ";")) {
        char path[512]; unsigned base, bss;
        if (sscanf(tok, "%511[^,],%x,%x", path, &base, &bss) != 3) continue;
        size_t rn; uint8_t *raw = slurp(path, &rn);
        static xl_rel r[4]; static int nr;
        if (!raw || nr >= 4 || xl_link_rel(raw, rn, base, bss, &r[nr])) { fprintf(stderr, "REL %s: %s\n", path, raw ? r[nr].error : "unreadable"); return -1; }
        for (int k = 0; k < r[nr].nsec; k++) in.sec[in.nsec++] = r[nr].sec[k];
        for (int e = 0; e < 3; e++) if (r[nr].entries[e]) funcs[in.nfunctions++] = r[nr].entries[e];
        nr++;
    }
    in.functions = funcs;
    for (int k = 0; k < in.nsec; k++)
        if (in.sec[k].data) memcpy(mem + (in.sec[k].addr & 0x01FFFFFFu), in.sec[k].data, in.sec[k].size);
    xa_run(&in, &s_ana);
    printf("analysis: %d functions, %d jump tables\n", s_ana.nfuncs, s_ana.njts);
    if (!getenv("XT_NOSUMM")) {
        s_summ = calloc((size_t)s_ana.nfuncs, sizeof *s_summ);
        xs_sum_input si = { &s_ana, guest_ptr, xt_game_kind, NULL, NULL };
        xs_summaries(&si, s_summ);
    }
    return 0;
}

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (uint32_t)s_rng; }
static uint32_t rnd_val(void) {
    switch (rnd() % 10) {
    case 0: case 1: case 2: case 3: return 0x80000000u | ((rnd() % 0x01800000u) & ~3u);  /* RAM pointer */
    case 4: return 0x80000000u | (rnd() % 0x01800000u);
    case 5: case 6: return (uint32_t)((int)(rnd() % 80) - 16);                          /* small int */
    case 7: return rnd() & 0xFFFF;
    case 8: return 0xCC008000u;                                                         /* the pipe */
    default: return rnd();
    }
}
static void rnd_state(CPU *c) {
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 32; i++) c->r[i] = rnd_val();
    c->r[1] = 0x81000000u + (rnd() % 0x00700000u & ~7u);
    for (int i = 0; i < 8; i++) c->cr[i] = (uint8_t)(rnd() & 0xE);   /* GK_NO_SO: SO never set */
    c->lr = rnd_val();
    c->ctr = rnd() % 3 ? rnd() % 40 : rnd();
    c->xer_ca = rnd() & 1;
    for (int i = 0; i < 32; i++) {
        for (int l = 0; l < 2; l++) {
            double v;
            switch (rnd() % 6) {
            case 0: v = (double)(int)(rnd() % 2000) - 1000.0; break;
            case 1: v = (double)(float)((double)(int)rnd() / 65536.0); break;
            case 2: v = (rnd() & 1) ? 0.0 : -0.0; break;
            case 3: v = (double)(float)((double)(rnd() % 100000) / 977.0 - 50.0); break;
            case 4: { uint64_t u = (uint64_t)rnd() << 32 | rnd(); memcpy(&v, &u, 8); if (v != v) v = NAN; break; }  /* any bits but NaN payloads */
            default: v = (double)(int)(rnd() % 7) * 0.25; break;
            }
            if (l) c->f[i].ps1 = v; else c->f[i].ps0 = v;
        }
    }
    for (int i = 0; i < 8; i++) {
        static const uint32_t kinds[] = { 0, 0, 0x00040004u, 0x00050005u, 0x00060006u, 0x00070007u };
        c->gqr[i] = kinds[rnd() % 6] | (rnd() & 0x3F003F00u);
    }
    c->fpscr = rnd() & 0xFFFFFFF3u & ~0x60000000u;
}

static int dnan_eq(double a, double b);
static int fregs_eq(const CPU *a, const CPU *b) {
    for (int i = 0; i < 32; i++)
        if (!dnan_eq(a->f[i].ps0, b->f[i].ps0) || !dnan_eq(a->f[i].ps1, b->f[i].ps1)) return 0;
    return 1;
}

static volatile int s_crashed;
static void on_sig(int sig) { s_crashed = sig; siglongjmp(s_jb, 2); }

/* default-NaN mode: a NaN result does not depend on which operand the compiler
 * put first (C leaves NaN signs and payloads unspecified) */
static void fp_mode(void) {
    uint32_t f;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f));
    f |= 1u << 25;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(f));
}

static int run(void (*fn)(CPU *), CPU *c, uint8_t *mem, int which) {
    gk_mem = mem;
    s_cur = &s_io[which];
    memset(s_cur, 0, sizeof *s_cur);
    gk_gp_wp = s_cur->pipe; gk_gp_lim = s_cur->pipe + sizeof s_cur->pipe - 32;
    s_irqs = 0;
    int r = sigsetjmp(s_jb, 1);
    fp_mode();
    if (r == 0) fn(c);
    return r;
}

static uint32_t be32(const uint8_t *p);
/* NaN signs and payloads are unspecified in C (the compiler may pass a float
 * through unconverted, or pick either operand's NaN): two NaNs compare equal */
static int fnan(uint32_t w) { return (w & 0x7F800000u) == 0x7F800000u && (w & 0x007FFFFFu); }
static int dnan_eq(double a, double b) {
    uint64_t x, y; memcpy(&x, &a, 8); memcpy(&y, &b, 8);
    return x == y || (a != a && b != b);
}
/* the pipe is a byte stream (8/16/32-bit writes): a float NaN can sit at any offset */
static long cmp_stream(const uint8_t *a, const uint8_t *b, size_t n) {
    size_t k = 0;
    while (k < n) {
        if (!(k & 4095) && n - k >= 4096 && !memcmp(a + k, b + k, 4096)) { k += 4096; continue; }
        if (a[k] == b[k]) { k++; continue; }
        size_t skip = 0;
        for (size_t o = k >= 3 ? k - 3 : 0; o <= k && o + 4 <= n; o++)
            if (fnan(be32(a + o)) && fnan(be32(b + o))) { skip = o + 4; break; }
        if (!skip) return (long)k;
        k = skip;
    }
    return -1;
}

static void dump_diff(const CPU *a, const CPU *b) {
    for (int i = 0; i < 32; i++) if (a->r[i] != b->r[i]) printf("    r%d: ref %08X xl %08X\n", i, a->r[i], b->r[i]);
    for (int i = 0; i < 8; i++) if (a->cr[i] != b->cr[i]) printf("    cr%d: ref %X xl %X\n", i, a->cr[i], b->cr[i]);
    if (a->lr != b->lr) printf("    lr: ref %08X xl %08X\n", a->lr, b->lr);
    if (a->ctr != b->ctr) printf("    ctr: ref %08X xl %08X\n", a->ctr, b->ctr);
    if (a->xer_ca != b->xer_ca) printf("    ca: ref %u xl %u\n", a->xer_ca, b->xer_ca);
    for (int i = 0; i < 32; i++) {
        uint64_t x0, y0, x1, y1;
        memcpy(&x0, &a->f[i].ps0, 8); memcpy(&y0, &b->f[i].ps0, 8); memcpy(&x1, &a->f[i].ps1, 8); memcpy(&y1, &b->f[i].ps1, 8);
        if (!dnan_eq(a->f[i].ps0, b->f[i].ps0)) printf("    f%d.ps0: ref %016llX (%g) xl %016llX (%g)\n", i, (unsigned long long)x0, a->f[i].ps0, (unsigned long long)y0, b->f[i].ps0);
        if (!dnan_eq(a->f[i].ps1, b->f[i].ps1)) printf("    f%d.ps1: ref %016llX (%g) xl %016llX (%g)\n", i, (unsigned long long)x1, a->f[i].ps1, (unsigned long long)y1, b->f[i].ps1);
    }
    if (a->fpscr != b->fpscr) printf("    fpscr: ref %08X xl %08X\n", a->fpscr, b->fpscr);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: harness main.dol [states] [only-addr] [-v]\n"); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    int states = argc > 2 ? atoi(argv[2]) : 8;
    uint32_t only = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 16) : 0;
    int shard_i = 0, shard_n = 1;
    if (getenv("XT_SHARD")) sscanf(getenv("XT_SHARD"), "%d/%d", &shard_i, &shard_n);
    int verbose = argc > 4;
    s_img = calloc(1, MEMSZ);
    uint8_t *ma = (uint8_t *)calloc(1, 64 + MEMSZ) + 64, *mb = (uint8_t *)calloc(1, 64 + MEMSZ) + 64;
    ((uint32_t *)ma)[-1] = 1; ((uint32_t *)mb)[-1] = 1;          /* gk_irq_flag: interrupt checks always fire */
    /* XT_SNAP=1: keep each state's starting memory to save failing cases;
     * XT_REPLAY=file: run one saved case (with only-addr) */
    int snap = getenv("XT_SNAP") != NULL;
    const char *replay = getenv("XT_REPLAY");
    uint8_t *mc = snap ? calloc(1, MEMSZ) : NULL;
    CPU snap_c;
    memset(&snap_c, 0, sizeof snap_c);
    if (load_and_analyze(argv[1], s_img)) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    memcpy(ma, s_img, MEMSZ); memcpy(mb, s_img, MEMSZ);

    xl_env env = {
        .gk_mem_ptr = (uint32_t)&gk_mem, 
        .fn_irq = (uint32_t)gk_irq, .fn_idle = (uint32_t)gk_idle,
        .fn_call = (uint32_t)gk_call, .fn_jump = (uint32_t)gk_jump,
        .helper = {
            [XH_cr_pack] = (uint32_t)xh_cr_pack, [XH_cr_unpack] = (uint32_t)xh_cr_unpack,
            [XH_xer_pack] = (uint32_t)xh_xer_pack, [XH_xer_unpack] = (uint32_t)xh_xer_unpack,
            [XH_set_msr] = (uint32_t)gk_set_msr, [XH_mtspr] = (uint32_t)gk_mtspr,
            [XH_get_dec] = (uint32_t)gk_get_dec, [XH_set_dec] = (uint32_t)gk_set_dec,
            [XH_get_tb] = (uint32_t)gk_get_tb, [XH_set_tb] = (uint32_t)gk_set_tb,
            [XH_trap] = (uint32_t)gk_trap, [XH_dcbz] = (uint32_t)gk_dcbz, [XH_dcbi] = (uint32_t)gk_dcbi,
            [XH_sc] = (uint32_t)gk_sc, [XH_rfi] = (uint32_t)gk_rfi, [XH_illegal] = (uint32_t)gk_illegal,
            [XH_set_fpscr] = (uint32_t)gk_set_fpscr, [XH_fctiw] = (uint32_t)xh_fctiw,
            [XH_fres] = (uint32_t)gk_fres, [XH_frsqrte] = (uint32_t)gk_frsqrte,
            [XH_psq_l] = (uint32_t)xh_psq_l, [XH_psq_st] = (uint32_t)xh_psq_st,
            [XH_lswi] = (uint32_t)gk_lswi, [XH_stswi] = (uint32_t)gk_stswi,
            [XH_read64] = (uint32_t)gk_mmio_read64, [XH_write64] = (uint32_t)gk_mmio_write64,
            [XH_savepoint] = (uint32_t)gk_savepoint, [XH_setjmp] = (uint32_t)setjmp,
        },
        .fn_idiv = (uint32_t)xl_idiv, .fn_udiv = (uint32_t)xl_udiv,
        .fn_slow_r8 = (uint32_t)xl_slow_r8, .fn_slow_r16 = (uint32_t)xl_slow_r16, .fn_slow_r32 = (uint32_t)xl_slow_r32,
        .fn_slow_w8 = (uint32_t)xl_slow_w8, .fn_slow_w16 = (uint32_t)xl_slow_w16, .fn_slow_w32 = (uint32_t)xl_slow_w32,
        .gp_ptrs = getenv("XT_NOPIPE") ? 0 : (uint32_t)&gk_gp, .fn_fifo_flush = (uint32_t)gc_fifo_flush,
    };
    xl_ctx x = { .env = &env, .guest_ptr = guest_ptr, .resolve = resolve, .callsum = callsum, .jumptable = jumptable };
    /* unread compare results are not stored: the fields a function may leave
     * undefined (cr0, cr1, cr5-cr7) are compared only with XT_NOCRELIM=1 */
    x.no_cr_elim = getenv("XT_NOCRELIM") != NULL;
    x.no_mirror = getenv("XT_NOMIRROR") != NULL;
    x.no_flag_fusion = getenv("XT_NOFLAGS") != NULL;
    x.no_fpr_cache = getenv("XT_NOFPR") != NULL;
    x.no_direct = getenv("XT_NODIRECT") != NULL;
    x.no_loop_collapse = getenv("XT_NOCOLLAPSE") != NULL;
    x.no_jt_index = getenv("XT_NOJTINDEX") != NULL;
    x.flat_weights = getenv("XT_FLATW") != NULL;
    uint8_t crmask[8] = { 0, 0, 0xFF, 0xFF, 0xFF, 0, 0, 0 };
    if (x.no_cr_elim) memset(crmask, 0xFF, 8);
    uint32_t *exec = mmap(NULL, 64u << 20, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    size_t exec_n = 0;

    struct sigaction sa = { .sa_handler = on_sig };
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);

    int tried = 0, accepted = 0, passed = 0, failed = 0;
    long words = 0, gwords = 0;
    static int why_n[64]; static const char *why_s[64]; int nwhy = 0;
    for (int ti = 0; ti < xt_ntests; ti++) {
        const test_fn *tf = &xt_tests[ti];
        if (only && tf->start != only) continue;
        if (shard_n > 1 && ti % shard_n != shard_i) continue;   /* XT_SHARD=i/n */
        tried++;
        const xa_func *af = xa_find(&s_ana, tf->start);
        if (!af) { printf("%08X: not found by the analysis\n", tf->start); failed++; continue; }
        xl_func f = { af->start, af->end, tf->unchecked, af->addrs, af->naddrs };
        x.n = 0;
        long e = xl_translate(&x, &f);
        if (e < 0) {
            int k = 0;
            while (k < nwhy && strcmp(why_s[k], x.error)) k++;
            if (k == nwhy && nwhy < 64) { why_s[nwhy] = x.error; why_n[nwhy++] = 0; }
            if (k < 64) why_n[k]++;
            if (only) printf("refused %08X: %s at %08X\n", tf->start, x.error, x.error_addr);
            continue;
        }
        accepted++;
        words += (long)x.n; gwords += af->naddrs;
        memcpy(exec + exec_n, x.code, x.n * 4);
        void (*xf)(CPU *) = (void (*)(CPU *))(exec + exec_n);
        __builtin___clear_cache((char *)(exec + exec_n), (char *)(exec + exec_n + x.n));
        exec_n += x.n;
        if (exec_n > (60u << 20) / 4) exec_n = 0;
        if (verbose) {
            FILE *o = fopen("/tmp/xt/last.bin", "wb"); fwrite(x.code, 4, x.n, o); fclose(o);
        }
        int bad = 0;
        for (int s = 0; s < states && !bad; s++) {
            CPU ca, cb;
            rnd_state(&ca); cb = ca;
            s_irq_limit = 1 + (int)(rnd() % 64);
            if (replay) {                                   /* XT_REPLAY: the saved state and memory */
                FILE *rf = fopen(replay, "rb");
                if (!rf || fread(&ca, sizeof ca, 1, rf) != 1 || fread(&s_irq_limit, 4, 1, rf) != 1 || fread(ma, 1, MEMSZ, rf) != MEMSZ) {
                    fprintf(stderr, "cannot read %s\n", replay); return 2;
                }
                fclose(rf);
                cb = ca; memcpy(mb, ma, MEMSZ);
                states = 1;
            }
            if (snap) { memcpy(mc, ma, MEMSZ); snap_c = ca; }
            int ra = run(tf->ref, &ca, ma, 0);
            int irq_a = s_irqs;
            if (ra == 2) { printf("%08X: reference crashed (signal %d), skipped\n", tf->start, s_crashed); memcpy(ma, mb, MEMSZ); break; }
            int rb = run(xf, &cb, mb, 1);
            int irq_b = s_irqs;
            const char *what = NULL;
            if (rb == 2) what = "crash";
            else if (ra != rb || irq_a != irq_b) what = "different exit";
            int crdiff = 0;
            for (int f = 0; f < 8; f++) crdiff |= (ca.cr[f] ^ cb.cr[f]) & crmask[f];
            if (what) {}
            else if (memcmp(ca.r, cb.r, sizeof ca.r) || crdiff || ca.lr != cb.lr ||
                     ca.ctr != cb.ctr || ca.xer_ca != cb.xer_ca) what = "registers";
            else if (!fregs_eq(&ca, &cb) || ca.fpscr != cb.fpscr || memcmp(ca.gqr, cb.gqr, sizeof ca.gqr) ||
                     ca.msr != cb.msr || ca.reserve != cb.reserve || ca.reserve_addr != cb.reserve_addr ||
                     memcmp(ca.sr, cb.sr, sizeof ca.sr) || memcmp(ca.spr, cb.spr, sizeof ca.spr) || ca.xer_so != cb.xer_so ||
                     ca.xer_ov != cb.xer_ov || ca.pc != cb.pc || ca.srr0 != cb.srr0 || ca.srr1 != cb.srr1) what = "other state";
            else if (s_io[0].nw != s_io[1].nw || memcmp(s_io[0].w, s_io[1].w, sizeof(wlog) * (size_t)s_io[0].nw)) what = "hardware writes";
            else if (cmp_stream(s_io[0].pipe, s_io[1].pipe, sizeof s_io[0].pipe) >= 0 || s_io[0].flushes != s_io[1].flushes) what = "pipe";
            else if (cmp_stream(ma, mb, MEMSZ - 64) >= 0) what = "memory";
            if (what) {
                bad = 1;
                printf("FAIL %08X-%08X (%s) state %d: %s (exit %d/%d, irqs %d/%d)\n", tf->start, tf->end,
                       tf->unchecked ? "unchecked" : "checked", s, what, ra, rb, irq_a, irq_b);
                if (rb == 2) printf("    signal %d\n", s_crashed);
                dump_diff(&ca, &cb);
                if (!strcmp(what, "memory")) {
                    long k = cmp_stream(ma, mb, MEMSZ - 64) & ~3L;
                    printf("    first memory difference at %08lX: ref %08X xl %08X (previous word ref %08X xl %08X)\n", k,
                           be32(ma + k), be32(mb + k), k >= 4 ? be32(ma + k - 4) : 0, k >= 4 ? be32(mb + k - 4) : 0);
                }
                if (!strcmp(what, "pipe")) {
                    long k = cmp_stream(s_io[0].pipe, s_io[1].pipe, sizeof s_io[0].pipe);
                    if (k >= 0) {
                        printf("    pipe difference at %ld: ref %08X xl %08X\n", k, be32(s_io[0].pipe + k), be32(s_io[1].pipe + k));
                        if (verbose) for (long j = k - 16 < 0 ? 0 : k - 16; j < k + 20; j += 4) printf("      %4ld: %08X %08X\n", j, be32(s_io[0].pipe + j), be32(s_io[1].pipe + j));
                    }
                    else printf("    flushes %d/%d\n", s_io[0].flushes, s_io[1].flushes);
                }
                if (!strcmp(what, "hardware writes")) {
                    int n = s_io[0].nw < s_io[1].nw ? s_io[0].nw : s_io[1].nw;
                    printf("    %d/%d records\n", s_io[0].nw, s_io[1].nw);
                    for (int k = 0; k < n; k++) if (memcmp(&s_io[0].w[k], &s_io[1].w[k], sizeof(wlog))) {
                        printf("    record %d: ref (%u, %08X, %08X) xl (%u, %08X, %08X)\n", k, s_io[0].w[k].size, s_io[0].w[k].ea, s_io[0].w[k].v,
                               s_io[1].w[k].size, s_io[1].w[k].ea, s_io[1].w[k].v);
                        break;
                    }
                }
                if (snap) {                                  /* save the case for XT_REPLAY */
                    char path[128];
                    snprintf(path, sizeof path, "/tmp/xt/fail_%08X.bin", tf->start);
                    FILE *wf = fopen(path, "wb");
                    if (wf) { fwrite(&snap_c, sizeof snap_c, 1, wf); fwrite(&s_irq_limit, 4, 1, wf); fwrite(mc, 1, MEMSZ, wf); fclose(wf); printf("    saved %s\n", path); }
                }
                memcpy(mb, ma, MEMSZ);
            }
        }
        if (bad) failed++; else passed++;
    }
    printf("functions tried %d, translated %d, passed %d, failed %d\n", tried, accepted, passed, failed);
    if (gwords) printf("code: %ld ARM words for %ld guest words (%.2fx)\n", words, gwords, (double)words / (double)gwords);
    for (int k = 0; k < nwhy; k++) for (int j = k + 1; j < nwhy; j++)
        if (why_n[j] > why_n[k]) { int t = why_n[k]; why_n[k] = why_n[j]; why_n[j] = t; const char *s = why_s[k]; why_s[k] = why_s[j]; why_s[j] = s; }
    printf("refusals:");
    for (int k = 0; k < nwhy && k < 20; k++) printf(" %s=%d", why_s[k], why_n[k]);
    printf("\n");
    return failed != 0;
}
