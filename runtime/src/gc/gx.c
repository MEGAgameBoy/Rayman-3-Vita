/*
 * GX: Flipper command-stream decoder and software renderer.
 *
 * Decodes the command stream (CP/XF/BP register loads, indexed loads,
 * display-list calls, draw primitives), decodes vertices according to the
 * VCD/VAT, transforms them through the XF matrices, projection and viewport,
 * and rasterises into a 640x528 EFB with depth test, alpha compare, a TEV
 * combiner evaluated per pixel, texture sampling (all GameCube texture
 * formats) and blending. EFB->XFB copies present a frame.
 *
 * A software renderer is the correctness baseline and runs on any host,
 * the Vita included, without a shader compiler. It is not fast enough for
 * full-speed play on the Vita; a GXM backend is the next step (see README).
 * Register layouts follow public documentation (YAGCD, libogc gx.h).
 */
#include "gc.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>

void gc_pe_finish(void);
void gc_pe_token(uint16_t tok, int irq);

#define EFB_W 640
#define EFB_H 528

static uint32_t s_cp[256];
static uint32_t s_xf[0x1100];
static uint32_t s_bp[256];
static uint32_t s_tmem_tlut[0x2000 / 4];   /* TLUT area of TMEM, as 16-bit entries */
static uint16_t s_tlut[2][16][256];         /* decoded palette cache unused slot */
static uint32_t s_efb[EFB_W * EFB_H];
static float    s_zb[EFB_W * EFB_H];
uint32_t gx_frame_count;
/* Hitches (stats): the longest time between two shown frames in each report,
 * and how many took over 50 and 100 ms; and the shader programs made then
 * (a new combination of the game's texture stages needs one). */
uint32_t gx_prog_made; uint64_t gx_prog_us;
static uint64_t s_gap_last, s_gap_max; static uint32_t s_gap_50, s_gap_100;
static void gx_frame_gap(void) {
    uint64_t now = host_time_us();
    if (s_gap_last) {
        uint64_t g = now - s_gap_last;
        if (g > s_gap_max) s_gap_max = g;
        if (g > 50000) s_gap_50++;
        if (g > 100000) s_gap_100++;
    }
    s_gap_last = now;
}
uint32_t gx_frames_done;                /* copies to the XFB with something drawn (GX thread) */
static int s_dump_state;                /* frame dump: 0 off, 1 waiting for a frame end, 2 recording, 3 recorded */
static int s_dump_xfb;                  /* frame dump: a copy to the XFB was made */

/* command bytes waiting for the parser; grows for primitives drawn straight
 * through the FIFO, which can be several MB (65535 vertices) */
static uint8_t *s_fifo;
static uint32_t s_fifo_cap;
#define FIFO_MAX (16u * 1024 * 1024)
static uint32_t s_fifo_len;
uint64_t gx_stat_us;                        /* time spent decoding and drawing (stats) */
uint64_t gx_present_us;                     /* time spent presenting (stats) */
static uint64_t s_present_in_parse_us;      /* of it: presents run from inside parse() (EFB copies) */
static int s_parsing;                       /* parse() running on this (the GX) thread */
uint64_t gx_glcall_us;                      /* of gx_stat_us: inside GL draw submission */
uint32_t gx_tex_decodes;                    /* textures decoded (cache misses) */
uint64_t gx_decode_us, gx_xf_us;            /* of gx_stat_us: vertex decoding, transform + lighting */
uint32_t gx_vertices, gx_draw_calls;
uint32_t gx_prims, gx_bp_writes, gx_bp_same;    /* per-frame stats */
static uint32_t s_parse_need;               /* FIFO: bytes the pending command needs */

#ifdef R3V_HAVE_GL
static int s_gl;                            /* GPU renderer active (gx_gl.inc) */
static int gl_xf_active(void);
static int gl_xf_checking(void);
static void gl_xf_write(void);
static int s_pcopy_n;                       /* copies to texture still to be made (gx_gl.inc) */
static uint32_t s_draw_seq;
static void gl_copies_before_draw(void);
#else
#define s_gl 0
#endif

static inline float xf_f(uint32_t a) { float f; memcpy(&f, &s_xf[a], 4); return f; }

static void gxt_start(void);
static void vw_start(void);

void gx_init(void) {
    memset(s_cp, 0, sizeof s_cp); memset(s_xf, 0, sizeof s_xf); memset(s_bp, 0, sizeof s_bp);
    for (int i = 0; i < EFB_W * EFB_H; i++) { s_efb[i] = 0xFF000000u; s_zb[i] = 1.0f; }
    s_fifo_len = 0; s_parse_need = 0;
    (void)s_tlut;
#ifdef R3V_HAVE_GL
    {
        int gx_gl_init(void);
        s_gl = gx_gl_init();
        if (!s_gl) host_log("renderer: software");
        else { gxt_start(); vw_start(); }
    }
#endif
}

static void gx_pe_event(int type, uint32_t val);
void gx_reset_fifo_state(void) { s_fifo_len = 0; s_parse_need = 0; }   /* (only before the GX thread starts) */

/* bring-up diagnostics: bytes waiting in the command parser */
uint32_t gx_pending(char *head, int n) {
    int k = 0;
    for (uint32_t i = 0; i < s_fifo_len && i < (uint32_t)n; i++) k += sprintf(head + k, "%02x", s_fifo[i]);
    head[k] = 0;
    return s_fifo_len;
}

/* ======================================================= texture decode */

typedef struct {
    uint32_t addr, fmt, w, h, tlut, sum;
    uint32_t *px;               /* decoded RGBA (software renderer only) */
    uint32_t gl;                /* GL texture name (GPU renderer; GLuint) */
    uint16_t wrap;
    int valid;
    uint32_t seen;              /* s_tex_epoch when its contents were last checked */
} tex_entry;
/* Textures are checked (sampled hash of their memory) once per epoch, not at
 * every use: hashing touches up to 256 cache lines per texture, and a 3D frame
 * binds textures a few hundred times. The epoch advances with every frame
 * copied out, every TLUT load and every texture cache invalidation (which the
 * SDK issues when the game changes texture memory). */
static uint32_t s_tex_epoch = 1;
#define TEX_CACHE 64
static tex_entry s_tc[TEX_CACHE];
static int s_tc_next;

static inline uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return r | (g << 8) | (b << 16) | (a << 24);
}
static inline uint32_t c565(uint16_t v) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return rgba((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255);
}
static inline uint32_t c5a3(uint16_t v) {
    if (v & 0x8000) {
        uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return rgba((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2), 255);
    }
    uint32_t a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
    return rgba(r * 17, g * 17, b * 17, (a << 5) | (a << 2) | (a >> 1));
}
static inline uint32_t cia8(uint16_t v) {
    uint32_t i = v & 0xFF, a = v >> 8;
    return rgba(i, i, i, a);
}

static uint32_t tlut_color(uint32_t tfmt, uint32_t tmem_off, uint32_t idx) {
    uint32_t e = (tmem_off + idx) & 0xFFF;
    uint16_t v = (uint16_t)(s_tmem_tlut[e >> 1] >> ((e & 1) ? 0 : 16));
    return tfmt == 0 ? cia8(v) : tfmt == 1 ? c565(v) : c5a3(v);
}

static void decode_texture(uint32_t *out, uint32_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t tlut) {
    const uint8_t *src = gk_mem + (addr & 0x01FFFFFFu);
    uint32_t tw, th;
    switch (fmt) {
    case 0: case 8: case 14: tw = 8; th = 8; break;     /* I4, CI4, CMPR */
    case 1: case 2: case 9: tw = 8; th = 4; break;      /* I8, IA4, CI8 */
    default: tw = 4; th = 4; break;
    }
    uint32_t tfmt = (tlut >> 10) & 3, toff = (tlut & 0x3FF) << 4;
    uint32_t bw = (w + tw - 1) / tw, bh = (h + th - 1) / th;
    const uint8_t *p = src;
    for (uint32_t by = 0; by < bh; by++)
    for (uint32_t bx = 0; bx < bw; bx++) {
        if (fmt == 14) {                                  /* CMPR: 2x2 DXT1 sub-blocks */
            for (int sb = 0; sb < 4; sb++) {
                uint16_t c0 = (uint16_t)(p[0] << 8 | p[1]), c1 = (uint16_t)(p[2] << 8 | p[3]);
                uint32_t pal[4]; pal[0] = c565(c0); pal[1] = c565(c1);
                for (int k = 0; k < 3; k++) {
                    uint32_t a = (pal[0] >> (8 * k)) & 255, b = (pal[1] >> (8 * k)) & 255;
                    uint32_t m2, m3;
                    if (c0 > c1) { m2 = (2 * a + b) / 3; m3 = (a + 2 * b) / 3; }
                    else { m2 = (a + b) / 2; m3 = 0; }
                    if (k == 0) { pal[2] = m2; pal[3] = m3; }
                    else { pal[2] |= m2 << (8 * k); pal[3] |= m3 << (8 * k); }
                }
                pal[2] |= 0xFF000000u;
                pal[3] |= (c0 > c1) ? 0xFF000000u : 0;
                for (int y = 0; y < 4; y++) {
                    uint8_t bits = p[4 + y];
                    for (int x = 0; x < 4; x++) {
                        uint32_t X = bx * 8 + (sb & 1) * 4 + x, Y = by * 8 + (sb >> 1) * 4 + y;
                        if (X < w && Y < h) out[Y * w + X] = pal[(bits >> (6 - 2 * x)) & 3];
                    }
                }
                p += 8;
            }
            continue;
        }
        if (fmt == 6) {                                   /* RGBA8: AR plane then GB plane */
            for (uint32_t i = 0; i < 16; i++) {
                uint32_t X = bx * 4 + (i & 3), Y = by * 4 + (i >> 2);
                uint32_t a = p[2 * i], r = p[2 * i + 1], g = p[32 + 2 * i], b = p[33 + 2 * i];
                if (X < w && Y < h) out[Y * w + X] = rgba(r, g, b, a);
            }
            p += 64;
            continue;
        }
        for (uint32_t y = 0; y < th; y++)
        for (uint32_t x = 0; x < tw; x++) {
            uint32_t X = bx * tw + x, Y = by * th + y, c;
            switch (fmt) {
            case 0: { uint8_t v = p[(y * 8 + x) / 2]; uint32_t i = (x & 1) ? (v & 15) : (v >> 4); i *= 17; c = rgba(i, i, i, i); break; }
            case 1: { uint32_t i = p[y * 8 + x]; c = rgba(i, i, i, i); break; }
            case 2: { uint8_t v = p[y * 8 + x]; uint32_t i = (v & 15) * 17, a = (v >> 4) * 17; c = rgba(i, i, i, a); break; }
            case 3: c = cia8((uint16_t)(p[2 * (y * 4 + x)] << 8 | p[2 * (y * 4 + x) + 1])); break;
            case 4: c = c565((uint16_t)(p[2 * (y * 4 + x)] << 8 | p[2 * (y * 4 + x) + 1])); break;
            case 5: c = c5a3((uint16_t)(p[2 * (y * 4 + x)] << 8 | p[2 * (y * 4 + x) + 1])); break;
            case 8: { uint8_t v = p[(y * 8 + x) / 2]; c = tlut_color(tfmt, toff, (x & 1) ? (v & 15) : (v >> 4)); break; }
            case 9: c = tlut_color(tfmt, toff, p[y * 8 + x]); break;
            case 10: c = tlut_color(tfmt, toff, (uint32_t)(p[2 * (y * 4 + x)] << 8 | p[2 * (y * 4 + x) + 1]) & 0x3FFF); break;
            default: c = rgba(255, 0, 255, 255); break;
            }
            if (X < w && Y < h) out[Y * w + X] = c;
        }
        p += 32;
    }
}

static uint32_t tex_bytes(uint32_t fmt, uint32_t w, uint32_t h) {
    uint32_t bpp = (fmt == 0 || fmt == 8 || fmt == 14) ? 4 : (fmt == 1 || fmt == 2 || fmt == 9) ? 8 : (fmt == 6) ? 32 : 16;
    return ((w + 7) & ~7u) * ((h + 7) & ~7u) * bpp / 8;
}

static const tex_entry *get_texture(int map) {
    static const uint8_t img0[8] = { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB };
    static const uint8_t img3[8] = { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 };
    static const uint8_t tlr[8] = { 0x98, 0x99, 0x9A, 0x9B, 0xB8, 0xB9, 0xBA, 0xBB };
    uint32_t i0 = s_bp[img0[map]];
    uint32_t w = (i0 & 0x3FF) + 1, h = ((i0 >> 10) & 0x3FF) + 1, fmt = (i0 >> 20) & 0xF;
    uint32_t addr = (s_bp[img3[map]] & 0xFFFFFF) << 5;
    uint32_t tlut = s_bp[tlr[map]];
    uint32_t n = tex_bytes(fmt, w, h);
    if ((addr & 0x01FFFFFF) + n > GK_MEM1_SIZE) return NULL;
    for (int k = 0; k < TEX_CACHE; k++) {           /* already checked in this epoch */
        tex_entry *e = &s_tc[k];
        if (e->seen == s_tex_epoch && e->valid && e->addr == addr && e->fmt == fmt && e->w == w && e->h == h && e->tlut == tlut) return e;
    }
    const uint32_t *q = (const uint32_t *)(gk_mem + (addr & 0x01FFFFFF));
    uint32_t sum = 0;
    for (uint32_t k = 0; k < n / 4; k += 1 + n / 256) sum = sum * 31 + q[k];
    if (fmt >= 8 && fmt <= 10) sum ^= s_tmem_tlut[(tlut & 0x3FF) << 3] * 7 + tlut;
    for (int k = 0; k < TEX_CACHE; k++) {
        tex_entry *e = &s_tc[k];
        if (e->valid && e->addr == addr && e->fmt == fmt && e->w == w && e->h == h && e->tlut == tlut && e->sum == sum) { e->seen = s_tex_epoch; return e; }
    }
    tex_entry *e = &s_tc[s_tc_next++ % TEX_CACHE];
    free(e->px);
    e->px = (uint32_t *)malloc(w * h * 4);
    if (!e->px) { e->valid = 0; return NULL; }
    e->addr = addr; e->fmt = fmt; e->w = w; e->h = h; e->tlut = tlut; e->sum = sum; e->valid = 1; e->seen = s_tex_epoch;
    for (int k = 0; k < TEX_CACHE; k++)             /* an older copy of this texture is stale now */
        if (&s_tc[k] != e && s_tc[k].valid && s_tc[k].addr == addr && s_tc[k].fmt == fmt && s_tc[k].w == w && s_tc[k].h == h && s_tc[k].tlut == tlut) s_tc[k].seen = 0;
    decode_texture(e->px, addr, fmt, w, h, tlut);
    gx_tex_decodes++;
#ifdef R3V_HAVE_GL
    if (s_gl) {                                 /* the GPU keeps its own copy */
        void gl_upload_entry_ext(tex_entry *e);
        gl_upload_entry_ext(e);
        free(e->px); e->px = NULL;
    }
#endif
    return e;
}

/* ========================================================= vertex decode */

typedef struct {
    float pos[3], nrm[3];
    float col[2][4];
    float tex[8][2];
    int pnmtx, texmtx[8];
} gvtx;

#ifdef R3V_HAVE_GL
static void gl_draw_raw(int prim, const gvtx *gs, int count);
static void gl_draw_raw_data(int prim, int vat, const uint8_t *data, int count);
#endif

typedef struct { float x, y, z, w; float col[2][4]; float tex[8][3]; } svtx;   /* clip space */

/* GL vertex (also the layout of the fast path, gx_fast.inc) */
typedef struct { float pos[4]; uint8_t c0[4], c1[4]; float t[8][3]; } glvtx;

static uint8_t col8(float v) { v *= 255.f; return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f)); }

static void gl_vertex(const svtx *s, glvtx *o, float wd, float ht, float zr, float xo, float yo, float fz, int ntex) {
    float w = s->w;
    o->pos[0] = 2.f * (s->x * wd + (xo - 342.f) * w) / (float)EFB_W - w;
    o->pos[1] = 2.f * (s->y * ht + (yo - 342.f) * w) / (float)EFB_H - w;
    o->pos[2] = 2.f * (s->z * zr + fz * w) / 16777215.f - w;
    o->pos[3] = w;
    for (int k = 0; k < 4; k++) { o->c0[k] = col8(s->col[0][k]); o->c1[k] = col8(s->col[1][k]); }
    for (int t = 0; t < ntex; t++) {
        o->t[t][0] = s->tex[t][0]; o->t[t][1] = s->tex[t][1];
        float q = s->tex[t][2];
        o->t[t][2] = (q == 0.f) ? 1.f : q;
    }
}

/* CPU-transform batches use a packed layout: position, two colours and only
 * the texture coordinates the batch uses (glvtx without the unused tail) */
#define GLV_STRIDE(ntex) (24 + 12 * (ntex))

static float read_comp(const uint8_t **pp, int fmt, float scale) {
    const uint8_t *p = *pp;
    float v;
    switch (fmt) {
    case 0: v = (float)p[0]; *pp += 1; break;
    case 1: v = (float)(int8_t)p[0]; *pp += 1; break;
    case 2: v = (float)(uint16_t)(p[0] << 8 | p[1]); *pp += 2; break;
    case 3: v = (float)(int16_t)(p[0] << 8 | p[1]); *pp += 2; break;
    default: { uint32_t u = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; memcpy(&v, &u, 4); *pp += 4; return v; }
    }
    return v * scale;
}

static void read_color(const uint8_t **pp, int fmt, float out[4]) {
    const uint8_t *p = *pp;
    uint32_t r, g, b, a = 255;
    switch (fmt) {
    case 0: { uint16_t v = (uint16_t)(p[0] << 8 | p[1]); uint32_t c = c565(v); r = c & 255; g = (c >> 8) & 255; b = (c >> 16) & 255; *pp += 2; break; }
    case 1: r = p[0]; g = p[1]; b = p[2]; *pp += 3; break;
    case 2: r = p[0]; g = p[1]; b = p[2]; *pp += 4; break;
    case 3: { uint16_t v = (uint16_t)(p[0] << 8 | p[1]); r = ((v >> 12) & 15) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; *pp += 2; break; }
    case 4: { uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2]; r = ((v >> 18) & 63) * 255 / 63; g = ((v >> 12) & 63) * 255 / 63; b = ((v >> 6) & 63) * 255 / 63; a = (v & 63) * 255 / 63; *pp += 3; break; }
    default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; *pp += 4; break;
    }
    const float k = 1.f / 255.f;
    out[0] = (float)r * k; out[1] = (float)g * k; out[2] = (float)b * k; out[3] = (float)a * k;
}

