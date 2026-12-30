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
#include "../../../xlate/ppc.h"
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
/* tests (XL_SLOWCOUNT under qemu): how often the slow paths run */
static uint32_t s_slow_cnt[8];       /* reads, pipe writes, other writes, psq_l, psq_st */
#define XL_COUNT(k) (s_slow_cnt[k]++)
static uint32_t xl_slow_r8(uint32_t ea)  { XL_COUNT(0); return gk_mmio_read8(ea); }
static uint32_t xl_slow_r16(uint32_t ea) { XL_COUNT(0); return gk_mmio_read16(ea); }
static uint32_t xl_slow_r32(uint32_t ea) { XL_COUNT(0); return gk_mmio_read32(ea); }
/* GMW's slow branch: the write-gather pipe inline, other registers through the devices */
void gc_fifo_flush(void);
#define XL_PIPE(e) (((e) & 0x3FFF8000u) == 0x0C008000u)
#define XL_GP_PUT(T, b) do { uint8_t *p_ = gk_gp_wp; T b_ = (b); memcpy(p_, &b_, sizeof(T)); p_ += sizeof(T); gk_gp_wp = p_; \
    if (p_ >= gk_gp_lim) gc_fifo_flush(); } while (0)
static void xl_slow_w8(uint32_t ea, uint32_t v)  { XL_COUNT(XL_PIPE(ea) ? 1 : 2); if (XL_PIPE(ea)) XL_GP_PUT(uint8_t, (uint8_t)v); else gk_mmio_write8(ea, (uint8_t)v); }
static void xl_slow_w16(uint32_t ea, uint32_t v) { XL_COUNT(XL_PIPE(ea) ? 1 : 2); if (XL_PIPE(ea)) XL_GP_PUT(uint16_t, __builtin_bswap16((uint16_t)v)); else gk_mmio_write16(ea, (uint16_t)v); }
static void xl_slow_w32(uint32_t ea, uint32_t v) { XL_COUNT(XL_PIPE(ea) ? 1 : 2); if (XL_PIPE(ea)) XL_GP_PUT(uint32_t, __builtin_bswap32(v)); else gk_mmio_write32(ea, v); }
static uint32_t xh_cr_pack(CPU *c) { return gk_cr_pack(c); }
static void xh_cr_unpack(CPU *c, uint32_t v, uint32_t crm) { gk_cr_unpack(c, v, crm); }
static uint32_t xh_xer_pack(CPU *c) { return gk_xer_pack(c); }
static void xh_xer_unpack(CPU *c, uint32_t v) { gk_xer_unpack(c, v); }
static uint64_t xh_fctiw(CPU *c, double b, int tr) { return gk_fctiw(c, b, tr); }
/* the quantized (non-float) halves of the generated code's GK_PSQ_LV and gk_psq_stv */
static void xh_psq_l(CPU *c, uint32_t ea, uint32_t dwi) {
    XL_COUNT(3);
    int d = dwi & 31, w = dwi >> 8 & 1, i = dwi >> 16 & 7;
    uint32_t g = c->gqr[i], t = (g >> 16) & 7, sc = (g >> 24) & 0x3F, z = (t == 4 || t == 6) ? 1 : 2;
    double v0 = gk_psq_read1(t, sc, ea);
    double v1 = w ? 1.0 : gk_psq_read1(t, sc, ea + z);
    c->f[d].ps0 = v0; c->f[d].ps1 = v1;
}
static void xh_psq_st(CPU *c, uint32_t ea, uint32_t dwi) {
    XL_COUNT(4);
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
void hle_vid_pb_pic(CPU *restrict c, gk_func orig);
void hle_vid_i_plane(CPU *restrict c, gk_func orig);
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
    { "hle_vid_pb_pic", (void *)hle_vid_pb_pic, 1 },
    { "hle_vid_i_plane", (void *)hle_vid_i_plane, 1 },
    { "hle_vid_mc_copy", (void *)hle_vid_mc_copy, 0 },
    { "hle_vid_mc_h", (void *)hle_vid_mc_h, 0 },
    { "hle_vid_mc_v", (void *)hle_vid_mc_v, 0 },
    { "hle_vid_mc_hv", (void *)hle_vid_mc_hv, 0 },
    { "hle_vid_mc_blocks", (void *)hle_vid_mc_blocks, 0 },
};

