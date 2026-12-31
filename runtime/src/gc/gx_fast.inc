/* ===================================================== fast vertex path
 *
 * Included by gx.c after gx_gl.inc. The CPU-transform GL renderer used to make
 * three passes per vertex over wide structures: decode_vertex into a gvtx (eight
 * texture coordinates whether used or not), xf_vertex into an svtx, gl_vertex
 * into the GL layout, re-reading the vertex format and the XF registers each
 * time. Here a plan made once per primitive (attribute formats and offsets,
 * what the texgens and lights really read, the viewport folded into two
 * constants per axis) drives a single pass that writes the packed GL vertex.
 *
 * Vertices are independent, so large primitives are shared with worker
 * threads: on the Vita the GX work otherwise keeps one core busy while the
 * other two idle. R3V_WORKERS=n sets their number (default 2, 0 = none).
 * R3V_VCHECK=1 also runs the old path on every vertex and logs differences;
 * R3V_FAST=0 goes back to the old path. */

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

typedef struct {
    int8_t mode, fmt, cnt;              /* mode: 0 absent, 1 direct, 2 index8, 3 index16 */
    uint16_t off;                       /* byte offset in the vertex (data or index) */
    float sc;
    uint32_t base, stride;              /* indexed: array */
} vattr;

typedef struct {
    int vsize, ntex, nch, persp, need_nrm;
    int pnoff, toff[8];                 /* per-vertex matrix index offsets, -1: none */
    int pn_def, tm_def[8];
    vattr pos, nrm, col[2], tex[8];
    float tmx[8][12];                   /* texture matrices when not per vertex */
    int tmid[8];                        /* their kind: 0 matrix, 1 identity / pass-through */
    int unlit[2];                       /* colour channel: rgb and alpha both unlit */
    uint8_t matb[2][4];                 /* material registers as bytes */
    float ax, bx, ay, by, az, bz;       /* GL position = projected * a + w * b */
} vplan;
static vplan s_vp;

static void vplan_attr(vattr *a, int mode, int arr, int fmt, int cnt, float sc, int size_direct, int size_index, int *o) {
    a->mode = (int8_t)mode; a->fmt = (int8_t)fmt; a->cnt = (int8_t)cnt; a->sc = sc;
    a->off = (uint16_t)*o;
    a->base = s_cp[0xA0 + arr] & 0x03FFFFFF; a->stride = s_cp[0xB0 + arr] & 0xFF;
    if (mode == 1) *o += size_direct;
    else if (mode) *o += (mode == 2 ? 1 : 2) * size_index;
}

static void vneon_prepare(void);

/* builds s_vp for vertex format vatn and a batch with ntex texture coordinates
 * (xf_prepare must have run); 0 if the format is not handled here */
static int vplan_make_base(int vatn, int ntex);
static void vneon_choose(void);
static int vplan_make(int vatn, int ntex) {
    int r = vplan_make_base(vatn, ntex);
    vneon_prepare();
    vneon_choose();
    return r;
}
static int vplan_make_base(int vatn, int ntex) {
    vplan *P = &s_vp;
    vat_t v; get_vat(vatn, &v);
    uint32_t lo = s_cp[0x50], hi = s_cp[0x60];
    int o = 0;
    uint32_t ma = s_cp[0x30], mb = s_cp[0x40];
    P->pn_def = (int)(ma & 63);
    for (int t = 0; t < 4; t++) P->tm_def[t] = (int)((ma >> (6 + 6 * t)) & 63);
    for (int t = 0; t < 4; t++) P->tm_def[4 + t] = (int)((mb >> (6 * t)) & 63);
    P->pnoff = (lo & 1) ? o++ : -1;
    for (int t = 0; t < 8; t++) P->toff[t] = ((lo >> (1 + t)) & 1) ? o++ : -1;
    int m = (int)((lo >> 9) & 3), pc = v.poscnt ? 3 : 2;
    vplan_attr(&P->pos, m, 0, v.posfmt, pc, v.posscale, comp_size(v.posfmt) * pc, 1, &o);
    m = (int)((lo >> 11) & 3);
    float nsc = v.nrmfmt == 1 ? 1.f / 64 : v.nrmfmt == 3 ? 1.f / 16384 : 1.f;
    vplan_attr(&P->nrm, m, 1, v.nrmfmt, 3, nsc, comp_size(v.nrmfmt) * (v.nrmcnt ? 9 : 3), (v.nrmcnt && v.nrmidx3) ? 3 : 1, &o);
    for (int k = 0; k < 2; k++) {
        m = (int)((lo >> (13 + 2 * k)) & 3);
        vplan_attr(&P->col[k], m, 2 + k, v.colfmt[k], 4, 1.f, color_size(v.colfmt[k]), 1, &o);
    }
    for (int t = 0; t < 8; t++) {
        m = (int)((hi >> (2 * t)) & 3);
        int tc = v.texcnt[t] ? 2 : 1;
        vplan_attr(&P->tex[t], m, 4 + t, v.texfmt[t], tc, v.texscale[t], comp_size(v.texfmt[t]) * tc, 1, &o);
    }
    P->vsize = o;
    P->ntex = ntex;
    P->nch = X.nch;
    P->persp = X.persp;
    P->need_nrm = s_xf_need_normal;
    for (int ch = 0; ch < 2; ch++) {
        P->unlit[ch] = !X.cc[ch][0].lit && !X.cc[ch][1].lit;
        uint32_t mr = s_xf[0x100C + ch];
        for (int k = 0; k < 4; k++) P->matb[ch][k] = (uint8_t)((mr >> (24 - 8 * k)) & 255);
    }
    for (int t = 0; t < ntex && t < X.ntg; t++) {
        int tm = P->tm_def[t];
        P->tmid[t] = X.tg[t].type == 2 || X.tg[t].type == 3 || tm == 60;
        for (int k = 0; k < 12; k++) P->tmx[t][k] = xf_f((uint32_t)tm * 4 + (uint32_t)k);
    }
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    P->ax = 2.f * wd / (float)EFB_W; P->bx = 2.f * (xo - 342.f) / (float)EFB_W - 1.f;
    P->ay = 2.f * ht / (float)EFB_H; P->by = 2.f * (yo - 342.f) / (float)EFB_H - 1.f;
    P->az = 2.f * zr / 16777215.f;   P->bz = 2.f * fz / 16777215.f - 1.f;
    return 1;
}

static inline const uint8_t *vattr_ptr(const vattr *a, const uint8_t *p) {
    if (a->mode == 1) return p + a->off;
    uint32_t idx = a->mode == 2 ? p[a->off] : (uint32_t)(p[a->off] << 8 | p[a->off + 1]);
    return gk_mem + ((a->base + idx * a->stride) & 0x01FFFFFF);
}

/* big-endian loads: one (unaligned) load and a byte swap */
static inline uint32_t be32(const uint8_t *q) { uint32_t u; memcpy(&u, q, 4); return __builtin_bswap32(u); }
static inline uint16_t be16(const uint8_t *q) { uint16_t u; memcpy(&u, q, 2); return (uint16_t)__builtin_bswap16(u); }