static const uint8_t *attr_ptr(int arr, uint32_t idx) {
    uint32_t base = s_cp[0xA0 + arr] & 0x03FFFFFF, stride = s_cp[0xB0 + arr] & 0xFF;
    return gk_mem + ((base + idx * stride) & 0x01FFFFFF);
}

typedef struct { int size; } vfmt_info;

static int comp_size(int fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }
static int color_size(int fmt) { static const int s[8] = { 2, 3, 4, 2, 3, 4, 4, 4 }; return s[fmt & 7]; }

static int attr_mode(int which) {   /* 0 none 1 direct 2 idx8 3 idx16 */
    uint32_t lo = s_cp[0x50], hi = s_cp[0x60];
    if (which < 9) return (int)((lo >> which) & 1);           /* matrix indices: direct only */
    if (which == 9) return (int)((lo >> 9) & 3);              /* position */
    if (which == 10) return (int)((lo >> 11) & 3);            /* normal */
    if (which == 11) return (int)((lo >> 13) & 3);            /* color0 */
    if (which == 12) return (int)((lo >> 15) & 3);            /* color1 */
    return (int)((hi >> (2 * (which - 13))) & 3);             /* tex0..7 */
}

typedef struct {
    int poscnt, posfmt; float posscale;
    int nrmcnt, nrmfmt, nrmidx3;
    int colfmt[2];
    int texcnt[8], texfmt[8]; float texscale[8];
} vat_t;

static void get_vat(int n, vat_t *v) {
    uint32_t a = s_cp[0x70 + n], b = s_cp[0x80 + n], c = s_cp[0x90 + n];
    v->poscnt = a & 1; v->posfmt = (a >> 1) & 7; v->posscale = 1.0f / (float)(1u << ((a >> 4) & 31));
    v->nrmcnt = (a >> 9) & 1; v->nrmfmt = (a >> 10) & 7; v->nrmidx3 = (a >> 31) & 1;
    v->colfmt[0] = (a >> 14) & 7; v->colfmt[1] = (a >> 18) & 7;
    int tc[8], tf[8], ts[8];
    tc[0] = (a >> 21) & 1; tf[0] = (a >> 22) & 7; ts[0] = (a >> 25) & 31;
    tc[1] = b & 1; tf[1] = (b >> 1) & 7; ts[1] = (b >> 4) & 31;
    tc[2] = (b >> 9) & 1; tf[2] = (b >> 10) & 7; ts[2] = (b >> 13) & 31;
    tc[3] = (b >> 18) & 1; tf[3] = (b >> 19) & 7; ts[3] = (b >> 22) & 31;
    tc[4] = (b >> 27) & 1; tf[4] = (b >> 28) & 7; ts[4] = c & 31;
    tc[5] = (c >> 5) & 1; tf[5] = (c >> 6) & 7; ts[5] = (c >> 9) & 31;
    tc[6] = (c >> 14) & 1; tf[6] = (c >> 15) & 7; ts[6] = (c >> 18) & 31;
    tc[7] = (c >> 23) & 1; tf[7] = (c >> 24) & 7; ts[7] = (c >> 27) & 31;
    for (int i = 0; i < 8; i++) { v->texcnt[i] = tc[i]; v->texfmt[i] = tf[i]; v->texscale[i] = 1.0f / (float)(1u << ts[i]); }
}

static int vertex_size(int vatn) {
    vat_t v; get_vat(vatn, &v);
    int s = 0;
    for (int i = 0; i < 9; i++) s += attr_mode(i);
    int m;
    if ((m = attr_mode(9))) s += m == 1 ? comp_size(v.posfmt) * (v.poscnt ? 3 : 2) : m == 2 ? 1 : 2;
    if ((m = attr_mode(10))) {
        int n = v.nrmcnt ? 9 : 3;
        if (m == 1) s += comp_size(v.nrmfmt) * n;
        else s += (m == 2 ? 1 : 2) * ((v.nrmcnt && v.nrmidx3) ? 3 : 1);
    }
    for (int k = 0; k < 2; k++) if ((m = attr_mode(11 + k))) s += m == 1 ? color_size(v.colfmt[k]) : m == 2 ? 1 : 2;
    for (int t = 0; t < 8; t++) if ((m = attr_mode(13 + t))) s += m == 1 ? comp_size(v.texfmt[t]) * (v.texcnt[t] ? 2 : 1) : m == 2 ? 1 : 2;
    return s;
}

/* vertex format of the primitive being decoded (set once per primitive) */
static vat_t s_dec_vat;
static int s_dec_mode[21];
static int s_dec_vatn = -1;

static uint32_t s_dec_base[12], s_dec_stride[12];   /* vertex arrays, per primitive */
static void decode_prepare(int vatn) {
    get_vat(vatn, &s_dec_vat);
    for (int i = 0; i < 21; i++) s_dec_mode[i] = attr_mode(i);
    for (int a = 0; a < 12; a++) { s_dec_base[a] = s_cp[0xA0 + a] & 0x03FFFFFF; s_dec_stride[a] = s_cp[0xB0 + a] & 0xFF; }
    s_dec_vatn = vatn;
}
#define DEC_PTR(arr, idx) (gk_mem + ((s_dec_base[arr] + (idx) * s_dec_stride[arr]) & 0x01FFFFFF))

static void decode_vertex(const uint8_t **pp, int vatn, gvtx *o) {
    (void)vatn;
    #define v (*vp)
    const vat_t *vp = &s_dec_vat;
    #define attr_mode(i) s_dec_mode[i]
    const uint8_t *p = *pp;
    uint32_t ma = s_cp[0x30], mb = s_cp[0x40];
    o->pnmtx = (int)(ma & 63);
    o->texmtx[0] = (int)((ma >> 6) & 63); o->texmtx[1] = (int)((ma >> 12) & 63);
    o->texmtx[2] = (int)((ma >> 18) & 63); o->texmtx[3] = (int)((ma >> 24) & 63);
    o->texmtx[4] = (int)(mb & 63); o->texmtx[5] = (int)((mb >> 6) & 63);
    o->texmtx[6] = (int)((mb >> 12) & 63); o->texmtx[7] = (int)((mb >> 18) & 63);
    /* per-vertex matrix indices are row numbers, like MATINDEX (GX_PNMTX1 = 3) */
    if (attr_mode(0)) o->pnmtx = *p++ & 63;
    for (int t = 0; t < 8; t++) if (attr_mode(1 + t)) o->texmtx[t] = *p++ & 63;
    memset(o->pos, 0, sizeof o->pos);
    int m;
    #define IDX(mode) ((mode) == 2 ? (uint32_t)*p++ : (p += 2, (uint32_t)(p[-2] << 8 | p[-1])))
    if ((m = attr_mode(9))) {
        const uint8_t *q = m == 1 ? p : DEC_PTR(0, IDX(m));
        const uint8_t *q0 = q;
        o->pos[0] = read_comp(&q, v.posfmt, v.posscale);
        o->pos[1] = read_comp(&q, v.posfmt, v.posscale);
        if (v.poscnt) o->pos[2] = read_comp(&q, v.posfmt, v.posscale);
        if (m == 1) p += q - q0;
    }
    o->nrm[0] = 0; o->nrm[1] = 0; o->nrm[2] = 1;
    if ((m = attr_mode(10))) {
        float sc = v.nrmfmt == 1 ? 1.f / 64 : v.nrmfmt == 3 ? 1.f / 16384 : 1.f;
        const uint8_t *q = m == 1 ? p : DEC_PTR(1, IDX(m));
        const uint8_t *q0 = q;
        for (int k = 0; k < 3; k++) o->nrm[k] = read_comp(&q, v.nrmfmt, sc);
        if (v.nrmcnt) { float dummy; for (int k = 0; k < 6; k++) { if (m == 1 || !v.nrmidx3) dummy = read_comp(&q, v.nrmfmt, sc); } (void)dummy; }
        if (m == 1) p += q - q0;
        else if (v.nrmcnt && v.nrmidx3) { (void)IDX(m); (void)IDX(m); }
    }
    for (int k = 0; k < 2; k++) {
        o->col[k][0] = o->col[k][1] = o->col[k][2] = o->col[k][3] = 1.f;
        if ((m = attr_mode(11 + k))) {
            const uint8_t *q = m == 1 ? p : DEC_PTR(2 + k, IDX(m));
            const uint8_t *q0 = q;
            read_color(&q, v.colfmt[k], o->col[k]);
            if (m == 1) p += q - q0;
        }
    }
    for (int t = 0; t < 8; t++) {
        o->tex[t][0] = o->tex[t][1] = 0;
        if ((m = attr_mode(13 + t))) {
            const uint8_t *q = m == 1 ? p : DEC_PTR(4 + t, IDX(m));
            const uint8_t *q0 = q;
            o->tex[t][0] = read_comp(&q, v.texfmt[t], v.texscale[t]);
            if (v.texcnt[t]) o->tex[t][1] = read_comp(&q, v.texfmt[t], v.texscale[t]);
            if (m == 1) p += q - q0;
        }
    }
    #undef IDX
    #undef attr_mode
    #undef v
    *pp = p;
}

/* ============================================================ transform */

/* Everything xf_vertex needs from the XF registers, decoded once per primitive
 * (the registers cannot change inside one). */
static int s_xf_need_normal;
static struct {
    int persp;
    float p[6];                          /* projection */
    int nch;                             /* colour channels written (others 0) */
    struct {
        uint8_t lit, matv, ambv, df, af, nl; /* lighting on, material / ambient from vertex, diffuse fn, attenuation fn (0: none), lights */
        uint8_t light[8];
        float mat[4], amb[4];
    } cc[2][2];                          /* [channel][0 rgb, 1 alpha] */
    float lcol[8][4], lpos[8][3], ldir[8][4];
    float latt[8][8];                    /* attenuation: by the angle (3 factors, 0), by the distance (3 factors, 0) */
    int ntg;
    struct { uint8_t proj, src, type; } tg[8];
} X;

static void xf_prepare(void) {
    int need = 0;
    X.persp = s_xf[0x1026] == 0;
    for (int i = 0; i < 6; i++) X.p[i] = xf_f(0x1020 + (uint32_t)i);
    int ncol = (int)(s_xf[0x1009] & 3);
    X.nch = ncol ? ncol : 2;
    uint32_t lused = 0;
    for (int ch = 0; ch < 2; ch++) {
        uint32_t matreg = s_xf[0x100C + ch], ambreg = s_xf[0x100A + ch];
        for (int comp = 0; comp < 2; comp++) {
            uint32_t ctl = comp ? s_xf[0x1010 + ch] : s_xf[0x100E + ch];
            __typeof__(X.cc[0][0]) *c = &X.cc[ch][comp];
            c->lit = (ctl & 2) != 0; c->matv = (ctl & 1) != 0; c->ambv = (ctl & 0x40) != 0;
            c->df = (uint8_t)((ctl >> 7) & 3); c->af = 0;
            for (int k = 0; k < 4; k++) {
                c->mat[k] = (float)((matreg >> (24 - 8 * k)) & 255) * (1.f / 255.f);
                c->amb[k] = (float)((ambreg >> (24 - 8 * k)) & 255) * (1.f / 255.f);
            }
            c->nl = 0;
            if (c->lit) {
                need = 1;
                uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
                for (int L = 0; L < 8; L++) if (mask & (1u << L)) {
                    c->light[c->nl++] = (uint8_t)L; lused |= 1u << L;
                    /* spotlight or specular attenuation; the game sets it on every light, nearly always with factors that make it 1 */
                    uint32_t at = 0x604 + (uint32_t)L * 16;
                    static const uint32_t one[6] = { 0x3F800000u, 0, 0, 0x3F800000u, 0, 0 };
                    if ((ctl >> 9) & 1) for (int k = 0; k < 6; k++) if ((k % 3 ? s_xf[at + (uint32_t)k] & 0x7FFFFFFFu : s_xf[at + (uint32_t)k]) != one[k]) c->af = (uint8_t)((ctl >> 9) & 3);
                }
            }
        }
    }
    for (int L = 0; L < 8; L++) if (lused & (1u << L)) {
        uint32_t lb = 0x600 + (uint32_t)L * 16, lc = s_xf[lb + 3];
        for (int k = 0; k < 4; k++) X.lcol[L][k] = (float)((lc >> (24 - 8 * k)) & 255) * (1.f / 255.f);
        for (int k = 0; k < 3; k++) {
            X.lpos[L][k] = xf_f(lb + 10 + (uint32_t)k); X.ldir[L][k] = xf_f(lb + 13 + (uint32_t)k);
            X.latt[L][k] = xf_f(lb + 4 + (uint32_t)k); X.latt[L][4 + k] = xf_f(lb + 7 + (uint32_t)k);
        }
        X.ldir[L][3] = X.latt[L][3] = X.latt[L][7] = 0;
    }
    int ntg = (int)(s_xf[0x103F] & 15);
    X.ntg = ntg > 8 ? 8 : ntg;
    for (int t = 0; t < X.ntg; t++) {
        uint32_t tg = s_xf[0x1040 + t];
        X.tg[t].proj = (uint8_t)((tg >> 1) & 1); X.tg[t].src = (uint8_t)((tg >> 7) & 31); X.tg[t].type = (uint8_t)((tg >> 4) & 7);
        if (X.tg[t].src == 1 || X.tg[t].type == 1) need = 1;
    }
    s_xf_need_normal = need;
}

/* how much of light L reaches a point v with normal n: the diffuse term times the
 * attenuation, as the hardware computes them */
static float xf_light(int L, int df, int af, const float v[3], const float n[3]) {
    float l[3] = { X.lpos[L][0] - v[0], X.lpos[L][1] - v[1], X.lpos[L][2] - v[2] };
    float d2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2], dist = sqrtf(d2), at = 1.f;
    const float *q = X.latt[L], *dir = X.ldir[L];
    #define DOT3(p, q) ((p)[0] * (q)[0] + (p)[1] * (q)[1] + (p)[2] * (q)[2])
    if (af) {
        float c, e;
        if (af == 1) {                                   /* specular: directions only */
            float pl = sqrtf(DOT3(X.lpos[L], X.lpos[L])), r = pl > 0 ? 1.f / pl : 0;
            for (int k = 0; k < 3; k++) l[k] = X.lpos[L][k] * r;
            c = DOT3(n, l) >= 0 ? DOT3(n, dir) : 0;
            if (c < 0) c = 0;
            e = c;
        } else {                                         /* spotlight: the angle, and the distance */
            for (int k = 0; k < 3; k++) l[k] = dist > 0 ? l[k] / dist : 0;
            c = DOT3(l, dir);
            if (c < 0) c = 0;
            e = dist;
        }
        float up = q[0] + q[1] * c + q[2] * c * c, dn = q[4] + q[5] * e + q[6] * e * e;
        at = up <= 0 ? 0 : dn != 0 ? up / dn : 1.f;
    } else for (int k = 0; k < 3; k++) l[k] = dist > 0 ? l[k] / dist : 0;
    if (!df) return at;
    float d = DOT3(l, n);
    #undef DOT3
    return df == 2 && d < 0 ? 0 : d * at;
}

static void xf_vertex(const gvtx *g, svtx *s) {
    uint32_t pm = (uint32_t)g->pnmtx * 4;
    float px = g->pos[0], py = g->pos[1], pz = g->pos[2];
    float vx = xf_f(pm + 0) * px + xf_f(pm + 1) * py + xf_f(pm + 2) * pz + xf_f(pm + 3);
    float vy = xf_f(pm + 4) * px + xf_f(pm + 5) * py + xf_f(pm + 6) * pz + xf_f(pm + 7);
    float vz = xf_f(pm + 8) * px + xf_f(pm + 9) * py + xf_f(pm + 10) * pz + xf_f(pm + 11);
    if (X.persp) { s->x = X.p[0] * vx + X.p[1] * vz; s->y = X.p[2] * vy + X.p[3] * vz; s->z = X.p[4] * vz + X.p[5]; s->w = -vz; }
    else { s->x = X.p[0] * vx + X.p[1]; s->y = X.p[2] * vy + X.p[3]; s->z = X.p[4] * vz + X.p[5]; s->w = 1.f; }
    /* normal in view space (for lighting) */
    float n0 = 0, n1 = 0, n2 = 1;
    if (s_xf_need_normal) {
        uint32_t nm = 0x400 + (uint32_t)(g->pnmtx & 31) * 3;
        n0 = xf_f(nm + 0) * g->nrm[0] + xf_f(nm + 1) * g->nrm[1] + xf_f(nm + 2) * g->nrm[2];
        n1 = xf_f(nm + 3) * g->nrm[0] + xf_f(nm + 4) * g->nrm[1] + xf_f(nm + 5) * g->nrm[2];
        n2 = xf_f(nm + 6) * g->nrm[0] + xf_f(nm + 7) * g->nrm[1] + xf_f(nm + 8) * g->nrm[2];
        float nl2 = n0 * n0 + n1 * n1 + n2 * n2;
        if (nl2 > 0) { float r = 1.f / sqrtf(nl2); n0 *= r; n1 *= r; n2 *= r; }
    }
    /* colour channels */
    for (int ch = 0; ch < 2; ch++) {
        if (ch >= X.nch) { s->col[ch][0] = s->col[ch][1] = s->col[ch][2] = s->col[ch][3] = 0; continue; }
        for (int comp = 0; comp < 2; comp++) {
            const __typeof__(X.cc[0][0]) *c = &X.cc[ch][comp];
            const float *mat = c->matv ? g->col[ch] : c->mat;
            int k0 = comp ? 3 : 0, k1 = comp ? 4 : 3;
            if (!c->lit) { for (int k = k0; k < k1; k++) s->col[ch][k] = mat[k]; continue; }
            const float *amb = c->ambv ? g->col[ch] : c->amb;
            float lit[4] = { amb[0], amb[1], amb[2], amb[3] };
            for (int i = 0; i < c->nl; i++) {
                int L = c->light[i];
                const float v3[3] = { vx, vy, vz }, n3[3] = { n0, n1, n2 };
                float d = xf_light(L, c->df, c->af, v3, n3);
                for (int k = k0; k < k1; k++) lit[k] += X.lcol[L][k] * d;
            }
            for (int k = k0; k < k1; k++) s->col[ch][k] = mat[k] * (lit[k] > 1 ? 1 : lit[k] < 0 ? 0 : lit[k]);
        }
    }
    /* texture coordinate generation */
    for (int t = 0; t < 8; t++) {
        if (t >= X.ntg) { s->tex[t][0] = s->tex[t][1] = 0; s->tex[t][2] = 1; continue; }
        int src = X.tg[t].src, type = X.tg[t].type;
        float i0 = 0, i1 = 0, i2 = 1;
        if (src == 0) { i0 = px; i1 = py; i2 = pz; }
        else if (src == 1) { i0 = g->nrm[0]; i1 = g->nrm[1]; i2 = g->nrm[2]; }
        else if (src >= 5 && src <= 12) { i0 = g->tex[src - 5][0]; i1 = g->tex[src - 5][1]; }
        else if (src == 2 || src == 3) { i0 = g->col[src - 2][0]; i1 = g->col[src - 2][1]; }
        if (type == 2 || type == 3) { s->tex[t][0] = i0; s->tex[t][1] = i1; s->tex[t][2] = 1; continue; }
        if (g->texmtx[t] == 60) { s->tex[t][0] = i0; s->tex[t][1] = i1; s->tex[t][2] = 1; continue; }   /* GX_IDENTITY */
        uint32_t tm = (uint32_t)g->texmtx[t] * 4;
        s->tex[t][0] = xf_f(tm + 0) * i0 + xf_f(tm + 1) * i1 + xf_f(tm + 2) * i2 + xf_f(tm + 3);
        s->tex[t][1] = xf_f(tm + 4) * i0 + xf_f(tm + 5) * i1 + xf_f(tm + 6) * i2 + xf_f(tm + 7);
        s->tex[t][2] = X.tg[t].proj ? xf_f(tm + 8) * i0 + xf_f(tm + 9) * i1 + xf_f(tm + 10) * i2 + xf_f(tm + 11) : 1;
    }
}