/* ---- translation */

typedef struct { uint32_t addr; void *fn; int orig, abi; const char *name; } hook;
typedef struct {
    xa_input in;
    xa_result ana;
    hook hooks[64];
    int nhooks;
    const uint32_t (*unchecked)[2];
    int nunchecked;
    uint32_t *host;               /* per function: word offset of its entry (translated or thunk) */
    xs_summary *summ;             /* per function: what a call to it reads and changes (summary.h) */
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
/* FPR masks (ps0, ps1) -> the translator's lanes (bit 2n, 2n + 1) */
static uint64_t spread(uint32_t v) {               /* bit n -> bit 2n */
    uint64_t x = v;
    x = (x | (x << 16)) & 0x0000FFFF0000FFFFull;
    x = (x | (x << 8)) & 0x00FF00FF00FF00FFull;
    x = (x | (x << 4)) & 0x0F0F0F0F0F0F0F0Full;
    x = (x | (x << 2)) & 0x3333333333333333ull;
    x = (x | (x << 1)) & 0x5555555555555555ull;
    return x;
}
static uint64_t lanes_of(uint32_t f0, uint32_t f1) { return spread(f0) | spread(f1) << 1; }
static int s_keep_lr;                       /* XL_KEEPLR (tests): every bl sets LR */
static int s_no_plain;                      /* XL_NOPLAIN (tests): every call passes r0 = CPU */
static int callsum(void *user, uint32_t target, xl_callsum *out) {
    (void)user;
    int k = func_index(target);
    if (k < 0 || !S.summ) return 0;
    const xs_summary *s = &S.summ[k];
    out->uc_g = s->uc.g; out->w_g = s->w.g;
    out->uc_l = lanes_of(s->uc.f0, s->uc.f1); out->w_l = lanes_of(s->w.f0, s->w.f1);
    out->lr_free = !s->lr && !s_keep_lr;
    out->plain = !hook_at(target) && !s_keep_lr && !s_no_plain;
    return 1;
}
/* what host code replaces a function, for the summaries (codegen.py's
 * HLE_EXACT: the registers these hooks read and leave changed) */
static int summary_kind(void *user, uint32_t start, xs_regs *u, xs_regs *w) {
    (void)user;
    for (int k = 0; k < xl_cfg.nsavepoints; k++) if (xl_cfg.savepoints[k] == start) return XS_CTX_SAVE;
    const hook *h = hook_at(start);
    if (!h) return XS_PLAIN;
    static const struct { const char *name; uint32_t u, w; } exact[] = {
        { "hle_memmove", 0x78, 0x70 }, { "hle_fill_mem", 0x38, 0 },
        { "hle_vid_mc_copy", 0x78, 0 }, { "hle_vid_mc_h", 0x78, 0 }, { "hle_vid_mc_v", 0x78, 0 },
        { "hle_vid_mc_hv", 0x78, 0 }, { "hle_vid_mc_blocks", 0x78, 0 },
    };
    for (size_t j = 0; j < sizeof exact / sizeof exact[0]; j++)
        if (!strcmp(h->name, exact[j].name)) { *u = (xs_regs){ exact[j].u, 0, 0 }; *w = (xs_regs){ exact[j].w, 0, 0 }; return XS_EXACT; }
    if (!strcmp(h->name, "hle_OSLoadContext")) return XS_CTX_LOAD;
    return h->abi ? XS_HOOK_ABI : XS_HOOK;
}
static int jumptable(void *user, uint32_t bctr, const uint32_t **targets) {
    (void)user;
    const xa_jt *j = xa_jumptable(&S.ana, bctr);
    if (!j) return 0;
    *targets = j->targets;
    return j->n;
}
static uint32_t s_code_base;
/* host code address -> guest function, for the loop sampler (hw.c) */
static uint32_t *s_fn_host, s_fn_end;      /* the functions' C entries in code order; the end of their code */
static int *s_fn_order;                     /* function index of each s_fn_host entry */
uint32_t xl_func_start(int id) { return id >= 0 && id < S.ana.nfuncs ? S.ana.funcs[id].start : 0; }
uint32_t xl_module_guest_of_host(uintptr_t pc);
uint32_t xl_guest_of_host(uintptr_t pc) {
    if (!s_fn_host) return xl_module_guest_of_host(pc);      /* the game code file's code */
    if (pc < s_fn_host[0] || pc >= s_fn_end) return 0;
    int lo = 0, hi = S.ana.nfuncs - 1;
    while (lo < hi) { int mid = (lo + hi + 1) / 2; if (s_fn_host[mid] <= pc) lo = mid; else hi = mid - 1; }
    return S.ana.funcs[s_fn_order[lo]].start;
}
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
        S.hooks[S.nhooks++] = (hook){ h[k].addr, k_hle[j].fn, k_hle[j].orig, at && !strcmp(at, "@abi"), k_hle[j].name };
    }
}
/* the host version of a function that is hooked with its original at hand
 * (name@orig), for code files made before that hook existed (xl_module.c) */