static inline void vattr_read(const vattr *a, const uint8_t *q, float *o) {
    int n = a->cnt;
    float sc = a->sc;
    switch (a->fmt) {
    case 0: for (int k = 0; k < n; k++) o[k] = (float)q[k] * sc; break;
    case 1: for (int k = 0; k < n; k++) o[k] = (float)(int8_t)q[k] * sc; break;
    case 2: for (int k = 0; k < n; k++) o[k] = (float)be16(q + 2 * k) * sc; break;
    case 3: for (int k = 0; k < n; k++) o[k] = (float)(int16_t)be16(q + 2 * k) * sc; break;
    default:
        for (int k = 0; k < n; k++) { uint32_t u = be32(q + 4 * k); memcpy(&o[k], &u, 4); }
        break;
    }
}

static inline void vcol_read(const uint8_t *p, int fmt, uint8_t o[4]) {
    uint32_t r, g, b, a = 255;
    switch (fmt) {
    case 0: { uint32_t c = c565((uint16_t)(p[0] << 8 | p[1])); r = c & 255; g = (c >> 8) & 255; b = (c >> 16) & 255; break; }
    case 1: case 2: r = p[0]; g = p[1]; b = p[2]; break;
    case 3: { uint32_t v = (uint32_t)(p[0] << 8 | p[1]); r = ((v >> 12) & 15) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; break; }
    case 4: { uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2]; r = ((v >> 18) & 63) * 255 / 63; g = ((v >> 12) & 63) * 255 / 63; b = ((v >> 6) & 63) * 255 / 63; a = (v & 63) * 255 / 63; break; }
    default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
    }
    o[0] = (uint8_t)r; o[1] = (uint8_t)g; o[2] = (uint8_t)b; o[3] = (uint8_t)a;
}

/* vertices [i0, i1) of the primitive at data, written from out on */
/* clip-space position straight from the model-space one: modelview, projection
 * and the viewport fold in one 4x4 matrix, stored by columns */
static void vfast_clip_matrix(const float *m, float col[4][4]) {
    const vplan *P = &s_vp;
    float r[4][4];
    if (P->persp) {
        float kx0 = P->ax * X.p[0], kx2 = P->ax * X.p[1] - P->bx;
        float ky1 = P->ay * X.p[2], ky2 = P->ay * X.p[3] - P->by;
        float kz2 = P->az * X.p[4] - P->bz, kz3 = P->az * X.p[5];
        for (int k = 0; k < 4; k++) {
            r[0][k] = kx0 * m[k] + kx2 * m[8 + k];
            r[1][k] = ky1 * m[4 + k] + ky2 * m[8 + k];
            r[2][k] = kz2 * m[8 + k];
            r[3][k] = -m[8 + k];
        }
        r[2][3] += kz3;
    } else {
        for (int k = 0; k < 4; k++) {
            r[0][k] = P->ax * X.p[0] * m[k];
            r[1][k] = P->ay * X.p[2] * m[4 + k];
            r[2][k] = P->az * X.p[4] * m[8 + k];
            r[3][k] = 0;
        }
        r[0][3] += P->ax * X.p[1] + P->bx;
        r[1][3] += P->ay * X.p[3] + P->by;
        r[2][3] += P->az * X.p[5] + P->bz;
        r[3][3] = 1;
    }
    for (int k = 0; k < 4; k++) for (int j = 0; j < 4; j++) col[k][j] = r[j][k];
}

static void vfast_run(const uint8_t *data, int i0, int i1, uint8_t *out) {
    const vplan *P = &s_vp;
    const int st = GLV_STRIDE(P->ntex), ntex = P->ntex, ntg = X.ntg;
    /* nothing lit: the view-space position is not needed, only the clip-space one */
    const int direct = !P->need_nrm && (P->nch < 1 || P->unlit[0]) && (P->nch < 2 || P->unlit[1]);
    int cur_pm = -1;
    float m[12], nm[9], cm[4][4];
#ifdef __ARM_NEON
    float32x4_t c0 = vdupq_n_f32(0), c1 = c0, c2 = c0, c3 = c0;
#endif
    const int vs = P->vsize;
    for (int i = i0; i < i1; i++, out += st) {
        const uint8_t *p = data + (size_t)i * (size_t)vs;
        if (i + 8 < i1) {                               /* fetch the indexed data a few vertices ahead */
            const uint8_t *q = p + 8 * vs;
            if (P->pos.mode >= 2) __builtin_prefetch(vattr_ptr(&P->pos, q));
            if (P->col[0].mode >= 2) __builtin_prefetch(vattr_ptr(&P->col[0], q));
            if (P->tex[0].mode >= 2) __builtin_prefetch(vattr_ptr(&P->tex[0], q));
            __builtin_prefetch(q + 8 * vs);
        }
        int pm = P->pnoff >= 0 ? (p[P->pnoff] & 63) : P->pn_def;
        if (pm != cur_pm) {
            cur_pm = pm;
            for (int k = 0; k < 12; k++) m[k] = xf_f((uint32_t)pm * 4 + (uint32_t)k);
            if (P->need_nrm) for (int k = 0; k < 9; k++) nm[k] = xf_f(0x400u + (uint32_t)(pm & 31) * 3 + (uint32_t)k);
            vfast_clip_matrix(m, cm);
#ifdef __ARM_NEON
            c0 = vld1q_f32(cm[0]); c1 = vld1q_f32(cm[1]); c2 = vld1q_f32(cm[2]); c3 = vld1q_f32(cm[3]);
#endif
        }
        float pos[3] = { 0, 0, 0 };
        if (P->pos.mode) vattr_read(&P->pos, vattr_ptr(&P->pos, p), pos);
        float px = pos[0], py = pos[1], pz = pos[2];
        float *f = (float *)out;
        float vx = 0, vy = 0, vz = 0;
        /* always by the combined matrix: a surface drawn in two passes, one lit and one
         * not, must get the same depth to the last bit, or parts of the second are lost */
#ifdef __ARM_NEON
        vst1q_f32(f, vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(c3, c0, px), c1, py), c2, pz));
#else
        for (int k = 0; k < 4; k++) f[k] = cm[0][k] * px + cm[1][k] * py + cm[2][k] * pz + cm[3][k];
