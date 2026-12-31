/* Host version of the film player's colour conversion (vid_dll.rel, hooked at
 * 0x817F0818 in this game). Every decoded film frame goes through it: planar
 * YUV 4:2:0 (a luma plane, then two chroma planes at half resolution) to an
 * RGBA8 texture in the GameCube's 4x4 tile layout, through lookup tables that
 * live in the module's data. Recompiled it costs about forty ARM instructions
 * per pixel (every byte and table load checked and byte-swapped), which on the
 * Vita alone takes a large part of the time a film frame has. Same tables,
 * same arithmetic, same output.
 *
 * In:  r3 = luma plane, r4 = destination texture, r5 = width, r6 = height
 * Tables (big-endian s16, from the module): T16[Y], T16[256+V], T16[512+V],
 * T16[768+U], T16[1024+U], then a byte clamp table at byte offset 2560:
 *   R = clamp[y + rv], G = clamp[y + gv + gu], B = clamp[y + bu], A = 0xFF
 * (U is the plane right after the luma, V the one after that.)
 * Tile layout: 64 bytes per 4x4 tile, A,R pairs for the 16 pixels row by row,
 * then G,B pairs. R3V_VIDCHECK=1 also runs the original and compares. */
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VID_TABLES 0x817F44C0u

static int vid_ok(uint32_t ea, uint32_t n) {
    uint32_t p = ea & 0x3FFFFFFFu;
    return p < GK_MEM1_SIZE && n <= GK_MEM1_SIZE - p;
}

/* One conversion, split by rows of 4x4 tiles between the game thread and two
 * helper threads (cores 1 and 2, idle-ish during films): the frame takes about
 * 18 ms on the Vita on one core. The game thread waits for the helpers, so the
 * result is complete when the hook returns, as before. R3V_VIDTHREADS=0: one
 * thread. */
typedef struct {
    int32_t ty[256], trv[256], tgv[256], tgu[256], tbu[256];
    const uint8_t *clamp, *Y, *U, *V;
    uint8_t *out;
    int32_t w, h;
} vid_job;

static void convert_rows(const vid_job *j, int32_t row0, int32_t row1) {
    const int32_t w = j->w, cw = w / 2;
    const uint8_t *clamp = j->clamp;
    for (int32_t row = row0; row < row1; row += 4) {
        for (int half = 0; half < 2; half++) {               /* tile rows 0-1, then 2-3 */
            const uint8_t *y0 = j->Y + (size_t)(row + 2 * half) * (size_t)w, *y1 = y0 + w;
            const uint8_t *u = j->U + (size_t)(row / 2 + half) * (size_t)cw, *v = j->V + (size_t)(row / 2 + half) * (size_t)cw;
            uint8_t *t = j->out + (size_t)(row / 4) * (size_t)(w / 4) * 64 + 16 * half;
            for (int32_t x = 0; x < w; x += 4, t += 64) {
                for (int k = 0; k < 2; k++) {                /* two 2x2 blocks per tile row pair */
                    int ci = x / 2 + k;
                    int32_t rv = j->trv[v[ci]], gv = j->tgv[v[ci]] + j->tgu[u[ci]], bu = j->tbu[u[ci]];
                    const uint8_t *cr = clamp + rv, *cg = clamp + gv, *cb = clamp + bu;
                    for (int r = 0; r < 2; r++) {
                        const uint8_t *yy = r ? y1 : y0;
                        int32_t a = j->ty[yy[x + 2 * k]], b = j->ty[yy[x + 2 * k + 1]];
                        /* bytes in memory order: A R A R, then G B G B */
                        uint32_t war = 0x00FF00FFu | ((uint32_t)cr[a] << 8) | ((uint32_t)cr[b] << 24);
                        uint32_t wgb = (uint32_t)cg[a] | ((uint32_t)cb[a] << 8) | ((uint32_t)cg[b] << 16) | ((uint32_t)cb[b] << 24);
                        uint8_t *ar = t + 8 * r + 4 * k;
                        memcpy(ar, &war, 4);
                        memcpy(ar + 32, &wgb, 4);
                    }
                }
            }
        }
    }
}

#define VID_HELPERS 2
/* one "done" semaphore per helper: a Vita semaphore counts to 1 at most */
typedef struct { host_sema *go, *done; const vid_job *job; int32_t row0, row1; void (*fn)(void *); void *arg; } vid_helper;
static vid_helper s_help[VID_HELPERS];
static int s_helpers = -1;                  /* helper threads running (0: none) */
static int s_help_busy;                     /* a picture is being decoded (below) */

static void helper_main(void *arg) {
    vid_helper *hp = (vid_helper *)arg;
    for (;;) {
        host_sema_wait(hp->go);
        if (hp->fn) { hp->fn(hp->arg); hp->fn = NULL; }                  /* a plane to decode (below) */
        else convert_rows(hp->job, hp->row0, hp->row1);
        host_sema_post(hp->done);
    }
}

static void helpers_init(void) {
    const char *e = getenv("R3V_VIDTHREADS");
    s_helpers = 0;
    if (e && atoi(e) == 0) return;
    for (int i = 0; i < VID_HELPERS; i++) {
        s_help[i].go = host_sema_create(0);
        s_help[i].done = host_sema_create(0);
        /* core 2 has the least to do in a film; the first shares core 1 with the GX thread when
         * the picture's own thread (below) is on the fourth core */
        if (!s_help[i].go || !s_help[i].done || !host_helper_create(helper_main, &s_help[i], 64 * 1024, i || !host_core3_open() ? 2 : 1)) break;
        s_helpers++;
    }
    host_log("film conversion: %d helper thread%s", s_helpers, s_helpers == 1 ? "" : "s");
}

static int convert(CPU *restrict c, uint32_t ysrc, uint32_t dst, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0 || (w & 3) || (h & 3)) return 0;
    uint32_t n = (uint32_t)w * (uint32_t)h;
    if (!vid_ok(ysrc, n + n / 2) || !vid_ok(dst, n * 4) || !vid_ok(VID_TABLES, 2560 + 1024)) return 0;
    static vid_job j;
    const uint8_t *tb = gk_mem + (VID_TABLES & 0x01FFFFFFu);
    for (int i = 0; i < 256; i++) {
        #define S16(o) ((int32_t)(int16_t)((tb[(o)] << 8) | tb[(o) + 1]))
        j.ty[i] = S16(2 * i);
        j.trv[i] = S16(512 + 2 * i);
        j.tgv[i] = S16(1024 + 2 * i);
        j.tgu[i] = S16(1536 + 2 * i);
        j.tbu[i] = S16(2048 + 2 * i);
        #undef S16
    }
    j.clamp = tb + 2560;
    j.Y = gk_mem + (ysrc & 0x3FFFFFFFu);
    j.U = j.Y + n; j.V = j.U + n / 4;
    j.out = gk_mem + (dst & 0x3FFFFFFFu);
    j.w = w; j.h = h;
    if (s_helpers < 0) helpers_init();
    int nh = s_help_busy ? 0 : s_helpers;                /* (another guest thread's picture may be half decoded) */
    int parts = 1 + nh;
    int32_t tiles = h / 4, per = (tiles + parts - 1) / parts;
    for (int i = 0; i < nh; i++) {
        int32_t r0 = (i + 1) * per * 4, r1 = (i + 2) * per * 4;
        if (r1 > h) r1 = h;
        s_help[i].job = &j; s_help[i].row0 = r0 < h ? r0 : h; s_help[i].row1 = r1;
        host_sema_post(s_help[i].go);
    }
    int32_t mine_end = per * 4 < h ? per * 4 : h;
    for (int32_t r = 0; r < mine_end; r += 16) {          /* the game thread's part; interrupts as the original */
        convert_rows(&j, r, r + 16 < mine_end ? r + 16 : mine_end);
        if (gk_irq_flag && !nh) gk_irq(c);
    }
    for (int i = 0; i < nh; i++) host_sema_wait(s_help[i].done);
    if (gk_irq_flag) gk_irq(c);
    return 1;
}

/* The conversion straight into a GL texture (gx_film_buffer in gx_gl.inc), by a thread
 * of its own: the player goes on at once, the GX thread waits for the picture when it
 * draws it, and the decoder before it makes another (film_wait; the player gives the
 * buffer back to it). The module's tables are roundings of these products: */
