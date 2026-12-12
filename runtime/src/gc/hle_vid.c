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
typedef struct { host_sema *go, *done; const vid_job *job; int32_t row0, row1; } vid_helper;
static vid_helper s_help[VID_HELPERS];
static int s_helpers = -1;                  /* helper threads running (0: none) */

static void helper_main(void *arg) {
    vid_helper *hp = (vid_helper *)arg;
    for (;;) {
        host_sema_wait(hp->go);
        convert_rows(hp->job, hp->row0, hp->row1);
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
        if (!s_help[i].go || !s_help[i].done || !host_helper_create(helper_main, &s_help[i], 64 * 1024, 1 + i)) break;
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
    int parts = 1 + s_helpers;
    int32_t tiles = h / 4, per = (tiles + parts - 1) / parts;
    for (int i = 0; i < s_helpers; i++) {
        int32_t r0 = (i + 1) * per * 4, r1 = (i + 2) * per * 4;
        if (r1 > h) r1 = h;
        s_help[i].job = &j; s_help[i].row0 = r0 < h ? r0 : h; s_help[i].row1 = r1;
        host_sema_post(s_help[i].go);
    }
    int32_t mine_end = per * 4 < h ? per * 4 : h;
    for (int32_t r = 0; r < mine_end; r += 16) {          /* the game thread's part; interrupts as the original */
        convert_rows(&j, r, r + 16 < mine_end ? r + 16 : mine_end);
        if (gk_irq_flag && !s_helpers) gk_irq(c);
    }
    for (int i = 0; i < s_helpers; i++) host_sema_wait(s_help[i].done);
    if (gk_irq_flag) gk_irq(c);
    return 1;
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
#define VBE16(p) ((uint32_t)((p)[0] << 8 | (p)[1]))
#define VBE32(p) ((uint32_t)(p)[0] << 24 | (uint32_t)(p)[1] << 16 | (uint32_t)(p)[2] << 8 | (uint32_t)(p)[3])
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
    uint64_t t0 = host_time_us();
    if (!convert(c, ysrc, dst, w, h)) { orig(c); return; }
    gc_vid_us += host_time_us() - t0;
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