#endif
        if (!direct) {
            vx = m[0] * px + m[1] * py + m[2] * pz + m[3];
            vy = m[4] * px + m[5] * py + m[6] * pz + m[7];
            vz = m[8] * px + m[9] * py + m[10] * pz + m[11];
        }
        /* normal: raw (texgen source) and in view space (lighting) */
        float nr[3] = { 0, 0, 1 }, n0 = 0, n1 = 0, n2 = 1;
        if (P->need_nrm) {
            if (P->nrm.mode) vattr_read(&P->nrm, vattr_ptr(&P->nrm, p), nr);
            n0 = nm[0] * nr[0] + nm[1] * nr[1] + nm[2] * nr[2];
            n1 = nm[3] * nr[0] + nm[4] * nr[1] + nm[5] * nr[2];
            n2 = nm[6] * nr[0] + nm[7] * nr[1] + nm[8] * nr[2];
            float nl2 = n0 * n0 + n1 * n1 + n2 * n2;
            if (nl2 > 0) { float r = 1.f / sqrtf(nl2); n0 *= r; n1 *= r; n2 *= r; }
        }
        /* colours */
        uint8_t vc[2][4] = { { 255, 255, 255, 255 }, { 255, 255, 255, 255 } };
        for (int k = 0; k < 2; k++) if (P->col[k].mode) vcol_read(vattr_ptr(&P->col[k], p), P->col[k].fmt, vc[k]);
        uint8_t *co = out + 16;
        for (int ch = 0; ch < 2; ch++, co += 4) {
            if (ch >= P->nch) { co[0] = co[1] = co[2] = co[3] = 0; continue; }
            if (P->unlit[ch]) {
                const uint8_t *rgb = X.cc[ch][0].matv ? vc[ch] : P->matb[ch];
                const uint8_t *al = X.cc[ch][1].matv ? vc[ch] : P->matb[ch];
                co[0] = rgb[0]; co[1] = rgb[1]; co[2] = rgb[2]; co[3] = al[3];
                continue;
            }
            float vcf[4];
            for (int k = 0; k < 4; k++) vcf[k] = (float)vc[ch][k] * (1.f / 255.f);
            for (int comp = 0; comp < 2; comp++) {
                const __typeof__(X.cc[0][0]) *c = &X.cc[ch][comp];
                const float *mat = c->matv ? vcf : c->mat;
                int k0 = comp ? 3 : 0, k1 = comp ? 4 : 3;
                if (!c->lit) { for (int k = k0; k < k1; k++) co[k] = col8(mat[k]); continue; }
                const float *amb = c->ambv ? vcf : c->amb;
                float lit[4] = { amb[0], amb[1], amb[2], amb[3] };
                for (int li = 0; li < c->nl; li++) {
                    int L = c->light[li];
                    const float v3[3] = { vx, vy, vz }, n3[3] = { n0, n1, n2 };
                    float d = xf_light(L, c->df, c->af, v3, n3);
                    for (int k = k0; k < k1; k++) lit[k] += X.lcol[L][k] * d;
                }
                for (int k = k0; k < k1; k++) co[k] = col8(mat[k] * (lit[k] > 1 ? 1 : lit[k] < 0 ? 0 : lit[k]));
            }
        }
        /* texture coordinates */
        float *to = (float *)(out + 24);
        for (int t = 0; t < ntex; t++, to += 3) {
            if (t >= ntg) { to[0] = 0; to[1] = 0; to[2] = 1; continue; }
            int src = X.tg[t].src, type = X.tg[t].type;
            float in[3] = { 0, 0, 1 };
            if (src == 0) { in[0] = px; in[1] = py; in[2] = pz; }
            else if (src == 1) {
                if (!P->need_nrm && P->nrm.mode) vattr_read(&P->nrm, vattr_ptr(&P->nrm, p), nr);
                in[0] = nr[0]; in[1] = nr[1]; in[2] = nr[2];
            } else if (src >= 5 && src <= 12) {
                const vattr *a = &P->tex[src - 5];
                if (a->mode) {
                    float tc[2] = { 0, 0 };
                    vattr_read(a, vattr_ptr(a, p), tc);
                    in[0] = tc[0]; in[1] = tc[1];
                }
            } else if (src == 2 || src == 3) {
                in[0] = (float)vc[src - 2][0] * (1.f / 255.f); in[1] = (float)vc[src - 2][1] * (1.f / 255.f);
            }
            const float *tmm = P->tmx[t];
            float tvm[12];
            if (P->toff[t] >= 0) {                      /* matrix chosen per vertex */
                int tmx = p[P->toff[t]] & 63;
                if (type == 2 || type == 3 || tmx == 60) { to[0] = in[0]; to[1] = in[1]; to[2] = 1; continue; }
                for (int k = 0; k < 12; k++) tvm[k] = xf_f((uint32_t)tmx * 4 + (uint32_t)k);
                tmm = tvm;
            } else if (P->tmid[t]) { to[0] = in[0]; to[1] = in[1]; to[2] = 1; continue; }
            to[0] = tmm[0] * in[0] + tmm[1] * in[1] + tmm[2] * in[2] + tmm[3];
            to[1] = tmm[4] * in[0] + tmm[5] * in[1] + tmm[6] * in[2] + tmm[7];
            float q = X.tg[t].proj ? tmm[8] * in[0] + tmm[9] * in[1] + tmm[10] * in[2] + tmm[11] : 1.f;
            to[2] = q == 0.f ? 1.f : q;
        }
    }
}

/* ------------------------------------------------------------ NEON path
 *
 * The same work for the formats that make up nearly all of the game's vertices
 * (from a level capture: 70% unlit with indexed float position, RGBA8 colour
 * and float texture coordinates; 30% the same lit by two diffuse lights), kept
 * in NEON registers from the loads to the stores. On the Cortex-A9 every move
 * of a float result to an ARM register (a float compare, a float-to-int
 * conversion for a colour byte) stalls the pipeline for ~20 cycles; the loop
 * above did several per vertex, plus a format switch per attribute. Here the
 * colour bytes are converted and stored by NEON, the light terms are clamped
 * with vmax instead of compares, and the formats are fixed per primitive. Any
 * other format stays on the loop above. */

static struct {
    int ok, lit;
    int chmode[2];                      /* 0: zeros, 1: unlit, 2: lit */
    uint32_t chmask[2], chmat[2];       /* unlit: bytes from the vertex colour (mask) or the material */
    struct { int8_t a; uint8_t ident; float cs[2], ct[2], cc[2]; } tx[8];   /* a: attribute, -1 none */
} s_vn;

/* the vertex colour of channel ch as 4 bytes r,g,b,a (little-endian word) */
static inline uint32_t vn_colour(const vplan *P, int ch, const uint8_t *p) {
    const vattr *a = &P->col[ch];
    if (!a->mode) return 0xFFFFFFFFu;
    const uint8_t *q = vattr_ptr(a, p);
    if (a->fmt == 5) { uint32_t w; memcpy(&w, q, 4); return w; }
    if (a->fmt == 1 || a->fmt == 2) return (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | 0xFF000000u;
    uint8_t c[4];
    vcol_read(q, a->fmt, c);
    return (uint32_t)c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)c[3] << 24;
}

static void vneon_prepare(void) {
    s_vn.ok = 0;
#ifdef __ARM_NEON
    const vplan *P = &s_vp;
    static int env = -1;
    if (env < 0) env = !getenv("R3V_NEON") || atoi(getenv("R3V_NEON")) != 0;
    if (!env) return;
    if (!P->pos.mode || (P->pos.fmt != 4 && P->pos.fmt != 3)) return;
    if (P->need_nrm && P->nrm.mode && P->nrm.fmt != 4 && P->nrm.fmt != 3 && P->nrm.fmt != 1) return;
    s_vn.lit = 0;
    for (int ch = 0; ch < 2; ch++) {
        if (ch >= P->nch) { s_vn.chmode[ch] = 0; continue; }
        if (P->unlit[ch]) {
            s_vn.chmode[ch] = 1;
            s_vn.chmask[ch] = (X.cc[ch][0].matv ? 0x00FFFFFFu : 0) | (X.cc[ch][1].matv ? 0xFF000000u : 0);
            s_vn.chmat[ch] = (uint32_t)P->matb[ch][0] | (uint32_t)P->matb[ch][1] << 8 |
                             (uint32_t)P->matb[ch][2] << 16 | (uint32_t)P->matb[ch][3] << 24;
        } else {
            s_vn.chmode[ch] = 2;
            s_vn.lit = 1;
            for (int comp = 0; comp < 2; comp++) if (X.cc[ch][comp].nl > 8) return;
        }
    }
    for (int t = 0; t < P->ntex; t++) {
        s_vn.tx[t].a = -1;
        if (t >= X.ntg) continue;
        int src = X.tg[t].src;
        if (src < 5 || src > 12 || P->toff[t] >= 0) return;
        if (X.tg[t].proj && !P->tmid[t]) return;
        const vattr *a = &P->tex[src - 5];
        if (a->mode && a->fmt != 4 && a->fmt != 3) return;
        s_vn.tx[t].a = a->mode ? (int8_t)(src - 5) : (int8_t)8;   /* 8: no attribute, input (0,0,1) */
        s_vn.tx[t].ident = (uint8_t)P->tmid[t];
        const float *m = P->tmx[t];
        s_vn.tx[t].cs[0] = m[0]; s_vn.tx[t].cs[1] = m[4];
        s_vn.tx[t].ct[0] = m[1]; s_vn.tx[t].ct[1] = m[5];
        s_vn.tx[t].cc[0] = m[2] + m[3]; s_vn.tx[t].cc[1] = m[6] + m[7];
    }
    s_vn.ok = 1;
#endif
}