/* =========================================================== TEV / PE */

typedef struct { int16_t r, g, b, a; } c16;

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static c16 reg_color(int idx) {     /* TEV registers C0..C2 / PREV (BP 0xE0..0xE7 pairs) */
    uint32_t ra = s_bp[0xE0 + 2 * idx], bg = s_bp[0xE1 + 2 * idx];
    c16 c;
    c.r = (int16_t)(((int32_t)(ra << 21)) >> 21); c.a = (int16_t)(((int32_t)((ra >> 12) << 21)) >> 21);
    c.b = (int16_t)(((int32_t)(bg << 21)) >> 21); c.g = (int16_t)(((int32_t)((bg >> 12) << 21)) >> 21);
    return c;
}

static c16 s_konst[4];
static c16 s_tevreg_init[4];

static c16 konst_color(int sel, int is_alpha) {
    c16 r;
    static const int fixed[8] = { 255, 223, 191, 159, 128, 96, 64, 32 };
    if (sel < 8) { r.r = r.g = r.b = r.a = (int16_t)fixed[sel]; return r; }
    if (sel < 12) { (void)is_alpha; return s_konst[sel - 8]; }  /* undefined in hw for 8..11 in color */
    c16 k = s_konst[(sel - 12) & 3];
    int comp = sel < 16 ? -1 : (sel - 16) / 4;
    if (comp < 0) return k;
    int16_t v = comp == 0 ? k.r : comp == 1 ? k.g : comp == 2 ? k.b : k.a;
    r.r = r.g = r.b = r.a = v;
    return r;
}

static int alpha_cmp(int f, int a, int ref) {
    switch (f) { case 0: return 0; case 1: return a < ref; case 2: return a == ref; case 3: return a <= ref;
                 case 4: return a > ref; case 5: return a != ref; case 6: return a >= ref; default: return 1; }
}

static inline int tev_bias_scale(int v, int bias, int scale, int sub, int d, int a, int b, int c) {
    c += c >> 7;                                     /* 255 -> 256, as the hardware does */
    int lerp = ((a * (256 - c)) + (b * c)) >> 8;
    int r = sub ? d - lerp : d + lerp;
    (void)v;
    if (bias == 1) r += 128; else if (bias == 2) r -= 128;
    switch (scale) { case 1: r <<= 1; break; case 2: r <<= 2; break; case 3: r >>= 1; break; }
    return r;
}

/* Evaluate all active TEV stages for one pixel. ras[2] are the rasterised
 * colour channels, tex[8] sampled texels (RGBA8). Returns RGBA8. */
static uint32_t tev_eval(const uint32_t ras[2], const uint32_t *texc) {
    int nstages = (int)((s_bp[0x00] >> 10) & 15) + 1;
    c16 reg[4];
    for (int i = 0; i < 4; i++) reg[i] = s_tevreg_init[i];
    for (int s = 0; s < nstages; s++) {
        uint32_t cenv = s_bp[0xC0 + 2 * s], aenv = s_bp[0xC1 + 2 * s];
        uint32_t tref = s_bp[0x28 + s / 2] >> ((s & 1) * 12);
        int texmap = (int)(tref & 7), texen = (int)((tref >> 6) & 1), chan = (int)((tref >> 7) & 7);
        uint32_t ksel = s_bp[0xF6 + s / 2] >> ((s & 1) * 10);
        int kc = (int)((ksel >> 4) & 31), ka = (int)((ksel >> 9) & 31);
        uint32_t swap = s_bp[0xF6 + s / 2];
        (void)swap;
        uint32_t t = texen ? texc[texmap] : 0xFFFFFFFFu;
        c16 tc = { (int16_t)(t & 255), (int16_t)((t >> 8) & 255), (int16_t)((t >> 16) & 255), (int16_t)(t >> 24) };
        uint32_t rc = chan == 0 ? ras[0] : chan == 1 ? ras[1] : chan == 7 ? 0 : ras[0];
        c16 rs = { (int16_t)(rc & 255), (int16_t)((rc >> 8) & 255), (int16_t)((rc >> 16) & 255), (int16_t)(rc >> 24) };
        c16 kk = konst_color(kc, 0), ka_ = konst_color(ka, 1);
        /* colour inputs */
        int in[4][3];
        for (int k = 0; k < 4; k++) {
            int sel = (int)((cenv >> (12 - 4 * k)) & 15);
            int v3[3];
            switch (sel) {
            case 0: v3[0] = reg[0].r; v3[1] = reg[0].g; v3[2] = reg[0].b; break;   /* CPREV */
            case 1: v3[0] = v3[1] = v3[2] = reg[0].a; break;
            case 2: v3[0] = reg[1].r; v3[1] = reg[1].g; v3[2] = reg[1].b; break;
            case 3: v3[0] = v3[1] = v3[2] = reg[1].a; break;
            case 4: v3[0] = reg[2].r; v3[1] = reg[2].g; v3[2] = reg[2].b; break;
            case 5: v3[0] = v3[1] = v3[2] = reg[2].a; break;
            case 6: v3[0] = reg[3].r; v3[1] = reg[3].g; v3[2] = reg[3].b; break;
            case 7: v3[0] = v3[1] = v3[2] = reg[3].a; break;
            case 8: v3[0] = tc.r; v3[1] = tc.g; v3[2] = tc.b; break;
            case 9: v3[0] = v3[1] = v3[2] = tc.a; break;
            case 10: v3[0] = rs.r; v3[1] = rs.g; v3[2] = rs.b; break;
            case 11: v3[0] = v3[1] = v3[2] = rs.a; break;
            case 12: v3[0] = v3[1] = v3[2] = 255; break;
            case 13: v3[0] = v3[1] = v3[2] = 128; break;
            case 14: v3[0] = kk.r; v3[1] = kk.g; v3[2] = kk.b; break;
            default: v3[0] = v3[1] = v3[2] = 0; break;
            }
            for (int q = 0; q < 3; q++) in[k][q] = (k < 3) ? (v3[q] & 255) : v3[q];
        }
        int cbias = (int)((cenv >> 16) & 3), csub = (int)((cenv >> 18) & 1), cclamp = (int)((cenv >> 19) & 1);
        int cscale = (int)((cenv >> 20) & 3), cdest = (int)((cenv >> 22) & 3);
        int out3[3];
        for (int q = 0; q < 3; q++) {
            int v = tev_bias_scale(0, cbias, cscale, csub, in[3][q], in[0][q], in[1][q], in[2][q]);
            if (cbias == 3) {                               /* compare modes */
                int op = (cscale << 1) | csub;
                int A = in[0][q], B = in[1][q];
                int res = 0;
                switch (op) { case 0: res = A > B; break; case 1: res = A == B; break; default: res = A > B; break; }
                v = in[3][q] + (res ? in[2][q] : 0);
            }
            out3[q] = cclamp ? clamp255(v) : (v < -1024 ? -1024 : v > 1023 ? 1023 : v);
        }
        /* alpha inputs */
        int ain[4];
        for (int k = 0; k < 4; k++) {
            int sel = (int)((aenv >> (13 - 3 * k)) & 7);
            int v;
            switch (sel) {
            case 0: v = reg[0].a; break; case 1: v = reg[1].a; break; case 2: v = reg[2].a; break;
            case 3: v = reg[3].a; break; case 4: v = tc.a; break; case 5: v = rs.a; break;
            case 6: v = ka_.a; break; default: v = 0; break;
            }
            ain[k] = (k < 3) ? (v & 255) : v;
        }
        int abias = (int)((aenv >> 16) & 3), asub = (int)((aenv >> 18) & 1), aclamp = (int)((aenv >> 19) & 1);
        int ascale = (int)((aenv >> 20) & 3), adest = (int)((aenv >> 22) & 3);
        int av = tev_bias_scale(0, abias, ascale, asub, ain[3], ain[0], ain[1], ain[2]);
        if (abias == 3) av = ain[3] + ((ain[0] > ain[1]) ? ain[2] : 0);
        av = aclamp ? clamp255(av) : (av < -1024 ? -1024 : av > 1023 ? 1023 : av);
        int ci = (cdest + 0) & 3, ai = adest & 3;
        /* dest 0 = PREV, 1..3 = C0..C2: reg[] indices are PREV,C0,C1,C2 */
        reg[ci].r = (int16_t)out3[0]; reg[ci].g = (int16_t)out3[1]; reg[ci].b = (int16_t)out3[2];
        reg[ai].a = (int16_t)av;
    }
    return rgba((uint32_t)clamp255(reg[0].r), (uint32_t)clamp255(reg[0].g), (uint32_t)clamp255(reg[0].b), (uint32_t)clamp255(reg[0].a));
}

static uint32_t sample(const tex_entry *t, int map, float s, float u) {
    static const uint8_t mode0[8] = { 0x80, 0x81, 0x82, 0x83, 0xA0, 0xA1, 0xA2, 0xA3 };
    if (!t) return 0xFFFFFFFFu;
    uint32_t m = s_bp[mode0[map]];
    int ws = (int)(m & 3), wt = (int)((m >> 2) & 3);
    int x = (int)floorf(s * (float)t->w), y = (int)floorf(u * (float)t->h);
    int W = (int)t->w, H = (int)t->h;
    #define WRAP(v, n, mode) do { if ((mode) == 0) v = v < 0 ? 0 : v >= n ? n - 1 : v; \
        else if ((mode) == 1) { v %= n; if (v < 0) v += n; } \
        else { int p_ = v / n; v %= n; if (v < 0) { v += n; p_--; } if (p_ & 1) v = n - 1 - v; } } while (0)
    WRAP(x, W, ws); WRAP(y, H, wt);
    #undef WRAP
    return t->px[y * W + x];
}

/* ============================================================ raster */

typedef struct { float x, y, z, iw; float col[2][4]; float tex[8][3]; } rvtx;

static int s_ntex_used;

static uint32_t s_px_drawn;
static int s_gxlog_on;

static void raster_tri(const rvtx *a, const rvtx *b, const rvtx *c) {
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (fabsf(area) < 1e-6f) return;
    int cull = (int)((s_bp[0x00] >> 14) & 3);
    if (cull == 3) return;
    /* hw encoding: 1 = cull back, 2 = cull front; front faces are clockwise
     * on screen (y down), i.e. positive area here */
    if (cull == 1 && area < 0) return;
    if (cull == 2 && area > 0) return;
    /* scissor (with the 342 offset) */
    int sx0 = (int)(s_bp[0x20] >> 12 & 0x7FF) - 342, sy0 = (int)(s_bp[0x20] & 0x7FF) - 342;
    int sx1 = (int)(s_bp[0x21] >> 12 & 0x7FF) - 342, sy1 = (int)(s_bp[0x21] & 0x7FF) - 342;
    if (sx1 < sx0 || (s_bp[0x21] == 0 && s_bp[0x20] == 0)) { sx0 = 0; sy0 = 0; sx1 = EFB_W - 1; sy1 = EFB_H - 1; }
    int minx = (int)floorf(fminf(a->x, fminf(b->x, c->x))), maxx = (int)ceilf(fmaxf(a->x, fmaxf(b->x, c->x)));
    int miny = (int)floorf(fminf(a->y, fminf(b->y, c->y))), maxy = (int)ceilf(fmaxf(a->y, fmaxf(b->y, c->y)));
    if (minx < sx0) minx = sx0;
    if (miny < sy0) miny = sy0;
    if (maxx > sx1) maxx = sx1;
    if (maxy > sy1) maxy = sy1;
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= EFB_W) maxx = EFB_W - 1;
    if (maxy >= EFB_H) maxy = EFB_H - 1;
    if (minx > maxx || miny > maxy) return;

    uint32_t zm = s_bp[0x40], cm = s_bp[0x41], ac = s_bp[0xF3];
    int zen = zm & 1, zfunc = (int)((zm >> 1) & 7), zupd = (int)((zm >> 4) & 1);
    int blend = cm & 1, cupd = (int)((cm >> 3) & 1), aupd = (int)((cm >> 4) & 1);
    int dstf = (int)((cm >> 5) & 7), srcf = (int)((cm >> 8) & 7), bsub = (int)((cm >> 11) & 1);
    int lop = !blend && ((cm >> 1) & 1) ? (int)((cm >> 12) & 15) : 3;    /* a logic operation instead of blending (3: copy) */
    int dsta = aupd && (s_bp[0x43] & 7) == 1 && ((s_bp[0x42] >> 8) & 1) ? (int)(s_bp[0x42] & 0xFC) : -1;   /* a constant instead of the alpha */
    int aref0 = (int)(ac & 255), aref1 = (int)((ac >> 8) & 255);
    int acomp0 = (int)((ac >> 16) & 7), acomp1 = (int)((ac >> 19) & 7), alogic = (int)((ac >> 22) & 3);
    const tex_entry *tx[8] = { 0 };
    int nst = (int)((s_bp[0x00] >> 10) & 15) + 1;
    int used_maps = 0;
    for (int s = 0; s < nst; s++) {
        uint32_t tref = s_bp[0x28 + s / 2] >> ((s & 1) * 12);
        if ((tref >> 6) & 1) used_maps |= 1 << (tref & 7);
    }
    for (int m = 0; m < 8; m++) if (used_maps & (1 << m)) tx[m] = get_texture(m);
    int texcoord_of_map[8] = { 0 };
    for (int s = 0; s < nst; s++) {
        uint32_t tref = s_bp[0x28 + s / 2] >> ((s & 1) * 12);
        texcoord_of_map[tref & 7] = (int)((tref >> 3) & 7);
    }
    float inv = 1.0f / area;
    for (int y = miny; y <= maxy; y++) {
        float py = (float)y + 0.5f;
        for (int x = minx; x <= maxx; x++) {
            float px = (float)x + 0.5f;
            float w0 = ((b->x - px) * (c->y - py) - (b->y - py) * (c->x - px)) * inv;
            float w1 = ((c->x - px) * (a->y - py) - (c->y - py) * (a->x - px)) * inv;
            float w2 = 1.f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float z = w0 * a->z + w1 * b->z + w2 * c->z;
            int idx = y * EFB_W + x;
            if (zen) {
                float zd = s_zb[idx];
                int pass;
                switch (zfunc) { case 0: pass = 0; break; case 1: pass = z < zd; break; case 2: pass = z == zd; break;
                                 case 3: pass = z <= zd; break; case 4: pass = z > zd; break; case 5: pass = z != zd; break;
                                 case 6: pass = z >= zd; break; default: pass = 1; break; }
                if (!pass) continue;
            }
            float iw = w0 * a->iw + w1 * b->iw + w2 * c->iw;
            float pw = iw != 0 ? 1.f / iw : 0;
            float q0 = w0 * a->iw * pw, q1 = w1 * b->iw * pw, q2 = w2 * c->iw * pw;
            uint32_t ras[2];
            for (int ch = 0; ch < 2; ch++) {
                int v[4];
                for (int k = 0; k < 4; k++) v[k] = clamp255((int)((q0 * a->col[ch][k] + q1 * b->col[ch][k] + q2 * c->col[ch][k]) * 255.f + 0.5f));
                ras[ch] = rgba((uint32_t)v[0], (uint32_t)v[1], (uint32_t)v[2], (uint32_t)v[3]);
            }
            uint32_t texc[8] = { 0 };
            for (int m = 0; m < 8; m++) if (used_maps & (1 << m)) {
                int tcn = texcoord_of_map[m];
                float s = q0 * a->tex[tcn][0] + q1 * b->tex[tcn][0] + q2 * c->tex[tcn][0];
                float t = q0 * a->tex[tcn][1] + q1 * b->tex[tcn][1] + q2 * c->tex[tcn][1];
                float qq = q0 * a->tex[tcn][2] + q1 * b->tex[tcn][2] + q2 * c->tex[tcn][2];
                if (qq != 0 && qq != 1) { s /= qq; t /= qq; }
                texc[m] = sample(tx[m], m, s, t);
            }
            uint32_t col = tev_eval(ras, texc);
            int sa = (int)(col >> 24);
            int p0 = alpha_cmp(acomp0, sa, aref0), p1 = alpha_cmp(acomp1, sa, aref1);
            int ap = alogic == 0 ? (p0 && p1) : alogic == 1 ? (p0 || p1) : alogic == 2 ? (p0 != p1) : (p0 == p1);
            if (!ap) continue;
            uint32_t dst = s_efb[idx];
            if (blend) {
                int sc[4], dc[4], o[4];
                for (int k = 0; k < 4; k++) { sc[k] = (int)((col >> (8 * k)) & 255); dc[k] = (int)((dst >> (8 * k)) & 255); }
                int da = dc[3];
                for (int k = 0; k < 4; k++) {
                    int fs, fd;
                    switch (srcf) { case 0: fs = 0; break; case 1: fs = 255; break; case 2: fs = dc[k]; break; case 3: fs = 255 - dc[k]; break;
                                    case 4: fs = sa; break; case 5: fs = 255 - sa; break; case 6: fs = da; break; default: fs = 255 - da; break; }
                    switch (dstf) { case 0: fd = 0; break; case 1: fd = 255; break; case 2: fd = sc[k]; break; case 3: fd = 255 - sc[k]; break;
                                    case 4: fd = sa; break; case 5: fd = 255 - sa; break; case 6: fd = da; break; default: fd = 255 - da; break; }
                    o[k] = bsub ? dc[k] - sc[k] : (sc[k] * fs + dc[k] * fd) / 255;
                    o[k] = clamp255(o[k]);
                }
                col = rgba((uint32_t)o[0], (uint32_t)o[1], (uint32_t)o[2], (uint32_t)o[3]);
            }
            if (lop != 3) {                                /* GX_LO_CLEAR ... GX_LO_SET: bit 0 = (s & d), bit 1 = (s & ~d), bit 2 = (~s & d), bit 3 = (~s & ~d) */
                uint32_t r = 0;
                if (lop & 1) r |= col & dst;
                if (lop & 2) r |= col & ~dst;
                if (lop & 4) r |= ~col & dst;
                if (lop & 8) r |= ~col & ~dst;
                col = r;
            }
            if (dsta >= 0) col = (col & 0x00FFFFFFu) | (uint32_t)dsta << 24;
            uint32_t out = dst;
            if (cupd) out = (out & 0xFF000000u) | (col & 0x00FFFFFFu);
            if (aupd) out = (out & 0x00FFFFFFu) | (col & 0xFF000000u);
            s_efb[idx] = out;
            s_px_drawn++;
            if (zen && zupd) s_zb[idx] = z;
        }
    }
    (void)s_ntex_used;
}

