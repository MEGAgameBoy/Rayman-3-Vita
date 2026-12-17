/* Self-translating build (R3V_XLATE): the game's code is not part of the
 * program. At boot, main.dol (already loaded from the player's disc by
 * boot.c) and the REL modules on the disc are analysed (xlate/analyze.c, the
 * same function discovery as the PC builder) and translated to ARM code
 * (xlate/xlate.c) in executable memory; the function table the runtime looks
 * calls up in is built from the result. The game's config (hooks, savepoints,
 * unchecked ranges) comes from config/<game>.toml through the generated
 * xl_gamecfg.c, which holds addresses only.
 *
 * The translated code keeps the generated C's conventions (void f(CPU *c),
 * guest state in the CPU struct at calls), so everything else in the runtime
 * is unchanged. */
#include "gc.h"
#include "xl_game.h"
#include "../../../xlate/analyze.h"
#include "../../../xlate/rel.h"
#include "../../../xlate/summary.h"
#include "../../../xlate/xlate.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>

/* ---- the tables boot.c and the runtime read */
uint32_t gk_rel_count;
gk_rel_entry gk_rel_table[XL_MAX_RELS + 1];
gk_func_entry *gk_func_table;
uint32_t gk_func_count;
uint32_t gk_image_entry, gk_image_bss_addr, gk_image_bss_size;
char gk_image_sha1[41];

void xl_boot_prepare(void) {
    snprintf(gk_image_sha1, sizeof gk_image_sha1, "%s", xl_cfg.dol_sha1);
}

/* ---- REL modules found on the disc, linked where prepare_game.py puts them */
static xl_rel s_rel[XL_MAX_RELS];
static char s_rel_name[XL_MAX_RELS][64];
static char s_rel_sha1[XL_MAX_RELS][41];
static int s_nrel;

static uint32_t fnv1a(const uint8_t *p, uint32_t n) {
    uint32_t h = 0x811C9DC5u;
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

int xl_boot_rels(uint32_t fst_addr) {
    uint32_t top = ((fst_addr - 0x2000u) & ~31u) & ~0xFFu;
    const char *path;
    uint32_t off, size;
    for (int i = 0; gc_disc_file(i, &path, &off, &size); i++) {
        size_t n = strlen(path);
        if (n < 4 || strcasecmp(path + n - 4, ".rel") || size < 0x40 || s_nrel >= XL_MAX_RELS) continue;
        uint8_t *raw = (uint8_t *)malloc(size);
        if (!raw || !gc_disc_read(off, raw, size)) { free(raw); continue; }
        uint32_t bss_size = (uint32_t)raw[0x20] << 24 | raw[0x21] << 16 | raw[0x22] << 8 | raw[0x23];
        uint32_t need = ((size + 31) & ~31u) + ((bss_size + 31) & ~31u);
        uint32_t base = (top - need) & ~0xFFu;
        uint32_t bss = (base + size + 31) & ~31u;
        top = base;
        xl_rel *r = &s_rel[s_nrel];
        if (xl_link_rel(raw, size, base, bss, r)) {
            host_log("translator: %s: %s", path, r->error);
            free(raw);
            continue;
        }
        const char *slash = strrchr(path, '/');
        snprintf(s_rel_name[s_nrel], sizeof s_rel_name[s_nrel], "%s", slash ? slash + 1 : path);
        gc_sha1(raw, size, s_rel_sha1[s_nrel]);
        gk_rel_entry *e = &gk_rel_table[gk_rel_count++];
        e->id = r->id; e->size = size; e->fnv = fnv1a(raw, size);
        e->base = base; e->bss = bss; e->bss_size = r->bss_size; e->name = s_rel_name[s_nrel];
        host_log("translator: REL %s (module %u), %u bytes at %08x, bss %08x", e->name, (unsigned)e->id,
                 (unsigned)size, (unsigned)base, (unsigned)bss);
        free(raw);
        s_nrel++;
    }
    return 1;
}

/* ---- what the translated code calls */

static uint32_t xl_idiv(uint32_t a, uint32_t b) {
    int32_t a_ = (int32_t)a, b_ = (int32_t)b;
    if (b_ == 0 || (a == 0x80000000u && b_ == -1)) return a_ < 0 ? 0xFFFFFFFFu : 0u;
    return (uint32_t)(a_ / b_);
}
static uint32_t xl_udiv(uint32_t a, uint32_t b) { return b ? a / b : 0u; }
static uint32_t xl_slow_r8(uint32_t ea)  { return gk_mmio_read8(ea); }
static uint32_t xl_slow_r16(uint32_t ea) { return gk_mmio_read16(ea); }
static uint32_t xl_slow_r32(uint32_t ea) { return gk_mmio_read32(ea); }
/* GMW's slow branch: the write-gather pipe inline, other registers through the devices */
extern uint8_t *gk_gp_wp, *gk_gp_lim;
void gc_fifo_flush(void);
#define XL_PIPE(e) (((e) & 0x3FFF8000u) == 0x0C008000u)
#define XL_GP_PUT(T, b) do { uint8_t *p_ = gk_gp_wp; T b_ = (b); memcpy(p_, &b_, sizeof(T)); p_ += sizeof(T); gk_gp_wp = p_; \
    if (p_ >= gk_gp_lim) gc_fifo_flush(); } while (0)