#ifdef __ARM_NEON
/* three components (x, y, z; lane 3 undefined): float or s16 */
static inline float32x4_t vn_read3(const vattr *a, const uint8_t *p) {
    const uint8_t *q = vattr_ptr(a, p);
    if (a->mode >= 2) {                                 /* in guest RAM: whole-register loads are safe */
        float32x4_t r;
        if (a->fmt == 4) r = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(q)));
        else if (a->fmt == 3) r = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vreinterpret_s16_u8(vrev16_u8(vld1_u8(q))))), a->sc);
        else r = vmulq_n_f32(vcvtq_f32_s32((int32x4_t){ (int8_t)q[0], (int8_t)q[1], (int8_t)q[2], 0 }), a->sc);
        if (a->cnt < 3) r = vsetq_lane_f32(0.f, r, 2);
        return r;
    }
    /* direct: in the command data, read only the vertex's own bytes */
    int32_t v[4] = { 0, 0, 0, 0 };
    if (a->fmt == 4) {
        for (int k = 0; k < a->cnt; k++) v[k] = (int32_t)be32(q + 4 * k);
        return vreinterpretq_f32_s32(vld1q_s32(v));
    }
    if (a->fmt == 3) for (int k = 0; k < a->cnt; k++) v[k] = (int16_t)be16(q + 2 * k);
    else for (int k = 0; k < a->cnt; k++) v[k] = (int8_t)q[k];
    return vmulq_n_f32(vcvtq_f32_s32(vld1q_s32(v)), a->sc);
}

/* two components (s, t): float or s16 */
static inline float32x2_t vn_read2(const vattr *a, const uint8_t *p) {
    const uint8_t *q = vattr_ptr(a, p);
    float32x2_t r;
    if (a->mode >= 2) {
        if (a->fmt == 4) r = vreinterpret_f32_u8(vrev32_u8(vld1_u8(q)));
        else r = vmul_n_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(vreinterpret_s16_u8(vrev16_u8(vld1_u8(q)))))), a->sc);
    } else {
        int32_t v[2] = { 0, 0 };
        if (a->fmt == 4) {
            for (int k = 0; k < a->cnt; k++) v[k] = (int32_t)be32(q + 4 * k);
            return vreinterpret_f32_s32(vld1_s32(v));
        }
        for (int k = 0; k < a->cnt; k++) v[k] = (int16_t)be16(q + 2 * k);
        r = vmul_n_f32(vcvt_f32_s32(vld1_s32(v)), a->sc);
    }
    if (a->cnt < 2) r = vset_lane_f32(0.f, r, 1);
    return r;
}

/* 1/sqrt(x) for x > 0 (lanes), two Newton steps: relative error ~1e-6 */
static inline float32x2_t vn_rsqrt(float32x2_t x) {
    float32x2_t e = vrsqrte_f32(x);
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(x, e), e));
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(x, e), e));
    return e;
}

/* sum of the four lanes of a and of b: (sum a, sum b) */
static inline float32x2_t vn_hadd2(float32x4_t a, float32x4_t b) {
    return vpadd_f32(vpadd_f32(vget_low_f32(a), vget_high_f32(a)), vpadd_f32(vget_low_f32(b), vget_high_f32(b)));
}

/* the diffuse term d times the light's attenuation (xf_light in gx.c, on lanes) */
static float32x2_t vn_attenuation(const __typeof__(X.cc[0][0]) *c, int L, float32x2_t s, float32x4_t l, float32x4_t v, float32x4_t n, float32x2_t d) {
    if (c->af == 1) {                                    /* specular: rare */
        float v4[4], n4[4];
        vst1q_f32(v4, v); vst1q_f32(n4, n);
        return vdup_n_f32(xf_light(L, c->df, c->af, v4, n4));
    }
    const float32x2_t zero = vdup_n_f32(0.f);
    float32x2_t d2 = vdup_lane_f32(s, 0), rs = vn_rsqrt(vmax_f32(d2, vdup_n_f32(1e-30f)));
    float32x4_t w = vmulq_f32(l, vld1q_f32(X.ldir[L]));
    float32x2_t a = vmax_f32(vmul_f32(vn_hadd2(w, w), rs), zero), e = vmul_f32(d2, rs);       /* angle, distance */
    float32x2_t x = vset_lane_f32(vget_lane_f32(e, 0), a, 1);
    const float *q = X.latt[L];
    float32x4x2_t k = vtrnq_f32(vld1q_f32(q), vld1q_f32(q + 4));     /* (q0,q4,q2,q6) (q1,q5,0,0) */
    /* (up, down) = q0 + x (q1 + x q2) */
    float32x2_t ud = vmla_f32(vget_low_f32(k.val[0]), x, vmla_f32(vget_low_f32(k.val[1]), x, vget_high_f32(k.val[0])));
    float32x2_t up = vdup_lane_f32(ud, 0), dn = vdup_lane_f32(ud, 1), r = vrecpe_f32(dn);
    r = vmul_f32(r, vrecps_f32(dn, r));
    r = vmul_f32(r, vrecps_f32(dn, r));
    float32x2_t at = vbsl_f32(vceq_f32(dn, zero), vdup_n_f32(1.f), vmul_f32(up, r));
    at = vbsl_f32(vcgt_f32(up, zero), at, zero);
    return c->df ? vmul_f32(d, at) : at;
}

/* one colour component group (rgb or alpha) of a lit channel */
static inline __attribute__((always_inline)) float32x4_t vn_light(const __typeof__(X.cc[0][0]) *c, float32x4_t vcf, float32x4_t v, float32x4_t n,
                                   const float32x4_t *lp, const float32x4_t *lc) {
    float32x4_t mat = c->matv ? vcf : vld1q_f32(c->mat);
    if (!c->lit) return mat;
    float32x4_t lit = c->ambv ? vcf : vld1q_f32(c->amb);
    const float32x2_t tiny = vdup_n_f32(1e-30f), zero = vdup_n_f32(0.f);
    for (int li = 0; li < c->nl; li++) {
        int L = c->light[li];
        if (!c->df && !c->af) { lit = vaddq_f32(lit, lc[L]); continue; }
        float32x4_t l = vsubq_f32(lp[L], v);                /* lane 3: 0 - 0 */
        float32x2_t s = vn_hadd2(vmulq_f32(l, l), vmulq_f32(l, n));   /* (|l|^2, l.n) */
        float32x2_t d = vmul_f32(vdup_lane_f32(s, 1), vn_rsqrt(vmax_f32(vdup_lane_f32(s, 0), tiny)));
        if (c->df == 2) d = vmax_f32(d, zero);
        if (c->af) d = vn_attenuation(c, L, s, l, v, n, d);
        lit = vmlaq_lane_f32(lit, lc[L], d, 0);
    }
    return vmulq_f32(mat, vminq_f32(lit, vdupq_n_f32(1.f)));
}