void *xl_orig_hook(int k, uint32_t *addr) {
    if (k >= xl_cfg.nsp_hooks) return NULL;
    const char *at = strchr(xl_cfg.sp_hooks[k].name, '@');
    *addr = xl_cfg.sp_hooks[k].addr;
    if (at && !strcmp(at, "@orig"))
        for (size_t j = 0; j < sizeof k_hle / sizeof k_hle[0]; j++)
            if (k_hle[j].orig && !strncmp(k_hle[j].name, xl_cfg.sp_hooks[k].name, (size_t)(at - xl_cfg.sp_hooks[k].name)) &&
                !k_hle[j].name[at - xl_cfg.sp_hooks[k].name]) return k_hle[j].fn;
    *addr = 0;
    return (void *)1;                                    /* another kind: go on with the next */
}
/* XL_PROFILE=file (tests under qemu): basic-block counters, written out at
 * exit as one line per translated instruction (guest address, function,
 * opcode, ARM words, runs); XL_PROF_FROM=n counts from frame n only */
static uint32_t *s_prof_cnt, *s_prof_base_snap;
static xl_ctx *s_prof_x;
#define XL_PROF_BLOCKS (1u << 20)
void xl_prof_frame(int frame) {
    if (getenv("XL_SLOWCOUNT") && frame % 100 == 0) {
        host_log("slow paths in 100 frames: reads %u, pipe writes %u, other writes %u, psq_l %u, psq_st %u",
                 s_slow_cnt[0], s_slow_cnt[1], s_slow_cnt[2], s_slow_cnt[3], s_slow_cnt[4]);
        memset(s_slow_cnt, 0, sizeof s_slow_cnt);
    }
    static int from = -2;
    if (from == -2) from = getenv("XL_PROF_FROM") ? atoi(getenv("XL_PROF_FROM")) : -1;
    if (!s_prof_cnt || frame != from) return;
    s_prof_base_snap = (uint32_t *)malloc(XL_PROF_BLOCKS * 4);
    memcpy(s_prof_base_snap, s_prof_cnt, XL_PROF_BLOCKS * 4);
    host_log("translator: profile from frame %d", frame);
}
static void prof_dump(void) {
    FILE *f = fopen(getenv("XL_PROFILE"), "w");
    if (!f || !s_prof_x) return;
    for (size_t k = 0; k < s_prof_x->nprof; k++) {
        const struct xl_prof_ins *p = &s_prof_x->prof[k];
        uint32_t n = s_prof_cnt[p->block] - (s_prof_base_snap ? s_prof_base_snap[p->block] : 0);
        if (n) fprintf(f, "%08x %08x %s %u %u\n", (unsigned)p->guest, (unsigned)p->func, ppc_op_name(p->op), (unsigned)p->words, (unsigned)n);
    }
    fclose(f);
}

static void emit_word(xl_ctx *x, uint32_t w) {
    if (x->n == x->cap) { x->cap = x->cap ? x->cap * 2 : 4096; x->code = (uint32_t *)realloc(x->code, x->cap * 4); }
    x->code[x->n++] = w;
}