static inline int32_t film_ty(int32_t v) { return (v * 19071 + 745480) >> 12; }
static inline int32_t film_rv(int32_t v) { return (v * 26149 - 3345025) >> 12; }
static inline int32_t film_gv(int32_t v) { int32_t d = v - 128, m = ((d < 0 ? -d : d) * 1665 + 260) >> 9; return d < 0 ? m : -m; }
static inline int32_t film_gu(int32_t v) { return (v * -6407 + 822144) >> 12; }
static inline int32_t film_bu(int32_t v) { return (v * 16531 - 2114945) >> 11; }
static inline uint32_t film_px(int32_t y, int32_t r, int32_t g, int32_t b) {
    #define C(x) ((uint32_t)((x) < 254 ? 0 : (x) > 254 + 1023 ? 255 : ((x) - 254) >> 2))
    return C(y + r) | C(y + g) << 8 | C(y + b) << 16 | 0xFF000000u;
    #undef C
}
static int film_tables_ok(void) {                        /* the module's tables are the ones above */
    static int ok = -1;
    if (ok >= 0) return ok;
    const uint8_t *tb = gk_mem + (VID_TABLES & 0x01FFFFFFu);
    ok = 1;
    for (int i = 0; i < 256; i++) {
        #define S16(o) ((int32_t)(int16_t)((tb[(o)] << 8) | tb[(o) + 1]))
        if (S16(2 * i) != film_ty(i) || S16(512 + 2 * i) != film_rv(i) || S16(1024 + 2 * i) != film_gv(i) ||
            S16(1536 + 2 * i) != film_gu(i) || S16(2048 + 2 * i) != film_bu(i)) ok = 0;
        #undef S16
    }
    for (int i = 0; i < 1536; i++) if (tb[2560 + i] != (film_px(i, 0, 0, 0) & 255)) ok = 0;
    if (!ok) host_log("film: other colour tables than expected: the slower conversion is used");
    return ok;
}
#ifdef __ARM_NEON
#include <arm_neon.h>
static inline int16x8_t film_lin(uint8x8_t v, int16_t mul, int32_t add, int shift11) {       /* (v * mul + add) >> 12 (or 11) */
    int16x8_t x = vreinterpretq_s16_u16(vmovl_u8(v)); int32x4_t a = vdupq_n_s32(add);
    int32x4_t lo = vmlal_n_s16(a, vget_low_s16(x), mul), hi = vmlal_n_s16(a, vget_high_s16(x), mul);
    return shift11 ? vcombine_s16(vshrn_n_s32(lo, 11), vshrn_n_s32(hi, 11)) : vcombine_s16(vshrn_n_s32(lo, 12), vshrn_n_s32(hi, 12));
}
#endif
static void film_rows(const uint8_t *Y, const uint8_t *U, const uint8_t *V, int32_t w, int32_t h, uint32_t *out) {
    for (int32_t y = 0; y < h; y += 2, Y += 2 * w, U += w / 2, V += w / 2, out += 2 * w) {
        int32_t x = 0;
#ifdef __ARM_NEON
        const uint8x8_t ff = vdup_n_u8(255);
        for (; x + 16 <= w; x += 16) {
            uint8x8_t u = vld1_u8(U + x / 2), v = vld1_u8(V + x / 2);
            __builtin_prefetch(Y + x + 128); __builtin_prefetch(Y + w + x + 128);
            int16x8_t rv = film_lin(v, 26149, -3345025, 0), gu = film_lin(u, -6407, 822144, 0), bu = film_lin(u, 16531, -2114945, 1);
            int16x8_t d = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v)), vdupq_n_s16(128)), sg = vmvnq_s16(vshrq_n_s16(d, 15));
            uint16x8_t m = vreinterpretq_u16_s16(vabsq_s16(d));
            uint32x4_t k = vdupq_n_u32(260);
            int16x8_t gm = vreinterpretq_s16_u16(vcombine_u16(vshrn_n_u32(vmlal_n_u16(k, vget_low_u16(m), 1665), 9), vshrn_n_u32(vmlal_n_u16(k, vget_high_u16(m), 1665), 9)));
            int16x8_t gg = vaddq_s16(vsubq_s16(veorq_s16(gm, sg), sg), gu);      /* minus where v >= 128 */
            int16x8x2_t R = vzipq_s16(rv, rv), G = vzipq_s16(gg, gg), B = vzipq_s16(bu, bu);
            for (int r = 0; r < 2; r++) {
                uint8x16_t yy = vld1q_u8(Y + (r ? w : 0) + x);
                /* less 254: the clamp table's zero */
                int16x8_t a = film_lin(vget_low_u8(yy), 19071, 745480 - (254 << 12), 0), b = film_lin(vget_high_u8(yy), 19071, 745480 - (254 << 12), 0);
                uint8x8x4_t p;
                p.val[3] = ff;
                p.val[0] = vqshrun_n_s16(vaddq_s16(a, R.val[0]), 2); p.val[1] = vqshrun_n_s16(vaddq_s16(a, G.val[0]), 2); p.val[2] = vqshrun_n_s16(vaddq_s16(a, B.val[0]), 2);
                uint8_t *o = (uint8_t *)(out + (r ? w : 0) + x);
                vst4_u8(o, p);
                p.val[0] = vqshrun_n_s16(vaddq_s16(b, R.val[1]), 2); p.val[1] = vqshrun_n_s16(vaddq_s16(b, G.val[1]), 2); p.val[2] = vqshrun_n_s16(vaddq_s16(b, B.val[1]), 2);
                vst4_u8(o + 32, p);
            }
        }
#endif
        for (; x < w; x += 2) {
            int32_t r = film_rv(V[x / 2]), g = film_gv(V[x / 2]) + film_gu(U[x / 2]), b = film_bu(U[x / 2]);
            for (int k = 0; k < 4; k++) { int32_t o = (k >> 1) * w + x + (k & 1); out[o] = film_px(film_ty(Y[o]), r, g, b); }
        }
    }
}

uint32_t *gx_film_buffer(uint32_t dst, int w, int h, int *slot);
void gx_film_done(int slot);
extern uint32_t gc_vid_frames;
extern uint64_t gc_vid_us;
static struct { host_sema *go; const uint8_t *Y; int32_t w, h; uint32_t *out; int slot, busy, on; } s_film;
static void film_make_picture(void) {
    uint64_t t0 = host_time_us();
    uint32_t n = (uint32_t)(s_film.w * s_film.h);
    film_rows(s_film.Y, s_film.Y + n, s_film.Y + n + n / 4, s_film.w, s_film.h, s_film.out);
#ifdef __arm__
    __asm__ volatile("dsb");                             /* out of the write buffers, before the GPU reads it */
#endif
    gx_film_done(s_film.slot);
    gc_vid_us += host_time_us() - t0;
    __atomic_store_n(&s_film.busy, 0, __ATOMIC_RELEASE);
}
static void film_main(void *arg) { (void)arg; for (;;) { host_sema_wait(s_film.go); film_make_picture(); } }
static void film_wait(void) { while (__atomic_load_n(&s_film.busy, __ATOMIC_ACQUIRE)) host_sleep_us(100); }
static int film_convert(uint32_t ysrc, uint32_t dst, int32_t w, int32_t h) {
#ifdef R3V_HAVE_GL
    if (w <= 0 || h <= 0 || (w & 3) || (h & 3)) return 0;
    uint32_t n = (uint32_t)w * (uint32_t)h;
    if (!vid_ok(ysrc, n + n / 2) || !vid_ok(dst, n * 4) || !film_tables_ok()) return 0;
    film_wait();
    int slot; uint32_t *out = gx_film_buffer(dst, w, h, &slot);
    if (!out) return 0;
    if (!s_film.on) {
        const char *e = getenv("R3V_VIDTHREADS");
        s_film.on = -1;
        if ((!e || atoi(e)) && (s_film.go = host_sema_create(0)) && host_helper_create(film_main, NULL, 64 * 1024, 1)) s_film.on = 1;
        host_log("film: pictures go straight into textures%s", s_film.on > 0 ? ", from a thread of their own" : "");
    }
    s_film.Y = gk_mem + (ysrc & 0x3FFFFFFFu); s_film.w = w; s_film.h = h; s_film.out = out; s_film.slot = slot;
    __atomic_store_n(&s_film.busy, 1, __ATOMIC_RELEASE);
    if (s_film.on > 0) host_sema_post(s_film.go); else film_make_picture();
    return 1;
#else
    (void)ysrc; (void)dst; (void)w; (void)h;
    return 0;
#endif
}

/* The decoder's motion compensation (0x801EF300/39C/538/6E4, called once per
 * 4x4 block): copy, or average with the next pixel, the next row, or both,
 * rounding as the originals. r3 = destination, r4 = its stride, r5 = source,
 * r6 = its stride. They touch no other register the callers use. */