/* rgb from a, alpha from b */
static inline float32x4_t vcopyq_laneq_f32_compat(float32x4_t a, float32x4_t b) {
    return vsetq_lane_f32(vgetq_lane_f32(b, 3), a, 3);
}

/* col8 on four lanes, stored as 4 bytes */
static inline void vn_store_col(uint8_t *co, float32x4_t c) {
    float32x4_t x = vminq_f32(vmaxq_f32(vmulq_n_f32(c, 255.f), vdupq_n_f32(0.f)), vdupq_n_f32(255.f));
    uint32x4_t u = vcvtq_u32_f32(vaddq_f32(x, vdupq_n_f32(0.5f)));
    uint16x4_t h = vmovn_u32(u);
    uint8x8_t b = vmovn_u16(vcombine_u16(h, h));
    vst1_lane_u32((uint32_t *)(void *)co, vreinterpret_u32_u8(b), 0);
}

static void vneon_run(const uint8_t *data, int i0, int i1, uint8_t *out) {
    const vplan *P = &s_vp;
    const int st = GLV_STRIDE(P->ntex), ntex = P->ntex, vs = P->vsize, lit = s_vn.lit, need_nrm = P->need_nrm;
    int cur_pm = -1;
    float32x4_t c0 = vdupq_n_f32(0), c1 = c0, c2 = c0, c3 = c0;     /* clip matrix columns */
    float32x4_t m0 = c0, m1 = c0, m2 = c0, m3 = c0;                 /* modelview columns (lit) */
    float32x4_t n0 = c0, n1 = c0, n2 = c0;                          /* normal matrix columns */
    float32x4_t lp[8], lc[8];
    if (lit)
        for (int L = 0; L < 8; L++) {
            lp[L] = (float32x4_t){ X.lpos[L][0], X.lpos[L][1], X.lpos[L][2], 0.f };
            lc[L] = vld1q_f32(X.lcol[L]);
        }
    float32x2_t tcs[8], tct[8], tcc[8];
    for (int t = 0; t < ntex; t++) { tcs[t] = vld1_f32(s_vn.tx[t].cs); tct[t] = vld1_f32(s_vn.tx[t].ct); tcc[t] = vld1_f32(s_vn.tx[t].cc); }
    const uint32_t one = 0x3F800000u;
    for (int i = i0; i < i1; i++, out += st) {
        const uint8_t *p = data + (size_t)i * (size_t)vs;
        if (i + 8 < i1) {                               /* fetch the indexed data a few vertices ahead */
            const uint8_t *q = p + 8 * vs;
            if (P->pos.mode >= 2) __builtin_prefetch(vattr_ptr(&P->pos, q));
            if (P->col[0].mode >= 2) __builtin_prefetch(vattr_ptr(&P->col[0], q));
            if (P->tex[0].mode >= 2) __builtin_prefetch(vattr_ptr(&P->tex[0], q));
            if (need_nrm && P->nrm.mode >= 2) __builtin_prefetch(vattr_ptr(&P->nrm, q));
            __builtin_prefetch(q + 8 * vs);
        }
        int pm = P->pnoff >= 0 ? (p[P->pnoff] & 63) : P->pn_def;
        if (pm != cur_pm) {
            cur_pm = pm;
            float m[12], cm[4][4];
            for (int k = 0; k < 12; k++) m[k] = xf_f((uint32_t)pm * 4 + (uint32_t)k);
            vfast_clip_matrix(m, cm);
            c0 = vld1q_f32(cm[0]); c1 = vld1q_f32(cm[1]); c2 = vld1q_f32(cm[2]); c3 = vld1q_f32(cm[3]);
            if (lit) {
                m0 = (float32x4_t){ m[0], m[4], m[8], 0.f }; m1 = (float32x4_t){ m[1], m[5], m[9], 0.f };
                m2 = (float32x4_t){ m[2], m[6], m[10], 0.f }; m3 = (float32x4_t){ m[3], m[7], m[11], 0.f };
            }
            if (need_nrm) {
                float nm[9];
                for (int k = 0; k < 9; k++) nm[k] = xf_f(0x400u + (uint32_t)(pm & 31) * 3 + (uint32_t)k);
                n0 = (float32x4_t){ nm[0], nm[3], nm[6], 0.f }; n1 = (float32x4_t){ nm[1], nm[4], nm[7], 0.f };
                n2 = (float32x4_t){ nm[2], nm[5], nm[8], 0.f };
            }
        }
        float32x4_t pos = vn_read3(&P->pos, p);
        float32x2_t plo = vget_low_f32(pos), phi = vget_high_f32(pos);
        vst1q_f32((float *)(void *)out,
                  vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(c3, c0, plo, 0), c1, plo, 1), c2, phi, 0));
        uint8_t *co = out + 16;
        if (!lit) {
            for (int ch = 0; ch < 2; ch++, co += 4) {
                uint32_t w = 0;
                if (s_vn.chmode[ch]) {
                    uint32_t mk = s_vn.chmask[ch];
                    w = s_vn.chmat[ch] & ~mk;
                    if (mk) w |= vn_colour(P, ch, p) & mk;
                }
                memcpy(co, &w, 4);
            }
        } else {
            float32x4_t v = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(m3, m0, plo, 0), m1, plo, 1), m2, phi, 0);
            float32x4_t n = vdupq_n_f32(0.f);
            if (need_nrm) {
                float32x4_t nr = P->nrm.mode ? vn_read3(&P->nrm, p) : (float32x4_t){ 0.f, 0.f, 1.f, 0.f };
                float32x2_t nlo = vget_low_f32(nr), nhi = vget_high_f32(nr);
                n = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(n0, nlo, 0), n1, nlo, 1), n2, nhi, 0);
                float32x2_t s = vn_hadd2(vmulq_f32(n, n), vmulq_f32(n, n));
                n = vmulq_lane_f32(n, vn_rsqrt(vmax_f32(s, vdup_n_f32(1e-30f))), 0);
            }
            for (int ch = 0; ch < 2; ch++, co += 4) {
                if (s_vn.chmode[ch] != 2) {
                    uint32_t w = 0;
                    if (s_vn.chmode[ch]) {
                        uint32_t mk = s_vn.chmask[ch];
                        w = s_vn.chmat[ch] & ~mk;
                        if (mk) w |= vn_colour(P, ch, p) & mk;
                    }
                    memcpy(co, &w, 4);
                    continue;
                }
                uint32_t vw = vn_colour(P, ch, p);
                float32x4_t vcf = vmulq_n_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(vw)))))), 1.f / 255.f);
                float32x4_t rgb = vn_light(&X.cc[ch][0], vcf, v, n, lp, lc);
                float32x4_t al = vn_light(&X.cc[ch][1], vcf, v, n, lp, lc);
                vn_store_col(co, vcopyq_laneq_f32_compat(rgb, al));
            }
        }
        /* texture coordinates */
        uint8_t *to = out + 24;
        for (int t = 0; t < ntex; t++, to += 12) {
            int a = s_vn.tx[t].a;
            float32x2_t r;
            if (a < 0) r = vdup_n_f32(0.f);
            else {
                float32x2_t in = a < 8 ? vn_read2(&P->tex[a], p) : vdup_n_f32(0.f);
                r = s_vn.tx[t].ident ? in : vmla_lane_f32(vmla_lane_f32(tcc[t], tcs[t], in, 0), tct[t], in, 1);
            }
            vst1_f32((float *)(void *)to, r);
            memcpy(to + 8, &one, 4);
        }
    }
}
#endif