static void to_screen(const svtx *s, rvtx *r) {
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C);
    float xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    float iw = s->w != 0 ? 1.f / s->w : 0;
    r->x = s->x * iw * wd + xo - 342.f;
    r->y = s->y * iw * ht + yo - 342.f;
    r->z = (s->z * iw * zr + fz) / 16777215.f;
    r->iw = iw;
    memcpy(r->col, s->col, sizeof r->col);
    memcpy(r->tex, s->tex, sizeof r->tex);
}

static void lerp_svtx(const svtx *a, const svtx *b, float t, svtx *o) {
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)o;
    for (size_t i = 0; i < sizeof(svtx) / sizeof(float); i++) po[i] = pa[i] + (pb[i] - pa[i]) * t;
}

static void draw_tri(const svtx *v0, const svtx *v1, const svtx *v2) {
    /* clip against the near plane (z >= -w) and w > 0 */
    svtx in[8], out[8];
    int n = 3, m;
    in[0] = *v0; in[1] = *v1; in[2] = *v2;
    m = 0;
    for (int i = 0; i < n; i++) {
        const svtx *a = &in[i], *b = &in[(i + 1) % n];
        float da = a->z + a->w, db = b->z + b->w;
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) lerp_svtx(a, b, da / (da - db), &out[m++]);
    }
    if (m < 3) return;
    rvtx r[8];
    for (int i = 0; i < m; i++) {
        if (out[i].w <= 1e-6f) return;
        to_screen(&out[i], &r[i]);
    }
    for (int i = 1; i + 1 < m; i++) raster_tri(&r[0], &r[i], &r[i + 1]);
}

/* R3V_GXLOG=FRAME[:N]: log the GX state of the first N draws (default 40)
 * from presented frame FRAME on. */
static void gx_log_draw(int prim, int vat, int count, const svtx *v0) {
    static int from = -2, left;
    if (from == -2) {
        const char *e = getenv("R3V_GXLOG");
        from = e ? atoi(e) : -1;
        left = e && strchr(e, ':') ? atoi(strchr(e, ':') + 1) : 40;
    }
    s_gxlog_on = 0;
    if (from < 0 || (int)gx_frame_count < from || left <= 0) return;
    left--;
    s_gxlog_on = 1;
    uint32_t gm = s_bp[0x00];
    int ntev = (int)((gm >> 10) & 15) + 1, ntex = (int)(gm & 15), nch = (int)((gm >> 4) & 7);
    host_log("GX draw f%u prim %d vat %d n %d  tev %d tex %d chan %d ind %d  blend %06x z %06x acmp %06x  v0 %.1f,%.1f,%.3f w %.3f",
             (unsigned)gx_frame_count, prim, vat, count, ntev, ntex, nch, (int)((gm >> 16) & 7),
             (unsigned)(s_bp[0x41] & 0xFFFFFF), (unsigned)(s_bp[0x40] & 0xFFFFFF), (unsigned)(s_bp[0xF3] & 0xFFFFFF),
             v0->x, v0->y, v0->z, v0->w);
    host_log("   ztex bias %06x op/fmt %06x  zcompare-early %u", (unsigned)(s_bp[0xF4] & 0xFFFFFF), (unsigned)(s_bp[0xF5] & 0xFFFFFF), (unsigned)((s_bp[0x43] >> 6) & 1));
    host_log("   v0 tex0 %.3f,%.3f,%.3f col0 %.2f,%.2f,%.2f,%.2f  viewport %.1f %.1f %.1f / %.1f %.1f %.1f  scissor %06x %06x  texgen0 %08x",
             v0->tex[0][0], v0->tex[0][1], v0->tex[0][2], v0->col[0][0], v0->col[0][1], v0->col[0][2], v0->col[0][3],
             xf_f(0x101A), xf_f(0x101B), xf_f(0x101C), xf_f(0x101D), xf_f(0x101E), xf_f(0x101F),
             (unsigned)(s_bp[0x20] & 0xFFFFFF), (unsigned)(s_bp[0x21] & 0xFFFFFF), (unsigned)s_xf[0x1040]);
    for (int i = 0; i < ntev; i++)
        host_log("   stage %d order %03x  color %06x alpha %06x ksel %06x ind %06x", i,
                 (unsigned)((s_bp[0x28 + i / 2] >> ((i & 1) * 12)) & 0xFFF),
                 (unsigned)(s_bp[0xC0 + 2 * i] & 0xFFFFFF), (unsigned)(s_bp[0xC1 + 2 * i] & 0xFFFFFF),
                 (unsigned)(s_bp[0xF6 + i / 2] & 0xFFFFFF), (unsigned)(s_bp[0x10 + i] & 0xFFFFFF));
    static const uint8_t img0[8] = { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB };
    static const uint8_t img3[8] = { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 };
    for (int m = 0; m < 8; m++) {
        uint32_t i0 = s_bp[img0[m]];
        if (!i0) continue;
        uint32_t ta = ((s_bp[img3[m]] & 0xFFFFFF) << 5) & 0x01FFFFFF, nz = 0;
        for (uint32_t k = 0; k < 0x10000 && ta + k < GK_MEM1_SIZE; k++) nz += gk_mem[ta + k] != 0;
        host_log("   tex %d: %ux%u fmt %u at %08x  (%u of the first 64K bytes non-zero)", m, (unsigned)(i0 & 0x3FF) + 1, (unsigned)((i0 >> 10) & 0x3FF) + 1,
                 (unsigned)((i0 >> 20) & 15), (unsigned)ta, (unsigned)nz);
    }
    host_log("   tevreg c0 %06x/%06x c1 %06x/%06x c2 %06x/%06x prev %06x/%06x",
             (unsigned)(s_bp[0xE2] & 0xFFFFFF), (unsigned)(s_bp[0xE3] & 0xFFFFFF), (unsigned)(s_bp[0xE4] & 0xFFFFFF),
             (unsigned)(s_bp[0xE5] & 0xFFFFFF), (unsigned)(s_bp[0xE6] & 0xFFFFFF), (unsigned)(s_bp[0xE7] & 0xFFFFFF),
             (unsigned)(s_bp[0xE0] & 0xFFFFFF), (unsigned)(s_bp[0xE1] & 0xFFFFFF));
}

#ifdef R3V_HAVE_GL
static int vfast_draw(int prim, int vat, const uint8_t *data, int count);
#endif
static int s_cap_state = -1;
static void gx_capture(int prim, int vat, const uint8_t *data, int count);
static int s_null_gx = -1;               /* R3V_NULL_GX=1: skip drawing (benchmarks of the game code) */

/* Frameskip (R3V_FRAMESKIP): of every n+1 frames only one is drawn. A frame
 * ends with its copy to the XFB. In a skipped frame the GX thread still
 * follows every state change and answers the game's PE tokens and draw-done
 * waits, but draws nothing, makes no EFB copies (textures keep their last
 * contents) and presents nothing (the screen keeps the last drawn frame).
 * "auto": skip the next frame only while the GX thread is the limit (see
 * fskip_frame_end). Only the GX thread's work is saved: when the game thread
 * is the limit, frameskip does not help. */
static int s_fskip_n = -2;               /* -2 not read yet, -1 auto, 0 off, n */
static int s_fskip_on;                   /* the current frame is skipped */
static unsigned s_fskip_count;
static uint64_t s_fskip_gx0;             /* GX time at the start of the frame */
uint32_t gx_frames_skipped;              /* stats */
extern uint64_t gx_stat_us, gx_present_us;
static uint32_t s_fskip_vlast;           /* gx_vertices at the last frame end */
/* At a copy to the XFB. Returns with s_fskip_on set for what follows. A copy
 * with no vertices drawn since the previous one is not a frame end: the intro
 * video copies a blank EFB and then the picture into the same XFB within one
 * field, and counting both would lock frameskip 1 onto the blank ones. A frame
 * whose copy does not clear the EFB leaves its picture for the next one to
 * draw over, so the next frame is not skipped. */
static void fskip_frame_end(int clears) {
    if (s_fskip_n == -2) {
        const char *e = getenv("R3V_FRAMESKIP");
        s_fskip_n = !e ? 0 : !strcmp(e, "auto") ? -1 : atoi(e);
        if (s_fskip_n > 4) s_fskip_n = 4;
        if (s_fskip_n) host_log("frameskip: %s", s_fskip_n < 0 ? "auto" : e);
    }
    if (!s_fskip_n) { s_fskip_on = 0; return; }
    if (gx_vertices == s_fskip_vlast) return;
    s_fskip_vlast = gx_vertices;
    uint64_t used = gx_stat_us + gx_present_us - s_fskip_gx0;
    s_fskip_gx0 = gx_stat_us + gx_present_us;
    if (s_fskip_on) gx_frames_skipped++;
    s_fskip_count++;
    if (s_fskip_n > 0) s_fskip_on = (s_fskip_count % (unsigned)(s_fskip_n + 1)) != 0;
    else {
        /* auto: skip only when the GX thread is what holds the frame rate back:
         * drawing a frame keeps it busy for (nearly) the whole frame time, and
         * longer than the game thread needs to make a frame (its busy time,
         * without waiting for the VI or for the GX queue). The game runs at
         * 30 fps by design; when the GX thread keeps up with that, or when the
         * game thread is the limit, skipping would only show fewer frames.
         * Averages over recent frames; at most one frame in two. */
        extern uint64_t gk_idle_us, gx_wait_us;
        static uint64_t t0, idle0;
        static double gx_avg, game_avg, wall_avg;
        uint64_t now = host_time_us(), idle = *(volatile uint64_t *)&gk_idle_us + *(volatile uint64_t *)&gx_wait_us;
        if (t0) {
            double wall = (double)(now - t0), game = wall - (double)(idle - idle0);
            if (game < 0) game = 0;
            game_avg += (game - game_avg) * 0.125;
            wall_avg += (wall - wall_avg) * 0.125;
            if (!s_fskip_on) gx_avg += ((double)used - gx_avg) * 0.25;
        }
        t0 = now; idle0 = idle;
        s_fskip_on = !s_fskip_on && gx_avg > 0.9 * wall_avg && gx_avg > game_avg * 1.15;
    }
    if (!clears) s_fskip_on = 0;
}