#define MC_PTR(ea) (gk_mem + ((ea) & 0x01FFFFFFu))
void hle_vid_mc_copy(CPU *restrict c) {
    uint8_t *d = MC_PTR(c->r[3]); const uint8_t *s = MC_PTR(c->r[5]);
    int32_t ds = (int32_t)c->r[4], ss = (int32_t)c->r[6];
    for (int y = 0; y < 4; y++, d += ds, s += ss) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3]; }
}
void hle_vid_mc_h(CPU *restrict c) {
    uint8_t *d = MC_PTR(c->r[3]); const uint8_t *s = MC_PTR(c->r[5]);
    int32_t ds = (int32_t)c->r[4], ss = (int32_t)c->r[6];
    for (int y = 0; y < 4; y++, d += ds, s += ss)
        for (int x = 0; x < 4; x++) d[x] = (uint8_t)((s[x] + s[x + 1] + 1) >> 1);
}
void hle_vid_mc_v(CPU *restrict c) {
    uint8_t *d = MC_PTR(c->r[3]); const uint8_t *s = MC_PTR(c->r[5]);
    int32_t ds = (int32_t)c->r[4], ss = (int32_t)c->r[6];
    for (int y = 0; y < 4; y++, d += ds, s += ss)
        for (int x = 0; x < 4; x++) d[x] = (uint8_t)((s[x] + s[x + ss] + 1) >> 1);
}
void hle_vid_mc_hv(CPU *restrict c) {
    uint8_t *d = MC_PTR(c->r[3]); const uint8_t *s = MC_PTR(c->r[5]);
    int32_t ds = (int32_t)c->r[4], ss = (int32_t)c->r[6];
    for (int y = 0; y < 4; y++, d += ds, s += ss)
        for (int x = 0; x < 4; x++) d[x] = (uint8_t)((s[x] + s[x + 1] + s[x + ss] + s[x + ss + 1] + 2) >> 2);
}

/* The loop that calls them (0x801EF214), once per block of the picture, for
 * the three planes: the motion vector (r5, r6) scaled per plane, half-pel bits
 * picking copy/horizontal/vertical/two-way average, block offsets from the
 * plane's list. Word-at-a-time averages (same rounding: (a+b+1)>>1 per byte,
 * (a+b+c+d+2)>>2). In: r3 = 3 plane descriptions (56 bytes each), r4 = 3
 * buffers (52 bytes each: +20 destination base, +24 reference base). */
static inline uint32_t ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline uint32_t avg2(uint32_t a, uint32_t b) { return (a | b) - (((a ^ b) & 0xFEFEFEFEu) >> 1); }
static inline uint32_t avg4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint32_t hi = ((a >> 2) & 0x3F3F3F3Fu) + ((b >> 2) & 0x3F3F3F3Fu) + ((c >> 2) & 0x3F3F3F3Fu) + ((d >> 2) & 0x3F3F3F3Fu);
    uint32_t lo = (a & 0x03030303u) + (b & 0x03030303u) + (c & 0x03030303u) + (d & 0x03030303u) + 0x02020202u;
    return hi + ((lo >> 2) & 0x03030303u);
}
static inline uint32_t VBE16(const uint8_t *p) { return (uint32_t)(p[0] << 8 | p[1]); }
static inline uint32_t VBE32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return GK_BSWAP32(v); }
static inline int32_t sraw32(int32_t v, uint32_t n) { n &= 0x3F; return n > 31 ? (v >> 31) : (v >> n); }
void hle_vid_mc_blocks(CPU *restrict c) {
    uint32_t pd = c->r[3], bf = c->r[4];
    int32_t mvx = (int32_t)c->r[5], mvy = (int32_t)c->r[6];
    for (int p = 0; p < 3; p++, pd += 56, bf += 52) {
        const uint8_t *P = MC_PTR(pd), *B = MC_PTR(bf);
        int32_t x = sraw32(mvx, P[48]), y = sraw32(mvy, P[49]);
        int32_t stride = (int32_t)VBE16(P + 40);
        int hx = x & 1, hy = y & 1;
        x >>= 1; y >>= 1;
        uint32_t srcbase = (uint32_t)(y * stride) + VBE32(B + 24) + (uint32_t)x;
        uint32_t dstbase = VBE32(B + 20);
        int n = P[52];
        for (int k = 0; k < n; k++) {
            uint32_t off = VBE32(P + 24 + 4 * k);
            uint8_t *d = MC_PTR(dstbase + off);
            const uint8_t *sp = MC_PTR(srcbase + off);
            if (!hy && !hx) for (int r = 0; r < 4; r++, d += stride, sp += stride) st32(d, ld32(sp));
            else if (!hy) for (int r = 0; r < 4; r++, d += stride, sp += stride) st32(d, avg2(ld32(sp), ld32(sp + 1)));
            else if (!hx) for (int r = 0; r < 4; r++, d += stride, sp += stride) st32(d, avg2(ld32(sp), ld32(sp + stride)));
            else for (int r = 0; r < 4; r++, d += stride, sp += stride)
                st32(d, avg4(ld32(sp), ld32(sp + 1), ld32(sp + stride), ld32(sp + stride + 1)));
        }
    }
}

/* ------------------------------------------------------- picture decoder
 * The films are HVQM4: 4x4 blocks in three planes. A picture is either coded on its own
 * (every block a flat or smoothed colour, raw pixels, or a sum of small patterns
 * taken from a "nest" of samples) or against earlier pictures (motion
 * compensated 8x8 macroblocks, with patterns added where needed).
 *
 * hle_vid_pb_pic replaces 0x801F13E4 (a predicted picture) and hle_vid_i_plane
 * 0x801EF098 (one plane of a picture coded on its own). The recompiled originals
 * read the bit streams a bit at a time through memory and take four fifths of
 * the time a film picture has on the Vita. Here the Huffman trees become lookup
 * tables, blocks are done with NEON, and the three planes of a predicted picture
 * are decoded at the same time: they only share the motion vectors, which are read
 * first. Everything the original leaves in guest memory (pixels, block table,
 * stream positions) is the same. R3V_VIDCHECK=1 runs both and compares.
 *
 * The player's state (big-endian, at the address in the first word of the sequence
 * object), as far as it is used here: per plane p, 56 bytes at p*56:
 *   +4 block table (2 bytes a block: value, type), +8/+10 blocks across/down,
 *   +12 table entries per row, +16 the macroblock's blocks as table offsets (u16),
 *   +24 and as pixel offsets (u32), +40 pixels per row, +44 the plane's size,
 *   +48/+49 subsampling shifts, +50/+51 blocks per macroblock across/down,
 *   +52 blocks per macroblock.
 * Bit streams, 20 bytes each: next word's address, -, current word, bit (-1: used
 * up), Huffman tree. A tree: root at +4, then for a node n its children at
 * +8 + 4n (bit 0) and +2056 + 4n (bit 1); nodes under 256 are symbols, their values
 * at +8 + 4n. */
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
enum { VS_DC = 24792, VS_SCALE = 24912, VS_TYPE_Y = 24972, VS_TYPE_C = 24992, VS_RUN_Y = 25012, VS_RUN_C = 25032, VS_RAW = 25052,
       VS_MV_X = 25100, VS_MV_Y = 25120, VS_COPY = 25140, VS_KIND = 25160,
       VS_NEST_W = 25180, VS_WIDE = 25184, VS_NEST = 25185, VS_HIGH = 27848, VS_LOW = 27852, VS_SHIFT = 27856, VS_DCSHIFT = 27857, VS_MVBITS_X = 27858, VS_MVBITS_Y = 27860,
       VS_SIZE = 27864 };
#define VT_CLAMP 0x803B7070u                /* the player's tables: clamp (from -128), */
#define VT_DIV   0x803B7270u                /* 1/range for patterns, */
#define VT_MCDIV 0x803B72B0u                /* 1/range for predicted blocks */
#define VT_KIND  0x801F9158u                /* which kind of macroblock follows which */

typedef struct { int32_t val; uint16_t node; uint8_t len; } vlut_e;     /* node: where to go on after 8 bits, 0: done */
typedef struct { uint32_t ea; const uint8_t *tree; vlut_e e[256]; } vlut;
typedef struct { const uint8_t *base; uint32_t pos, pos0; const vlut *lut; uint8_t *st; } vbits;

typedef struct {
    int32_t stride, tstride, n, xsh, ysh, tstepx, tstepy, stepx, stepy;
    const uint8_t *toff; const uint8_t *poff;       /* the lists at +16 and +24 */
    uint8_t *table;
    uint8_t *dst;
    const uint8_t *ref[2];
    vbits scale, dc;
    const uint8_t *raw; uint8_t *raw_st;
} vplane;
typedef struct { uint8_t kind, copy; int16_t x, y, nest; } vmb;         /* kind 0: on its own, 1-2: from picture kind-1; nest: its saved samples, or -1 */
typedef struct {
    uint8_t *S;
    vplane p[3];
    int32_t mbw, mbh, wide, shift, dcshift, high, low;
    const uint8_t *div, *mcdiv;
    vmb *mb;
} vpic;
static vlut s_vlut[16];
static const vlut s_vlut_none;               /* for a stream that isn't there: always 0 */
static int s_nvlut;
static vmb s_mb[128 * 128];
/* A picture can also refer to itself: the parts made so far, and what was there
 * before. A colour block's patterns then come from brightness that is half made, so
 * the brightness thread keeps a copy of those samples at the right moment. */