#ifdef __ARM_NEON
/* The two formats that make up nearly all vertices, with every attribute
 * indexed by 16 bits, float positions and texture coordinates and a single
 * position matrix: everything the loop needs is in locals (registers), so the
 * stores to the output cannot force reloads of the plan. kind 1: unlit, RGBA8
 * colour (or material); kind 2: channel 0 lit (normals indexed float, colour
 * RGBA8 direct or indexed). */
#define VN_IDX(off) ((uint32_t)__builtin_bswap16(*(const uint16_t *)(const void *)(p + (off))))
#define VN_AT(base, stride, idx) (mem + (((base) + (idx) * (stride)) & 0x01FFFFFFu))

static inline __attribute__((always_inline)) void vn_spec(const uint8_t *data, int i0, int i1, uint8_t *out,
                                                          const int ntex, const int kind) {
    const vplan *P = &s_vp;
    const uint8_t *mem = gk_mem;
    const int vs = P->vsize, st = GLV_STRIDE(ntex);
    const uint32_t po = P->pos.off, pb = P->pos.base, ps = P->pos.stride;
    const uint32_t cmask = s_vn.chmask[0], cmat = s_vn.chmat[0] & ~s_vn.chmask[0];
    const int cmode = P->col[0].mode;
    const uint32_t c_off = P->col[0].off, cb = P->col[0].base, cs = P->col[0].stride;
    const uint32_t no = P->nrm.off, nb = P->nrm.base, nst = P->nrm.stride;
    uint32_t t_off[2] = { 0, 0 }, tb[2] = { 0, 0 }, ts[2] = { 0, 0 };
    int tid[2] = { 1, 1 };
    float32x2_t tcs[2], tct[2], tcc[2];
    for (int t = 0; t < ntex; t++) {
        const vattr *a = &P->tex[t];
        t_off[t] = a->off; tb[t] = a->base; ts[t] = a->stride; tid[t] = s_vn.tx[t].ident;
        tcs[t] = vld1_f32(s_vn.tx[t].cs); tct[t] = vld1_f32(s_vn.tx[t].ct); tcc[t] = vld1_f32(s_vn.tx[t].cc);
    }
    float m[12], cm[4][4];
    for (int k = 0; k < 12; k++) m[k] = xf_f((uint32_t)P->pn_def * 4 + (uint32_t)k);
    vfast_clip_matrix(m, cm);
    const float32x4_t c0 = vld1q_f32(cm[0]), c1 = vld1q_f32(cm[1]), c2 = vld1q_f32(cm[2]), c3 = vld1q_f32(cm[3]);
    float32x4_t m0 = vdupq_n_f32(0), m1 = m0, m2 = m0, m3 = m0, n0 = m0, n1 = m0, n2 = m0;
    float32x4_t lp[8], lc[8];
    if (kind == 2) {
        m0 = (float32x4_t){ m[0], m[4], m[8], 0.f }; m1 = (float32x4_t){ m[1], m[5], m[9], 0.f };
        m2 = (float32x4_t){ m[2], m[6], m[10], 0.f }; m3 = (float32x4_t){ m[3], m[7], m[11], 0.f };
        float nm[9];
        for (int k = 0; k < 9; k++) nm[k] = xf_f(0x400u + (uint32_t)(P->pn_def & 31) * 3 + (uint32_t)k);
        n0 = (float32x4_t){ nm[0], nm[3], nm[6], 0.f }; n1 = (float32x4_t){ nm[1], nm[4], nm[7], 0.f };
        n2 = (float32x4_t){ nm[2], nm[5], nm[8], 0.f };
        for (int L = 0; L < 8; L++) {
            lp[L] = (float32x4_t){ X.lpos[L][0], X.lpos[L][1], X.lpos[L][2], 0.f };
            lc[L] = vld1q_f32(X.lcol[L]);
        }
    }
    const __typeof__(X.cc[0][0]) cc0 = X.cc[0][0], cc1 = X.cc[0][1];    /* locals: not reloaded after each store */
    const uint32_t one = 0x3F800000u, zero = 0;
    for (int i = i0; i < i1; i++, out += st) {
        const uint8_t *p = data + (size_t)i * (size_t)vs;
        if (i + 8 < i1) {
            const uint8_t *p8 = p;
            p = p8 + 8 * vs;
            __builtin_prefetch(VN_AT(pb, ps, VN_IDX(po)));
            if (ntex) __builtin_prefetch(VN_AT(tb[0], ts[0], VN_IDX(t_off[0])));
            if (kind == 2) __builtin_prefetch(VN_AT(nb, nst, VN_IDX(no)));
            else if (cmask && cmode == 3) __builtin_prefetch(VN_AT(cb, cs, VN_IDX(c_off)));
            __builtin_prefetch(p + 8 * vs);
            p = p8;
        }
        float32x4_t pos = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(VN_AT(pb, ps, VN_IDX(po)))));
        float32x2_t plo = vget_low_f32(pos), phi = vget_high_f32(pos);
        vst1q_f32((float *)(void *)out, vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(c3, c0, plo, 0), c1, plo, 1), c2, phi, 0));
        uint32_t w = cmat;
        if (cmask || kind == 2) {
            uint32_t c;
            if (cmode == 3) memcpy(&c, VN_AT(cb, cs, VN_IDX(c_off)), 4);
            else if (cmode == 1) memcpy(&c, p + c_off, 4);
            else c = 0xFFFFFFFFu;
            if (kind == 1) w |= c & cmask;
            else w = c;
        }
        if (kind == 1) {
            memcpy(out + 16, &w, 4);
        } else {
            float32x4_t v = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(m3, m0, plo, 0), m1, plo, 1), m2, phi, 0);
            float32x4_t nr = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(VN_AT(nb, nst, VN_IDX(no)))));
            float32x2_t nlo = vget_low_f32(nr), nhi = vget_high_f32(nr);
            float32x4_t n = vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(n0, nlo, 0), n1, nlo, 1), n2, nhi, 0);
            float32x2_t s = vn_hadd2(vmulq_f32(n, n), vmulq_f32(n, n));
            n = vmulq_lane_f32(n, vn_rsqrt(vmax_f32(s, vdup_n_f32(1e-30f))), 0);
            float32x4_t vcf = vmulq_n_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(w)))))), 1.f / 255.f);
            float32x4_t rgb = vn_light(&cc0, vcf, v, n, lp, lc);
            float32x4_t al = vn_light(&cc1, vcf, v, n, lp, lc);
            vn_store_col(out + 16, vcopyq_laneq_f32_compat(rgb, al));
        }
        memcpy(out + 20, &zero, 4);
        for (int t = 0; t < ntex; t++) {
            float32x2_t in = vreinterpret_f32_u8(vrev32_u8(vld1_u8(VN_AT(tb[t], ts[t], VN_IDX(t_off[t])))));
            float32x2_t r = tid[t] ? in : vmla_lane_f32(vmla_lane_f32(tcc[t], tcs[t], in, 0), tct[t], in, 1);
            vst1_f32((float *)(void *)(out + 24 + 12 * t), r);
            memcpy(out + 32 + 12 * t, &one, 4);
        }
    }
}