static void draw_primitive(int prim, int vat, const uint8_t *data, int count) {
    if (s_null_gx < 0) s_null_gx = getenv("R3V_NULL_GX") && atoi(getenv("R3V_NULL_GX"));
    if (s_null_gx || s_fskip_on) { gx_vertices += (uint32_t)count; return; }
    if (s_cap_state) gx_capture(prim, vat, data, count);
#ifdef R3V_HAVE_GL
    if (s_gl) { s_draw_seq++; if (s_pcopy_n) gl_copies_before_draw(); }
#endif
#ifndef __vita__
    {   /* R3V_DRAW_LOG=frame:file (analysis): every draw of that frame, one line each */
        static int at = -2; static FILE *f;
        if (at == -2) { const char *e = getenv("R3V_DRAW_LOG"); at = -1; if (e && strchr(e, ':')) { at = atoi(e); f = fopen(strchr(e, ':') + 1, "w"); } }
        if (f && (int)gx_frame_count == at)
        {
            fprintf(f, "%d %d %d %08x %08x %u %u %08x", prim, vat, count, (unsigned)(s_cp[0xA0] & 0x03FFFFFF),
                    (unsigned)(((s_bp[0x94] & 0xFFFFFF) << 5) & 0x01FFFFFF), (unsigned)(s_cp[0x30] & 0x3F),
                    (unsigned)((s_bp[0x00] >> 10) & 15) + 1, (unsigned)(s_cp[0x50] | 0));
            /* channel count, colour and alpha controls, ambient and material, blend, z mode, alpha test, EFB copies so far */
            fprintf(f, " ch%u c%05x %05x a%05x %05x amb%08x %08x mat%08x %08x bl%06x z%02x at%06x\n", (unsigned)(s_xf[0x1009] & 3),
                    (unsigned)s_xf[0x100E], (unsigned)s_xf[0x100F], (unsigned)s_xf[0x1010], (unsigned)s_xf[0x1011],
                    (unsigned)s_xf[0x100A], (unsigned)s_xf[0x100B], (unsigned)s_xf[0x100C], (unsigned)s_xf[0x100D],
                    (unsigned)(s_bp[0x41] & 0xFFFFFF), (unsigned)(s_bp[0x40] & 0x1F), (unsigned)(s_bp[0xF3] & 0xFFFFFF));
            {   int nst = (int)((s_bp[0x00] >> 10) & 15) + 1;
                for (int st = 0; st < nst; st++) {
                    uint32_t o = s_bp[0x28 + st / 2] >> ((st & 1) ? 12 : 0), kk = s_bp[0xF6 + st / 2];
                    fprintf(f, "   tev %d colour %06x alpha %06x map %u coord %u on %u ras %u ksel %u %u\n", st, (unsigned)(s_bp[0xC0 + 2 * st] & 0xFFFFFF),
                            (unsigned)(s_bp[0xC1 + 2 * st] & 0xFFFFFF), (unsigned)(o & 7), (unsigned)((o >> 3) & 7), (unsigned)((o >> 6) & 1), (unsigned)((o >> 7) & 7),
                            (unsigned)((kk >> ((st & 1) ? 14 : 4)) & 31), (unsigned)((kk >> ((st & 1) ? 19 : 9)) & 31));
                }
                fprintf(f, "   regs %06x %06x | %06x %06x | %06x %06x | %06x %06x  tex0 %06x %06x  genmode %06x fog %06x %06x\n",
                        (unsigned)(s_bp[0xE0] & 0xFFFFFF), (unsigned)(s_bp[0xE1] & 0xFFFFFF), (unsigned)(s_bp[0xE2] & 0xFFFFFF), (unsigned)(s_bp[0xE3] & 0xFFFFFF),
                        (unsigned)(s_bp[0xE4] & 0xFFFFFF), (unsigned)(s_bp[0xE5] & 0xFFFFFF), (unsigned)(s_bp[0xE6] & 0xFFFFFF), (unsigned)(s_bp[0xE7] & 0xFFFFFF),
                        (unsigned)(s_bp[0x88] & 0xFFFFFF), (unsigned)(s_bp[0x80] & 0xFFFFFF), (unsigned)(s_bp[0x00] & 0xFFFFFF), (unsigned)(s_bp[0xF1] & 0xFFFFFF), (unsigned)(s_bp[0xF2] & 0xFFFFFF));
            }
            uint32_t m = (((s_xf[0x100E] | s_xf[0x100F]) >> 2) & 15) | ((((s_xf[0x100E] | s_xf[0x100F]) >> 11) & 15) << 4);
            if (!((s_xf[0x100E] | s_xf[0x100F]) & 2)) m = 0;
            for (int L = 0; L < 8; L++) if (m & (1u << L)) {
                uint32_t b = 0x600 + (uint32_t)L * 16;
                fprintf(f, "   light %d colour %08x cos %g %g %g dist %g %g %g pos %g %g %g dir %g %g %g\n", L, (unsigned)s_xf[b + 3],
                        xf_f(b + 4), xf_f(b + 5), xf_f(b + 6), xf_f(b + 7), xf_f(b + 8), xf_f(b + 9),
                        xf_f(b + 10), xf_f(b + 11), xf_f(b + 12), xf_f(b + 13), xf_f(b + 14), xf_f(b + 15));
            }
        }
        else if (f && (int)gx_frame_count > at) { fclose(f); f = NULL; }
    }
#endif
    static int slow = -1;                   /* R3V_GX_SLOW=us: busy-wait per primitive (simulates a slow GPU path) */
    if (slow < 0) slow = getenv("R3V_GX_SLOW") ? atoi(getenv("R3V_GX_SLOW")) : 0;
    if (slow) { uint64_t t = host_time_us(); while (host_time_us() - t < (uint64_t)slow) { } }
    static svtx vs[65536 / 4];
    if (count > (int)(sizeof vs / sizeof vs[0])) count = (int)(sizeof vs / sizeof vs[0]);
    static gvtx gs[65536 / 4];
    const uint8_t *p = data;
    uint64_t t0 = host_time_us();
    decode_prepare(vat);
#ifdef R3V_HAVE_GL
    if (s_gl && gl_xf_active() && !gl_xf_checking()) {   /* decode straight into the GPU buffer */
        uint64_t gl0 = gx_glcall_us;                    /* batch flushes inside are GL time, not decoding */
        gl_draw_raw_data(prim, vat, data, count);
        gx_decode_us += host_time_us() - t0 - (gx_glcall_us - gl0); gx_vertices += (uint32_t)count;
        return;
    }
#endif
#ifdef R3V_HAVE_GL
    if (s_gl && !gl_xf_active() && !s_gxlog_on && vfast_draw(prim, vat, data, count)) {   /* one pass, gx_fast.inc */
        gx_vertices += (uint32_t)count;
        return;
    }
#endif
    for (int i = 0; i < count; i++) decode_vertex(&p, vat, &gs[i]);
#ifndef __vita__
    {   static int on = -1;                     /* R3V_COLOR_LOG=1 (analysis): the vertex colours of each draw */
        if (on < 0) on = getenv("R3V_COLOR_LOG") != NULL;
        if (on && count > 0) {
            float a[4] = { 0 }, m[4] = { 0 };
            for (int i = 0; i < count; i++) for (int k = 0; k < 4; k++) { a[k] += gs[i].col[0][k]; if (gs[i].col[0][k] > m[k]) m[k] = gs[i].col[0][k]; }
            host_log("colour: %d vertices, vcd %05x, avg %.0f %.0f %.0f %.0f max %.0f %.0f %.0f %.0f array %08x stride %u fmt %u", count, (unsigned)(s_cp[0x50] & 0x1FFFF),
                     255 * a[0] / count, 255 * a[1] / count, 255 * a[2] / count, 255 * a[3] / count, 255 * m[0], 255 * m[1], 255 * m[2], 255 * m[3],
                     (unsigned)(s_cp[0xA2] & 0x03FFFFFF), (unsigned)(s_cp[0xB2] & 255), (unsigned)((s_cp[0x70 + vat] >> 14) & 7));
            int nst = (int)((s_bp[0x00] >> 10) & 15) + 1, seen = 0;
            for (int st = 0; st < nst; st++) {
                uint32_t o = s_bp[0x28 + st / 2] >> ((st & 1) ? 12 : 0);
                if (!(o & 64) || (seen & (1 << (o & 7)))) continue;
                seen |= 1 << (o & 7);
                const tex_entry *te = get_texture((int)(o & 7));
                if (!te || !te->px) continue;
                double q[4] = { 0 }; uint32_t np = te->w * te->h;
                for (uint32_t i = 0; i < np; i++) for (int k = 0; k < 4; k++) q[k] += (te->px[i] >> (8 * k)) & 255;
                host_log("    texture %u: %ux%u format %u at %08x avg %.0f %.0f %.0f %.0f; coords from %.2f %.2f; mode %06x", (unsigned)(o & 7), (unsigned)te->w, (unsigned)te->h,
                         (unsigned)te->fmt, (unsigned)(te->addr & 0x1FFFFFF), q[0] / np, q[1] / np, q[2] / np, q[3] / np, gs[0].tex[(o >> 3) & 7][0], gs[0].tex[(o >> 3) & 7][1],
                         (unsigned)(s_bp[0x80 + (o & 3)] & 0xFFFFFF));
            }
        }
    }
#endif
    uint64_t t1 = host_time_us();
#ifdef R3V_HAVE_GL
    if (s_gl && gl_xf_active()) {               /* the GPU transforms and lights */
        uint64_t gl0 = gx_glcall_us;
        gl_draw_raw(prim, gs, count);
        gx_decode_us += host_time_us() - t0 - (gx_glcall_us - gl0); gx_vertices += (uint32_t)count;
        return;
    }
#endif
    xf_prepare();
    for (int i = 0; i < count; i++) xf_vertex(&gs[i], &vs[i]);
    uint64_t t2 = host_time_us();
    gx_decode_us += t1 - t0; gx_xf_us += t2 - t1; gx_vertices += (uint32_t)count;
    if (count > 0) gx_log_draw(prim, vat, count, &vs[0]);
    uint32_t px_before = s_px_drawn;
#ifdef R3V_HAVE_GL
    if (s_gl) {
        void gl_draw_primitive_ext(int prim, const svtx *vs, int count);
        gl_draw_primitive_ext(prim, vs, count);
        if (s_gxlog_on) host_log("   -> %u vertices sent to the GPU", (unsigned)(s_px_drawn - px_before));
        return;
    }
#endif
    static int null_raster = -1;            /* R3V_NULL_RASTER=1: everything but the software rasteriser (profiling) */
    static int raster_from = -1;            /* R3V_RASTER_FROM=n (headless tests): the rasteriser from frame n on */
    if (null_raster < 0) {
        null_raster = getenv("R3V_NULL_RASTER") && atoi(getenv("R3V_NULL_RASTER"));
        raster_from = getenv("R3V_RASTER_FROM") ? atoi(getenv("R3V_RASTER_FROM")) : 0;
    }
    if (null_raster) return;
    if (raster_from > 0) { extern int r3v_headless_frame(void) __attribute__((weak)); if (!r3v_headless_frame || r3v_headless_frame() < raster_from) return; }
    switch (prim) {
    case 0: for (int i = 0; i + 3 < count; i += 4) { draw_tri(&vs[i], &vs[i + 1], &vs[i + 2]); draw_tri(&vs[i], &vs[i + 2], &vs[i + 3]); } break;
    case 1: for (int i = 0; i + 3 < count; i += 4) { draw_tri(&vs[i], &vs[i + 1], &vs[i + 2]); draw_tri(&vs[i], &vs[i + 2], &vs[i + 3]); } break;
    case 2: for (int i = 0; i + 2 < count; i += 3) draw_tri(&vs[i], &vs[i + 1], &vs[i + 2]); break;
    case 3: for (int i = 0; i + 2 < count; i++) {
                if (i & 1) draw_tri(&vs[i + 1], &vs[i], &vs[i + 2]);
                else draw_tri(&vs[i], &vs[i + 1], &vs[i + 2]);
            } break;
    case 4: for (int i = 1; i + 1 < count; i++) draw_tri(&vs[0], &vs[i], &vs[i + 1]); break;
    default: break;   /* lines / points: not rasterised yet */
    }
    if (s_gxlog_on) host_log("   -> %u pixels written", (unsigned)(s_px_drawn - px_before));
}

/* ======================================================= EFB copies */

#define XFB_SAMPLES 128
#define XFB_SLOTS 4

static int s_gxt_on;                        /* commands run on the GX thread (end of file) */
volatile int gx_phase;                       /* diagnostics: what the GX thread is doing (stall report) */
static void vw_state(char *buf, size_t n);
#ifdef R3V_HAVE_GL
#include "gx_gl.inc"
void gl_upload_entry_ext(tex_entry *e) { host_gl_acquire(); gl_upload_entry(e); }
void gl_draw_primitive_ext(int prim, const svtx *vs, int count) { gl_draw_primitive(prim, vs, count); }
void gx_gl_thread_switch(void) { if (s_gl && !s_gxt_on) { gl_flush(); host_gl_release(); } }
#else
void gx_gl_thread_switch(void) {}
uint32_t gx_efb_copies;
#endif

/* XFB model. The real XFB holds YUYV that the VI scans out. Here an EFB->XFB
 * copy keeps the frame on the host side instead (an RGBA copy for the
 * software renderer, a texture for the GPU one), keyed by its XFB address,
 * and writes a tag (a fixed set of words derived from the copy's generation)
 * into the guest XFB. At each VI field the buffer the VI points at is shown:
 *  - a buffer whose tags are intact holds a copied frame: it is presented
 *    from the host side, once per copy;
 *  - a buffer whose tags were overwritten was drawn by the CPU (video players
 *    do this): it is converted from guest YUYV and presented when it changes.
 * Until the game points the VI at a copied frame, copies are presented as
 * they happen. R3V_XFB_ALWAYS=1 converts from guest memory every time. */
typedef struct {
    uint32_t addr; int w, h, used;
    uint32_t gen;                       /* bumped by every copy into it */
    int skipped;                        /* copied in a skipped frame (frameskip): nothing drawn */
    uint32_t *px;                       /* host RGBA copy (software renderer) */
    uint32_t off[XFB_SAMPLES];
} xfb_entry;
static xfb_entry s_xfb[XFB_SLOTS];
static int s_xfb_next;
static uint32_t s_xfb_gen;
static uint32_t s_shown_addr, s_shown_gen, s_shown_hash;
static int s_vi_driven;                 /* the VI has pointed at a copied frame */
/* Copies are presented as they happen while the VI is not driving (this game:
 * always, its XFB tags get overwritten). A copy with nothing drawn since the
 * previous one shows only the clear colour; the intro video makes one of those
 * into the XFB just before copying the picture into it, in the same field, and
 * presenting both made every other frame black. Such a copy is presented at the
 * next VI field unless another copy came first. */
static uint32_t s_xfb_vlast;            /* gx_vertices at the last copy to the XFB */
static int s_blank_pending;             /* slot + 1 of a blank copy not presented yet */
static int s_blank_ok = -1;             /* R3V_DEFER_BLANK=0 presents them at once (as before) */

static uint32_t xfb_tag(uint32_t gen, int i) {
    uint32_t x = gen * 0x9E3779B1u + (uint32_t)i * 0x85EBCA77u + 0x165667B1u;
    x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12; x *= 0x297A2D39u; x ^= x >> 15;
    return x;
}

/* records a copy into the XFB at dst; returns the slot (or -1) */
static int xfb_copy(uint32_t dst, const uint32_t *src, int w, int h, int stride_px) {
    dst &= 0x01FFFFE0u;
    uint32_t stride = (uint32_t)w * 2;
    if (dst + stride * (uint32_t)h > GK_MEM1_SIZE || w < 2 || h < 1) return -1;
    int slot = -1;
    for (int i = 0; i < XFB_SLOTS; i++) if (s_xfb[i].used && s_xfb[i].addr == dst) slot = i;
    if (slot < 0) { slot = s_xfb_next; s_xfb_next = (s_xfb_next + 1) % XFB_SLOTS; }
    xfb_entry *e = &s_xfb[slot];
    if (src) {
        if (!e->px || e->w * e->h < w * h) {
            free(e->px);
            e->px = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
            if (!e->px) { e->used = 0; return -1; }
        }
        for (int y = 0; y < h; y++) memcpy(e->px + y * w, src + y * stride_px, (size_t)w * 4);
    }
    e->addr = dst; e->w = w; e->h = h; e->used = 1; e->gen = ++s_xfb_gen; e->skipped = 0;
    s_tex_epoch++;                               /* a frame is done: check textures again */
    uint32_t seed = 0x9E3779B9u;
    for (int i = 0; i < XFB_SAMPLES; i++) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t x = ((seed >> 8) % (uint32_t)(w / 2)) * 2, y = (seed >> 20) % (uint32_t)h;
        e->off[i] = y * stride + x * 2;
        MW32(0x80000000u | (dst + e->off[i]), xfb_tag(e->gen, i));
    }
    return slot;
}

static int xfb_env_always = -1;

static void present_slot_inner(int slot, const xfb_entry *e);
static void present_slot(int slot) {
    const xfb_entry *e = &s_xfb[slot];
    uint64_t t0 = host_time_us();
    present_slot_inner(slot, e);
    uint64_t dt = host_time_us() - t0;
    gx_present_us += dt;
    if (s_parsing) s_present_in_parse_us += dt;  /* not decode time: counted once, as presenting */
}

static void present_slot_inner(int slot, const xfb_entry *e) {
#ifdef R3V_HAVE_GL
    if (s_gl) { gl_present_texture(s_xfb_gltex[slot], e->w, e->h); gx_frame_count++; gx_frame_gap(); return; }
#endif
    host_present(e->px, e->w, e->h, e->w);
    gx_frame_count++;
}

static void present_yuyv(uint32_t xfb, int width, int height, uint32_t stride) {
    static uint32_t *buf; static int buf_px;
    if (buf_px < width * height) { free(buf); buf = (uint32_t *)malloc((size_t)width * height * 4); buf_px = buf ? width * height : 0; }
    if (!buf) return;
    for (int y = 0; y < height; y++) {
        const uint8_t *row = gk_mem + xfb + (uint32_t)y * stride;
        uint32_t *o = buf + y * width;
        for (int x = 0; x + 1 < width; x += 2) {
            int y0 = row[2 * x] - 16, u = row[2 * x + 1] - 128, y1 = row[2 * x + 2] - 16, v = row[2 * x + 3] - 128;
            int rr = 409 * v + 128, gg = -100 * u - 208 * v + 128, bb = 516 * u + 128;
            for (int k = 0; k < 2; k++) {
                int yy = 298 * (k ? y1 : y0);
                int r = (yy + rr) >> 8, g = (yy + gg) >> 8, b = (yy + bb) >> 8;
                r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
                o[x + k] = 0xFF000000u | (uint32_t)b << 16 | (uint32_t)g << 8 | (uint32_t)r;
            }
        }
    }
#ifdef R3V_HAVE_GL
    if (s_gl) { host_gl_acquire(); gl_present_pixels(buf, width, height); gx_frame_count++; gx_frame_gap(); return; }
#endif
    host_present(buf, width, height, width);
    gx_frame_count++;
}