#define VN_MAX 400
#define VN_STRIDE 72
#define VN_BYTES (VN_STRIDE * 40)
static uint8_t *s_nest;
static int s_nnest, s_nest_ready;

static inline uint32_t vpeek(const vbits *b) {                          /* the next 25 bits or more, at the top */
    uint32_t v; memcpy(&v, b->base + (b->pos >> 3), 4);
    return GK_BSWAP32(v) << (b->pos & 7);
}
static inline int vbit(vbits *b) { int v = (int)(vpeek(b) >> 31); b->pos++; return v; }
static inline int32_t vsym(vbits *b) {
    const vlut_e *e = &b->lut->e[vpeek(b) >> 24];
    b->pos += e->len;
    if (GK_LIKELY(!e->node)) return e->val;
    uint32_t n = e->node;
    while (n >= 256) n = VBE32(b->lut->tree + 8 + ((uint32_t)vbit(b) << 11) + 4 * n);
    return (int32_t)VBE32(b->lut->tree + 8 + 4 * n);
}
static void vlut_fill(vlut *l, uint32_t n, uint32_t code, int len) {
    if (n < 256 || len == 8) {
        vlut_e e = { n < 256 ? (int32_t)VBE32(l->tree + 8 + 4 * n) : 0, (uint16_t)(n < 256 ? 0 : n), (uint8_t)len };
        for (uint32_t i = 0; i < (256u >> len); i++) l->e[(code << (8 - len)) + i] = e;
        return;
    }
    for (uint32_t b = 0; b < 2; b++) vlut_fill(l, VBE32(l->tree + 8 + (b << 11) + 4 * (n & 511)), code * 2 + b, len + 1);
}
static int vbits_open(vbits *b, uint8_t *S, uint32_t off) {
    uint8_t *st = S + off;
    uint32_t ptr = VBE32(st), tree = VBE32(st + 16);
    int32_t bit = (int32_t)VBE32(st + 12);
    b->st = st; b->lut = &s_vlut_none;
    if (!ptr) { b->base = gk_mem; b->pos = b->pos0 = 0; return 1; }     /* not in this picture */
    if (!vid_ok(ptr - 4, 8) || !vid_ok(tree, 4104) || bit > 31) return 0;
    if (bit >= 0) { b->base = MC_PTR(ptr - 4); b->pos = 31u - (uint32_t)bit; }
    else { b->base = MC_PTR(ptr); b->pos = 0; }
    b->pos0 = b->pos;
    for (int i = 0; i < s_nvlut; i++) if (s_vlut[i].ea == tree) { b->lut = &s_vlut[i]; return 1; }
    if (s_nvlut == (int)(sizeof s_vlut / sizeof s_vlut[0])) return 0;
    vlut *l = &s_vlut[s_nvlut++];
    l->ea = tree; l->tree = MC_PTR(tree);
    uint32_t root = VBE32(l->tree + 4);
    if (root > 511) return 0;
    vlut_fill(l, root, 0, 0);
    b->lut = l;
    return 1;
}
static inline void vput32(uint8_t *p, uint32_t v) { v = GK_BSWAP32(v); memcpy(p, &v, 4); }
static void vbits_close(vbits *b) {                                     /* leave the stream as the original would */
    if (b->pos == b->pos0) return;
    uint32_t words = b->pos >> 5, rem = b->pos & 31;
    uint32_t ea = 0x80000000u + (uint32_t)(b->base - gk_mem) + 4 * words;
    if (rem) { vput32(b->st, ea + 4); memcpy(b->st + 8, b->base + 4 * words, 4); vput32(b->st + 12, 31 - rem); }
    else { vput32(b->st, ea); memcpy(b->st + 8, b->base + 4 * words - 4, 4); vput32(b->st + 12, 0xFFFFFFFFu); }
}
static inline int32_t vrun(vbits *b) { int32_t n = 0, v; do { v = vsym(b); n += v; } while (v >= 255); return n; }
static inline int32_t vdc(const vpic *v, vbits *b) { int32_t n = 0, x; do { x = vsym(b); n += x; } while (x <= v->low || x >= v->high); return n; }

static inline uint8_t vclamp(int32_t x) { return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x); }

/* one pattern: 16 samples picked from the nest (positions, spacing and sign in 16
 * raw bits), scaled by its range; added to acc */
static inline void vpattern(vplane *P, int32_t acc[16], int32_t *scale, const uint8_t *nest, int32_t nw, int wide, const uint8_t *div, int down) {
    uint32_t d = VBE16(P->raw); P->raw += 2;
    int32_t dx, dy; const uint8_t *q;
    if (wide) { q = nest + (int32_t)((d >> 6) & 31) * nw + (d & 63); dx = 1 << ((d >> 11) & 1); dy = nw << ((d >> 12) & 1); }
    else { q = nest + (int32_t)(d & 63) * nw + ((d >> 6) & 31); dx = 1 << ((d >> 12) & 1); dy = nw << ((d >> 11) & 1); }
#ifdef __ARM_NEON
    uint8x8_t r[4];
    if (dx == 1) for (int y = 0; y < 4; y++, q += dy) { uint32_t w; memcpy(&w, q, 4); r[y] = vreinterpret_u8_u32(vdup_n_u32(w)); }
    else for (int y = 0; y < 4; y++, q += dy) { uint32_t w; memcpy(&w, q, 4); uint32_t w2 = (uint32_t)q[4] | (uint32_t)q[6] << 16; w = (w & 0xFF) | ((w >> 8) & 0xFF00); w |= (w2 & 0xFF) << 16 | (w2 >> 16) << 24; r[y] = vreinterpret_u8_u32(vdup_n_u32(w)); }
    uint8x8_t a = vreinterpret_u8_u32(vzip_u32(vreinterpret_u32_u8(r[0]), vreinterpret_u32_u8(r[1])).val[0]);
    uint8x8_t b = vreinterpret_u8_u32(vzip_u32(vreinterpret_u32_u8(r[2]), vreinterpret_u32_u8(r[3])).val[0]);
    if (down) { a = vshr_n_u8(a, 4); b = vshr_n_u8(b, 4); }
    uint8x8_t mx = vmax_u8(a, b), mn = vmin_u8(a, b);
    mx = vpmax_u8(mx, mn); mn = vpmin_u8(mn, mn);
    mx = vpmax_u8(mx, mx); mx = vpmax_u8(mx, mx); mn = vpmin_u8(mn, mn); mn = vpmin_u8(mn, mn);
    uint32_t range = (uint32_t)vget_lane_u8(mx, 0) - (uint32_t)vget_lane_u8(mn, 0);
    *scale += vsym(&P->scale);
    int32_t f = (*scale + (int32_t)((d >> 13) & 3)) * (int32_t)VBE32(div + 4 * range);
    if (d & 0x8000) f = -f;
    uint16x8_t wa = vmovl_u8(a), wb = vmovl_u8(b);
    vst1q_s32(acc, vmlaq_n_s32(vld1q_s32(acc), vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(wa))), f));
    vst1q_s32(acc + 4, vmlaq_n_s32(vld1q_s32(acc + 4), vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(wa))), f));
    vst1q_s32(acc + 8, vmlaq_n_s32(vld1q_s32(acc + 8), vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(wb))), f));
    vst1q_s32(acc + 12, vmlaq_n_s32(vld1q_s32(acc + 12), vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(wb))), f));
#else
    int32_t o[16], mn = 255, mx = 0;
    for (int y = 0; y < 4; y++, q += dy) for (int x = 0; x < 4; x++) {
        int32_t s = q[x * dx]; if (down) s >>= 4;
        o[4 * y + x] = s; if (s < mn) mn = s; if (s > mx) mx = s;
    }
    *scale += vsym(&P->scale);
    int32_t f = (*scale + (int32_t)((d >> 13) & 3)) * (int32_t)VBE32(div + 4 * (mx - mn));
    if (d & 0x8000) f = -f;
    for (int i = 0; i < 16; i++) acc[i] += f * o[i];
#endif
}
static inline int32_t vsum16(const int32_t a[16]) { int32_t t = 0; for (int i = 0; i < 16; i++) t += a[i]; return t; }
static inline void vraw(vplane *P, uint8_t *d, int32_t st) { for (int y = 0; y < 4; y++, d += st, P->raw += 4) memcpy(d, P->raw, 4); }