static void xl_slow_w8(uint32_t ea, uint32_t v)  { if (XL_PIPE(ea)) XL_GP_PUT(uint8_t, (uint8_t)v); else gk_mmio_write8(ea, (uint8_t)v); }
static void xl_slow_w16(uint32_t ea, uint32_t v) { if (XL_PIPE(ea)) XL_GP_PUT(uint16_t, __builtin_bswap16((uint16_t)v)); else gk_mmio_write16(ea, (uint16_t)v); }
static void xl_slow_w32(uint32_t ea, uint32_t v) { if (XL_PIPE(ea)) XL_GP_PUT(uint32_t, __builtin_bswap32(v)); else gk_mmio_write32(ea, v); }
static uint32_t xh_cr_pack(CPU *c) { return gk_cr_pack(c); }
static void xh_cr_unpack(CPU *c, uint32_t v, uint32_t crm) { gk_cr_unpack(c, v, crm); }
static uint32_t xh_xer_pack(CPU *c) { return gk_xer_pack(c); }
static void xh_xer_unpack(CPU *c, uint32_t v) { gk_xer_unpack(c, v); }
static uint64_t xh_fctiw(CPU *c, double b, int tr) { return gk_fctiw(c, b, tr); }
/* the quantized (non-float) halves of the generated code's GK_PSQ_LV and gk_psq_stv */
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
/* a function the translator refused (none on the supported game): stops with its address */
static void untranslated(CPU *c, uint32_t addr) {
    (void)c;
    host_fatal("The translator could not translate the game function at %08x.", (unsigned)addr);
}
#if defined(setjmp)
#define XL_SETJMP_FN ((uint32_t)_setjmp)
#else
#define XL_SETJMP_FN ((uint32_t)setjmp)
#endif

/* ---- hooks: host versions of guest functions (config [hooks]) */
void hle_OSLoadContext(CPU *restrict c);
void hle_memmove(CPU *restrict c);
void hle_fill_mem(CPU *restrict c);
void hle_OSLink(CPU *restrict c, gk_func orig);
void hle_OSUnlink(CPU *restrict c, gk_func orig);
void hle_vid_yuv2rgba(CPU *restrict c, gk_func orig);
void hle_vid_mc_copy(CPU *restrict c);
void hle_vid_mc_h(CPU *restrict c);
void hle_vid_mc_v(CPU *restrict c);
void hle_vid_mc_hv(CPU *restrict c);
void hle_vid_mc_blocks(CPU *restrict c);
static const struct { const char *name; void *fn; int orig; } k_hle[] = {
    { "hle_OSLoadContext", (void *)hle_OSLoadContext, 0 },
    { "hle_memmove", (void *)hle_memmove, 0 },
    { "hle_fill_mem", (void *)hle_fill_mem, 0 },
    { "hle_OSLink", (void *)hle_OSLink, 1 },
    { "hle_OSUnlink", (void *)hle_OSUnlink, 1 },
    { "hle_vid_yuv2rgba", (void *)hle_vid_yuv2rgba, 1 },
    { "hle_vid_mc_copy", (void *)hle_vid_mc_copy, 0 },
    { "hle_vid_mc_h", (void *)hle_vid_mc_h, 0 },
    { "hle_vid_mc_v", (void *)hle_vid_mc_v, 0 },
    { "hle_vid_mc_hv", (void *)hle_vid_mc_hv, 0 },
    { "hle_vid_mc_blocks", (void *)hle_vid_mc_blocks, 0 },
};