/* every 5 s of real time: frames shown and where the time went */
int gx_busy(void);
void gx_perf_report(void) {
    if (!host_log_on()) return;                 /* no log file (Vita: R3V_LOG=0) */
    extern uint64_t gk_idle_us;
    static uint64_t idle_last;
    static uint64_t t_last, gx_last, pr_last, gl_last;
    static uint32_t f_last, td_last, v_last, dc_last;
    uint64_t now = host_time_us();
    if (!t_last) { t_last = now; gx_last = gx_stat_us; pr_last = gx_present_us; gl_last = gx_glcall_us; f_last = gx_frame_count; idle_last = gk_idle_us; return; }
    static int every = -1;                  /* R3V_PERF_EVERY=n: every n frames instead (benchmarks) */
    if (every < 0) every = getenv("R3V_PERF_EVERY") ? atoi(getenv("R3V_PERF_EVERY")) : 0;
    if (every > 0 ? gx_frame_count - f_last < (uint32_t)every : now - t_last < 5000000) return;
    double dt = (double)(now - t_last);

    extern uint64_t gx_wait_us, gc_ax_us;
    static uint64_t gw0_last, ax_last;
    if (s_gxt_on)                               /* two threads: GX thread time, and the game thread's own split */
        host_log("perf: %.1f fps; GX thread busy %.0f%% (GL calls %.0f%%, presenting %.0f%%); game thread: game %.0f%%, idle %.0f%%, waiting for GX %.0f%%; sound emulation %.0f%%; %u texture decodes",
                 (gx_frame_count - f_last) * 1e6 / dt, 100.0 * (double)(gx_stat_us - gx_last + gx_present_us - pr_last) / dt,
                 100.0 * (double)(gx_glcall_us - gl_last) / dt, 100.0 * (double)(gx_present_us - pr_last) / dt,
                 100.0 - 100.0 * (double)(gk_idle_us - idle_last + gx_wait_us - gw0_last) / dt,
                 100.0 * (double)(gk_idle_us - idle_last) / dt, 100.0 * (double)(gx_wait_us - gw0_last) / dt,
                 100.0 * (double)(gc_ax_us - ax_last) / dt,
                 (unsigned)(gx_tex_decodes - td_last));
    else
        host_log("perf: %.1f fps, GPU commands %.0f%% (GL calls %.0f%%), presenting %.0f%%, idle %.0f%%, game and the rest %.0f%%, %u texture decodes",
             (gx_frame_count - f_last) * 1e6 / dt, 100.0 * (double)(gx_stat_us - gx_last) / dt,
             100.0 * (double)(gx_glcall_us - gl_last) / dt,
             100.0 * (double)(gx_present_us - pr_last) / dt, 100.0 * (double)(gk_idle_us - idle_last) / dt,
             100.0 - 100.0 * (double)(gx_stat_us - gx_last + gx_present_us - pr_last + gk_idle_us - idle_last) / dt,
             (unsigned)(gx_tex_decodes - td_last));
    if (gx_frame_count == f_last) {             /* nothing presented: say where things stand */
        extern CPU *gc_current_cpu(void);
        CPU *gc = gc_current_cpu();
        char vw[96];
        vw_state(vw, sizeof vw);
        host_log("stall: game lr %08x ctr %08x r1 %08x r3 %08x msr %08x; GX phase %d, busy %d; %s",
                 (unsigned)gc->lr, (unsigned)gc->ctr, (unsigned)gc->r[1], (unsigned)gc->r[3], (unsigned)gc->msr, gx_phase,
                 gx_busy(), vw);
        static int dumped;
        if (!dumped++) { void gc_dsp_dump(void); gc_dsp_dump(); }
    }
    gw0_last = gx_wait_us; ax_last = gc_ax_us;
    idle_last = gk_idle_us;
    double frames = (double)(gx_frame_count - f_last);
    extern uint32_t gk_thread_switches;
    static uint32_t sw_last;
    static uint32_t pr_lastn, bw_last, bs_last;
#ifdef R3V_HAVE_GL
    extern uint64_t gx_vw_worker_us;
    extern uint32_t gx_forced_frames;
#else
    uint64_t gx_vw_worker_us = 0; uint32_t gx_forced_frames = 0;
#endif
    static uint64_t ww_last; static uint32_t ff_last, fs_last, vp_last;
    extern uint32_t gc_vi_pulled;
    host_log("perf:   vertices %u/s; %.0f draw calls per frame; vertex worker busy %.0f%%; %.0f thread switches/s; %u frames shown again, %u skipped; %u refreshes brought forward",
             (unsigned)((gx_vertices - v_last) * 1e6 / dt), frames > 0 ? (double)(gx_draw_calls - dc_last) / frames : 0.0,
             100.0 * (double)(gx_vw_worker_us - ww_last) / dt, (gk_thread_switches - sw_last) * 1e6 / dt,
             (unsigned)(gx_forced_frames - ff_last), (unsigned)(gx_frames_skipped - fs_last), (unsigned)(gc_vi_pulled - vp_last));
    ww_last = gx_vw_worker_us; ff_last = gx_forced_frames; fs_last = gx_frames_skipped; vp_last = gc_vi_pulled;
    {   /* sound: the game mixes one 5 ms frame per audio block; fewer frames than
         * blocks means the game's sound runs slower than the picture */
        extern uint32_t gc_ai_blocks, gc_ai_missed, gc_ai_dropped; uint32_t gc_ax_lists(void);
        static uint32_t ab_last, am_last, al_last, ad_last;
        uint32_t ab = gc_ai_blocks, am = gc_ai_missed, al = gc_ax_lists(), ad = gc_ai_dropped;
        if (ab != ab_last)
            host_log("perf:   sound: %u blocks/s (real time: 200), %u mixed by the game; %u repeated, %u skipped",
                     (unsigned)((ab - ab_last) * 1e6 / dt), (unsigned)((al - al_last) * 1e6 / dt),
                     (unsigned)(am - am_last), (unsigned)(ad - ad_last));
        ab_last = ab; am_last = am; al_last = al; ad_last = ad;
    }
    {   extern uint32_t gc_tl_frames; extern uint64_t gc_tl_flip_us, gc_tl_game_us, gc_tl_gx_us; uint32_t gc_pull_why(int);
        static uint32_t tf_last, pw_last[5]; static uint64_t tfl_last, tg_last, tx_last;
        uint32_t nf = gc_tl_frames - tf_last;
        if (nf) {
            uint32_t pw[5]; for (int i = 0; i < 5; i++) { pw[i] = gc_pull_why(i) - pw_last[i]; pw_last[i] += pw[i]; }
            host_log("perf:   frame timeline after a flip: game waiting at %.1f ms, GX done at %.1f ms, next flip at %.1f ms "
                     "(pull checks %u: not ready %u, limit %u, refresh just came %u, refresh due %u)",
                     (double)(gc_tl_game_us - tg_last) / 1000.0 / nf, (double)(gc_tl_gx_us - tx_last) / 1000.0 / nf,
                     (double)(gc_tl_flip_us - tfl_last) / 1000.0 / nf, pw[0], pw[1], pw[2], pw[3], pw[4]);
        }
        tf_last = gc_tl_frames; tfl_last = gc_tl_flip_us; tg_last = gc_tl_game_us; tx_last = gc_tl_gx_us;
    }
    {   extern uint32_t gc_vid_frames; extern uint64_t gc_vid_us, gk_switch_us; extern uint32_t gk_thread_switches;
        static uint32_t vf_last, ts_last; static uint64_t vu_last, su_last;
        uint32_t vf = gc_vid_frames - vf_last, ts = gk_thread_switches - ts_last;
        if (vf) {
            extern uint64_t gc_viddec_us; static uint64_t vd_last;
            host_log("perf:   film: %.1f frames/s converted (%.2f ms each), pictures decoded in %.2f ms each", vf * 1e6 / dt, (double)(gc_vid_us - vu_last) / 1000.0 / vf,
                     (double)(gc_viddec_us - vd_last) / 1000.0 / vf);
            vd_last = gc_viddec_us;
        }
        if (ts) host_log("perf:   thread switches: %.0f us each on average, %.1f%% of the time", (double)(gk_switch_us - su_last) / ts, 100.0 * (double)(gk_switch_us - su_last) / dt);
        vf_last = gc_vid_frames; vu_last = gc_vid_us; ts_last = gk_thread_switches; su_last = gk_switch_us;
    }
    {   extern uint64_t gc_exc_us; extern uint32_t gc_exc_count[16];
        static uint64_t eu_last; static uint32_t en_last;
        uint32_t en = gc_exc_count[4] + gc_exc_count[8];     /* external, decrementer */
        host_log("perf:   interrupts: %u/s, game thread in their handlers %.1f%% (with what they wake)", (unsigned)((en - en_last) * 1e6 / dt),
                 100.0 * (double)(gc_exc_us - eu_last) / dt);
        eu_last = gc_exc_us; en_last = en;
        extern uint32_t gc_irq_by_cause[16]; static uint32_t bc_last[16];
        char l[200]; int o = snprintf(l, sizeof l, "perf:   interrupt causes/s:");
        static const char *nm[16] = { "error", "reset", "disc", "pads", "EXI", "stream", "DSP/audio", "mem", "video", "PE token", "PE finish", "CP", "debug", "HSP", "14", "15" };
        for (int b = 0; b < 16; b++) if (gc_irq_by_cause[b] != bc_last[b]) { o += snprintf(l + o, sizeof l - (size_t)o, " %s %u", nm[b], (unsigned)((gc_irq_by_cause[b] - bc_last[b]) * 1e6 / dt)); bc_last[b] = gc_irq_by_cause[b]; }
        host_log("%s", l);
    }
    {   extern uint64_t gc_disc_us, gc_disc_bytes, gc_disc_wait_us, gc_disc_max_us, gc_card_write_max_us; extern uint32_t gc_disc_reads; void gc_hot_report(void);
        static uint64_t dw_last;
        static uint64_t du_last, db_last; static uint32_t dr_last;
        if (gc_disc_reads != dr_last)
            host_log("perf:   disc: %u reads, %.0f KB/s, longest %.0f ms; game thread waited for the disc %.1f%%", (unsigned)(gc_disc_reads - dr_last),
                     (double)(gc_disc_bytes - db_last) / 1024.0 * 1e6 / dt, (double)gc_disc_max_us / 1000.0,
                     100.0 * (double)(gc_disc_wait_us - dw_last) / dt);
        if (gc_card_write_max_us) host_log("perf:   memory card: longest write to its file %.0f ms", (double)gc_card_write_max_us / 1000.0);
        {   static uint32_t pm_last; static uint64_t pu_last;
            host_log("perf:   hitches: longest frame %.0f ms, %u frames over 50 ms, %u over 100 ms; %u shader programs made (%.0f ms)",
                     (double)s_gap_max / 1000.0, (unsigned)s_gap_50, (unsigned)s_gap_100, (unsigned)(gx_prog_made - pm_last),
                     (double)(gx_prog_us - pu_last) / 1000.0);
            s_gap_max = 0; s_gap_50 = s_gap_100 = 0; pm_last = gx_prog_made; pu_last = gx_prog_us; }
        gc_disc_max_us = 0; gc_card_write_max_us = 0;
        du_last = gc_disc_us; db_last = gc_disc_bytes; dr_last = gc_disc_reads; dw_last = gc_disc_wait_us;
        gc_hot_report();
        { void gc_prof_report(void); gc_prof_report(); }
        host_sched_report();
    }
#ifdef R3V_HAVE_GL
    extern uint64_t gx_vwork_us;
    extern uint32_t gx_par_jobs, gx_efb_copies;
#else
    uint64_t gx_vwork_us = 0; uint32_t gx_par_jobs = 0, gx_efb_copies = 0;
#endif
    static uint64_t vw_last; static uint32_t pj_last, ec_last;
    if (frames > 0)
        host_log("perf:   per frame: %.0f vertices, %.0f primitives (%.0f shared with workers), %.0f BP writes (%.0f unchanged), %.1f EFB copies; vertex work %.0f%%",
                 (double)(gx_vertices - v_last) / frames, (double)(gx_prims - pr_lastn) / frames, (double)(gx_par_jobs - pj_last) / frames,
                 (double)(gx_bp_writes - bw_last) / frames, (double)(gx_bp_same - bs_last) / frames, (double)(gx_efb_copies - ec_last) / frames,
                 100.0 * (double)(gx_vwork_us - vw_last) / dt);
    pr_lastn = gx_prims; bw_last = gx_bp_writes; bs_last = gx_bp_same; vw_last = gx_vwork_us; pj_last = gx_par_jobs; ec_last = gx_efb_copies;
#ifdef R3V_HAVE_GL
    {   extern uint32_t gx_copies_deferred, gx_copy_runs, gx_copy_runs_use, gx_copy_runs_overlap, gx_copy_runs_draw;
        extern uint32_t gx_copies_skipped, gx_copy_us;
        static uint32_t cd_last, cr_last, cu_last, co_last, cw_last, cs_last, ct_last;
        if (frames > 0 && (gx_copies_deferred != cd_last || gx_copies_skipped != cs_last))
            host_log("perf:   small copies made later: %.1f per frame, in %.1f groups (%.1f for a draw over their area, %.1f for a draw that used one, %.1f for a copy from the same area); %.1f left out; copies took %.1f ms per frame",
                     (double)(gx_copies_deferred - cd_last) / frames, (double)(gx_copy_runs - cr_last) / frames,
                     (double)(gx_copy_runs_draw - cw_last) / frames, (double)(gx_copy_runs_use - cu_last) / frames,
                     (double)(gx_copy_runs_overlap - co_last) / frames, (double)(gx_copies_skipped - cs_last) / frames,
                     (double)(gx_copy_us - ct_last) / 1000.0 / frames);
        cd_last = gx_copies_deferred; cr_last = gx_copy_runs; cu_last = gx_copy_runs_use; co_last = gx_copy_runs_overlap; cw_last = gx_copy_runs_draw;
        cs_last = gx_copies_skipped; ct_last = gx_copy_us; }
#endif
    extern uint32_t gk_lc_access, gk_lc_dma_bytes;
    static uint32_t lc_last, lcd_last;
    extern uint32_t gk_cp_reads, gk_pe_reads, gk_idle_calls, gk_gp_writes;
    static uint32_t cr_last, pe_last, id_last, gp_last;
    if (frames > 0 && getenv("R3V_PERF_MORE"))
        host_log("perf:   per frame: %.0f locked cache accesses, %.0f KB locked cache DMA, %.1f CP reads, %.1f PE reads, %.1f idle waits, %.0f KB through the pipe",
                 (double)(gk_lc_access - lc_last) / frames, (double)(gk_lc_dma_bytes - lcd_last) / frames / 1024.0,
                 (double)(gk_cp_reads - cr_last) / frames, (double)(gk_pe_reads - pe_last) / frames, (double)(gk_idle_calls - id_last) / frames,
                 (double)(gk_gp_writes - gp_last) / frames / 1024.0);
    lc_last = gk_lc_access; lcd_last = gk_lc_dma_bytes; cr_last = gk_cp_reads; pe_last = gk_pe_reads; id_last = gk_idle_calls; gp_last = gk_gp_writes;
    {
        extern uint32_t gk_tb_reads, gk_irq_n, gk_icalls, gk_icall_hits;
        static uint32_t tb0, ir0, ic0, ih0;
        if (frames > 0 && getenv("R3V_PERF_MORE"))
            host_log("perf:   per frame: %.0f timebase reads, %.0f interrupt checks, %.0f indirect calls not in the call-site caches (%.0f found there)",
                     (double)(gk_tb_reads - tb0) / frames, (double)(gk_irq_n - ir0) / frames, (double)(gk_icalls - ic0) / frames,
                     (double)(gk_icall_hits - ih0) / frames);
        tb0 = gk_tb_reads; ir0 = gk_irq_n; ic0 = gk_icalls; ih0 = gk_icall_hits;
    }

    sw_last = gk_thread_switches;
    dc_last = gx_draw_calls;
    v_last = gx_vertices;
    td_last = gx_tex_decodes;
    t_last = now; gx_last = gx_stat_us; pr_last = gx_present_us; gl_last = gx_glcall_us; f_last = gx_frame_count;
}

static void gx_vi_field_now(uint32_t xfb, int width, int height, uint32_t stride) {
    xfb &= 0x01FFFFE0u;
    if (s_blank_pending) {
        int slot = s_blank_pending - 1;
        s_blank_pending = 0;
        if (!s_vi_driven && s_xfb[slot].used && !s_xfb[slot].skipped) {
#ifdef R3V_HAVE_GL
            if (s_gl) host_gl_acquire();
#endif
            present_slot(slot);
            s_shown_addr = s_xfb[slot].addr; s_shown_gen = s_xfb[slot].gen; s_shown_hash = 0;
        }
    }
    if (!xfb || width < 16 || height < 16 || xfb + stride * (uint32_t)height > GK_MEM1_SIZE) return;
    if (xfb_env_always < 0) { const char *e = getenv("R3V_XFB_ALWAYS"); xfb_env_always = e && *e == '1'; }
    if (!xfb_env_always)
        for (int i = 0; i < XFB_SLOTS; i++) {
            const xfb_entry *e = &s_xfb[i];
            if (!e->used || e->addr != xfb) continue;
            int same = 1;
            for (int k = 0; k < XFB_SAMPLES && same; k++)
                if (MR32(0x80000000u | (xfb + e->off[k])) != xfb_tag(e->gen, k)) same = 0;
            if (!same) break;
            if (!s_vi_driven) host_log("gx: the VI shows copied frames now (frame %u)", (unsigned)gx_frame_count);
            s_vi_driven = 1;                         /* a copied frame: show each copy once */
            if (e->skipped) return;                  /* frameskip: keep showing the last drawn frame */
            if (xfb != s_shown_addr || e->gen != s_shown_gen) {
                s_shown_addr = xfb; s_shown_gen = e->gen; s_shown_hash = 0;
#ifdef R3V_HAVE_GL
                if (s_gl) host_gl_acquire();
#endif
                present_slot(i);
            }
            return;
        }
    /* drawn by the CPU: present it when its contents changed since last shown */
    uint32_t h = 0x811C9DC5u;
    for (int k = 0; k < 512; k++) {
        uint32_t o = (uint32_t)((uint64_t)k * (stride * (uint32_t)height / 4) / 512) * 4;
        h = (h ^ MR32(0x80000000u | (xfb + o))) * 0x01000193u;
    }
    if (xfb == s_shown_addr && s_shown_gen == 0 && h == s_shown_hash) return;
    if (!s_vi_driven && !xfb_env_always) return;     /* VI not in use yet: copies present themselves */
    s_shown_addr = xfb; s_shown_gen = 0; s_shown_hash = h;
    uint64_t t0 = host_time_us();
    present_yuyv(xfb, width, height, stride);
    gx_present_us += host_time_us() - t0;
}

static void efb_copy(uint32_t v) {
    uint32_t tl = s_bp[0x49], wh = s_bp[0x4A];
    int x0 = (int)(tl & 0x3FF), y0 = (int)((tl >> 10) & 0x3FF);
    int w = (int)(wh & 0x3FF) + 1, h = (int)((wh >> 10) & 0x3FF) + 1;
    if (x0 + w > EFB_W) w = EFB_W - x0;
    if (y0 + h > EFB_H) h = EFB_H - y0;
    uint32_t dst = ((s_bp[0x4B] & 0xFFFFFF) << 5) & 0x01FFFFE0u;
    if (s_gxlog_on)
        host_log("GX copy %s src %d,%d %dx%d dst %08x clear %d  clear color %06x/%06x",
                 (v & (1u << 14)) ? "to XFB" : "to texture", x0, y0, w, h, (unsigned)dst,
                 (int)((v >> 11) & 1), (unsigned)(s_bp[0x4F] & 0xFFFFFF), (unsigned)(s_bp[0x50] & 0xFFFFFF));
    if (w <= 0 || h <= 0) return;
#ifdef R3V_HAVE_GL
    if (s_gl) {
        if (v & (1u << 14)) { if (s_dump_state == 2) s_dump_state = 3; s_dump_xfb = 1; }
        if ((v & (1u << 14)) && gx_vertices != s_xfb_vlast)        /* a finished frame (frame pacing, hw.c) */
            __atomic_add_fetch(&gx_frames_done, 1, __ATOMIC_RELEASE);
        {   static int vl = -1; if (vl < 0) vl = getenv("R3V_VI_LOG") != NULL;
            if (vl && (v & (1u << 14))) host_log("GX: copy to the XFB at %llu us (%s)", (unsigned long long)host_time_us(), gx_vertices != s_xfb_vlast ? "a frame" : "blank"); }
        int blank = 0;
        if (s_blank_ok < 0) s_blank_ok = !getenv("R3V_DEFER_BLANK") || atoi(getenv("R3V_DEFER_BLANK"));
        if (v & (1u << 14)) {
            blank = gx_vertices == s_xfb_vlast;
            s_xfb_vlast = gx_vertices;
            s_blank_pending = 0;                /* superseded by this copy */
        }
        if (s_fskip_on) {                       /* a skipped frame: nothing to copy or clear */
            if (v & (1u << 14)) {
                /* the game will point the VI at this XFB: tag it so that the VI
                 * keeps the last drawn frame on screen instead of showing what is
                 * in guest memory there (black, or an older frame) */
                int slot = xfb_copy(dst, NULL, w, h, 0);
                if (slot >= 0) s_xfb[slot].skipped = 1;
                fskip_frame_end(1);
            }
            return;
        }
        if (v & (1u << 14)) fskip_frame_end((int)((v >> 11) & 1));  /* the next frame may be skipped */
        host_gl_acquire();
        if (v & (1u << 14)) {
            int slot = xfb_copy(dst, NULL, w, h, 0);
            if (slot >= 0) {
                gl_copy_to_xfb(slot, x0, y0, w, h);
                if (!s_vi_driven && blank && s_blank_ok) s_blank_pending = slot + 1;
                else if (!s_vi_driven) {
                    present_slot(slot);
                    s_shown_addr = dst; s_shown_gen = s_xfb[slot].gen; s_shown_hash = 0;
                }
            }
        } else {
            int fmt = (int)(((v >> 4) & 7) | ((v >> 3) & 1) << 3);
            gl_copy_to_texture(dst, x0, y0, w, h, fmt, (int)((v >> 9) & 1), (int)((v >> 15) & 1), (int)((v >> 11) & 1));
        }
        if (v & (1u << 11)) gl_clear_rect(x0, y0, w, h);
        return;
    }
#endif
    if (v & (1u << 14)) {                       /* to XFB */
        int slot = xfb_copy(dst, s_efb + y0 * EFB_W + x0, w, h, EFB_W);
        if (!s_vi_driven) {                     /* until the VI shows copied frames */
            host_present(s_efb + y0 * EFB_W + x0, w, h, EFB_W);
            gx_frame_count++;
            if (slot >= 0) { s_shown_addr = dst; s_shown_gen = s_xfb[slot].gen; s_shown_hash = 0; }
        }
    } else {                                    /* to texture (RGBA8 / RGB565 subset) */
        int fmt = (int)(((v >> 4) & 7) | ((v >> 3) & 1) << 3);
        int half = (int)((v >> 9) & 1);
        int cw = half ? w / 2 : w, ch = half ? h / 2 : h;
        uint8_t *o = gk_mem + dst;
        int bw = (cw + 3) / 4, bh = (ch + 3) / 4;
        for (int by = 0; by < bh; by++) for (int bx = 0; bx < bw; bx++) {
            for (int i = 0; i < 16; i++) {
                int X = bx * 4 + (i & 3), Y = by * 4 + (i >> 2);
                int sx = x0 + (half ? 2 * X : X), sy = y0 + (half ? 2 * Y : Y);
                uint32_t c = (sx < EFB_W && sy < EFB_H) ? s_efb[sy * EFB_W + sx] : 0;
                uint32_t r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
                if (fmt == 6) { o[2 * i] = (uint8_t)a; o[2 * i + 1] = (uint8_t)r; o[32 + 2 * i] = (uint8_t)g; o[33 + 2 * i] = (uint8_t)b; }
                else { uint16_t p565 = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); o[2 * i] = (uint8_t)(p565 >> 8); o[2 * i + 1] = (uint8_t)p565; }
            }
            o += fmt == 6 ? 64 : 32;
        }
    }
    if (v & (1u << 11)) {                       /* clear the copied rectangle */
        uint32_t ar = s_bp[0x4F], gb = s_bp[0x50];
        uint32_t col = rgba(ar & 255, (gb >> 8) & 255, gb & 255, (ar >> 8) & 255);
        float z = (float)(s_bp[0x51] & 0xFFFFFF) / 16777215.f;
        /* the clear follows the colour, alpha and depth write enables */
        uint32_t mask = ((s_bp[0x41] >> 3) & 1 ? rgba(255, 255, 255, 0) : 0) | ((s_bp[0x41] >> 4) & 1 ? rgba(0, 0, 0, 255) : 0);
        for (int y = y0; y < y0 + h && y < EFB_H; y++)
            for (int x = x0; x < x0 + w && x < EFB_W; x++) {
                uint32_t *p = &s_efb[y * EFB_W + x];
                *p = (*p & ~mask) | (col & mask);
                if ((s_bp[0x40] >> 4) & 1) s_zb[y * EFB_W + x] = z;
            }
    }
}