/* a block of a picture coded on its own that is a colour plus n patterns */
static void vblock_patterns(const vpic *v, vplane *P, uint8_t *d, int32_t st, int32_t value, unsigned n) {
    if (n == 6) { vraw(P, d, st); return; }
    int32_t acc[16] = { 0 }, scale = 0;
    int32_t nw = (int32_t)VBE16(v->S + VS_NEST_W);
    while (n--) vpattern(P, acc, &scale, v->S + VS_NEST, nw, v->wide, v->div, 0);
    int32_t base = (value << v->shift) - (vsum16(acc) >> 4);
    for (int y = 0; y < 4; y++, d += st) for (int x = 0; x < 4; x++) d[x] = vclamp((acc[4 * y + x] + base) >> v->shift);
}
static inline void vblock_flat(uint8_t *d, int32_t st, uint32_t value) { value *= 0x01010101u; for (int y = 0; y < 4; y++, d += st) st32(d, value); }
/* a colour blended towards its neighbours' */
static void vblock_smooth(uint8_t *d, int32_t st, int32_t c, int32_t u, int32_t dn, int32_t l, int32_t r) {
    if (((c ^ u) | (c ^ dn) | (c ^ l) | (c ^ r)) == 0) { vblock_flat(d, st, (uint32_t)c); return; }
    int32_t m = 8 * c + 4, v = u - dn, h = l - r, c2 = 2 * c;
    int32_t a = m + v + h, b = m + v - h, e = m - v + h, f = m - v - h;
    d[0] = vclamp((a + u + l - c2) >> 3); d[1] = vclamp((a + u - l) >> 3); d[2] = vclamp((b + u - r) >> 3); d[3] = vclamp((b + u + r - c2) >> 3); d += st;
    d[0] = vclamp((a - u + l) >> 3); d[1] = vclamp((m - (dn + r - c2)) >> 3); d[2] = vclamp((m - (l + dn - c2)) >> 3); d[3] = vclamp((b - u + r) >> 3); d += st;
    d[0] = vclamp((e - dn + l) >> 3); d[1] = vclamp((m - (u + r - c2)) >> 3); d[2] = vclamp((m - (u + l - c2)) >> 3); d[3] = vclamp((f - dn + r) >> 3); d += st;
    d[0] = vclamp((e + l + dn - c2) >> 3); d[1] = vclamp((e + dn - l) >> 3); d[2] = vclamp((f + dn - r) >> 3); d[3] = vclamp((f + dn + r - c2) >> 3);
}

/* a 4x4 block of an earlier picture, between pixels when hx or hy */
static inline void vpredict(uint8_t *d, int32_t ds, const uint8_t *s, int32_t ss, int hx, int hy) {
    if (!hy && !hx) for (int r = 0; r < 4; r++, d += ds, s += ss) st32(d, ld32(s));
    else if (!hy) for (int r = 0; r < 4; r++, d += ds, s += ss) st32(d, avg2(ld32(s), ld32(s + 1)));
    else if (!hx) for (int r = 0; r < 4; r++, d += ds, s += ss) st32(d, avg2(ld32(s), ld32(s + ss)));
    else for (int r = 0; r < 4; r++, d += ds, s += ss) st32(d, avg4(ld32(s), ld32(s + 1), ld32(s + ss), ld32(s + ss + 1)));
}
#ifdef __ARM_NEON
/* the same for four blocks in a square: 8x8 */
static inline void vpredict8(uint8_t *d, const uint8_t *s, int32_t st, int hx, int hy) {
    if (!hy && !hx) for (int r = 0; r < 8; r++, d += st, s += st) vst1_u8(d, vld1_u8(s));
    else if (!hy) for (int r = 0; r < 8; r++, d += st, s += st) vst1_u8(d, vrhadd_u8(vld1_u8(s), vld1_u8(s + 1)));
    else if (!hx) { uint8x8_t a = vld1_u8(s); for (int r = 0; r < 8; r++, d += st) { s += st; uint8x8_t b = vld1_u8(s); vst1_u8(d, vrhadd_u8(a, b)); a = b; } }
    else { uint16x8_t a = vaddl_u8(vld1_u8(s), vld1_u8(s + 1));
           for (int r = 0; r < 8; r++, d += st) { s += st; uint16x8_t b = vaddl_u8(vld1_u8(s), vld1_u8(s + 1)); vst1_u8(d, vrshrn_n_u16(vaddq_u16(a, b), 2)); a = b; } }
}
#endif

/* a predicted block with n patterns, a brightness change and a contrast change added */
static void vblock_add(const vpic *v, vplane *P, uint8_t *d, const uint8_t *s, int hx, int hy, unsigned n, const uint8_t *nest, int32_t nw) {
    int32_t acc[16] = { 0 }, scale = 0;
    while (n--) vpattern(P, acc, &scale, nest, nw, v->wide, v->div, 1);
    int32_t mean = vsum16(acc) >> 4;
    uint8_t p[16];
    vpredict(p, 4, s, P->stride, hx, hy);
    int32_t t = 0, mn = 255, mx = 0;
    for (int i = 0; i < 16; i++) { int32_t x = p[i]; t += x; if (x < mn) mn = x; if (x > mx) mx = x; }
    int32_t pm = (t + 8) >> 4;
    int32_t add = ((vdc(v, &P->dc) >> v->dcshift) << v->shift) - mean;
    int32_t g = (vdc(v, &P->dc) >> v->dcshift) * (int32_t)VBE32(v->mcdiv + 4 * (mx - mn));
    add -= g * pm;
#ifdef __ARM_NEON
    uint8x16_t pp = vld1q_u8(p);
    uint16x8_t pa = vmovl_u8(vget_low_u8(pp)), pb = vmovl_u8(vget_high_u8(pp));
    int32x4_t ad = vdupq_n_s32(add), sh = vdupq_n_s32(-v->shift);
    #define ROW(i, half) vqmovn_s32(vshlq_s32(vaddq_s32(vmlaq_n_s32(vld1q_s32(acc + (i)), vreinterpretq_s32_u32(vmovl_u16(half)), g), ad), sh))
    int16x8_t a = vcombine_s16(ROW(0, vget_low_u16(pa)), ROW(4, vget_high_u16(pa)));
    int16x8_t b = vcombine_s16(ROW(8, vget_low_u16(pb)), ROW(12, vget_high_u16(pb)));
    #undef ROW
    uint32x2_t oa = vreinterpret_u32_u8(vqmovun_s16(vqaddq_s16(a, vreinterpretq_s16_u16(pa))));
    uint32x2_t ob = vreinterpret_u32_u8(vqmovun_s16(vqaddq_s16(b, vreinterpretq_s16_u16(pb))));
    st32(d, vget_lane_u32(oa, 0)); d += P->stride; st32(d, vget_lane_u32(oa, 1)); d += P->stride;
    st32(d, vget_lane_u32(ob, 0)); d += P->stride; st32(d, vget_lane_u32(ob, 1));
#else
    for (int y = 0; y < 4; y++, d += P->stride) for (int x = 0; x < 4; x++) { int i = 4 * y + x; d[x] = vclamp(p[i] + ((acc[i] + g * p[i] + add) >> v->shift)); }
#endif
}

static int vplane_open(vpic *v, int k) {
    vplane *P = &v->p[k]; const uint8_t *D = v->S + 56 * k;
    P->table = MC_PTR(VBE32(D + 4)); P->tstride = (int32_t)VBE16(D + 12);
    P->toff = D + 16; P->poff = D + 24; P->stride = (int32_t)VBE16(D + 40);
    P->xsh = D[48]; P->ysh = D[49]; P->tstepx = D[50]; P->tstepy = D[51] * P->tstride; P->n = D[52];
    if (P->xsh > 3 || P->ysh > 3 || P->n > 4) return 0;
    P->stepx = 8 >> P->xsh; P->stepy = (8 >> P->ysh) * P->stride;
    P->raw_st = v->S + VS_RAW + 16 * k; P->raw = MC_PTR(VBE32(P->raw_st));
    return vbits_open(&P->scale, v->S, VS_SCALE + 20 * (uint32_t)k) && vbits_open(&P->dc, v->S, VS_DC + 20 * (uint32_t)k);
}
static void vplane_close(vplane *P) {
    vbits_close(&P->scale); vbits_close(&P->dc);
    if (VBE32(P->raw_st)) vput32(P->raw_st, 0x80000000u + (uint32_t)(P->raw - gk_mem));
}
static int vpic_open(vpic *v, uint32_t state) {
    if (!vid_ok(state, VS_SIZE)) return 0;
    uint8_t *S = v->S = MC_PTR(state);
    v->wide = S[VS_WIDE] != 0; v->shift = S[VS_SHIFT]; v->dcshift = S[VS_DCSHIFT];
    v->high = (int32_t)VBE32(S + VS_HIGH); v->low = (int32_t)VBE32(S + VS_LOW);
    v->div = MC_PTR(VT_DIV); v->mcdiv = MC_PTR(VT_MCDIV);
    /* the clamp table is what the pixels go through: make sure it is one */
    const uint8_t *cl = MC_PTR(VT_CLAMP);
    if (v->shift > 24 || v->dcshift > 24 || cl[0] || cl[128] || cl[129] != 1 || cl[383] != 255 || cl[400] != 255) return 0;
    s_nvlut = 0;
    return 1;
}