int xl_boot_translate(uint32_t dol_off) {
    host_membench();                          /* guest RAM timings for the log */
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
    S.summ = (xs_summary *)calloc((size_t)S.ana.nfuncs + 1, sizeof *S.summ);
    xs_sum_input si = { &S.ana, guest_ptr, summary_kind, NULL, NULL };
    xs_summaries(&si, S.summ);
    uint64_t t1 = host_time_us();
    host_log("translator: %d functions, %d jump tables (%u ms)", S.ana.nfuncs, S.ana.njts, (unsigned)((t1 - t0) / 1000));

    xl_env env = {
        .gk_mem_ptr = (uint32_t)&gk_mem, 
        .fn_irq = (uint32_t)gk_irq, .fn_idle = (uint32_t)gk_idle,
        .fn_call = (uint32_t)gk_call, .fn_jump = (uint32_t)gk_jump,
        .fn_idiv = (uint32_t)xl_idiv, .fn_udiv = (uint32_t)xl_udiv,
        .fn_slow_r8 = (uint32_t)xl_slow_r8, .fn_slow_r16 = (uint32_t)xl_slow_r16, .fn_slow_r32 = (uint32_t)xl_slow_r32,
        .fn_slow_w8 = (uint32_t)xl_slow_w8, .fn_slow_w16 = (uint32_t)xl_slow_w16, .fn_slow_w32 = (uint32_t)xl_slow_w32,
        .gp_ptrs = (uint32_t)&gk_gp, .fn_fifo_flush = (uint32_t)gc_fifo_flush,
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
    static xl_ctx x;
    x = (xl_ctx){ .env = &env, .guest_ptr = guest_ptr, .resolve = resolve, .callsum = callsum, .jumptable = jumptable };
    /* test switches (comparisons under qemu): each turns one optimisation off */
    if (getenv("XL_NOFPR")) x.no_fpr_cache = 1;
    if (getenv("XL_NOFLAGS")) x.no_flag_fusion = 1;
    if (getenv("XL_NOCRELIM")) x.no_cr_elim = 1;
    if (getenv("XL_NOSUMM")) x.callsum = NULL;
    if (getenv("XL_NOMIRROR")) x.no_mirror = 1;
    if (getenv("XL_NOCOLD")) x.no_cold = 1;
    if (getenv("XL_NODIRECT")) x.no_direct = 1;
    if (getenv("XL_OLDFRAME")) x.old_frame = 1;
    if (getenv("XL_KEEPLR")) s_keep_lr = 1;
    if (getenv("XL_NOCOLLAPSE")) x.no_loop_collapse = 1;
    if (getenv("XL_NOJTINDEX")) x.no_jt_index = 1;
    if (getenv("XL_FLATW")) x.flat_weights = 1;
    if (getenv("XL_NOFORMS")) x.no_forms = 1;
    if (getenv("XL_NOPIPE")) x.no_pipe_inline = 1;
    {   /* device time profile, only with R3V_PROFILE=1 (a few % slower) */
        const char *pe = getenv("R3V_PROFILE");
        extern uint32_t *gc_prof_counts; extern int gc_prof_n;
        if (pe && atoi(pe) != 0) {
            x.profile_marks = 1;
            gc_prof_n = S.ana.nfuncs;
            gc_prof_counts = (uint32_t *)calloc((size_t)S.ana.nfuncs + 16, 4);
        }
    }
    if (getenv("XL_NOPLAIN")) s_no_plain = 1;
    if (getenv("XL_PROFILE")) {
        s_prof_cnt = (uint32_t *)calloc(XL_PROF_BLOCKS, 4);
        x.prof_base = (uint32_t)s_prof_cnt;
        s_prof_x = &x;
        atexit(prof_dump);
    }
    S.host = (uint32_t *)calloc((size_t)S.ana.nfuncs + 1, 4);
    uint32_t *centry = (uint32_t *)calloc((size_t)S.ana.nfuncs + 1, 4);   /* C entry (table, @orig) */
    long *entry = (long *)calloc((size_t)S.ana.nfuncs + 1, sizeof *entry);
    int refused = 0;
    /* Code layout: the functions the game runs most ([layout] hot) first and
     * together, so that the code run every frame spans as few cache lines,
     * TLB pages and L2 sets as can be; the rest after them, in address order. */
    int *order = (int *)malloc(((size_t)S.ana.nfuncs + 1) * sizeof *order), norder = 0;
    uint8_t *placed = (uint8_t *)calloc((size_t)S.ana.nfuncs + 1, 1);
    if (!getenv("XL_NOLAYOUT"))
        for (int h = 0; h < xl_cfg.nhot; h++) {
            int k = func_index(xl_cfg.hot[h]);
            if (k >= 0 && !placed[k]) { placed[k] = 1; order[norder++] = k; }
        }
    int nhot_placed = norder;
    for (int k = 0; k < S.ana.nfuncs; k++) if (!placed[k]) order[norder++] = k;
    free(placed);
    size_t hot_words = 0;
    for (int o = 0; o < norder; o++) {
        int k = order[o];
        if (o == nhot_placed) hot_words = x.n;
        const xa_func *f = &S.ana.funcs[k];
        xl_func xf = { f->start, f->end, is_unchecked(f->start), f->addrs, f->naddrs, k };
        entry[k] = xl_translate(&x, &xf);
        if (entry[k] < 0) {
            if (refused++ < 8) host_log("translator: %08x not translated: %s at %08x", (unsigned)f->start, x.error, (unsigned)x.error_addr);
            /* a stub in its place: untranslated(c, start); translated callers
             * enter one word early (they need not pass r0 = CPU, r11 has it) */
            entry[k] = (long)x.n;
            emit_word(&x, 0xE1A0000Bu);                                  /* mov r0, r11 */
            emit_word(&x, 0xE59F1004u);                                  /* ldr r1, [pc, #4] */
            emit_word(&x, 0xE59FC004u);                                  /* ldr r12, [pc, #4] */
            emit_word(&x, 0xE12FFF1Cu);                                  /* bx r12 */
            emit_word(&x, f->start);
            emit_word(&x, (uint32_t)untranslated);
            S.host[k] = (uint32_t)entry[k];
            centry[k] = (uint32_t)entry[k] + 1;
            continue;
        }
        centry[k] = (uint32_t)entry[k];
        S.host[k] = (uint32_t)entry[k] + XL_CENTRY_WORDS;            /* calls from translated code */
    }
    size_t fn_words = x.n;
    if (nhot_placed == norder) hot_words = x.n;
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
            emit_word(&x, centry[k]);                                    /* patched below: word offset -> address */
            emit_word(&x, (uint32_t)S.hooks[h].fn);
        } else {
            emit_word(&x, 0xE59FC000u);                                  /* ldr r12, [pc] */
            emit_word(&x, 0xE12FFF1Cu);                                  /* bx r12 */
            emit_word(&x, (uint32_t)S.hooks[h].fn);
        }
        S.host[k] = centry[k] = at;
    }
    uint64_t t2 = host_time_us();

    size_t bytes = x.n * 4;
    uint8_t *mem = (uint8_t *)host_exec_alloc(bytes);
    if (!mem) { host_log("translator: no executable memory (%u KB)", (unsigned)(bytes >> 10)); return 0; }
    s_code_base = (uint32_t)mem;
    for (int h = 0; h < S.nhooks; h++) if (lit_at[h]) x.code[lit_at[h]] = s_code_base + 4 * x.code[lit_at[h]];
    xl_patch(&x, x.code, s_code_base, host_of, NULL);
    host_exec_copy(mem, x.code, bytes);

    uint32_t *fn_host = (uint32_t *)calloc((size_t)S.ana.nfuncs + 1, 4);
    for (int o = 0; o < S.ana.nfuncs; o++) fn_host[o] = s_code_base + 4 * (uint32_t)entry[order[o]];
    s_fn_order = order;
    s_fn_host = fn_host;
    s_fn_end = s_code_base + 4 * (uint32_t)fn_words;
    gk_func_table = (gk_func_entry *)calloc((size_t)S.ana.nfuncs + 1, sizeof *gk_func_table);
    for (int k = 0; k < S.ana.nfuncs; k++)
        gk_func_table[k] = (gk_func_entry){ S.ana.funcs[k].start, (gk_func)(void *)(mem + 4 * centry[k]) };
    gk_func_count = (uint32_t)S.ana.nfuncs;
    host_log("translator: %u KB of ARM code, translated in %u ms, %u ms in all%s", (unsigned)(bytes >> 10),
             (unsigned)((t2 - t1) / 1000), (unsigned)((host_time_us() - t0) / 1000), refused ? " (some functions refused)" : "");
    if (nhot_placed) host_log("translator: %d most used functions first (%u KB)", nhot_placed, (unsigned)(hot_words >> 8));
    if (x.nblocks > XL_PROF_BLOCKS) host_fatal("translator: profile has %u blocks", (unsigned)x.nblocks);
    free(x.code); free(x.relocs); free(entry); free(centry);
    return 1;
}