/* BP registers that only hold state (writing one has no side effect beyond its value) */
static int bp_plain(uint32_t reg) {
    switch (reg) {
    case 0x45: case 0x46: case 0x47: case 0x48:  /* draw done, tokens */
    case 0x4F: case 0x50: case 0x51: case 0x52:  /* copy clear colour/z, copy */
    case 0x64: case 0x65: case 0x66: case 0x67:  /* TLUT load, invalidate texture cache, perf */
    case 0x0F:                                   /* indirect texture "mask" / reset */
    case 0xFE:                                   /* mask */
        return 0;
    }
    if (reg >= 0xE0 && reg <= 0xE7) return 0;    /* TEV colour registers: two-step loads */
    return 1;
}

static void load_bp(uint32_t v) {
    uint32_t reg = v >> 24, val = v & 0xFFFFFF;
    uint32_t mask = s_bp[0xFE] ? s_bp[0xFE] : 0xFFFFFF;
    if (reg != 0xFE) val = (s_bp[reg] & ~mask) | (val & mask);
    gx_bp_writes++;
    if (val == s_bp[reg] && bp_plain(reg)) {     /* rewrites an unchanged state register: nothing to do */
        gx_bp_same++;
        if (reg != 0xFE) s_bp[0xFE] = 0;
        return;
    }
#ifdef R3V_HAVE_GL
    if (s_gl) gl_bp_write();
#endif
    if (reg != 0xFE) s_bp[0xFE] = 0;
    s_bp[reg] = val;
    switch (reg) {
    case 0x45: if (val & 2) gx_pe_event(1, 0); break;
    case 0x47: gx_pe_event(2, val & 0xFFFF); break;
    case 0x48: gx_pe_event(2, (val & 0xFFFF) | 0x10000); break;
    case 0x52: efb_copy(val); break;
    case 0x66: s_tex_epoch++; break;             /* texture cache invalidation */
    case 0x65: {                                 /* load TLUT into TMEM */
        s_tex_epoch++;
        uint32_t src = (s_bp[0x64] & 0xFFFFFF) << 5;
        uint32_t tmem = (val & 0x3FF) << 4, cnt = ((val >> 10) & 0x7FF) * 16;
        for (uint32_t i = 0; i + 1 < cnt; i += 2) {
            uint32_t e = ((tmem + i / 2) & 0xFFF);
            uint16_t c = (uint16_t)(gk_mem[(src + i) & 0x01FFFFFF] << 8 | gk_mem[(src + i + 1) & 0x01FFFFFF]);
            if (e & 1) s_tmem_tlut[e >> 1] = (s_tmem_tlut[e >> 1] & 0xFFFF0000u) | c;
            else s_tmem_tlut[e >> 1] = (s_tmem_tlut[e >> 1] & 0xFFFF) | ((uint32_t)c << 16);
        }
        break;
    }
    default:
        if (reg >= 0xE0 && reg <= 0xE7) {
            int idx = (int)(reg - 0xE0) / 2;
            int is_konst = (int)((s_bp[0xE0 + 2 * idx] >> 23) & 1);
            uint32_t ra = s_bp[0xE0 + 2 * idx], bg = s_bp[0xE1 + 2 * idx];
            c16 c;
            c.r = (int16_t)(((int32_t)(ra << 21)) >> 21); c.a = (int16_t)(((int32_t)((ra >> 12) << 21)) >> 21);
            c.b = (int16_t)(((int32_t)(bg << 21)) >> 21); c.g = (int16_t)(((int32_t)((bg >> 12) << 21)) >> 21);
            if (is_konst) s_konst[idx] = c; else s_tevreg_init[idx] = c;
            (void)reg_color;
        }
        break;
    }
}

static void load_cp(uint8_t reg, uint32_t v) { s_cp[reg] = v; }

static void load_xf(uint32_t addr, int n, const uint8_t *p) {
#ifdef R3V_HAVE_GL
    if (s_gl) gl_xf_write();                /* the GPU transforms with XF state: flush first */
#endif
    for (int i = 0; i < n; i++) {
        uint32_t a = addr + (uint32_t)i;
        uint32_t v = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        if (a < 0x1100) s_xf[a] = v;
    }
#ifndef __vita__
    if (addr <= 0x1026 && addr + (uint32_t)n > 0x1020) {    /* R3V_PROJ_LOG=1 (analysis): each new near/far of a perspective */
        static int on = -1, nseen; static uint32_t seen[64];
        if (on < 0) on = getenv("R3V_PROJ_LOG") != NULL;
        if (on && s_xf[0x1026] == 0 && nseen < 64) {
            float p4 = xf_f(0x1024), p5 = xf_f(0x1025);
            uint32_t key = s_xf[0x1024] ^ (s_xf[0x1025] * 2654435761u);
            int k = 0; while (k < nseen && seen[k] != key) k++;
            if (k == nseen && p4 != 0.f && p4 != 1.f) { seen[nseen++] = key; host_log("projection: near %g far %g (%08x %08x)", p5 / (p4 - 1.f), p5 / p4, (unsigned)s_xf[0x1024], (unsigned)s_xf[0x1025]); }
        }
    }
#endif
}

static void load_indexed(int arr, uint32_t v) {
    uint32_t idx = v >> 16, size = ((v >> 12) & 15) + 1, addr = v & 0xFFF;
    const uint8_t *src = attr_ptr(arr, idx);
    load_xf(addr, (int)size, src);
}

/* Parse as many complete commands as possible. Returns bytes consumed. */
static uint32_t parse(const uint8_t *p, uint32_t len, int from_dl);

static void call_dl(uint32_t addr, uint32_t size) {
    addr &= 0x01FFFFFF;
    if (addr + size > GK_MEM1_SIZE) return;
    parse(gk_mem + addr, size, 1);
}

static uint32_t parse(const uint8_t *p, uint32_t len, int from_dl) {
    uint32_t o = 0;
    #define NEED(n) do { if (o + (n) > len) { if (!from_dl) s_parse_need = (uint32_t)(n); return o; } } while (0)
    #define U32(q) ((uint32_t)(q)[0] << 24 | (q)[1] << 16 | (q)[2] << 8 | (q)[3])
    while (o < len) {
        uint8_t cmd = p[o];
        switch (cmd) {
        case 0x00: o++; break;
        case 0x08: NEED(6); load_cp(p[o + 1], U32(p + o + 2)); o += 6; break;
        case 0x10: {
            NEED(5);
            uint32_t hdr = U32(p + o + 1);
            int n = (int)(hdr >> 16) + 1;
            NEED(5 + 4 * (uint32_t)n);
            load_xf(hdr & 0xFFFF, n, p + o + 5);
            o += 5 + 4 * (uint32_t)n;
            break;
        }
        case 0x20: case 0x28: case 0x30: case 0x38:
            NEED(5); load_indexed(12 + ((cmd - 0x20) >> 3), U32(p + o + 1)); o += 5; break;
        case 0x40: NEED(9); if (!from_dl) call_dl(U32(p + o + 1), U32(p + o + 5)); o += 9; break;
        case 0x44: case 0x48: o++; break;
        case 0x61: NEED(5); load_bp(U32(p + o + 1)); o += 5; break;
        default:
            if (cmd >= 0x80 && cmd < 0xC0) {
                NEED(3);
                gx_prims++;
                int vat = cmd & 7, prim = (cmd >> 3) & 7;
                int cnt = p[o + 1] << 8 | p[o + 2];
                uint32_t vs = (uint32_t)vertex_size(vat);
                NEED(3 + vs * (uint32_t)cnt);
                draw_primitive(prim, vat, p + o + 3, cnt);
                o += 3 + vs * (uint32_t)cnt;
            } else {
                static int warned;
                if (warned++ < 8) host_log("GX: unknown command %02x", cmd);
                o++;
            }
            break;
        }
    }
    #undef NEED
    #undef U32
    return o;
}

/* ------------------------------------------------------------ frame dump
 * One whole frame of GX commands, for drawing it again on the desktop
 * renderer: the GX registers and main memory at the start of a frame, then
 * every command chunk up to the frame's copy to the XFB. Requested with
 * gx_request_dump() (Vita: a touch on the rear touchpad), written to the save
 * folder as frameN.gxd. R3V_GXREPLAY=file (headless build) replays it, with
 * R3V_DUMP_COPIES=1 writing every EFB copy as a picture. Commands of the first
 * chunk of the frame that came before the dump started are missing (their
 * state changes are in the saved registers). */
static volatile int s_dump_req;
static FILE *s_dump_f;
static char s_dump_path[256];
void gx_request_dump(void) { s_dump_req = 1; }
static void dump_chunk(uint32_t type, const void *d, uint32_t len) {
    uint32_t h[2] = { type, len };
    fwrite(h, 4, 2, s_dump_f);
    if (len) fwrite(d, 1, len, s_dump_f);
}
static void dump_feed(const uint8_t *data, uint32_t len) {
    if (s_dump_req && !s_dump_state) { s_dump_req = 0; s_dump_state = 1; s_dump_xfb = 0; }
    if (s_dump_state == 1 && s_dump_xfb) {
        static int n;
        const char *dir = host_save_dir();
        snprintf(s_dump_path, sizeof s_dump_path, "%s/frame%d.gxd", dir ? dir : ".", n++);
        s_dump_f = fopen(s_dump_path, "wb");
        if (!s_dump_f) { host_log("frame dump: cannot write %s", s_dump_path); s_dump_state = 0; return; }
        uint32_t hdr[4] = { 0x31445847u /* GXD1 */, (uint32_t)sizeof s_cp, (uint32_t)sizeof s_xf, (uint32_t)sizeof s_bp };
        fwrite(hdr, 4, 4, s_dump_f);
        fwrite(s_cp, 1, sizeof s_cp, s_dump_f);
        fwrite(s_xf, 1, sizeof s_xf, s_dump_f);
        fwrite(s_bp, 1, sizeof s_bp, s_dump_f);
        fwrite(s_tmem_tlut, 1, sizeof s_tmem_tlut, s_dump_f);
        fwrite(gk_mem, 1, GK_MEM1_SIZE, s_dump_f);
        if (s_fifo_len) dump_chunk(1, s_fifo, s_fifo_len);       /* an incomplete command waiting */
        s_dump_state = 2; s_dump_xfb = 0;
    }
    if (s_dump_state == 2) dump_chunk(1, data, len);
}
static void dump_after_feed(void) {
    if (s_dump_state != 3) return;
    fclose(s_dump_f); s_dump_f = NULL; s_dump_state = 0;
    host_log("frame dump written: %s", s_dump_path);
}

static void gx_feed_now(const uint8_t *data, uint32_t len) {
    {   static int at = -2;                     /* R3V_DUMP_FRAME=n: a dump of frame n (testing) */
        if (at == -2) at = getenv("R3V_DUMP_FRAME") ? atoi(getenv("R3V_DUMP_FRAME")) : -1;
        if (at >= 0 && gx_frame_count >= (uint32_t)at) { s_dump_req = 1; at = -1; }
    }
    if (s_dump_req | s_dump_state) dump_feed(data, len);
    if (s_fifo_len + len > s_fifo_cap) {
        uint32_t cap = s_fifo_cap ? s_fifo_cap : 64 * 1024;
        while (cap < s_fifo_len + len && cap < FIFO_MAX) cap *= 2;
        if (s_fifo_len + len > cap) {
            static int warned;
            if (warned++ < 4) {
                char head[40]; gx_pending(head, 16);
                host_log("GX: %u command bytes without a complete command (starts %s): resetting", (unsigned)s_fifo_len, head);
            }
            s_fifo_len = 0; s_parse_need = 0;
        } else {
            uint8_t *n = (uint8_t *)realloc(s_fifo, cap);
            if (!n) { s_fifo_len = 0; s_parse_need = 0; host_log("GX: out of memory for the command buffer"); return; }
            s_fifo = n; s_fifo_cap = cap;
        }
    }
    memcpy(s_fifo + s_fifo_len, data, len);
    s_fifo_len += len;
    if (s_fifo_len < s_parse_need) return;      /* the pending command is still incomplete */
    s_parse_need = 0;
    uint64_t t0 = host_time_us(), pp0 = s_present_in_parse_us;
    s_parsing = 1;
    uint32_t used = parse(s_fifo, s_fifo_len, 0);
    s_parsing = 0;
    gx_stat_us += (host_time_us() - t0) - (s_present_in_parse_us - pp0);
    if (used) {
        memmove(s_fifo, s_fifo + used, s_fifo_len - used);
        s_fifo_len -= used;
    }
    if (s_dump_state == 3) dump_after_feed();
}

/* R3V_GXREPLAY: draw a frame dump again (headless build, no game).
 * R3V_GXREPLAY_N=n draws it n times: a frame can depend on what the one before left
 * in the EFB (its alpha counts shadows) */
static void gx_replay_once(const char *path);
void gx_replay(const char *path) {
    int n = getenv("R3V_GXREPLAY_N") ? atoi(getenv("R3V_GXREPLAY_N")) : 1;
    for (int i = 0; i < n; i++) gx_replay_once(path);
}
static void gx_replay_once(const char *path) {
    extern uint32_t gx_efb_copies;
    FILE *f = fopen(path, "rb");
    if (!f) host_fatal("cannot open %s", path);
    uint32_t hdr[4];
    if (fread(hdr, 4, 4, f) != 4 || hdr[0] != 0x31445847u || hdr[1] != sizeof s_cp || hdr[2] != sizeof s_xf || hdr[3] != sizeof s_bp)
        host_fatal("%s: not a frame dump of this version", path);
    if (fread(s_cp, 1, sizeof s_cp, f) != sizeof s_cp || fread(s_xf, 1, sizeof s_xf, f) != sizeof s_xf ||
        fread(s_bp, 1, sizeof s_bp, f) != sizeof s_bp || fread(s_tmem_tlut, 1, sizeof s_tmem_tlut, f) != sizeof s_tmem_tlut ||
        fread(gk_mem, 1, GK_MEM1_SIZE, f) != GK_MEM1_SIZE) host_fatal("%s: short", path);
    uint32_t h[2]; int chunks = 0; uint64_t bytes = 0;
    uint8_t *buf = NULL; uint32_t cap = 0;
    while (fread(h, 4, 2, f) == 2) {
        if (h[1] > cap) { cap = h[1]; buf = (uint8_t *)realloc(buf, cap); }
        if (fread(buf, 1, h[1], f) != h[1]) break;
        if (h[0] == 1) { gx_feed_now(buf, h[1]); chunks++; bytes += h[1]; }
    }
    fclose(f); free(buf);
    host_log("replayed %d chunks, %llu bytes, %u vertices, %u EFB copies", chunks, (unsigned long long)bytes,
             (unsigned)gx_vertices, (unsigned)gx_efb_copies);
#ifdef R3V_HAVE_GL
    {   extern uint32_t gx_copies_deferred, gx_copy_runs, gx_copy_runs_use, gx_copy_runs_overlap, gx_copy_runs_draw, gx_copies_skipped;
        if (gx_copies_deferred || gx_copies_skipped)
            host_log("copies made later: %u, in %u groups (%u for a draw over their area, %u for a draw that used one, %u for a copy from the same area); %u left out",
                     (unsigned)gx_copies_deferred, (unsigned)gx_copy_runs, (unsigned)gx_copy_runs_draw, (unsigned)gx_copy_runs_use,
                     (unsigned)gx_copy_runs_overlap, (unsigned)gx_copies_skipped); }
#endif
}

/* ============================================================ GX thread
 * On the Vita the command processor, vertex work and GL calls take more CPU
 * time than the game itself, all on one core. With R3V_GX_THREAD=1 (default
 * with the GPU renderer) they run on their own thread, as the real GPU runs
 * beside the CPU: the gather pipe hands command chunks to a queue, VI fields
 * travel in the same queue so frames are shown in order, and the PE's draw-done
 * and token signals come back as events that the CPU side turns into
 * interrupts. The GX thread reads guest memory (vertex arrays, display lists,
 * textures) while the game runs, like the hardware does; games synchronise
 * with draw-done before reusing that memory. All GL calls move to this thread. */