/* one plane of a predicted picture, once the macroblocks are known */
static const uint8_t *vnest_at(const vpic *v, const vmb *mb) {          /* where a macroblock's patterns come from */
    const vplane *L = &v->p[0];
    return L->ref[mb->kind - 1] + ((mb->y >> 1) - (v->wide ? 16 : 32)) * L->stride + (mb->x >> 1) - (v->wide ? 32 : 16);
}
/* the reach of a pattern: 32 by 64 places, then up to 4 samples 2 apart */
static void vnest_save(const vpic *v, const vmb *mb) {
    const uint8_t *q = vnest_at(v, mb); uint8_t *o = s_nest + mb->nest * VN_BYTES;
    if (v->wide) for (int y = 0; y < 38; y++) memcpy(o + y * VN_STRIDE, q + y * v->p[0].stride, 70);
    else for (int y = 0; y < 70; y++) memcpy(o + y * (VN_STRIDE / 2 + 4), q + y * v->p[0].stride, 38);
    __atomic_store_n(&s_nest_ready, mb->nest + 1, __ATOMIC_RELEASE);
}
static void vplane_decode(const vpic *v, int k, CPU *restrict c) {
    vplane *P = (vplane *)&v->p[k];
    const vplane *L = &v->p[0];
    const vmb *mb = v->mb;
    const int32_t st = P->stride, n = P->n, ts = 2 * P->tstride;
    uint32_t toff[4], poff[4];
    for (int i = 0; i < n; i++) { toff[i] = 2 * VBE16(P->toff + 2 * i); poff[i] = VBE32(P->poff + 4 * i); }
#ifdef __ARM_NEON
    const int square = n == 4 && poff[0] == 0 && poff[1] == 4 && poff[2] == 4 * (uint32_t)st && poff[3] == 4 * (uint32_t)st + 4;
#endif
    for (int32_t y = 0; y < v->mbh; y++) {
        uint8_t *d = P->dst + y * P->stepy;
        const uint8_t *t = P->table + 2 * y * P->tstepy;
        for (int32_t x = 0; x < v->mbw; x++, mb++, d += P->stepx, t += 2 * P->tstepx) {
            if (mb->kind == 0) {
                for (int i = 0; i < n; i++) {
                    const uint8_t *e = t + toff[i]; uint8_t *o = d + poff[i];
                    unsigned ty = e[1] & 15; int32_t val = e[0];
                    #define NEAR(q) (((q)[1] & 0x77) ? val : (q)[0])
                    if (ty == 0) vblock_smooth(o, st, val, NEAR(e - ts), NEAR(e + ts), NEAR(e - 2), NEAR(e + 2));
                    else if (ty == 8) vblock_flat(o, st, (uint32_t)val);
                    else vblock_patterns(v, P, o, st, val, ty);
                }
                continue;
            }
            int32_t mx = mb->x >> P->xsh, my = mb->y >> P->ysh;
            int hx = mx & 1, hy = my & 1;
            const uint8_t *from = P->ref[mb->kind - 1], *s = from + (my >> 1) * st + (mx >> 1);
            __builtin_prefetch(s + 32); __builtin_prefetch(s + 32 + 4 * st);
            if (mb->copy) {
#ifdef __ARM_NEON
                if (square && from != P->dst) { vpredict8(d, s, st, hx, hy); continue; }
#endif
                for (int i = 0; i < n; i++) vpredict(d + poff[i], st, s + poff[i], st, hx, hy);
                continue;
            }
            /* patterns come from the earlier picture's brightness around this place */
            const uint8_t *nest = vnest_at(v, mb); int32_t nw = L->stride;
            if (k && mb->nest >= 0) {
                while (__atomic_load_n(&s_nest_ready, __ATOMIC_ACQUIRE) <= mb->nest) host_sleep_us(50);
                nest = s_nest + mb->nest * VN_BYTES; nw = v->wide ? VN_STRIDE : VN_STRIDE / 2 + 4;
            }
            for (int i = 0; i < n; i++) {
                unsigned ty = t[toff[i] + 1] & 15;
                if (ty == 0) vpredict(d + poff[i], st, s + poff[i], st, hx, hy);
                else if (ty == 6) vraw(P, d + poff[i], st);
                else vblock_add(v, P, d + poff[i], s + poff[i], hx, hy, ty - 1, nest, nw);
            }
            if (!k && mb->nest >= 0) vnest_save(v, mb);
        }
        if (c && gk_irq_flag) gk_irq(c);                                /* the game thread's part: interrupts as in the original */
    }
}

/* a macroblock's block types: run-length coded, or all the same when it is a copy */
static inline void vtypes(vplane *p, uint8_t *t0, uint8_t *t1, uint8_t *t2, unsigned base, int copy, int32_t run[2], vbits s[4]) {
    if (copy) {
        for (int i = 0; i < p[0].n; i++) t0[2 * VBE16(p[0].toff + 2 * i) + 1] = (uint8_t)base;
        for (int i = 0; i < p[1].n; i++) t1[2 * VBE16(p[1].toff + 2 * i) + 1] = (uint8_t)base;
        for (int i = 0; i < p[2].n; i++) t2[2 * VBE16(p[2].toff + 2 * i) + 1] = (uint8_t)base;
        return;
    }
    for (int i = 0; i < p[0].n; i++) {
        uint8_t *e = t0 + 2 * VBE16(p[0].toff + 2 * i) + 1;
        if (run[0]) { run[0]--; *e = (uint8_t)base; continue; }
        int32_t x = (int16_t)vsym(&s[0]);
        *e = (uint8_t)(base | (unsigned)x);
        if (!x) run[0] = vsym(&s[1]);
    }
    for (int i = 0; i < p[1].n; i++) {
        uint32_t o = 2 * VBE16(p[1].toff + 2 * i) + 1;
        if (run[1]) { run[1]--; t1[o] = t2[o] = (uint8_t)base; continue; }
        int32_t x = (int16_t)vsym(&s[2]);
        t1[o] = (uint8_t)(base | ((unsigned)x & 15)); t2[o] = (uint8_t)(base | (((unsigned)x >> 4) & 15));
        if (!x) run[1] = vsym(&s[3]);
    }
}

typedef struct { const vpic *v; int plane; } vplane_job;
static void vplane_run(void *arg) { const vplane_job *j = (const vplane_job *)arg; vplane_decode(j->v, j->plane, NULL); }