/* ---- translation */

typedef struct { uint32_t addr; void *fn; int orig, abi; } hook;
typedef struct {
    xa_input in;
    xa_result ana;
    hook hooks[64];
    int nhooks;
    const uint32_t (*unchecked)[2];
    int nunchecked;
    uint32_t *host;               /* per function: word offset of its entry (translated or thunk) */
    uint32_t *clob;               /* per function: saved GPRs it may change (summary.h) */
} xl_state;
static xl_state S;

static const hook *hook_at(uint32_t a) {
    for (int k = 0; k < S.nhooks; k++) if (S.hooks[k].addr == a) return &S.hooks[k];
    return NULL;
}
static int func_index(uint32_t a) {
    int lo = 0, hi = S.ana.nfuncs - 1;
    while (lo <= hi) {
        int m = (lo + hi) >> 1;
        if (S.ana.funcs[m].start == a) return m;
        if (S.ana.funcs[m].start < a) lo = m + 1; else hi = m - 1;
    }
    return -1;
}
static const uint8_t *guest_ptr(uint32_t a) {
    for (int k = 0; k < S.in.nsec; k++) {
        const xa_section *s = &S.in.sec[k];
        if (s->data && a >= s->addr && a - s->addr < s->size) return s->data + (a - s->addr);
    }
    return gk_mem + (a & 0x01FFFFFFu);
}
static uint32_t resolve(void *user, uint32_t addr, int *kind) {
    (void)user;
    for (int k = 0; k < xl_cfg.nsavepoints; k++)
        if (xl_cfg.savepoints[k] == addr && func_index(addr) >= 0) { *kind = XR_SAVEPOINT; return 0; }
    *kind = func_index(addr) >= 0 ? XR_DEFER : XR_UNKNOWN;
    return 0;
}
static uint32_t clobbers(void *user, uint32_t target) {
    (void)user;
    int k = func_index(target);
    return k >= 0 ? S.clob[k] : XS_NONVOL_GPR;
}
static int hooked_fn(void *user, uint32_t start) {
    (void)user;
    const hook *h = hook_at(start);
    return h && !h->abi;
}
static int savepoint_fn(void *user, uint32_t addr) {
    (void)user;
    for (int k = 0; k < xl_cfg.nsavepoints; k++) if (xl_cfg.savepoints[k] == addr) return 1;
    return 0;
}
static int jumptable(void *user, uint32_t bctr, const uint32_t **targets) {
    (void)user;
    const xa_jt *j = xa_jumptable(&S.ana, bctr);
    if (!j) return 0;
    *targets = j->targets;
    return j->n;
}
static uint32_t s_code_base;
static uint32_t host_of(void *user, uint32_t target) {
    (void)user;
    int k = func_index(target);
    return k >= 0 ? s_code_base + 4 * S.host[k] : 0;
}
static int is_unchecked(uint32_t a) {
    for (int k = 0; k < S.nunchecked; k++) if (a >= S.unchecked[k][0] && a < S.unchecked[k][1]) return 1;
    return 0;
}
static void add_hooks(const xl_hook_cfg *h, int n) {
    for (int k = 0; k < n && S.nhooks < 64; k++) {
        const char *at = strchr(h[k].name, '@');
        size_t len = at ? (size_t)(at - h[k].name) : strlen(h[k].name);
        size_t j = 0;
        while (j < sizeof k_hle / sizeof k_hle[0] && (strlen(k_hle[j].name) != len || strncmp(k_hle[j].name, h[k].name, len))) j++;
        if (j == sizeof k_hle / sizeof k_hle[0]) { host_log("translator: no host function %s", h[k].name); continue; }
        S.hooks[S.nhooks++] = (hook){ h[k].addr, k_hle[j].fn, k_hle[j].orig, at && !strcmp(at, "@abi") };
    }
}
static void emit_word(xl_ctx *x, uint32_t w) {
    if (x->n == x->cap) { x->cap = x->cap ? x->cap * 2 : 4096; x->code = (uint32_t *)realloc(x->code, x->cap * 4); }
    x->code[x->n++] = w;
}