#define GXQ_CAP (4u << 20)                      /* power of two */
typedef struct { uint32_t type, len, a, b, c, d; } gxq_hdr;
enum { GXQ_PAD, GXQ_DATA, GXQ_VI, GXQ_RESET };
static uint8_t *s_gxq;
static volatile uint32_t s_gxq_head, s_gxq_tail;    /* byte counters; position = counter % GXQ_CAP */
static host_sema *s_gxq_wake;
/* How far the game may run ahead: about what the console's FIFO holds (the SDK
 * sets up 256 KB). The game cannot see this queue (its FIFO looks drained), so
 * without a limit it would run frames ahead and reuse memory the GX thread has
 * not read yet. R3V_GX_QUEUE=KB changes it. */
static uint32_t s_gxq_limit = 256u << 10;
static volatile int s_gxq_sleeping;
uint64_t gx_wait_us;                            /* stats: CPU side waiting for queue room */

#define GXE_CAP 1024
static volatile uint32_t s_gxe[GXE_CAP][2];
static volatile uint32_t s_gxe_head, s_gxe_tail;

/* GX thread -> CPU: a PE signal (1 finish, 2 token) */
static void gx_pe_event(int type, uint32_t val) {
    if (!s_gxt_on) {
        if (type == 1) gc_pe_finish(); else gc_pe_token((uint16_t)val, (int)(val >> 16));
        return;
    }
    uint32_t h = s_gxe_head;
    while (h - __atomic_load_n(&s_gxe_tail, __ATOMIC_ACQUIRE) >= GXE_CAP) host_sleep_us(50);
    s_gxe[h % GXE_CAP][0] = (uint32_t)type; s_gxe[h % GXE_CAP][1] = val;
    __atomic_store_n(&s_gxe_head, h + 1, __ATOMIC_RELEASE);
    gk_irq_flag = 1;                            /* the CPU side picks it up at its next check */
}

/* CPU side: is the GX thread still working through the queue / has it sent signals? */
static volatile int s_gxt_working;
int gx_busy(void) {
    return s_gxt_on && (s_gxt_working || __atomic_load_n(&s_gxq_tail, __ATOMIC_ACQUIRE) != s_gxq_head);
}
int gx_events_pending(void) { return s_gxt_on && __atomic_load_n(&s_gxe_head, __ATOMIC_ACQUIRE) != s_gxe_tail; }

/* CPU side: turn pending PE signals into register changes and interrupts */
void gx_drain_events(void) {
    if (!s_gxt_on) return;
    uint32_t t = s_gxe_tail;
    while (t != __atomic_load_n(&s_gxe_head, __ATOMIC_ACQUIRE)) {
        uint32_t type = s_gxe[t % GXE_CAP][0], val = s_gxe[t % GXE_CAP][1];
        if (type == 1) gc_pe_finish(); else gc_pe_token((uint16_t)val, (int)(val >> 16));
        t++;
        __atomic_store_n(&s_gxe_tail, t, __ATOMIC_RELEASE);
    }
}

static void gxq_push(uint32_t type, const void *data, uint32_t len, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t need = (uint32_t)sizeof(gxq_hdr) + ((len + 3u) & ~3u);
    uint32_t h = s_gxq_head, pos = h % GXQ_CAP;
    uint32_t pad = GXQ_CAP - pos < need ? GXQ_CAP - pos : 0;    /* a record never wraps */
    uint64_t t0 = 0;
    while ((h - __atomic_load_n(&s_gxq_tail, __ATOMIC_ACQUIRE)) + need + pad > s_gxq_limit) {
        if (!t0) t0 = host_time_us();
        gx_drain_events();
        if (__atomic_load_n(&s_gxq_sleeping, __ATOMIC_SEQ_CST)) host_sema_post(s_gxq_wake);
        host_sleep_us(100);
    }
    if (t0) gx_wait_us += host_time_us() - t0;
    if (pad) {
        gxq_hdr *ph = (gxq_hdr *)(s_gxq + pos);
        ph->type = GXQ_PAD; ph->len = pad - (uint32_t)sizeof(gxq_hdr);
        h += pad; pos = 0;
    }
    gxq_hdr *hd = (gxq_hdr *)(s_gxq + pos);
    hd->type = type; hd->len = len; hd->a = a; hd->b = b; hd->c = c; hd->d = d;
    if (len) memcpy(hd + 1, data, len);
    __atomic_store_n(&s_gxq_head, h + need, __ATOMIC_RELEASE);
    if (__atomic_load_n(&s_gxq_sleeping, __ATOMIC_SEQ_CST)) host_sema_post(s_gxq_wake);
}

static void gxt_main(void *arg) {
    (void)arg;
    host_thread_pin(1);
    host_gl_acquire();
    for (;;) {
        uint32_t t = s_gxq_tail;
        int spins = 0;
        gx_phase = 0;
        while (t == __atomic_load_n(&s_gxq_head, __ATOMIC_ACQUIRE)) {
            if (++spins < 4000) continue;
#ifdef R3V_HAVE_GL
            if (s_gl) gl_flush();                   /* nothing to do: send what is batched */
#endif
            __atomic_store_n(&s_gxq_sleeping, 1, __ATOMIC_SEQ_CST);
            if (t == __atomic_load_n(&s_gxq_head, __ATOMIC_SEQ_CST)) host_sema_wait(s_gxq_wake);
            __atomic_store_n(&s_gxq_sleeping, 0, __ATOMIC_SEQ_CST);
            spins = 0;
        }
        const gxq_hdr *hd = (const gxq_hdr *)(s_gxq + t % GXQ_CAP);
        s_gxt_working = 1;
        gx_phase = 1;
        switch (hd->type) {
        case GXQ_DATA: gx_feed_now((const uint8_t *)(hd + 1), hd->len); break;
        case GXQ_VI: gx_vi_field_now(hd->a, (int)hd->b, (int)hd->c, hd->d); break;
        case GXQ_RESET: s_fifo_len = 0; s_parse_need = 0; break;
        default: break;
        }
        __atomic_store_n(&s_gxq_tail, t + (uint32_t)sizeof(gxq_hdr) + ((hd->len + 3u) & ~3u), __ATOMIC_RELEASE);
        if (__atomic_load_n(&s_gxq_head, __ATOMIC_ACQUIRE) == s_gxq_tail) s_gxt_working = 0;
    }
}

/* starts the GX thread (after the GL renderer is up, on the thread that set it up) */
static void gxt_start(void) {
    const char *e = getenv("R3V_GX_THREAD");
    if (!s_gl || (e && atoi(e) == 0)) return;
    s_gxq = (uint8_t *)malloc(GXQ_CAP);
    if (getenv("R3V_GX_QUEUE")) {
        s_gxq_limit = (uint32_t)atoi(getenv("R3V_GX_QUEUE")) << 10;
        if (s_gxq_limit < (64u << 10)) s_gxq_limit = 64u << 10;
        if (s_gxq_limit > GXQ_CAP) s_gxq_limit = GXQ_CAP;
    }
    if (!s_gxq) return;
    s_gxq_wake = host_sema_create(0);
    host_gl_release();                          /* the GL context moves to the GX thread */
    s_gxt_on = 1;
    host_helper_create(gxt_main, NULL, 256 * 1024, 1);
    host_log("GX thread: on (core 1)");
}

void gx_feed(const uint8_t *data, uint32_t len) {
    if (s_gxt_on) gxq_push(GXQ_DATA, data, len, 0, 0, 0, 0);
    else gx_feed_now(data, len);
}

void gx_vi_field(uint32_t xfb, int width, int height, uint32_t stride) {
    if (s_gxt_on) gxq_push(GXQ_VI, NULL, 0, xfb, (uint32_t)width, (uint32_t)height, stride);
    else gx_vi_field_now(xfb, width, height, stride);
}

#include "gx_fast.inc"

/* ------------------------------------------------------- vertex benchmark
 * R3V_GXCAP=file:frame records the primitives of one frame (vertex data and
 * the CP/XF state each was drawn with) plus main memory, from a normal run.
 * R3V_GXBENCH=file replays them through the old vertex path and the fast one,
 * without the game, and times both: a repeatable measurement of the vertex
 * work on any machine (the ARM build runs it under qemu). */
static FILE *s_cap_f;
static uint32_t s_cap_frame, s_cap_frames = 1;

static void gx_capture(int prim, int vat, const uint8_t *data, int count) {
    if (s_cap_state < 0) {
        const char *e = getenv("R3V_GXCAP");
        s_cap_state = 0;
        if (e && strchr(e, ':')) {
            s_cap_state = 1; s_cap_frame = (uint32_t)atoi(strchr(e, ':') + 1);
            const char *n = strchr(strchr(e, ':') + 1, ':');
            if (n) s_cap_frames = (uint32_t)atoi(n + 1);
        }
        if (!s_cap_state) return;
    }
    if (s_cap_state == 1) {                        /* waiting for the frame */
        if (gx_frame_count < s_cap_frame) return;
        char path[256]; const char *e = getenv("R3V_GXCAP");
        snprintf(path, sizeof path, "%.*s", (int)(strchr(e, ':') - e), e);
        s_cap_f = fopen(path, "wb");
        if (!s_cap_f) { s_cap_state = 0; return; }
        fwrite("GXC1", 1, 4, s_cap_f);
        fwrite(gk_mem, 1, GK_MEM1_SIZE, s_cap_f);
        s_cap_state = 2;
    }
    if (gx_frame_count >= s_cap_frame + s_cap_frames) {
        fclose(s_cap_f); s_cap_f = NULL; s_cap_state = 0;
        host_log("GX capture written");
        return;
    }
    uint32_t hdr[5] = { 0x4D495250u, (uint32_t)prim, (uint32_t)vat, (uint32_t)count, (uint32_t)vertex_size(vat) * (uint32_t)count };
    fwrite(hdr, 4, 5, s_cap_f);
    fwrite(s_cp, 4, 256, s_cap_f);
    fwrite(s_xf, 4, 0x1100, s_cap_f);
    fwrite(&s_bp[0], 4, 1, s_cap_f);
    fwrite(data, 1, hdr[4], s_cap_f);
}

typedef struct { uint32_t hdr[5]; uint32_t cp[256], *xf, bp0; uint8_t *data; } gxcap_rec;

void gx_bench(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) host_fatal("cannot open %s", path);
    char magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "GXC1", 4)) host_fatal("%s: not a GX capture", path);
    if (!gk_mem) gk_mem = (uint8_t *)calloc(1, 64 + GK_MEM1_SIZE + 64) + 64;
    if (fread(gk_mem, 1, GK_MEM1_SIZE, f) != GK_MEM1_SIZE) host_fatal("%s: short", path);
    gxcap_rec *r = NULL; int n = 0, cap = 0;
    long total = 0;
    for (;;) {
        if (n == cap) { cap = cap ? cap * 2 : 256; r = (gxcap_rec *)realloc(r, sizeof *r * (size_t)cap); }
        gxcap_rec *q = &r[n];
        if (fread(q->hdr, 4, 5, f) != 5) break;
        q->xf = (uint32_t *)malloc(4 * 0x1100);
        q->data = (uint8_t *)malloc(q->hdr[4] + 16);
        if (fread(q->cp, 4, 256, f) != 256 || fread(q->xf, 4, 0x1100, f) != 0x1100 || fread(&q->bp0, 4, 1, f) != 1 ||
            fread(q->data, 1, q->hdr[4], f) != q->hdr[4]) break;
        if (q->hdr[1] <= 4) { total += (long)q->hdr[3]; n++; }
        if (getenv("R3V_GXBENCH_PRIMS") && n >= atoi(getenv("R3V_GXBENCH_PRIMS"))) break;
    }
    int fast_only = getenv("R3V_GXBENCH_FASTONLY") != NULL;
    fclose(f);
    if (getenv("R3V_GXBENCH_STATS")) {               /* what the vertices look like */
        for (int i = 0; i < n; i++) {
            gxcap_rec *q = &r[i];
            memcpy(s_cp, q->cp, sizeof s_cp); memcpy(s_xf, q->xf, sizeof s_xf); s_bp[0] = q->bp0;
            int vat = (int)q->hdr[2], ntex = (int)(q->bp0 & 15);
            xf_prepare(); vplan_make(vat, ntex > 8 ? 8 : ntex);
            const vplan *P = &s_vp;
            host_log("prim %d n %5u vsz %2d pn %d | pos %d/%d/%d nrm %d/%d col %d/%d %d/%d | ntex %d ntg %d tex0 %d/%d tex1 %d/%d | lit %d%d%d%d nl %d df %d nch %d persp %d tg0 src %d type %d tg1 src %d",
                     (int)q->hdr[1], (unsigned)q->hdr[3], P->vsize, P->pnoff >= 0, P->pos.mode, P->pos.fmt, P->pos.cnt, P->nrm.mode, P->nrm.fmt,
                     P->col[0].mode, P->col[0].fmt, P->col[1].mode, P->col[1].fmt, ntex, X.ntg, P->tex[0].mode, P->tex[0].fmt, P->tex[1].mode, P->tex[1].fmt,
                     X.cc[0][0].lit, X.cc[0][1].lit, X.cc[1][0].lit, X.cc[1][1].lit, X.cc[0][0].nl, X.cc[0][0].df, X.nch, X.persp,
                     X.tg[0].src, X.tg[0].type, X.tg[1].src);
        }
    }
    int rounds = getenv("R3V_GXBENCH_ROUNDS") ? atoi(getenv("R3V_GXBENCH_ROUNDS")) : 5;
    host_log("GX bench: %d primitives, %ld vertices, %d rounds", n, total, rounds);
    uint8_t *out = (uint8_t *)malloc((size_t)65536 * GLV_STRIDE(8)), *ref = (uint8_t *)malloc((size_t)65536 * GLV_STRIDE(8));
    static gvtx gs[16384]; static svtx vs[16384];
    double best_old = 1e30, best_new = 1e30;
    for (int round = 0; round < rounds; round++) {
        uint64_t t0 = host_time_us();
        for (int i = 0; i < n && !fast_only; i++) {
            gxcap_rec *q = &r[i];
            memcpy(s_cp, q->cp, sizeof s_cp); memcpy(s_xf, q->xf, sizeof s_xf); s_bp[0] = q->bp0;
            int vat = (int)q->hdr[2], count = (int)q->hdr[3], ntex = (int)(q->bp0 & 15);
            if (ntex > 8) ntex = 8;
            if (count > 16384) count = 16384;
            const uint8_t *p = q->data;
            decode_prepare(vat);
            for (int k = 0; k < count; k++) decode_vertex(&p, vat, &gs[k]);
            xf_prepare();
            for (int k = 0; k < count; k++) xf_vertex(&gs[k], &vs[k]);
            float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
            int st = GLV_STRIDE(ntex);
            for (int k = 0; k < count; k++) { glvtx g; gl_vertex(&vs[k], &g, wd, ht, zr, xo, yo, fz, ntex); memcpy(ref + (size_t)k * st, &g, (size_t)st); }
        }
        uint64_t t1 = host_time_us();
        for (int i = 0; i < n; i++) {
            gxcap_rec *q = &r[i];
            memcpy(s_cp, q->cp, sizeof s_cp); memcpy(s_xf, q->xf, sizeof s_xf); s_bp[0] = q->bp0;
            int vat = (int)q->hdr[2], count = (int)q->hdr[3], ntex = (int)(q->bp0 & 15);
            if (ntex > 8) ntex = 8;
            if (count > 16384) count = 16384;
            xf_prepare();
            vplan_make(vat, ntex);
            vw_run(q->data, count, out);
        }
        uint64_t t2 = host_time_us();
        if ((double)(t1 - t0) < best_old) best_old = (double)(t1 - t0);
        if ((double)(t2 - t1) < best_new) best_new = (double)(t2 - t1);
        host_log("GX bench round %d: old %.1f ms, fast %.1f ms", round, (t1 - t0) / 1000.0, (t2 - t1) / 1000.0);
    }
    host_log("GX bench: old %.3f us/vertex, fast %.3f us/vertex (%.2fx)", best_old / (double)total, best_new / (double)total, best_old / best_new);
    if (fast_only) exit(0);
    {   /* and the results agree? */
        long bad = 0, checked = 0, col_off = 0; double worst = 0;
        for (int i = 0; i < n; i++) {
            gxcap_rec *q = &r[i];
            memcpy(s_cp, q->cp, sizeof s_cp); memcpy(s_xf, q->xf, sizeof s_xf); s_bp[0] = q->bp0;
            int vat = (int)q->hdr[2], count = (int)q->hdr[3], ntex = (int)(q->bp0 & 15);
            if (ntex > 8) ntex = 8;
            if (count > 16384) count = 16384;
            const uint8_t *p = q->data;
            decode_prepare(vat);
            for (int k = 0; k < count; k++) decode_vertex(&p, vat, &gs[k]);
            xf_prepare();
            for (int k = 0; k < count; k++) xf_vertex(&gs[k], &vs[k]);
            float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
            int st = GLV_STRIDE(ntex);
            vplan_make(vat, ntex);
            vw_run(q->data, count, out);
            for (int k = 0; k < count; k++) {
                glvtx g; gl_vertex(&vs[k], &g, wd, ht, zr, xo, yo, fz, ntex);
                const float *fo = (const float *)(out + (size_t)k * st);
                float sw = fabsf(g.pos[3]) + 1.f;
                double d = 0;
                for (int c = 0; c < 4; c++) { double e = fabs((double)fo[c] - g.pos[c]) / sw; if (e > d) d = e; }
                const uint8_t *oc = out + (size_t)k * st + 16;
                for (int c = 0; c < 4; c++) {
                    int e0 = abs((int)oc[c] - (int)g.c0[c]), e1 = abs((int)oc[4 + c] - (int)g.c1[c]);
                    if (e0 > 1 || e1 > 1) d = 1;
                    if (e0 || e1) col_off++;
                }
                const float *ot = (const float *)(out + (size_t)k * st + 24);
                for (int t = 0; t < ntex; t++)
                    for (int c = 0; c < 3; c++) {
                        double e = fabs((double)ot[3 * t + c] - g.t[t][c]) / (fabs(g.t[t][c]) + 1.0);
                        if (e > d) d = e;
                    }
                if (d > worst) worst = d;
                if (d > 1e-4) bad++;
                checked++;
            }
        }
        host_log("GX bench check: %ld of %ld vertices differ (worst relative error %.2g; %ld colour bytes off by one)", bad, checked, worst, col_off);
    }
    exit(0);
}