static int decode_pb_body(CPU *restrict c, uint32_t seq, uint32_t out, uint32_t ref0, uint32_t ref1) {
    static vpic v;                                                      /* one picture at a time: an interrupt can switch guest threads */
    if (!vid_ok(seq, 8)) return 0;
    const uint8_t *Q = MC_PTR(seq);
    if (!vpic_open(&v, VBE32(Q))) return 0;
    v.mbw = ((int32_t)VBE16(Q + 4) + 7) / 8; v.mbh = ((int32_t)VBE16(Q + 6) + 7) / 8;
    if (v.mbw <= 0 || v.mbh <= 0 || (size_t)v.mbw * (size_t)v.mbh > sizeof s_mb / sizeof s_mb[0]) return 0;
    vbits ty[4], mvx, mvy, copy, kind;
    static const uint16_t tys[4] = { VS_TYPE_Y, VS_RUN_Y, VS_TYPE_C, VS_RUN_C };
    for (int i = 0; i < 4; i++) if (!vbits_open(&ty[i], v.S, tys[i])) return 0;
    if (!vbits_open(&mvx, v.S, VS_MV_X) || !vbits_open(&mvy, v.S, VS_MV_Y) || !vbits_open(&copy, v.S, VS_COPY) || !vbits_open(&kind, v.S, VS_KIND)) return 0;
    if (!VBE32(copy.st) || !VBE32(kind.st)) return 0;
    uint32_t off = 0;
    for (int k = 0; k < 3; k++) {
        if (!vplane_open(&v, k)) return 0;
        uint32_t size = (uint32_t)v.p[k].stepy * (uint32_t)v.mbh;
        if (!vid_ok(out + off, size) || !vid_ok(ref0 + off, size) || !vid_ok(ref1 + off, size)) return 0;
        v.p[k].dst = MC_PTR(out + off); v.p[k].ref[0] = MC_PTR(ref0 + off); v.p[k].ref[1] = MC_PTR(ref1 + off);
        off += VBE32(v.S + 56 * k + 44);
    }
    v.mb = s_mb;

    /* what each macroblock is, and its blocks' colours and types */
    const uint8_t *next = MC_PTR(VT_KIND);
    int32_t is_copy = vbit(&copy), ncopy = vrun(&copy);
    uint32_t kd = (uint32_t)vbit(&kind) << 1; kd |= (uint32_t)vbit(&kind);
    int32_t nkind = vrun(&kind), run[2] = { 0, 0 }, val[3] = { 127, 127, 127 };
    vmb *mb = s_mb;
    int bad = 0;
    for (int32_t y = 0; y < v.mbh; y++) {
        uint8_t *t[3]; for (int k = 0; k < 3; k++) t[k] = v.p[k].table + 2 * y * v.p[k].tstepy;
        for (int32_t x = 0; x < v.mbw; x++, mb++) {
            if (nkind == 0) { kd = VBE32(next + 12 * vbit(&kind) + 4 * kd); nkind = vrun(&kind); }
            nkind--;
            if (kd > 2) { bad = 1; kd = 0; }
            mb->kind = (uint8_t)kd; mb->copy = 0;
            if (kd == 0) {
                for (int k = 0; k < 3; k++) for (int i = 0; i < v.p[k].n; i++) {
                    val[k] += vdc(&v, &v.p[k].dc);
                    t[k][2 * VBE16(v.p[k].toff + 2 * i)] = (uint8_t)val[k];
                }
            } else {
                val[0] = val[1] = val[2] = 127;
                if (ncopy == 0) { is_copy ^= 1; ncopy = vrun(&copy); }
                ncopy--;
                mb->copy = (uint8_t)is_copy;
            }
            vtypes(v.p, t[0], t[1], t[2], (unsigned)(kd << 5 | (uint32_t)mb->copy << 4), mb->copy, run, ty);
            for (int k = 0; k < 3; k++) t[k] += 2 * v.p[k].tstepx;
        }
        if (c && gk_irq_flag) gk_irq(c);
    }
    if (bad) { static int said; if (!said++) host_log("film: a picture with an unknown kind of block"); }

    /* the motion vectors: differences from the one before, per reference picture used */
    mb = s_mb;
    int32_t mx = 0, my = 0, last = -1;
    for (int32_t y = 0; y < v.mbh; y++) for (int32_t x = 0; x < v.mbw; x++, mb++) {
        if (!mb->kind) continue;
        int32_t r = mb->kind - 1;
        if (r != last) { last = r; mx = my = 0; }
        for (int a = 0; a < 2; a++) {
            vbits *b = a ? &mvy : &mvx; int32_t *m = a ? &my : &mx;
            int nb = v.S[(a ? VS_MVBITS_Y : VS_MVBITS_X) + r];
            int32_t lim = 1 << (nb + 5), dv = (int32_t)((uint32_t)vsym(b) << nb);
            for (int i = nb - 1; i >= 0; i--) dv += vbit(b) << i;
            *m += dv;
            if (*m >= lim) *m -= 2 * lim; else if (*m < -lim) *m += 2 * lim;
        }
        mb->x = (int16_t)(16 * x + mx); mb->y = (int16_t)(16 * y + my);
    }

    /* colour blocks with patterns from this picture itself */
    s_nnest = 0; s_nest_ready = 0;
    mb = s_mb;
    for (int32_t y = 0; y < v.mbh; y++) for (int32_t x = 0; x < v.mbw; x++, mb++) {
        mb->nest = -1;
        if (!mb->kind || mb->copy || v.p[0].ref[mb->kind - 1] != v.p[0].dst) continue;
        for (int k = 1; k < 3 && mb->nest < 0; k++) {
            const uint8_t *t = v.p[k].table + 2 * (y * v.p[k].tstepy + x * v.p[k].tstepx);
            for (int i = 0; i < v.p[k].n; i++) {
                unsigned ty1 = t[2 * VBE16(v.p[k].toff + 2 * i) + 1] & 15;
                if (ty1 > 1 && ty1 != 6) { mb->nest = (int16_t)s_nnest++; break; }
            }
        }
        if (s_nnest > VN_MAX) return 0;                                 /* (nothing but the block table is written yet) */
    }
    if (s_nnest && !s_nest && !(s_nest = (uint8_t *)malloc(VN_MAX * VN_BYTES))) return 0;

    /* the pixels: brightness here, the two colour planes on the helper threads */
    if (s_helpers < 0) helpers_init();
    static vplane_job job[2];
    int away = 0;
    for (int k = 1; k < 3; k++) {
        if (k - 1 < s_helpers) { job[k - 1] = (vplane_job){ &v, k }; s_help[k - 1].fn = vplane_run; s_help[k - 1].arg = &job[k - 1]; host_sema_post(s_help[k - 1].go); away++; }
    }
    vplane_decode(&v, 0, c);
    for (int k = 1 + away; k < 3; k++) vplane_decode(&v, k, c);
    for (int i = 0; i < away; i++) host_sema_wait(s_help[i].done);

    for (int k = 0; k < 3; k++) vplane_close(&v.p[k]);
    for (int i = 0; i < 4; i++) vbits_close(&ty[i]);
    vbits_close(&mvx); vbits_close(&mvy); vbits_close(&copy); vbits_close(&kind);
    return 1;
}

/* The whole picture on a thread of its own (on the fourth core when a plugin opens it).
 * The player's decoder thread waits for it, but serves interrupts meanwhile, so the
 * player's other threads (display, sound, disc) have the game's core to themselves: with
 * the decoder on it they ran late, the film fell behind and the sound broke up. */
static int decode_i(uint32_t state, uint32_t k, uint32_t out);
static struct { host_sema *go; uint32_t a[4]; int kind, ok, done, on; } s_pic;
static void pic_main(void *arg) {
    (void)arg;
    for (;;) {
        host_sema_wait(s_pic.go);
        const uint32_t *a = s_pic.a;
        s_pic.ok = s_pic.kind ? decode_i(a[0], a[1], a[2]) : decode_pb_body(NULL, a[0], a[1], a[2], a[3]);
        __atomic_store_n(&s_pic.done, 1, __ATOMIC_RELEASE);
    }
}
static int pic_run(CPU *restrict c, int kind, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    if (!s_pic.on) {
        const char *e = getenv("R3V_VIDTHREADS");
        if (s_helpers < 0) helpers_init();
        s_pic.on = -1;
        if ((!e || atoi(e)) && s_helpers == VID_HELPERS && (s_pic.go = host_sema_create(0)) &&
            host_helper_create(pic_main, NULL, 128 * 1024, host_core3_open() ? 3 : 1)) s_pic.on = 1;
        host_log("film: pictures decoded on %s", s_pic.on < 0 ? "the game's core" : host_core3_open() ? "the fourth core" : "core 1");
    }
    if (s_pic.on < 0 || !c) return kind ? decode_i(a0, a1, a2) : decode_pb_body(c, a0, a1, a2, a3);
    s_pic.kind = kind; s_pic.a[0] = a0; s_pic.a[1] = a1; s_pic.a[2] = a2; s_pic.a[3] = a3;
    __atomic_store_n(&s_pic.done, 0, __ATOMIC_RELEASE);
    host_sema_post(s_pic.go);
    while (!__atomic_load_n(&s_pic.done, __ATOMIC_ACQUIRE)) {
        if (gk_irq_flag) gk_irq(c);
        else host_sleep_us(50);
    }
    return s_pic.ok;
}

/* c: NULL to leave interrupts pending */
static int decode_pb(CPU *restrict c, uint32_t seq, uint32_t out, uint32_t ref0, uint32_t ref1) {
    if (s_help_busy) return 0;
    s_help_busy = 1;
    int ok = pic_run(c, 0, seq, out, ref0, ref1);
    s_help_busy = 0;
    return ok;
}

static int decode_i(uint32_t state, uint32_t k, uint32_t out) {
    static vpic v;
    if (k > 2 || !vpic_open(&v, state) || !vplane_open(&v, (int)k)) return 0;
    vplane *P = &v.p[k];
    const uint8_t *D = v.S + 56 * k;
    int32_t bw = (int32_t)VBE16(D + 8), bh = (int32_t)VBE16(D + 10), st = P->stride;
    if (bw <= 0 || bh <= 0 || !vid_ok(out, (uint32_t)(4 * bh * st))) return 0;
    for (int32_t y = 0; y < bh; y++) {
        const uint8_t *e = P->table + 2 * y * (bw + 2);
        /* the first and last rows have no row above or below: themselves instead */
        int32_t up = y ? -2 * (bw + 2) : 0, dn = y && y == bh - 1 ? 0 : 2 * P->tstride;
        uint8_t *d = MC_PTR(out) + 4 * y * st;
        int32_t left = e[0];
        for (int32_t x = 0; x < bw; x++, e += 2, d += 4) {
            const uint8_t *nx = x + 1 < bw ? e + 2 : e;
            int32_t val = e[0];
            if (e[1] == 0) { vblock_smooth(d, st, val, NEAR(e + up), NEAR(e + dn), left, NEAR(nx)); left = val; }
            else if (e[1] == 8) { vblock_flat(d, st, (uint32_t)val); left = val; }
            else { vblock_patterns(&v, P, d, st, val, e[1]); left = nx[0]; }
        }
    }
    vplane_close(P);
    return 1;
}