static __attribute__((noinline)) void vn_u1(const uint8_t *d, int a, int b, uint8_t *o) { vn_spec(d, a, b, o, 1, 1); }
static __attribute__((noinline)) void vn_u2(const uint8_t *d, int a, int b, uint8_t *o) { vn_spec(d, a, b, o, 2, 1); }
static __attribute__((noinline)) void vn_l1(const uint8_t *d, int a, int b, uint8_t *o) { vn_spec(d, a, b, o, 1, 2); }
static __attribute__((noinline)) void vn_l2(const uint8_t *d, int a, int b, uint8_t *o) { vn_spec(d, a, b, o, 2, 2); }

/* which specialised loop fits the current primitive (0: none) */
static void (*vn_pick(void))(const uint8_t *, int, int, uint8_t *) {
    const vplan *P = &s_vp;
    static int env = -1;
    if (env < 0) env = !getenv("R3V_NEON_SPEC") || atoi(getenv("R3V_NEON_SPEC")) != 0;
    if (!env || !s_vn.ok || P->pnoff >= 0 || P->ntex < 1 || P->ntex > 2) return NULL;
    if (P->pos.mode != 3 || P->pos.fmt != 4 || P->pos.cnt != 3) return NULL;
    if (P->nch != 1 || s_vn.chmode[1] != 0) return NULL;
    for (int t = 0; t < P->ntex; t++) {
        const vattr *a = &P->tex[t];
        if (s_vn.tx[t].a != t || a->mode != 3 || a->fmt != 4 || a->cnt != 2) return NULL;
    }
    const vattr *c = &P->col[0];
    if (s_vn.chmode[0] == 1) {
        if (s_vn.chmask[0] && (c->mode != 3 || c->fmt != 5)) return NULL;
        return P->ntex == 1 ? vn_u1 : vn_u2;
    }
    /* lit: normals indexed float, colour RGBA8 (direct, indexed or none) */
    if (!P->need_nrm || P->nrm.mode != 3 || P->nrm.fmt != 4 || P->nrm.cnt != 3) return NULL;
    if (c->mode == 2 || (c->mode && c->fmt != 5)) return NULL;
    return P->ntex == 1 ? vn_l1 : vn_l2;
}
static void (*s_vn_spec)(const uint8_t *, int, int, uint8_t *);
#endif

static void vneon_choose(void) {
#ifdef __ARM_NEON
    s_vn_spec = vn_pick();
#endif
}

/* vertices [i0, i1) of the current primitive */
static inline void vrun_direct(const uint8_t *data, int i0, int i1, uint8_t *out) {
#ifdef __ARM_NEON
    if (s_vn_spec) { s_vn_spec(data, i0, i1, out); return; }
    if (s_vn.ok) { vneon_run(data, i0, i1, out); return; }
#endif
    vfast_run(data, i0, i1, out);
}

/* On the Vita the output is the GPU ring, uncached memory: the loops' small
 * stores (16, 4, 4, 8 and 4 bytes per vertex) each go out on the bus. Each
 * group of up to 64 vertices is built in a cached buffer on the stack and copied
 * over in one go (bursts). Device log of round six: about 370 cycles per vertex
 * against ~90 instructions. R3V_VSTAGE=0 writes straight into the ring. */
static int s_vstage = -1;
static void vrun(const uint8_t *data, int i0, int i1, uint8_t *out) {
#ifdef __vita__
    if (s_vstage < 0) s_vstage = !getenv("R3V_VSTAGE") || atoi(getenv("R3V_VSTAGE")) != 0;
    if (s_vstage) {
        uint8_t buf[64 * GLV_STRIDE(8)] __attribute__((aligned(16)));
        const size_t st = (size_t)GLV_STRIDE(s_vp.ntex);
        for (int a = i0; a < i1; a += 64) {
            int b = a + 64 < i1 ? a + 64 : i1;
            vrun_direct(data, a, b, buf);
            memcpy(out + (size_t)(a - i0) * st, buf, (size_t)(b - a) * st);
        }
        return;
    }
#endif
    vrun_direct(data, i0, i1, out);
}

/* ------------------------------------------------------------ workers */

#define VW_MAX 3
#define VW_CHUNK 32                             /* vertices per piece of work (primitives of 64 and more are shared) */
static int s_vw_n = -1;                         /* worker threads */
static host_sema *s_vw_wake[VW_MAX];
static volatile int s_vw_sleeping[VW_MAX];
static volatile uint32_t s_vw_gen;              /* bumped for every job */
static volatile uint32_t s_vw_next;             /* (job generation << 16) | next free piece */
static volatile int s_vw_done;                  /* pieces finished */
static struct { const uint8_t *data; uint8_t *out; int count, npieces, stride, dummy; } s_vw_job;
uint32_t gx_par_jobs;                           /* stats: primitives shared with the workers */
uint64_t gx_vw_worker_us;                       /* stats: time the workers spent on vertices */

/* Pieces are claimed one at a time by whoever is free (the GX thread too), so
 * a worker that starts late or runs slower only takes fewer of them. The job's
 * generation is part of the counter: a late worker cannot claim a piece of the
 * next job with the previous job in mind. */