int xl_boot_translate(uint32_t dol_off) {
    uint64_t t0 = host_time_us();
    uint8_t hdr[0x100];
    if (!gc_disc_read(dol_off, hdr, sizeof hdr)) return 0;
    #define BE(o) ((uint32_t)hdr[o] << 24 | (uint32_t)hdr[(o) + 1] << 16 | (uint32_t)hdr[(o) + 2] << 8 | hdr[(o) + 3])
    for (int i = 0; i < 18; i++) {
        uint32_t addr = BE(0x48 + 4 * i), size = BE(0x90 + 4 * i);
        if (size) S.in.sec[S.in.nsec++] = (xa_section){ addr, size, gk_mem + (addr & 0x01FFFFFFu), i < 7 };
    }
    S.in.entry = BE(0xE0);
    #undef BE
    static uint32_t funcs[256];
    int nf = 0;
    for (int k = 0; k < xl_cfg.nfunctions && nf < 240; k++) funcs[nf++] = xl_cfg.functions[k];
    /* the film module's speed-ups only for the exact module they were made for */
    int rel_ok = 0;
    for (int r = 0; r < s_nrel; r++) {
        for (int k = 0; k < s_rel[r].nsec && S.in.nsec < 32; k++) S.in.sec[S.in.nsec++] = s_rel[r].sec[k];
        for (int e = 0; e < 3; e++) if (s_rel[r].entries[e] && nf < 256) funcs[nf++] = s_rel[r].entries[e];
        if (xl_cfg.sp_rel_sha1 && !strcmp(s_rel_sha1[r], xl_cfg.sp_rel_sha1) && s_rel[r].base == xl_cfg.sp_rel_base) rel_ok = 1;
    }
    S.in.functions = funcs; S.in.nfunctions = nf;
    S.in.not_functions = xl_cfg.not_functions; S.in.nnot = xl_cfg.nnot_functions;
    S.in.jt_override = xl_cfg.jt; S.in.njt_override = xl_cfg.njt;
    add_hooks(xl_cfg.hooks, xl_cfg.nhooks);
    if (rel_ok) {
        add_hooks(xl_cfg.sp_hooks, xl_cfg.nsp_hooks);
        S.unchecked = xl_cfg.unchecked; S.nunchecked = xl_cfg.nunchecked;
        host_log("translator: using the speed-ups for this version");
    }

    xa_run(&S.in, &S.ana);
    S.clob = (uint32_t *)calloc((size_t)S.ana.nfuncs + 1, 4);
    xs_input xi = { &S.ana, guest_ptr, hooked_fn, savepoint_fn, NULL };
    xs_clobbers(&xi, S.clob);
    uint64_t t1 = host_time_us();
    host_log("translator: %d functions, %d jump tables (%u ms)", S.ana.nfuncs, S.ana.njts, (unsigned)((t1 - t0) / 1000));

    xl_env env = {
        .gk_mem_ptr = (uint32_t)&gk_mem, .irq_flag_ptr = (uint32_t)&gk_irq_flag,
        .fn_irq = (uint32_t)gk_irq, .fn_idle = (uint32_t)gk_idle,
        .fn_call = (uint32_t)gk_call, .fn_jump = (uint32_t)gk_jump,
        .fn_idiv = (uint32_t)xl_idiv, .fn_udiv = (uint32_t)xl_udiv,
        .fn_slow_r8 = (uint32_t)xl_slow_r8, .fn_slow_r16 = (uint32_t)xl_slow_r16, .fn_slow_r32 = (uint32_t)xl_slow_r32,
        .fn_slow_w8 = (uint32_t)xl_slow_w8, .fn_slow_w16 = (uint32_t)xl_slow_w16, .fn_slow_w32 = (uint32_t)xl_slow_w32,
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
            [XH_savepoint] = (uint32_t)gk_savepoint, [XH_setjmp] = XL_SETJMP_FN,
        },
    };
    xl_ctx x = { .env = &env, .guest_ptr = guest_ptr, .resolve = resolve, .clobbers = clobbers, .jumptable = jumptable };
    S.host = (uint32_t *)calloc((size_t)S.ana.nfuncs + 1, 4);
    long *entry = (long *)calloc((size_t)S.ana.nfuncs + 1, sizeof *entry);
    int refused = 0;
    for (int k = 0; k < S.ana.nfuncs; k++) {
        const xa_func *f = &S.ana.funcs[k];
        xl_func xf = { f->start, f->end, is_unchecked(f->start), f->addrs, f->naddrs };
        entry[k] = xl_translate(&x, &xf);
        if (entry[k] < 0) {
            if (refused++ < 8) host_log("translator: %08x not translated: %s at %08x", (unsigned)f->start, x.error, (unsigned)x.error_addr);
            /* a stub in its place: untranslated(c, start) */
            entry[k] = (long)x.n;
            emit_word(&x, 0xE59F1004u);                                  /* ldr r1, [pc, #4] */
            emit_word(&x, 0xE59FC004u);                                  /* ldr r12, [pc, #4] */
            emit_word(&x, 0xE12FFF1Cu);                                  /* bx r12 */
            emit_word(&x, f->start);
            emit_word(&x, (uint32_t)untranslated);
        }
        S.host[k] = (uint32_t)entry[k];
    }
    /* hooked functions: the table entry (and every call) goes to a thunk that
     * calls the host version, with the translated original for @orig hooks */
    size_t lit_at[64];
    for (int h = 0; h < S.nhooks; h++) {
        int k = func_index(S.hooks[h].addr);
        lit_at[h] = 0;
        if (k < 0) { host_log("translator: hook %08x is not a function start", (unsigned)S.hooks[h].addr); continue; }
        uint32_t at = (uint32_t)x.n;
        if (S.hooks[h].orig) {
            emit_word(&x, 0xE59F1004u);                                  /* ldr r1, [pc, #4]: the original */
            emit_word(&x, 0xE59FC004u);                                  /* ldr r12, [pc, #4]: the host function */
            emit_word(&x, 0xE12FFF1Cu);                                  /* bx r12 */
            lit_at[h] = x.n;
            emit_word(&x, (uint32_t)entry[k]);                           /* patched below: word offset -> address */
            emit_word(&x, (uint32_t)S.hooks[h].fn);
        } else {
            emit_word(&x, 0xE59FC000u);                                  /* ldr r12, [pc] */
            emit_word(&x, 0xE12FFF1Cu);                                  /* bx r12 */
            emit_word(&x, (uint32_t)S.hooks[h].fn);
        }
        S.host[k] = at;
    }
    uint64_t t2 = host_time_us();

    size_t bytes = x.n * 4;
    uint8_t *mem = (uint8_t *)host_exec_alloc(bytes);
    if (!mem) { host_log("translator: no executable memory (%u KB)", (unsigned)(bytes >> 10)); return 0; }
    s_code_base = (uint32_t)mem;
    for (int h = 0; h < S.nhooks; h++) if (lit_at[h]) x.code[lit_at[h]] = s_code_base + 4 * x.code[lit_at[h]];
    xl_patch(&x, x.code, s_code_base, host_of, NULL);
    host_exec_write_begin();
    memcpy(mem, x.code, bytes);
    host_exec_write_end(mem, bytes);

    gk_func_table = (gk_func_entry *)calloc((size_t)S.ana.nfuncs + 1, sizeof *gk_func_table);
    for (int k = 0; k < S.ana.nfuncs; k++)
        gk_func_table[k] = (gk_func_entry){ S.ana.funcs[k].start, (gk_func)(void *)(mem + 4 * S.host[k]) };
    gk_func_count = (uint32_t)S.ana.nfuncs;
    host_log("translator: %u KB of ARM code, translated in %u ms, %u ms in all%s", (unsigned)(bytes >> 10),
             (unsigned)((t2 - t1) / 1000), (unsigned)((host_time_us() - t0) / 1000), refused ? " (some functions refused)" : "");
    free(x.code); free(x.relocs); free(entry);
    return 1;
}