uint64_t gc_viddec_us;                      /* stats: time decoding film pictures */
static int vid_check(void) { static int on = -1; if (on < 0) on = getenv("R3V_VIDCHECK") ? atoi(getenv("R3V_VIDCHECK")) : 0; return on; }

#define VID_CHECK_SIZE (640u * 480 * 3 / 2)
/* R3V_VIDCHECK=1: the original on the same input afterwards; the pixels, the block
 * table and the stream positions must match */
static void vid_compare(CPU *restrict c, gk_func orig, const CPU *before, const char *what, uint32_t state, int k0, int k1, uint32_t out, int frame, const uint8_t *was, const uint8_t *old, uint64_t us) {
    uint8_t *S = MC_PTR(state);
    size_t n = 0, bad = 0, badt = 0, bads = 0, len[3], tl[3]; const uint8_t *px[3], *tb[3]; uint8_t *save[3], *savet[3];
    for (int k = k0; k <= k1; k++) {
        const uint8_t *D = S + 56 * k;
        len[k] = 4 * (size_t)VBE16(D + 10) * VBE16(D + 40); px[k] = MC_PTR(out); if (frame) out += VBE32(D + 44);
        tl[k] = 2 * (size_t)VBE16(D + 10) * VBE16(D + 12); tb[k] = MC_PTR(VBE32(D + 4));
        save[k] = (uint8_t *)malloc(len[k]); memcpy(save[k], px[k], len[k]);
        savet[k] = (uint8_t *)malloc(tl[k]); memcpy(savet[k], tb[k], tl[k]);
    }
    if (old) memcpy(MC_PTR(before->r[4]), old, VID_CHECK_SIZE);
    uint8_t *mine = (uint8_t *)malloc(VS_SIZE); memcpy(mine, S, VS_SIZE); memcpy(S, was, VS_SIZE);
    *c = *before;
    uint64_t t0 = host_time_us();
    orig(c);
    static uint64_t un, uo; static unsigned pics, wrong; un += us; uo += host_time_us() - t0; pics++;
    for (int k = k0; k <= k1; k++) {
        for (size_t i = 0; i < len[k]; i++) { n++; bad += save[k][i] != px[k][i]; }
        for (size_t i = 0; i < tl[k]; i++) badt += savet[k][i] != tb[k][i];
        free(save[k]); free(savet[k]);
    }
    for (int i = VS_DC; i < VS_KIND + 20; i++) bads += mine[i] != S[i];
    if (bad || badt || bads) { wrong++; if (wrong <= 10) host_log("vidcheck: %s: %lu of %lu pixels, %lu table bytes, %lu state bytes differ", what, (unsigned long)bad, (unsigned long)n, (unsigned long)badt, (unsigned long)bads); }
    free(mine);
    if (pics % 100 == 0) host_log("vidcheck: %u pictures decoded twice, %u different; native %.2f ms, recompiled %.2f ms each", pics, wrong, un / 1000.0 / pics, uo / 1000.0 / pics);
}

/* 0x801F13E4: r3 = sequence object, r4 = picture to make, r5 and r6 = the pictures it can refer to */
void hle_vid_pb_pic(CPU *restrict c, gk_func orig) {
    CPU before = *c;
    uint8_t *was = NULL, *old = NULL; uint32_t state = 0;
    if (vid_check() && vid_ok(c->r[3], 4) && vid_ok(state = MR32(c->r[3]), VS_SIZE) && vid_ok(c->r[4], VID_CHECK_SIZE)) {
        was = (uint8_t *)malloc(VS_SIZE); memcpy(was, MC_PTR(state), VS_SIZE);
        old = (uint8_t *)malloc(VID_CHECK_SIZE); memcpy(old, MC_PTR(c->r[4]), VID_CHECK_SIZE);      /* a picture can refer to itself */
    }
    film_wait();
    uint64_t t0 = host_time_us();
    int ok = decode_pb(was ? NULL : c, before.r[3], before.r[4], before.r[5], before.r[6]);
    uint64_t us = host_time_us() - t0;
    gc_viddec_us += us;
    if (!ok) { static int said; if (!said++) host_log("film: the native decoder can't read this picture: the original does"); free(was); free(old); orig(c); return; }
    if (was) { vid_compare(c, orig, &before, "predicted picture", state, 0, 2, before.r[4], 1, was, old, us); free(was); free(old); }
}

/* 0x801EF098: r3 = state, r4 = plane, r5 = its pixels */
void hle_vid_i_plane(CPU *restrict c, gk_func orig) {
    CPU before = *c;
    uint8_t *was = NULL; uint32_t state = c->r[3];
    if (vid_check() && vid_ok(state, VS_SIZE)) { was = (uint8_t *)malloc(VS_SIZE); memcpy(was, MC_PTR(state), VS_SIZE); }
    film_wait();
    uint64_t t0 = host_time_us();
    int ok;
    if (s_help_busy) ok = decode_i(before.r[3], before.r[4], before.r[5]);
    else { s_help_busy = 1; ok = pic_run(was ? NULL : c, 1, before.r[3], before.r[4], before.r[5], 0); s_help_busy = 0; }
    uint64_t us = host_time_us() - t0;
    gc_viddec_us += us;
    if (!ok) { free(was); orig(c); return; }
    if (was) { vid_compare(c, orig, &before, "plane", state, (int)before.r[4], (int)before.r[4], before.r[5], 0, was, NULL, us); free(was); }
    if (gk_irq_flag) gk_irq(c);
}

uint32_t gc_vid_frames;                     /* stats: film frames converted */
uint64_t gc_vid_us;                         /* stats: time converting them */

void hle_vid_yuv2rgba(CPU *restrict c, gk_func orig) {
    uint32_t ysrc = c->r[3], dst = c->r[4];
    int32_t w = (int32_t)c->r[5], h = (int32_t)c->r[6];
    static int check = -1;
    if (check < 0) check = getenv("R3V_VIDCHECK") ? atoi(getenv("R3V_VIDCHECK")) : 0;
    if (check) {
        uint32_t n = (uint32_t)w * (uint32_t)h * 4;
        if (w > 0 && h > 0 && vid_ok(dst, n)) {
            uint8_t *mine = (uint8_t *)malloc(n);
            uint8_t *save = (uint8_t *)malloc(n);
            uint8_t *d = gk_mem + (dst & 0x3FFFFFFFu);
            memcpy(save, d, n);
            uint64_t t0 = host_time_us();
            int ok = convert(c, ysrc, dst, w, h);
            uint64_t t1 = host_time_us();
            memcpy(mine, d, n);
            memcpy(d, save, n);
            CPU keep = *c;
            uint64_t t2 = host_time_us();
            orig(c);
            uint64_t t3 = host_time_us();
            static uint64_t tn, to; static int nt; tn += t1 - t0; to += t3 - t2;
            if (++nt % 30 == 0) host_log("vidcheck: native %.2f ms, recompiled %.2f ms per frame", tn / 1000.0 / nt, to / 1000.0 / nt);
            static int nlog;
            if (nlog < 20) {
                nlog++;
                size_t bad = 0, first = (size_t)-1;
                for (size_t i = 0; i < n; i++) if (mine[i] != d[i]) { bad++; if (first == (size_t)-1) first = i; }
                host_log("vidcheck: %dx%d frame: %s, %lu bytes differ (first at %ld)", (int)w, (int)h, ok ? "converted" : "NOT converted", (unsigned long)bad, first == (size_t)-1 ? -1L : (long)first);
            }
            (void)keep;
            free(mine); free(save);
            gc_vid_frames++;
            return;
        }
    }
    if (check || !film_convert(ysrc, dst, w, h)) {
        uint64_t t0 = host_time_us();
        if (!convert(c, ysrc, dst, w, h)) { orig(c); return; }
        gc_vid_us += host_time_us() - t0;
    }
    gc_vid_frames++;
    {   static int hs = -1; if (hs < 0) hs = getenv("R3V_VIDHASH") != NULL;     /* decoder checks: a hash per film frame */
        if (hs) { uint32_t hh = 2166136261u; const uint8_t *p = gk_mem + (ysrc & 0x3FFFFFFFu);
                  for (uint32_t i = 0; i < (uint32_t)(w * h) * 3 / 2; i++) hh = (hh ^ p[i]) * 16777619u;
                  host_log("film frame %u hash %08x", (unsigned)gc_vid_frames, (unsigned)hh); } }
    /* the original ends with a sync (sc); keep it */
    static gk_func sync_fn;
    if (!sync_fn) sync_fn = gk_lookup(0x800A8C38u);
    if (sync_fn) sync_fn(c);
}