static int vw_claim(uint32_t g) {
    for (;;) {
        uint32_t v = __atomic_load_n(&s_vw_next, __ATOMIC_ACQUIRE);
        if ((v >> 16) != (g & 0xFFFF) || (int)(v & 0xFFFF) >= s_vw_job.npieces) return -1;
        if (__atomic_compare_exchange_n(&s_vw_next, &v, v + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return (int)(v & 0xFFFF);
    }
}

static void vw_piece(int k) {
    if (!s_vw_job.dummy) {
        int a = k * VW_CHUNK, b = a + VW_CHUNK < s_vw_job.count ? a + VW_CHUNK : s_vw_job.count;
        vrun(s_vw_job.data, a, b, s_vw_job.out + (size_t)a * (size_t)s_vw_job.stride);
    }
    __atomic_fetch_add(&s_vw_done, 1, __ATOMIC_RELEASE);
}

static void vw_main(void *arg) {
    int w = (int)(intptr_t)arg & 0xFF;
    uint32_t seen = 0;
    /* the core it was made for: the guest runs on core 0, the GX thread on 1.
     * (This pinned every worker to core 2 with the GX thread on, so round 24's
     * worker for the fourth core ran on core 2.) */
    host_thread_pin((int)(intptr_t)arg >> 8);
    for (;;) {
        int spins = 0;
        while (__atomic_load_n(&s_vw_gen, __ATOMIC_ACQUIRE) == seen) {
            if (++spins < 20000) continue;
            /* nothing for a while: sleep until the next job */
            __atomic_store_n(&s_vw_sleeping[w], 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&s_vw_gen, __ATOMIC_SEQ_CST) == seen) host_sema_wait(s_vw_wake[w]);
            __atomic_store_n(&s_vw_sleeping[w], 0, __ATOMIC_SEQ_CST);
            spins = 0;
        }
        seen = __atomic_load_n(&s_vw_gen, __ATOMIC_ACQUIRE);
        int k;
        uint64_t t0 = host_time_us();
        while ((k = vw_claim(seen)) >= 0) vw_piece(k);
        gx_vw_worker_us += host_time_us() - t0;         /* stats only: a torn read now and then is harmless */
    }
}

/* publishes a job of n pieces (the s_vw_job fields are set) */
static uint32_t vw_post(int n) {
    s_vw_job.npieces = n;
    __atomic_store_n(&s_vw_done, 0, __ATOMIC_RELAXED);
    uint32_t g = s_vw_gen + 1;
    __atomic_store_n(&s_vw_next, (g & 0xFFFF) << 16, __ATOMIC_RELEASE);
    __atomic_store_n(&s_vw_gen, g, __ATOMIC_SEQ_CST);
    for (int w = 0; w < s_vw_n; w++)
        if (__atomic_load_n(&s_vw_sleeping[w], __ATOMIC_SEQ_CST)) host_sema_post(s_vw_wake[w]);
    return g;
}

static void vw_init(void) {
    const char *e = getenv("R3V_WORKERS");
    /* cores 1 and 2, or core 2 beside the GX thread; with the fourth core open
     * (host_core3_open), a second one there */
    int c3 = s_gxt_on && host_core3_open();
    s_vw_n = e ? atoi(e) : s_gxt_on ? 1 + c3 : 2;
    if (s_vw_n < 0) s_vw_n = 0;
    if (s_vw_n > VW_MAX) s_vw_n = VW_MAX;
    for (int w = 0; w < s_vw_n; w++) {
        s_vw_wake[w] = host_sema_create(0);
        int core = s_gxt_on ? (c3 && w % 2 ? 3 : 2) : 1 + w % 2;
        host_helper_create(vw_main, (void *)(intptr_t)(w | core << 8), 64 * 1024, core);
    }
    if (!s_vw_n) { host_log("vertex workers: 0"); return; }
    /* empty pieces that only the workers take: checks the hand-off and times it,
     * once with the workers just started and once after they fell asleep */
    uint64_t first = 0;
    for (int round = 0; round < 2; round++) {
        if (round) { uint64_t t = host_time_us(); while (host_time_us() - t < 20000) { } }
        memset(&s_vw_job, 0, sizeof s_vw_job);
        s_vw_job.dummy = 1;
        uint64_t t = host_time_us();
        vw_post(s_vw_n);
        while (__atomic_load_n(&s_vw_done, __ATOMIC_ACQUIRE) < s_vw_n) {
            if (host_time_us() - t > 2000000) { host_log("vertex workers: no answer, not used"); s_vw_n = 0; return; }
        }
        if (!round) first = host_time_us() - t;
    }
    s_vw_job.dummy = 0;
    host_log("vertex workers: %d (first hand-off %u us)", s_vw_n, (unsigned)first);
}

static void vw_start(void) { if (s_vw_n < 0) vw_init(); }

/* runs vertices [0, count) on this thread and the workers */
static void vw_run(const uint8_t *data, int count, uint8_t *out) {
    if (s_vw_n < 0) vw_init();
    if (s_vw_n == 0 || count < 2 * VW_CHUNK) { vrun(data, 0, count, out); return; }
    gx_par_jobs++;
    s_vw_job.data = data; s_vw_job.out = out; s_vw_job.count = count; s_vw_job.stride = GLV_STRIDE(s_vp.ntex);
    int n = (count + VW_CHUNK - 1) / VW_CHUNK;
    uint32_t g = vw_post(n);
    int k;
    while ((k = vw_claim(g)) >= 0) vw_piece(k);
    gx_phase = 2;
    while (__atomic_load_n(&s_vw_done, __ATOMIC_ACQUIRE) < n) { }
    gx_phase = 1;
}

static void vw_state(char *buf, size_t n) {
    snprintf(buf, n, "vertex job gen %u next %08x done %d of %d, spec %d neon %d",
             (unsigned)s_vw_gen, (unsigned)s_vw_next, s_vw_done, s_vw_job.npieces,
#ifdef __ARM_NEON
             s_vn_spec != NULL,
#else
             0,
#endif
             s_vn.ok);
}

/* ------------------------------------------------------------ check */

static void vfast_check(int vat, const uint8_t *data, int count, const uint8_t *out) {
    static int reported, checked;
    if (reported >= 30) return;
    const vplan *P = &s_vp;
    int st = GLV_STRIDE(P->ntex);
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    const uint8_t *p = data;
    for (int i = 0; i < count; i++) {
        gvtx g; svtx sv; glvtx ref;
        decode_vertex(&p, vat, &g);
        xf_vertex(&g, &sv);
        gl_vertex(&sv, &ref, wd, ht, zr, xo, yo, fz, P->ntex);
        const uint8_t *o = out + (size_t)i * st;
        const float *f = (const float *)o, *tf = (const float *)(o + 24);
        float sw = fabsf(ref.pos[3]) + 1.f;
        int bad = -1;
        for (int k = 0; k < 4 && bad < 0; k++) if (fabsf(f[k] - ref.pos[k]) > 1e-4f * sw) bad = k;
        for (int k = 0; k < 4 && bad < 0; k++) {
            if (abs((int)o[16 + k] - ref.c0[k]) > 1) bad = 10 + k;
            if (abs((int)o[20 + k] - ref.c1[k]) > 1) bad = 20 + k;
        }
        for (int t = 0; t < P->ntex && bad < 0; t++)
            for (int k = 0; k < 3; k++) if (fabsf(tf[3 * t + k] - ref.t[t][k]) > 1e-4f * (fabsf(ref.t[t][k]) + 1.f)) bad = 30 + 3 * t + k;
        checked++;
        if (bad >= 0) {
            host_log("VCHECK: vertex %d of %d (vat %d, size %d) differs at %d: fast %.6g %.6g %.6g %.6g  col %02x%02x%02x%02x  ref %.6g %.6g %.6g %.6g  col %02x%02x%02x%02x",
                     i, count, vat, P->vsize, bad, f[0], f[1], f[2], f[3], o[16], o[17], o[18], o[19],
                     ref.pos[0], ref.pos[1], ref.pos[2], ref.pos[3], ref.c0[0], ref.c0[1], ref.c0[2], ref.c0[3]);
            if (++reported >= 30) { host_log("VCHECK: stopping after %d vertices checked", checked); return; }
            return;
        }
    }
    if ((checked & 0xFFFFF) < (unsigned)count) host_log("VCHECK: %d vertices checked, %d differ", checked, reported);
}

/* ------------------------------------------------------------ draw */

#ifdef R3V_HAVE_GL
static int s_fast = -1, s_vcheck;
uint64_t gx_vwork_us;                           /* stats: time in the fast path */

/* returns 0 if the primitive is left to the old path */
static int vfast_draw(int prim, int vat, const uint8_t *data, int count) {
    if (s_fast < 0) {
        s_fast = !getenv("R3V_FAST") || atoi(getenv("R3V_FAST")) != 0;
        s_vcheck = getenv("R3V_VCHECK") && atoi(getenv("R3V_VCHECK"));
    }
    if (!s_fast) return 0;
    int ntri = gl_prim_tris(prim, count);
    if (ntri <= 0) return 1;
    int ntex = gl_batch_for(count, ntri);
    uint64_t t0 = host_time_us();
    xf_prepare();
    vplan_make(vat, ntex);
    if (s_vp.vsize != vertex_size(vat)) {
        static int warned;
        if (!warned++) host_log("fast vertex path: size mismatch for vat %d (%d, want %d)", vat, s_vp.vsize, vertex_size(vat));
        return 0;
    }
    int b = s_glv_n;
    uint8_t *out = s_glv + (size_t)b * GLV_STRIDE(ntex);
    vw_run(data, count, out);
    gx_vwork_us += host_time_us() - t0;
    if (s_vcheck) vfast_check(vat, data, count, out);
    gl_emit_indices(prim, b, count);
    return 1;
}
#endif
