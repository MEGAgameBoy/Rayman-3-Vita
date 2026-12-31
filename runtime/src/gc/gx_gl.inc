/*
 * GPU backend of the GX renderer: OpenGL ES 2.0, so the same code runs on
 * desktop (Mesa through EGL or SDL) and on the PS Vita (vitaGL).
 *
 * Included by gx.c and shares its register state. The CPU still decodes the
 * command stream, transforms and lights vertices (xf_vertex); the GPU
 * rasterises, runs the TEV stages as a generated fragment shader, tests depth
 * and alpha, and blends, all into an EFB framebuffer object.
 *
 * Coordinates: EFB row r is GL row r (no flip), so GL textures uploaded from
 * guest memory, EFB copies and the EFB itself all have row 0 at t = 0. Only
 * presentation flips the picture. A GameCube clockwise front face is then
 * counter-clockwise in GL window coordinates, which is GL's default front.
 */

#ifdef __vita__
#include <vitaGL.h>
#else
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#endif

#define GLC_INLINE inline __attribute__((always_inline))

#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES 0x88F0
#endif


static int s_gl_scale = 1;             /* EFB resolution multiplier */
/* Debug views (R3V_GL_VIEW, or tap the Vita's front screen to cycle):
 * 0 normal, 1 no fog, 2 vertex colour only, 3 texture only, 4 white (coverage),
 * 5 normal without depth test. 2-4 also skip the alpha test and fog. */
static int s_gl_view;
static int s_gl_dirty = 1;
static const char *const s_gl_view_names[6] = { "normal", "no fog", "vertex colour only", "texture only",
                                                "white (coverage)", "no depth test" };
/* Vertex transform on the CPU (default: gx_fast.inc, shared with a worker
 * thread) or on the GPU (R3V_GL_XF=1). On the Vita the GPU path is only kept
 * after the probe has checked it against the CPU path on the first 3D batches
 * (and picked a position fix if the plain shader draws nothing there). It
 * draws right there with the "z clamped" fix, but heavy scenes ran at 10-13
 * fps against 15-20 with the CPU path (device log 2cd099bc): its batches end
 * at every matrix load, its vertex preparation runs on the GX thread alone,
 * and the GPU's per-vertex lighting is not free either. */
static int s_gl_xf = 0;
static uint32_t s_xf_gen = 1;           /* bumped by every XF write */
static int s_xf_check;                  /* R3V_XF_CHECK=1: compare GPU and CPU transform per batch */
static void gl_xf_check(void);
static void gls_reset(void);
static int s_xf_probe;                  /* 3D batches still to examine (0: done) */
static int s_xf_cidx;                   /* variant: indices from client memory, no index buffer */
static int s_xf_fattr;                  /* variant: every attribute as float */
static int s_xf_cvtx;                   /* variant: vertices from client memory, no vertex buffer */
/* GPU-transform draw variants the probe tries, in order of preference:
 * client arrays first (vitaGL copies them to per-frame memory, cheaper than a
 * glBufferData allocation per draw), then buffer objects. */
#define XF_NVAR 5
static const struct { uint8_t cvtx, cidx, fattr; const char *name; } k_xf_var[XF_NVAR] = {
    { 1, 1, 0, "client arrays" }, { 0, 0, 0, "buffer objects" }, { 0, 1, 0, "buffer + client indices" },
    { 0, 0, 1, "buffer, float attributes" }, { 1, 1, 1, "client arrays, float attributes" } };
static int s_probe_n, s_probe_ok[XF_NVAR];
/* Diagnostic stages of the GPU-transform vertex shader, drawn once by the probe
 * to find which step goes wrong on the device: 0 real, 1 attributes only,
 * 2 + position matrix, 3 + projection, 4 real with z = 0, 5 real with constant
 * matrix rows 0-2, 6 real with projection/viewport baked in as constants,
 * 7 real, divided by w in the shader, 8 real reading gl_Position back for the
 * fog depth (the old shader). */
static int s_xf_stage;
#define XF_NSTAGE 13
/* Stages 9-12 are candidate fixes of the position output, tried on the device
 * when the real shader draws nothing there: 9 the whole position negated (same
 * point, opposite sign of w), 10 z clamped to [-|w|, |w|], 11 z rebuilt as
 * (z / w) * w, 12 w made positive (diagnostic only). The probe keeps the first
 * fix whose picture covers the same pixels as the CPU transform's. */
static int s_xf_fix, s_xf_stages_done;
static const char *const k_xf_fix_name[5] = { "none", "negated position", "z clamped to w", "z through z/w", "positive w" };
/* The probe's outcome is kept in xf_probe.txt for the same build, so later
 * starts skip it (a few slow seconds in the first 3D scene). */
static void xf_probe_key(char *k, size_t n) {
    snprintf(k, n, "%s %s %s", __DATE__, __TIME__, getenv("R3V_SHADER_FAST") && atoi(getenv("R3V_SHADER_FAST")) ? "fast" : "full");
}
static void xf_probe_save(int gpu, int fix, int var) {
    char path[300], key[64]; snprintf(path, sizeof path, "%s/xf_probe.txt", host_save_dir()); xf_probe_key(key, sizeof key);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%s\n%d %d %d\n", key, gpu, fix, var); fclose(f); }
}
static int xf_probe_load(int *gpu, int *fix, int *var) {
    char path[300], key[64], line[96]; snprintf(path, sizeof path, "%s/xf_probe.txt", host_save_dir()); xf_probe_key(key, sizeof key);
    FILE *f = fopen(path, "r"); int ok = 0;
    if (!f) return 0;
    if (fgets(line, sizeof line, f) && !strncmp(line, key, strlen(key)) && line[strlen(key)] == '\n' && fscanf(f, "%d %d %d", gpu, fix, var) == 3)
        ok = *var >= 0 && *var < XF_NVAR && *fix >= 0 && *fix <= 3;
    fclose(f);
    return ok;
}
static const char *xf_fix_code(int k) {
    switch (k) {
    case 1: return "  gp = -gp;\n";
    case 2: return "  gp.z = clamp(gp.z, -abs(gp.w), abs(gp.w));\n";
    case 3: return "  gp.z = (gp.z / gp.w) * gp.w;\n";
    case 4: return "  gp.w = abs(gp.w);\n";
    }
    return "";
}
static GLuint s_efb_fbo, s_efb_tex, s_efb_depth;
static int s_glw, s_glh;               /* EFB size in GL pixels */
static GLuint s_vbo, s_quad_vbo;
static GLuint s_blit_prog;             /* textured quad: presentation and copies */
static GLint  s_blit_u_tex, s_blit_u_mode;

static void gl_check(const char *where) {
    GLenum e = glGetError();
    static int n;
    if (e != GL_NO_ERROR && n++ < 20) host_log("GL error %04x at %s", (unsigned)e, where);
}

static GLuint gl_compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]; GLsizei n = 0;
        glGetShaderInfoLog(s, sizeof log, &n, log);
        host_log("GL: shader compile failed: %.*s\n%s", (int)n, log, src);
    }
    return s;
}

static GLuint gl_link(const char *vs, const char *fs, int ntex) {
    GLuint p = glCreateProgram();
    GLuint v = gl_compile(GL_VERTEX_SHADER, vs), f = gl_compile(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "a_pos");
    glBindAttribLocation(p, 1, "a_c0");
    glBindAttribLocation(p, 2, "a_c1");
    if (ntex >= 0) {                                     /* CPU transform: GL-ready texcoords */
        static const char *tn[8] = { "a_t0", "a_t1", "a_t2", "a_t3", "a_t4", "a_t5", "a_t6", "a_t7" };
        for (int i = 0; i < ntex; i++) glBindAttribLocation(p, (GLuint)(3 + i), tn[i]);
    } else {                                             /* GPU transform: raw attributes */
        static const char *xn[8] = { "a_x0", "a_x1", "a_x2", "a_x3", "a_x4", "a_x5", "a_x6", "a_x7" };
        glBindAttribLocation(p, 3, "a_nrm");
        glBindAttribLocation(p, 4, "a_i0");
        glBindAttribLocation(p, 5, "a_i1");
        glBindAttribLocation(p, 6, "a_i2");
        for (int i = 0; i < 8; i++) glBindAttribLocation(p, (GLuint)(7 + i), xn[i]);
    }
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048]; GLsizei n = 0;
        glGetProgramInfoLog(p, sizeof log, &n, log);
        host_log("GL: program link failed: %.*s", (int)n, log);
    }
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

/* ------------------------------------------------------------ shader text */

typedef struct { char *s; int n, cap; } sbuf;

static void sb_add(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_add(sbuf *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(b->s ? b->s + b->n : NULL, b->s ? (size_t)(b->cap - b->n) : 0, fmt, ap);
        va_end(ap);
        if (b->s && b->n + k < b->cap) { b->n += k; return; }
        b->cap = (b->cap ? b->cap * 2 : 4096) + k;
        b->s = (char *)realloc(b->s, (size_t)b->cap);
    }
}

/* ------------------------------------------------------------ TEV programs */

#define TEV_KEY_WORDS 100
typedef struct {
    uint32_t key[TEV_KEY_WORDS];
    uint32_t hash;
    GLuint prog;
    GLint u_reg, u_k, u_aref, u_fog, u_fogcol, u_dsta;
    GLint u_m, u_n, u_lc, u_lp, u_mat, u_amb, u_proj, u_vp;   /* GPU transform */
    uint32_t xf_gen;                                         /* XF state last uploaded */
    int used;
} tev_prog;
#define TEV_PROGS 512
static tev_prog s_progs[TEV_PROGS];

static int efb_has_alpha(void) { return (s_bp[0x43] & 7) == 1; }   /* RGBA6_Z24 */

/* The EFB's alpha as a shadow counter. The game draws characters' shadows with it:
 * every frame starts with alpha 127 everywhere (a quad over the whole screen that
 * writes a constant alpha, GXSetDstAlpha); the characters write a constant 0, so they
 * don't shade themselves; the front faces of the shadow volumes add 4 and the back
 * faces subtract 4; a quad with the logic operation AND and alpha 128 leaves 128
 * where a surface is inside a volume and 0 elsewhere; and a last one darkens the
 * picture by that alpha. (Without the constant and the AND, the last quad halved
 * the brightness of everything, and no shadow showed.) The hardware's alpha has 6
 * bits: 127 is 31 steps, and one front face makes it 32.
 *
 * Here the stencil buffer counts those steps: a constant alpha is a stencil value, the
 * volumes only change the stencil (no pixel is shaded, which is what counts on the
 * Vita's GPU), the AND is a comparison with 32 when the last quad is drawn, and that
 * quad only touches the pixels in shadow. */
enum { SH_NONE, SH_CONST, SH_COUNT, SH_AND, SH_DARKEN };
static int s_sh_anded;                                   /* the AND was made since the last alpha written */
static int dst_alpha_const(void) {                       /* the constant that replaces the alpha written, or -1 */
    return efb_has_alpha() && ((s_bp[0x41] >> 4) & 1) && ((s_bp[0x42] >> 8) & 1) ? (int)(s_bp[0x42] & 0xFC) : -1;
}
/* the alpha of a one-stage TEV that only passes a register or a constant on, or -1 */
static int tev_reg_alpha(void) {
    uint32_t e = s_bp[0xC1];
    if ((s_bp[0x00] >> 10) & 15) return -1;
    if (((e >> 7) & 7) != 7 || ((e >> 16) & 0xF) != 8 || ((e >> 20) & 3)) return -1;    /* c = 0: a + d; clamped, no bias or scale */
    int a = (int)((e >> 13) & 7), d = (int)((e >> 4) & 7), v = 0;
    for (int k = 0; k < 2; k++) {
        int x = k ? d : a;
        if (x < 4) v += s_tevreg_init[x].a;
        else if (x != 7) return -1;
    }
    return v < 0 ? 0 : v > 255 ? 255 : v;
}
static int shadow_op(void) {
    uint32_t cm = s_bp[0x41];
    int blend = cm & 1, cupd = (int)((cm >> 3) & 1), aupd = (int)((cm >> 4) & 1), srcf = (int)((cm >> 8) & 7), dstf = (int)((cm >> 5) & 7);
    if (!efb_has_alpha()) return SH_NONE;
    if (dst_alpha_const() >= 0) return SH_CONST;
    if ((cm & 0xF01Bu) == 0x1012u) return SH_AND;
    if (blend && !cupd && aupd && srcf == 1 && dstf == 1 && tev_reg_alpha() == 4) return SH_COUNT;
    if (s_sh_anded && blend && !aupd && srcf == 6 && dstf == 7 && !((cm >> 11) & 1)) return SH_DARKEN;
    return SH_NONE;
}
/* the shader's alpha is a uniform: the constant to write, or the shadows' darkness */
static int shadow_alpha(void) {
    int op = shadow_op(), cupd = (int)((s_bp[0x41] >> 3) & 1);
    if (op == SH_DARKEN) return 128;
    return op == SH_CONST && !((s_bp[0x41] & 1) && cupd) ? dst_alpha_const() : -1;
}

/* everything the generated shader depends on (not the colour values) */
static int tev_key(uint32_t *k) {
    int n = 0;
    uint32_t gm = s_bp[0x00];
    int nst = (int)((gm >> 10) & 15) + 1;
    k[n++] = gm & 0x3C7F;                                /* stages, texgens, channels */
    for (int s = 0; s < nst; s++) {
        k[n++] = s_bp[0xC0 + 2 * s] & 0xFFFFFF;
        k[n++] = s_bp[0xC1 + 2 * s] & 0xFFFFFF;
        k[n++] = (s_bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0xFFF;
        k[n++] = (s_bp[0xF6 + s / 2] >> ((s & 1) * 10 + 4)) & 0x3FF;
    }
    uint32_t sw = 0;                                     /* swap tables */
    for (int i = 0; i < 8; i++) sw |= (s_bp[0xF6 + i] & 15) << (4 * i);
    k[n++] = sw;
    k[n++] = (s_bp[0xF3] >> 16) & 0xFF;                  /* alpha compare functions + logic */
    k[n++] = ((s_bp[0xF1] >> 20) & 15) | (shadow_alpha() >= 0 ? 16u : 0);   /* fog: projection + function; constant alpha */
    k[n++] = (uint32_t)s_gl_xf;
    k[n++] = (uint32_t)s_gl_view;
    k[n++] = (uint32_t)s_xf_stage | (uint32_t)s_xf_fix << 8;
    if (s_gl_xf) {                                       /* vertex shader: XF configuration */
        k[n++] = s_xf[0x1009] & 3;
        for (int i = 0; i < 4; i++) k[n++] = s_xf[0x100E + i] & 0x7FFF;
        k[n++] = s_xf[0x103F] & 15;
        for (int i = 0; i < 8; i++) k[n++] = s_xf[0x1040 + i] & 0xFFFFFF;
        k[n++] = s_xf[0x1026] ? 1 : 0;
    }
    while (n < TEV_KEY_WORDS) k[n++] = 0;
    return n;
}

static const char *swz(int table, int which /* 0 ras, 1 tex */) {
    (void)which;
    /* swap table i: KSEL[2i] bits 0-1 R, 2-3 G; KSEL[2i+1] bits 0-1 B, 2-3 A */
    static char out[4][6];
    static int slot;
    uint32_t a = s_bp[0xF6 + 2 * table], b = s_bp[0xF7 + 2 * table];
    int sel[4] = { (int)(a & 3), (int)((a >> 2) & 3), (int)(b & 3), (int)((b >> 2) & 3) };
    char *o = out[slot];
    slot = (slot + 1) & 3;
    for (int i = 0; i < 4; i++) o[i] = "rgba"[sel[i]];
    o[4] = 0;
    return o;
}

static const char *konst_c(int sel) {
    static char buf[8][32];
    static int slot;
    char *o = buf[slot++ & 7];
    static const char *fixed[8] = { "1.0", "0.875", "0.75", "0.625", "0.5", "0.375", "0.25", "0.125" };
    if (sel < 8) { snprintf(o, 32, "vec3(%s)", fixed[sel]); return o; }
    if (sel < 12) { snprintf(o, 32, "u_k[%d].rgb", sel - 8); return o; }
    if (sel < 16) { snprintf(o, 32, "u_k[%d].rgb", sel - 12); return o; }
    snprintf(o, 32, "u_k[%d].%c%c%c", (sel - 16) & 3, "rgba"[(sel - 16) / 4], "rgba"[(sel - 16) / 4], "rgba"[(sel - 16) / 4]);
    return o;
}

static const char *konst_a(int sel) {
    static char buf[8][32];
    static int slot;
    char *o = buf[slot++ & 7];
    static const char *fixed[8] = { "1.0", "0.875", "0.75", "0.625", "0.5", "0.375", "0.25", "0.125" };
    if (sel < 8) { snprintf(o, 32, "%s", fixed[sel]); return o; }
    if (sel < 16) { snprintf(o, 32, "u_k[%d].a", sel & 3); return o; }
    snprintf(o, 32, "u_k[%d].%c", (sel - 16) & 3, "rgba"[(sel - 16) / 4]);
    return o;
}

static const char *s_reg_name[4] = { "rP", "r0", "r1", "r2" };

/* ------------------------------------------------------------ GPU transform */

/* Vertex shader doing what xf_vertex does on the CPU: position and normal
 * matrices (indexed per vertex), projection, the two colour channels with the
 * same lighting model, texture coordinate generation, and the GameCube
 * viewport folded into GL clip space. XF memory goes in as uniforms:
 * u_m = 0x000-0x0FF (position/texture matrix rows), u_n = 0x400-0x45F
 * (normal matrix rows of 3), lights, channel colours, projection, viewport. */

static int xf_needs_normal(void) {
    for (int ch = 0; ch < 2; ch++) if ((s_xf[0x100E + ch] | s_xf[0x1010 + ch]) & 2) return 1;
    int ntg = (int)(s_xf[0x103F] & 15);
    for (int t = 0; t < ntg && t < 8; t++) {
        uint32_t tg = s_xf[0x1040 + t];
        if (((tg >> 7) & 31) == 1 || ((tg >> 4) & 7) == 1) return 1;
    }
    return 0;
}

/* raw texture coordinates the texgens read (a_x0 .. a_x{n-1}) */
static int xf_raw_texcoords(int ntex) {
    int ntg = (int)(s_xf[0x103F] & 15), n = 0;
    for (int t = 0; t < ntg && t < 8 && t < ntex; t++) {
        uint32_t tg = s_xf[0x1040 + t];
        int src = (int)((tg >> 7) & 31), type = (int)((tg >> 4) & 7);
        (void)type;
        if (src >= 5 && src <= 12 && src - 4 > n) n = src - 4;
    }
    return n;
}

/* Fog depth travels as a varying: gl_FragCoord.z is not the GL window depth
 * on every GLES implementation (vitaGL maps gl_FragCoord to WPOS). Passing
 * clip z and w, both perspective-interpolated, and dividing per fragment
 * gives exactly the screen-linear window depth. Out of interpolators with 8
 * texture coordinates: fall back to gl_FragCoord there. */
static int s_fog_vary;

static void sb_replace(sbuf *b, const char *from, const char *to) {
    char *src = b->s; if (!src) return;
    sbuf o = { 0, 0, 0 };
    size_t fl = strlen(from);
    const char *p = src, *q;
    while ((q = strstr(p, from))) { sb_add(&o, "%.*s%s", (int)(q - p), p, to); p = q + fl; }
    sb_add(&o, "%s", p);
    free(src); *b = o;
}

static const char *const k_gp_line = "c.z * u_vp[1].x + c.w * u_vp[1].y - c.w, c.w);\n";
static void xf_fix_patch(sbuf *vs, int kind) {
    char rep[400]; snprintf(rep, sizeof rep, "%s%s", k_gp_line, xf_fix_code(kind));
    sb_replace(vs, k_gp_line, rep);
}
static void xf_stage_patch(sbuf *vs) {
    static const char *gp = k_gp_line;
    if (s_xf_stage >= 9) { xf_fix_patch(vs, s_xf_stage - 8); return; }
    if (s_xf_stage == 8) { sb_replace(vs, "v_zw = gp.zw;", "v_zw = gl_Position.zw;"); return; }   /* the old read-back */
    char add[600] = "";
    switch (s_xf_stage) {
    case 1: snprintf(add, sizeof add, "  gp = vec4(fract(a_pos.x * 0.013) * 1.6 - 0.8, fract(a_pos.y * 0.017) * 1.6 - 0.8, 0.0, 1.0);\n"); break;
    case 2: snprintf(add, sizeof add, "  gp = vec4(v.x / (abs(v.z) + 1.0), v.y / (abs(v.z) + 1.0), 0.0, 1.0);\n"); break;
    case 3: snprintf(add, sizeof add, "  gp = vec4(c.x / max(abs(c.w), 0.001), c.y / max(abs(c.w), 0.001), 0.0, 1.0);\n"); break;
    case 4: snprintf(add, sizeof add, "  gp.z = 0.0;\n"); break;
    case 5:
        sb_replace(vs, "u_m[pm]", "u_m[0]"); sb_replace(vs, "u_m[pm + 1]", "u_m[1]"); sb_replace(vs, "u_m[pm + 2]", "u_m[2]");
        return;
    case 6: {
        float pr[6], vp[6];
        for (int i = 0; i < 6; i++) pr[i] = xf_f(0x1020u + (uint32_t)i);
        float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
        vp[0] = 2.f * wd / EFB_W; vp[1] = 2.f * (xo - 342.f) / EFB_W; vp[2] = 2.f * ht / EFB_H; vp[3] = 2.f * (yo - 342.f) / EFB_H;
        vp[4] = 2.f * zr / 16777215.f; vp[5] = 2.f * fz / 16777215.f;
        char decl[600];
        snprintf(decl, sizeof decl, "void main() {\n  vec4 k_proj[2]; k_proj[0] = vec4(%.9g, %.9g, %.9g, %.9g); k_proj[1] = vec4(%.9g, %.9g, 0.0, 0.0);\n"
                 "  vec4 k_vp[2]; k_vp[0] = vec4(%.9g, %.9g, %.9g, %.9g); k_vp[1] = vec4(%.9g, %.9g, 0.0, 0.0);\n",
                 pr[0], pr[1], pr[2], pr[3], pr[4], pr[5], vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]);
        sb_replace(vs, "u_proj[0].", "k_proj[0]."); sb_replace(vs, "u_proj[1].", "k_proj[1].");
        sb_replace(vs, "u_vp[0].", "k_vp[0]."); sb_replace(vs, "u_vp[1].", "k_vp[1].");
        sb_replace(vs, "void main() {\n", decl);
        return;
    }
    case 7: snprintf(add, sizeof add, "  gp = vec4(gp.xyz / gp.w, 1.0);\n"); break;
    default: return;
    }
    char rep[800]; snprintf(rep, sizeof rep, "%s%s", gp, add);
    sb_replace(vs, gp, rep);
}

static void gen_xf_vs(sbuf *vs, int ntex) {
    int ntg = (int)(s_xf[0x103F] & 15);
    if (ntg > 8) ntg = 8;
    int ncol = (int)(s_xf[0x1009] & 3);
    int nch = ncol ? ncol : 2;
    int persp = s_xf[0x1026] == 0;
    int need_n = xf_needs_normal();
    sb_add(vs, "attribute vec3 a_pos;\nattribute vec3 a_nrm;\nattribute vec4 a_c0;\nattribute vec4 a_c1;\n"
               "attribute vec4 a_i0;\nattribute vec4 a_i1;\nattribute vec4 a_i2;\n");
    int ntx = xf_raw_texcoords(ntex);
    for (int i = 0; i < ntx; i++) sb_add(vs, "attribute vec2 a_x%d;\n", i);
    sb_add(vs, "uniform vec4 u_m[64];\nuniform vec4 u_n[32];\nuniform vec4 u_lc[8];\nuniform vec4 u_lp[8];\n"
               "uniform vec4 u_mat[2];\nuniform vec4 u_amb[2];\nuniform vec4 u_proj[2];\nuniform vec4 u_vp[2];\n");
    sb_add(vs, "varying vec4 v_c0;\nvarying vec4 v_c1;\n");
    for (int i = 0; i < ntex; i++) sb_add(vs, "varying vec3 v_t%d;\n", i);
    if (s_fog_vary) sb_add(vs, "varying vec2 v_zw;\n");
    sb_add(vs, "void main() {\n"
               "  int pm = int(floor(min(a_i0.x, 61.0) + 0.5));\n"
               "  vec4 P = vec4(a_pos, 1.0);\n"
               "  vec3 v = vec3(dot(u_m[pm], P), dot(u_m[pm + 1], P), dot(u_m[pm + 2], P));\n");
    if (persp) sb_add(vs, "  vec4 c = vec4(u_proj[0].x * v.x + u_proj[0].y * v.z, u_proj[0].z * v.y + u_proj[0].w * v.z, u_proj[1].x * v.z + u_proj[1].y, -v.z);\n");
    else sb_add(vs, "  vec4 c = vec4(u_proj[0].x * v.x + u_proj[0].y, u_proj[0].z * v.y + u_proj[0].w, u_proj[1].x * v.z + u_proj[1].y, 1.0);\n");
    /* the position goes through a temporary: reading gl_Position back (for the fog
     * depth) broke the position output on the Vita's GPU */
    sb_add(vs, "  vec4 gp = vec4(c.x * u_vp[0].x + c.w * u_vp[0].y - c.w, c.y * u_vp[0].z + c.w * u_vp[0].w - c.w,\n"
               "                 c.z * u_vp[1].x + c.w * u_vp[1].y - c.w, c.w);\n"
               "  gl_Position = gp;\n");
    if (need_n)
        sb_add(vs, "  int ni = int(min(mod(floor(a_i0.x + 0.5), 32.0), 29.0));\n"
                   "  vec3 n = vec3(dot(u_n[ni].xyz, a_nrm), dot(u_n[ni + 1].xyz, a_nrm), dot(u_n[ni + 2].xyz, a_nrm));\n"
                   "  float nl = length(n);\n  if (nl > 0.0) n = n / nl;\n");
    else sb_add(vs, "  vec3 n = vec3(0.0, 0.0, 1.0);\n");
    sb_add(vs, "  vec3 lp; float ll; float d;\n");
    for (int ch = 0; ch < 2; ch++) {
        if (ch >= nch) { sb_add(vs, "  v_c%d = vec4(0.0);\n", ch); continue; }
        sb_add(vs, "  vec4 out%d;\n", ch);
        for (int comp = 0; comp < 2; comp++) {
            uint32_t ctl = comp ? s_xf[0x1010 + ch] : s_xf[0x100E + ch];
            const char *mat = (ctl & 1) ? (ch ? "a_c1" : "a_c0") : (ch ? "u_mat[1]" : "u_mat[0]");
            const char *amb = (ctl & 0x40) ? (ch ? "a_c1" : "a_c0") : (ch ? "u_amb[1]" : "u_amb[0]");
            const char *sw = comp ? "a" : "rgb";
            if (ctl & 2) {
                sb_add(vs, "  { vec4 lit = %s;\n", amb);
                uint32_t mask = ((ctl >> 2) & 15) | (((ctl >> 11) & 15) << 4);
                int df = (int)((ctl >> 7) & 3);
                for (int L = 0; L < 8; L++) if (mask & (1u << L)) {
                    sb_add(vs, "    lp = u_lp[%d].xyz - v; ll = length(lp); d = ll > 0.0 ? dot(lp, n) / ll : 0.0;\n", L);
                    if (df == 0) sb_add(vs, "    d = 1.0;\n");
                    else if (df == 1) sb_add(vs, "    d = abs(d);\n");
                    sb_add(vs, "    lit += u_lc[%d] * max(d, 0.0);\n", L);
                }
                sb_add(vs, "    out%d.%s = (%s * min(lit, vec4(1.0))).%s; }\n", ch, sw, mat, sw);
            } else sb_add(vs, "  out%d.%s = %s.%s;\n", ch, sw, mat, sw);
        }
        sb_add(vs, "  v_c%d = out%d;\n", ch, ch);
    }
    static const char *ti[8] = { "a_i0.y", "a_i0.z", "a_i0.w", "a_i1.x", "a_i1.y", "a_i1.z", "a_i1.w", "a_i2.x" };
    for (int t = 0; t < ntex; t++) {
        if (t >= ntg) { sb_add(vs, "  v_t%d = vec3(0.0, 0.0, 1.0);\n", t); continue; }
        uint32_t tg = s_xf[0x1040 + t];
        int proj = (int)((tg >> 1) & 1), src = (int)((tg >> 7) & 31), type = (int)((tg >> 4) & 7);
        const char *in;
        char inb[48];
        if (src == 0) in = "vec4(a_pos, 1.0)";
        else if (src == 1) in = "vec4(a_nrm, 1.0)";
        else if (src >= 5 && src <= 12) { snprintf(inb, sizeof inb, "vec4(a_x%d, 1.0, 1.0)", src - 5); in = inb; }
        else if (src == 2) in = "vec4(a_c0.xy, 1.0, 1.0)";
        else if (src == 3) in = "vec4(a_c1.xy, 1.0, 1.0)";
        else in = "vec4(0.0, 0.0, 1.0, 1.0)";
        if (type == 2 || type == 3) { sb_add(vs, "  v_t%d = vec3((%s).xy, 1.0);\n", t, in); continue; }
        sb_add(vs, "  { vec4 tin = %s; float tm = %s;\n", in, ti[t]);
        sb_add(vs, "    if (tm > 59.5) v_t%d = vec3(tin.xy, 1.0);\n"
                   "    else { int r = int(floor(min(tm, 61.0) + 0.5));\n"
                   "      float q = %s;\n"
                   "      v_t%d = vec3(dot(u_m[r], tin), dot(u_m[r + 1], tin), q == 0.0 ? 1.0 : q); } }\n",
               t, proj ? "dot(u_m[r + 2], tin)" : "1.0", t);
    }
    if (s_fog_vary) sb_add(vs, "  v_zw = gp.zw;\n");
    sb_add(vs, "}\n");
    {   static int simbreak = -1;                         /* R3V_XF_SIMBREAK=1: negate the position, to test the probe's fixes */
        if (simbreak < 0) simbreak = getenv("R3V_XF_SIMBREAK") ? atoi(getenv("R3V_XF_SIMBREAK")) : 0;
        if (simbreak) sb_replace(vs, "vec4 gp = vec4(", "vec4 gp = -vec4("); }
}

static void gen_tev(sbuf *vs, sbuf *fs, int *ntex_out) {
    uint32_t gm = s_bp[0x00];
    int nst = (int)((gm >> 10) & 15) + 1, ntex = (int)(gm & 15);
    if (ntex > 8) ntex = 8;
    *ntex_out = ntex;
    int fsel = (int)((s_bp[0xF1] >> 21) & 7);
    static int fog_fragcoord = -1;                       /* R3V_FOG_FRAGCOORD=1: old path, for A/B tests */
    if (fog_fragcoord < 0) fog_fragcoord = getenv("R3V_FOG_FRAGCOORD") && atoi(getenv("R3V_FOG_FRAGCOORD"));
    s_fog_vary = fsel >= 2 && ntex < 8 && !fog_fragcoord;
    if (s_gl_xf) { gen_xf_vs(vs, ntex); if (s_xf_stage) xf_stage_patch(vs); else if (s_xf_fix) xf_fix_patch(vs, s_xf_fix); }
    else {
        /* vertex shader: positions arrive in GL clip space from the CPU */
        sb_add(vs, "attribute vec4 a_pos;\nattribute vec4 a_c0;\nattribute vec4 a_c1;\n");
        for (int i = 0; i < ntex; i++) sb_add(vs, "attribute vec3 a_t%d;\n", i);
        sb_add(vs, "varying vec4 v_c0;\nvarying vec4 v_c1;\n");
        for (int i = 0; i < ntex; i++) sb_add(vs, "varying vec3 v_t%d;\n", i);
        if (s_fog_vary) sb_add(vs, "varying vec2 v_zw;\n");
        sb_add(vs, "void main() {\n  gl_Position = a_pos;\n  v_c0 = a_c0;\n  v_c1 = a_c1;\n");
        for (int i = 0; i < ntex; i++) sb_add(vs, "  v_t%d = a_t%d;\n", i, i);
        if (s_fog_vary) sb_add(vs, "  v_zw = a_pos.zw;\n");
        sb_add(vs, "}\n");
    }

    sb_add(fs, "precision highp float;\nvarying vec4 v_c0;\nvarying vec4 v_c1;\n");
    for (int i = 0; i < ntex; i++) sb_add(fs, "varying vec3 v_t%d;\n", i);
    if (s_fog_vary) sb_add(fs, "varying vec2 v_zw;\n");
    int maps = 0;
    for (int s = 0; s < nst; s++) {
        uint32_t o = (s_bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0xFFF;
        if ((o >> 6) & 1) maps |= 1 << (o & 7);
    }
    for (int m = 0; m < 8; m++) if (maps & (1 << m)) sb_add(fs, "uniform sampler2D u_s%d;\n", m);
    sb_add(fs, "uniform vec4 u_reg[4];\nuniform vec4 u_k[4];\nuniform vec2 u_aref;\nuniform vec4 u_fog;\nuniform vec3 u_fogcol;\n");
    if (shadow_alpha() >= 0) sb_add(fs, "uniform float u_dsta;\n");
    sb_add(fs, "void main() {\n  vec4 rP = u_reg[0], r0 = u_reg[1], r1 = u_reg[2], r2 = u_reg[3];\n"
               "  vec4 t = vec4(1.0), ras = vec4(0.0);\n  vec3 ca, cb, cc, cd, cr;\n  float aa, ab, ac, ad, ar;\n");
    for (int s = 0; s < nst; s++) {
        uint32_t cenv = s_bp[0xC0 + 2 * s], aenv = s_bp[0xC1 + 2 * s];
        uint32_t o = (s_bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0xFFF;
        int map = (int)(o & 7), tc = (int)((o >> 3) & 7), en = (int)((o >> 6) & 1), chan = (int)((o >> 7) & 7);
        uint32_t ksel = s_bp[0xF6 + s / 2] >> ((s & 1) * 10);
        int kc = (int)((ksel >> 4) & 31), ka = (int)((ksel >> 9) & 31);
        int rswap = (int)(aenv & 3), tswap = (int)((aenv >> 2) & 3);
        sb_add(fs, "  // stage %d\n", s);
        if (en && tc < ntex) sb_add(fs, "  t = texture2D(u_s%d, v_t%d.xy / v_t%d.z).%s;\n", map, tc, tc, swz(tswap, 1));
        else if (en) sb_add(fs, "  t = texture2D(u_s%d, vec2(0.0)).%s;\n", map, swz(tswap, 1));
        else sb_add(fs, "  t = vec4(1.0);\n");
        if (chan == 0) sb_add(fs, "  ras = v_c0.%s;\n", swz(rswap, 0));
        else if (chan == 1) sb_add(fs, "  ras = v_c1.%s;\n", swz(rswap, 0));
        else sb_add(fs, "  ras = vec4(0.0);\n");
        /* colour */
        const char *kcs = konst_c(kc);
        char in[4][48];
        for (int k = 0; k < 4; k++) {
            int sel = (int)((cenv >> (12 - 4 * k)) & 15);
            static const char *nm[16] = { "rP.rgb", "rP.aaa", "r0.rgb", "r0.aaa", "r1.rgb", "r1.aaa", "r2.rgb", "r2.aaa",
                                          "t.rgb", "t.aaa", "ras.rgb", "ras.aaa", "vec3(1.0)", "vec3(0.5)", "", "vec3(0.0)" };
            snprintf(in[k], sizeof in[k], "%s", sel == 14 ? kcs : nm[sel]);
        }
        int cbias = (int)((cenv >> 16) & 3), csub = (int)((cenv >> 18) & 1), cclamp = (int)((cenv >> 19) & 1);
        int cscale = (int)((cenv >> 20) & 3), cdest = (int)((cenv >> 22) & 3);
        if (s == nst - 1) cdest = 0;                     /* the last stage always lands in PREV */
        sb_add(fs, "  ca = clamp(%s, 0.0, 1.0); cb = clamp(%s, 0.0, 1.0); cc = clamp(%s, 0.0, 1.0); cd = %s;\n",
               in[0], in[1], in[2], in[3]);
        if (cbias == 3) {
            int op = (cscale << 1) | csub;
            static const char *cmp[8] = {
                "(ca.r > cb.r + 0.001)", "(abs(ca.r - cb.r) < 0.002)",
                "(dot(ca.rg, vec2(1.0, 256.0)) > dot(cb.rg, vec2(1.0, 256.0)) + 0.001)",
                "(abs(dot(ca.rg, vec2(1.0, 256.0)) - dot(cb.rg, vec2(1.0, 256.0))) < 0.002)",
                "(dot(ca, vec3(1.0, 256.0, 65536.0)) > dot(cb, vec3(1.0, 256.0, 65536.0)) + 0.001)",
                "(abs(dot(ca, vec3(1.0, 256.0, 65536.0)) - dot(cb, vec3(1.0, 256.0, 65536.0))) < 0.002)",
                "", "" };
            if (op < 6) sb_add(fs, "  cr = cd + (%s ? cc : vec3(0.0));\n", cmp[op]);
            else if (op == 6) sb_add(fs, "  cr = cd + cc * step(cb + 0.001, ca);\n");
            else sb_add(fs, "  cr = cd + cc * (vec3(1.0) - step(0.002, abs(ca - cb)));\n");
        } else {
            static const char *bias[3] = { "", " + 0.5", " - 0.5" };
            static const char *scale[4] = { "", " * 2.0", " * 4.0", " * 0.5" };
            sb_add(fs, "  cr = (cd %s mix(ca, cb, cc)%s)%s;\n", csub ? "-" : "+", bias[cbias], scale[cscale]);
        }
        sb_add(fs, "  %s.rgb = clamp(cr, %s);\n", s_reg_name[cdest], cclamp ? "0.0, 1.0" : "-4.0, 4.0");
        /* alpha */
        const char *kas = konst_a(ka);
        char ain[4][40];
        for (int k = 0; k < 4; k++) {
            int sel = (int)((aenv >> (13 - 3 * k)) & 7);
            static const char *nm[8] = { "rP.a", "r0.a", "r1.a", "r2.a", "t.a", "ras.a", "", "0.0" };
            snprintf(ain[k], sizeof ain[k], "%s", sel == 6 ? kas : nm[sel]);
        }
        int abias = (int)((aenv >> 16) & 3), asub = (int)((aenv >> 18) & 1), aclamp = (int)((aenv >> 19) & 1);
        int ascale = (int)((aenv >> 20) & 3), adest = (int)((aenv >> 22) & 3);
        if (s == nst - 1) adest = 0;
        sb_add(fs, "  aa = clamp(%s, 0.0, 1.0); ab = clamp(%s, 0.0, 1.0); ac = clamp(%s, 0.0, 1.0); ad = %s;\n",
               ain[0], ain[1], ain[2], ain[3]);
        if (abias == 3) {
            int op = (ascale << 1) | asub;
            if (op == 6) sb_add(fs, "  ar = ad + (aa > ab + 0.001 ? ac : 0.0);\n");
            else if (op == 7) sb_add(fs, "  ar = ad + (abs(aa - ab) < 0.002 ? ac : 0.0);\n");
            else sb_add(fs, "  ar = ad + (ca.r > cb.r + 0.001 ? ac : 0.0);\n");   /* rare: colour compares */
        } else {
            static const char *bias[3] = { "", " + 0.5", " - 0.5" };
            static const char *scale[4] = { "", " * 2.0", " * 4.0", " * 0.5" };
            sb_add(fs, "  ar = (ad %s mix(aa, ab, ac)%s)%s;\n", asub ? "-" : "+", bias[abias], scale[ascale]);
        }
        sb_add(fs, "  %s.a = clamp(ar, %s);\n", s_reg_name[adest], aclamp ? "0.0, 1.0" : "-4.0, 4.0");
    }
    sb_add(fs, "  vec4 outc = clamp(rP, 0.0, 1.0);\n");
    if (s_gl_view >= 2 && s_gl_view <= 4) {
        static const char *dv[5] = { "", "", "vec4(v_c0.rgb, 1.0)", "vec4(t.rgb, 1.0)", "vec4(1.0)" };
        sb_add(fs, "  gl_FragColor = %s;\n}\n", dv[s_gl_view]);
        return;
    }
    /* alpha test, in the 8-bit domain like the hardware */
    uint32_t ac = s_bp[0xF3];
    int c0 = (int)((ac >> 16) & 7), c1 = (int)((ac >> 19) & 7), logic = (int)((ac >> 22) & 3);
    static const char *cmp[8] = { "false", "(a8 < u_aref.x)", "(a8 == u_aref.x)", "(a8 <= u_aref.x)",
                                  "(a8 > u_aref.x)", "(a8 != u_aref.x)", "(a8 >= u_aref.x)", "true" };
    static const char *cmp1[8] = { "false", "(a8 < u_aref.y)", "(a8 == u_aref.y)", "(a8 <= u_aref.y)",
                                   "(a8 > u_aref.y)", "(a8 != u_aref.y)", "(a8 >= u_aref.y)", "true" };
    if (!(c0 == 7 && c1 == 7 && logic == 0)) {
        static const char *lg[4] = { "&&", "||", "!=", "==" };
        sb_add(fs, "  float a8 = floor(outc.a * 255.0 + 0.5);\n  if (!(%s %s %s)) discard;\n", cmp[c0], lg[logic], cmp1[c1]);
    }
    /* fog: from the 24-bit window depth, as the hardware computes it
     * (u_fog = A, C, B magnitude, B shift) */
    uint32_t f3 = s_bp[0xF1];
    int proj = (int)((f3 >> 20) & 1);
    if (fsel >= 2 && s_gl_view != 1) {
        if (s_fog_vary) sb_add(fs, "  float zc = floor(clamp(v_zw.x / v_zw.y * 0.5 + 0.5, 0.0, 1.0) * 16777215.0 + 0.5);\n");
        else sb_add(fs, "  float zc = floor(gl_FragCoord.z * 16777215.0 + 0.5);\n");
        if (!proj) sb_add(fs, "  float ze = u_fog.x * 16777216.0 / (u_fog.z - floor(zc / exp2(u_fog.w)));\n");
        else sb_add(fs, "  float ze = u_fog.x * zc / 16777216.0;\n");
        sb_add(fs, "  float fog = clamp(ze - u_fog.y, 0.0, 1.0);\n");
        if (fsel == 4) sb_add(fs, "  fog = 1.0 - exp2(-8.0 * fog);\n");
        else if (fsel == 5) sb_add(fs, "  fog = 1.0 - exp2(-8.0 * fog * fog);\n");
        else if (fsel == 6) sb_add(fs, "  fog = exp2(-8.0 * (1.0 - fog));\n");
        else if (fsel == 7) sb_add(fs, "  fog = exp2(-8.0 * (1.0 - fog) * (1.0 - fog));\n");
        sb_add(fs, "  outc.rgb = mix(outc.rgb, u_fogcol, fog);\n");
    }
    if (shadow_alpha() >= 0) sb_add(fs, "  outc.a = u_dsta;\n");
    sb_add(fs, "  gl_FragColor = outc;\n}\n");
}

static tev_prog *tev_program(void) {
    uint32_t key[TEV_KEY_WORDS];
    tev_key(key);
    uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < TEV_KEY_WORDS; i++) h = (h ^ key[i]) * 0x01000193u;
    int slot = (int)(h % TEV_PROGS);
    for (int probe = 0; probe < TEV_PROGS; probe++) {
        tev_prog *p = &s_progs[(slot + probe) % TEV_PROGS];
        if (!p->used) break;
        if (p->hash == h && !memcmp(p->key, key, sizeof key)) return p;
    }
    tev_prog *p = NULL;
    for (int probe = 0; probe < TEV_PROGS && !p; probe++)
        if (!s_progs[(slot + probe) % TEV_PROGS].used) p = &s_progs[(slot + probe) % TEV_PROGS];
    if (!p) {                                            /* table full: start over */
        for (int i = 0; i < TEV_PROGS; i++) if (s_progs[i].used) glDeleteProgram(s_progs[i].prog);
        memset(s_progs, 0, sizeof s_progs);
        p = &s_progs[slot];
    }
    sbuf vs = { 0 }, fs = { 0 };
    int ntex = 0;
    gen_tev(&vs, &fs, &ntex);
    {   extern uint32_t gx_prog_made; extern uint64_t gx_prog_us;
        uint64_t t0 = host_time_us();
        p->prog = gl_link(vs.s, fs.s, s_gl_xf ? -1 : ntex);     /* a new shader: compiled, or from the cache */
        gx_prog_made++; gx_prog_us += host_time_us() - t0; }
    {   /* R3V_GL_DUMP=dir: write the generated shaders there (debugging) */
        static const char *dump = (const char *)1;
        static int nd;
        if (dump == (const char *)1) dump = getenv("R3V_GL_DUMP");
        if (dump && nd < 400) {
            char path[512];
            snprintf(path, sizeof path, "%s/prog%03d.vert", dump, nd);
            FILE *f = fopen(path, "w"); if (f) { fputs(vs.s, f); fclose(f); }
            snprintf(path, sizeof path, "%s/prog%03d.frag", dump, nd);
            f = fopen(path, "w"); if (f) { fputs(fs.s, f); fclose(f); }
            nd++;
        }
    }
    free(vs.s); free(fs.s);
    memcpy(p->key, key, sizeof key);
    p->hash = h;
    p->used = 1;
    gls_reset();
    glUseProgram(p->prog);
    for (int m = 0; m < 8; m++) {
        char nm[8]; snprintf(nm, sizeof nm, "u_s%d", m);
        GLint l = glGetUniformLocation(p->prog, nm);
        if (l != -1) glUniform1i(l, m);
    }
    p->u_reg = glGetUniformLocation(p->prog, "u_reg");
    p->u_k = glGetUniformLocation(p->prog, "u_k");
    p->u_aref = glGetUniformLocation(p->prog, "u_aref");
    p->u_dsta = glGetUniformLocation(p->prog, "u_dsta");
    p->u_fog = glGetUniformLocation(p->prog, "u_fog");
    p->u_fogcol = glGetUniformLocation(p->prog, "u_fogcol");
    p->u_m = glGetUniformLocation(p->prog, "u_m");
    p->u_n = glGetUniformLocation(p->prog, "u_n");
    p->u_lc = glGetUniformLocation(p->prog, "u_lc");
    p->u_lp = glGetUniformLocation(p->prog, "u_lp");
    p->u_mat = glGetUniformLocation(p->prog, "u_mat");
    p->u_amb = glGetUniformLocation(p->prog, "u_amb");
    p->u_proj = glGetUniformLocation(p->prog, "u_proj");
    p->u_vp = glGetUniformLocation(p->prog, "u_vp");
    p->xf_gen = 0;
    static int nprogs;
    if (++nprogs % 64 == 0) host_log("GL: %d TEV programs", nprogs);
    if (s_gl_xf && p->u_m == -1) {                       /* matrices are always read: a missing one means a broken program */
        static int warned;
        if (!warned++) host_log("GL: transform program has no matrix uniform (vertex shader compiled wrong?)");
    }
    return p;
}

/* ------------------------------------------------------------ textures */

/* EFB copies to texture live only on the GPU: looked up by address first. */
typedef struct { uint32_t addr, w, h, fmt; GLuint tex; uint32_t gen; uint16_t wrap; uint8_t pending, sized;
                 int16_t sx, sy, sw, sh; uint32_t frame; } efb_tex;     /* (source and frame of the last copy) */
#define EFB_TEXS 96
static efb_tex s_efbtex[EFB_TEXS];
static int s_efbtex_next;
/* copies to texture made later (see gl_run_copies) */
typedef struct { int e; int x0, y0, w, h; float u0, v0, u1, v1; int mode, alloc; uint32_t seq; } pend_copy;
static uint32_t s_draw_seq;             /* draws so far (a waiting copy notes it: were there draws since?) */
static pend_copy s_pcopy[EFB_TEXS];
static int s_pcopy_n;
static void gl_run_copies(int why);
static void gl_copies_for_map(int m);
static void gl_copies_before_draw(void);

/* Film pictures. The film player converts each picture to an RGBA8 texture in main
 * memory, 4x4 tiles, and draws it. Untiling that and handing it to GL took 20 ms per
 * picture on the Vita, while the player waited. hle_vid.c converts straight into these
 * textures instead (gx_film_buffer), from its own thread; they stand in for the game's
 * texture at that address as long as the memory there isn't written. */
#define FILM_SLOTS 4
static struct { GLuint tex; uint32_t *px; uint32_t addr, sig; int ready; uint32_t gen, shown; uint16_t wrap; } s_film[FILM_SLOTS];
static int s_film_w, s_film_h, s_film_made, s_film_want, s_film_next;
static uint32_t film_sig(uint32_t addr, uint32_t n) {
    const uint32_t *q = (const uint32_t *)(gk_mem + (addr & 0x01FFFFFF));
    uint32_t sum = 0;
    for (uint32_t k = 0; k < n / 4; k += 1 + n / 256) sum = sum * 31 + q[k];
    return sum;
}
/* game thread: where to put the w x h picture meant for the texture at dst (RGBA bytes,
 * w pixels per row), or NULL: as the original does it */
uint32_t *gx_film_buffer(uint32_t dst, int w, int h, int *slot) {
    if (!s_gl || w < 16 || h < 16 || (w & 7) || w > 1024 || h > 1024) return NULL;
    if (!__atomic_load_n(&s_film_made, __ATOMIC_ACQUIRE)) { __atomic_store_n(&s_film_want, w << 16 | h, __ATOMIC_RELEASE); return NULL; }
    if (s_film_w != w || s_film_h != h) return NULL;
    int i = s_film_next; s_film_next = (i + 1) % FILM_SLOTS;
    dst &= 0x01FFFFFF;
    __atomic_store_n(&s_film[i].addr, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    __atomic_store_n(&s_film[i].ready, 0, __ATOMIC_RELEASE);
    for (int k = 0; k < FILM_SLOTS; k++) if (s_film[k].addr == dst) __atomic_store_n(&s_film[k].addr, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    s_film[i].sig = film_sig(dst, (uint32_t)(w * h * 4));
    __atomic_store_n(&s_film[i].addr, dst, __ATOMIC_RELEASE);
    *slot = i;
    return s_film[i].px;
}
void gx_film_done(int slot) { s_film[slot].gen++; __atomic_store_n(&s_film[slot].ready, 1, __ATOMIC_RELEASE); }
/* GX thread */
static void film_make(void) {
    int want = __atomic_load_n(&s_film_want, __ATOMIC_ACQUIRE), w = want >> 16, h = want & 0xFFFF;
    gls_reset();
    for (int i = 0; i < FILM_SLOTS; i++) {
        glGenTextures(1, &s_film[i].tex);
        glBindTexture(GL_TEXTURE_2D, s_film[i].tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
#ifdef __vita__
        s_film[i].px = (uint32_t *)vglGetTexDataPointer(GL_TEXTURE_2D);
#else
        s_film[i].px = (uint32_t *)malloc((size_t)w * (size_t)h * 4);
#endif
        s_film[i].addr = 0xFFFFFFFFu; s_film[i].wrap = 0xFFFF;
        if (!s_film[i].px) { s_film_want = -1; return; }
    }
    s_film_w = w; s_film_h = h;
    __atomic_store_n(&s_film_made, 1, __ATOMIC_RELEASE);
}
static GLuint film_texture(uint32_t addr, uint32_t w, uint32_t h, uint16_t **wrap) {
    if (!s_film_made) { if (s_film_want > 0) film_make(); return 0; }
    if ((int)w != s_film_w || (int)h != s_film_h) return 0;
    for (int i = 0; i < FILM_SLOTS; i++) if (__atomic_load_n(&s_film[i].addr, __ATOMIC_ACQUIRE) == addr) {
        for (int k = 0; !__atomic_load_n(&s_film[i].ready, __ATOMIC_ACQUIRE); k++) { if (k > 2000) return 0; host_sleep_us(100); }
        if (film_sig(addr, w * h * 4) != s_film[i].sig) return 0;       /* something else is there now */
#ifndef __vita__
        if (s_film[i].shown != s_film[i].gen) {
            s_film[i].shown = s_film[i].gen;
            gls_reset(); glBindTexture(GL_TEXTURE_2D, s_film[i].tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, s_film[i].px);
        }
#endif
        *wrap = &s_film[i].wrap;
        return s_film[i].tex;
    }
    return 0;
}

static GLuint gl_texture_for(int map, int *w, int *h, uint16_t **wrap) {
    static const uint8_t img0[8] = { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB };
    static const uint8_t img3[8] = { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 };
    uint32_t i0 = s_bp[img0[map]];
    uint32_t addr = ((s_bp[img3[map]] & 0xFFFFFF) << 5) & 0x01FFFFFF;
    uint32_t tw = (i0 & 0x3FF) + 1, th = ((i0 >> 10) & 0x3FF) + 1;
    for (int i = 0; i < EFB_TEXS; i++)
        if (s_efbtex[i].tex && s_efbtex[i].addr == addr && s_efbtex[i].w == tw && s_efbtex[i].h == th) {
            *w = (int)tw; *h = (int)th;
            *wrap = &s_efbtex[i].wrap;
            return s_efbtex[i].tex;
        }
    if (((i0 >> 20) & 0xF) == 6 && (s_film_made || s_film_want)) {
        GLuint f = film_texture(addr, tw, th, wrap);
        if (f) { *w = (int)tw; *h = (int)th; return f; }
    }
    tex_entry *e = (tex_entry *)get_texture(map);
    if (!e) return 0;
    *w = (int)e->w; *h = (int)e->h;
    *wrap = &e->wrap;
    return e->gl;
}

static void gls_reset(void);
static void gl_upload_entry(tex_entry *e) {
    if (!e->gl) glGenTextures(1, &e->gl);
    gls_reset();
    glBindTexture(GL_TEXTURE_2D, e->gl);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)e->w, (GLsizei)e->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, e->px);
    e->wrap = 0xFFFF;                                     /* sampler state unknown */
}

static int is_pot(uint32_t v) { return v && !(v & (v - 1)); }

static void gl_sampler(int map, GLuint tex, int w, int h, uint16_t *cache) {
    static const uint8_t mode0[8] = { 0x80, 0x81, 0x82, 0x83, 0xA0, 0xA1, 0xA2, 0xA3 };
    uint32_t m = s_bp[mode0[map]];
    int ws = (int)(m & 3), wt = (int)((m >> 2) & 3), mag = (int)((m >> 4) & 1), min = (int)((m >> 5) & 7);
    uint16_t want = (uint16_t)(ws | wt << 2 | mag << 4 | (min & 4) << 3);
    if (cache && *cache == want) return;
    if (cache) *cache = want;
    (void)tex;
    static const GLenum wrap[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };
    int pot = is_pot((uint32_t)w) && is_pot((uint32_t)h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, pot ? wrap[ws] : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, pot ? wrap[wt] : GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (min & 4) ? GL_LINEAR : GL_NEAREST);
}

/* ------------------------------------------------------------ setup */

static const char *s_blit_vs =
    "attribute vec4 a_pos;\nattribute vec4 a_c0;\nvarying vec2 v_uv;\n"
    "void main() { gl_Position = a_pos; v_uv = a_c0.xy; }\n";
/* u_mode: 0 plain, 1 intensity (I8/I4), 2 intensity+alpha, 3 opaque (RGB565/RGB8);
 * raw channel copies, read back as intensity textures: 4 R, 5 G, 6 B, 7 A,
 * 8 R+G (RG8: I=R, A=G), 9 G+B (GB8), 10 R+A (RA4/RA8 without the intensity bit) */
static const char *s_blit_fs =
    "precision highp float;\nvarying vec2 v_uv;\nuniform sampler2D u_tex;\nuniform float u_mode;\n"
    "void main() {\n  vec4 c = texture2D(u_tex, v_uv);\n"
    "  float i = dot(c.rgb, vec3(0.257, 0.504, 0.098)) + 0.0625;\n"
    "  if (u_mode > 9.5) c = vec4(c.r, c.r, c.r, c.a);\n"
    "  else if (u_mode > 8.5) c = vec4(c.g, c.g, c.g, c.b);\n"
    "  else if (u_mode > 7.5) c = vec4(c.r, c.r, c.r, c.g);\n"
    "  else if (u_mode > 6.5) c = vec4(c.a);\n"
    "  else if (u_mode > 5.5) c = vec4(c.b);\n"
    "  else if (u_mode > 4.5) c = vec4(c.g);\n"
    "  else if (u_mode > 3.5) c = vec4(c.r);\n"
    "  else if (u_mode > 2.5) c.a = 1.0;\n"
    "  else if (u_mode > 1.5) c = vec4(i, i, i, c.a);\n"
    "  else if (u_mode > 0.5) c = vec4(i);\n"
    "  gl_FragColor = c;\n}\n";

/* One-time check of the GL features the renderer depends on, logged at start.
 * Each test draws into a small framebuffer and reads one pixel back:
 *  1. vertex shader: uniform array indexed by a byte attribute (GPU transform)
 *  2. vertex shader: full float precision (1000.125 - 1000 must be 0.125)
 *  3. fragment shader: 24-bit depth arithmetic, as fog does
 *  4. fragment shader: uniform array
 * The results show what to blame when pictures differ between GPUs. */
static void gl_selftest(void) {
    gls_reset();
    static const char *vs1 =
        "attribute vec4 a_pos;\nattribute vec4 a_i0;\nuniform vec4 u_m[64];\nuniform vec4 u_p;\nvarying vec4 v_c;\n"
        "void main() {\n  int k = int(floor(min(a_i0.x, 63.0) + 0.5));\n  v_c = u_m[k];\n"
        "  v_c.a = (u_p.x * a_pos.w - u_p.y) * 4.0;\n  gl_Position = a_pos;\n}\n";
    static const char *fs1 =
        "precision highp float;\nvarying vec4 v_c;\nvoid main() { gl_FragColor = v_c; }\n";
    static const char *vs2 =
        "attribute vec4 a_pos;\nattribute vec4 a_i0;\nvarying vec2 v_z;\n"
        "void main() { v_z = vec2(0.123456, a_i0.x); gl_Position = a_pos; }\n";
    static const char *fs2 =
        "precision highp float;\nuniform vec4 u_k[4];\nvarying vec2 v_z;\n"
        "void main() {\n  float zc = floor(v_z.x * 16777215.0 + 0.5);\n"
        "  gl_FragColor = vec4(mod(zc, 256.0) / 255.0, mod(floor(zc / 256.0), 256.0) / 255.0, floor(zc / 65536.0) / 255.0, u_k[2].w);\n}\n";
    const int W = 64, H = 16;
    GLuint fbo, tex, vbo;
    glGenFramebuffers(1, &fbo); glGenTextures(1, &tex); glGenBuffers(1, &vbo);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, W, H);
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    /* two quads: left half index 5, right half index 40 (pos xyzw + 4 index bytes) */
    struct { float p[4]; uint8_t i[4]; } v[12];
    static const float qx[2][2] = { { -1.f, 0.f }, { 0.f, 1.f } };
    static const int corner[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
    for (int q = 0; q < 2; q++)
        for (int c = 0; c < 6; c++) {
            v[q * 6 + c].p[0] = qx[q][corner[c][0]]; v[q * 6 + c].p[1] = corner[c][1] ? 1.f : -1.f;
            v[q * 6 + c].p[2] = 0.f; v[q * 6 + c].p[3] = 1.f;
            memset(v[q * 6 + c].i, q ? 40 : 5, 4);
        }
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
    for (GLuint a = 0; a < 16; a++) glDisableVertexAttribArray(a);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof v[0], (void *)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof v[0], (void *)16);
    uint8_t px[2][4][4];                                 /* [test program][pixel] rgba */
    for (int t = 0; t < 2; t++) {
        GLuint pr = glCreateProgram();
        GLuint a = gl_compile(GL_VERTEX_SHADER, t ? vs2 : vs1), b = gl_compile(GL_FRAGMENT_SHADER, t ? fs2 : fs1);
        glAttachShader(pr, a); glAttachShader(pr, b);
        glBindAttribLocation(pr, 0, "a_pos"); glBindAttribLocation(pr, 1, "a_i0");
        glLinkProgram(pr);
        GLint ok = 0; glGetProgramiv(pr, GL_LINK_STATUS, &ok);
        glUseProgram(pr);
        if (t == 0) {
            float m[256], up[4] = { 1000.125f, 1000.f, 0.f, 0.f };
            for (int i = 0; i < 64; i++) { m[4 * i] = i / 63.f; m[4 * i + 1] = 0.25f; m[4 * i + 2] = 0.75f; m[4 * i + 3] = 1.f; }
            GLint lm = glGetUniformLocation(pr, "u_m"), lp = glGetUniformLocation(pr, "u_p");
            if (lm != -1) glUniform4fv(lm, 64, m);
            if (lp != -1) glUniform4fv(lp, 1, up);
            if (lm == -1 || lp == -1) host_log("GL self-test: uniform not found (u_m %d, u_p %d)", (int)(lm != -1), (int)(lp != -1));
        } else {
            float k[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0.5f, 1, 1, 1, 1 };
            GLint lk = glGetUniformLocation(pr, "u_k");
            if (lk != -1) glUniform4fv(lk, 4, k); else host_log("GL self-test: uniform u_k not found");
        }
        glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 12);
        uint8_t row[64 * 4];
        glReadPixels(0, H / 2, W, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
        memcpy(px[t][0], row + (W / 4) * 4, 4);          /* left quad */
        memcpy(px[t][1], row + (3 * W / 4) * 4, 4);      /* right quad */
        if (!ok) host_log("GL self-test: test program %d did not link", t + 1);
        glUseProgram(0);
        glDeleteProgram(pr); glDeleteShader(a); glDeleteShader(b);
    }
    #define NEAR(x, w) ((x) + 3 >= (w) && (x) <= (w) + 3)
    int t1 = NEAR(px[0][0][0], 20) && NEAR(px[0][1][0], 162) && NEAR(px[0][0][1], 64) && NEAR(px[0][0][2], 191);
    int t2 = NEAR(px[0][0][3], 128);
    int t3 = px[1][0][0] == 208 && px[1][0][1] == 154 && px[1][0][2] == 31;
    int t3n = NEAR(px[1][0][1], 154) && px[1][0][2] == 31;  /* close: a rounding difference only */
    int t4 = NEAR(px[1][0][3], 128);
    #undef NEAR
    host_log("GL self-test: VS uniform array %s (%d,%d,%d / %d; want 20,64,191 / 162), VS precision %s (%d, want 128)",
             t1 ? "ok" : "BAD", px[0][0][0], px[0][0][1], px[0][0][2], px[0][1][0], t2 ? "ok" : "BAD", px[0][0][3]);
    host_log("GL self-test: FS depth math %s (%d,%d,%d, want 208,154,31), FS uniform array %s (%d, want 128)",
             t3 ? "ok" : t3n ? "nearly" : "BAD", px[1][0][0], px[1][0][1], px[1][0][2], t4 ? "ok" : "BAD", px[1][0][3]);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, s_efb_fbo);
    glViewport(0, 0, s_glw, s_glh);
    glDeleteFramebuffers(1, &fbo); glDeleteTextures(1, &tex); glDeleteBuffers(1, &vbo);
    gl_check("self-test");
}

void gx_gl_next_view(void) {
    s_gl_view = (s_gl_view + 1) % 6;
    s_gl_dirty = 1;                                      /* new programs and state from the next draw */
    host_log("GL debug view %d: %s", s_gl_view, s_gl_view_names[s_gl_view]);
}

int gx_gl_init(void) {
    if (!host_gl_init()) return 0;
    const char *ve = getenv("R3V_GL_VIEW");
    if (ve && atoi(ve) >= 0 && atoi(ve) <= 5) s_gl_view = atoi(ve);
    if (s_gl_view) host_log("GL debug view %d: %s", s_gl_view, s_gl_view_names[s_gl_view]);
    const char *xe = getenv("R3V_GL_XF");
    if (xe) s_gl_xf = *xe != '0';
    if (getenv("R3V_XF_FIX")) s_xf_fix = atoi(getenv("R3V_XF_FIX")) & 3;   /* force a position fix (tests) */
    s_xf_check = getenv("R3V_XF_CHECK") ? atoi(getenv("R3V_XF_CHECK")) : 0;
#ifdef __vita__
    s_xf_probe = 8;
    if (s_gl_xf && !getenv("R3V_XF_PROBE") && !getenv("R3V_XF_VARIANT") && !getenv("R3V_XF_FIX")) {
        int gpu, fix, var;
        if (xf_probe_load(&gpu, &fix, &var)) {
            s_xf_probe = 0; s_gl_xf = gpu; s_xf_fix = fix;
            s_xf_cvtx = k_xf_var[var].cvtx; s_xf_cidx = k_xf_var[var].cidx; s_xf_fattr = k_xf_var[var].fattr;
            if (gpu) host_log("GPU transform: as checked at an earlier start (%s, fix '%s'); xf_probe.txt", k_xf_var[var].name, k_xf_fix_name[fix]);
            else host_log("GPU transform: off, as found at an earlier start (delete xf_probe.txt to check again)");
        }
    }
#endif
    if (getenv("R3V_XF_PROBE")) s_xf_probe = atoi(getenv("R3V_XF_PROBE")) ? 8 : 0;
    if (!s_gl_xf) s_xf_probe = 0;
    if (s_xf_probe > 0 && s_xf_check <= 0) s_xf_check = 1;   /* the probe runs through the check */
    const char *xv = getenv("R3V_XF_VARIANT");             /* 1: client-side indices, 2: float attributes */
    if (xv && atoi(xv) >= 0 && atoi(xv) < XF_NVAR) {
        int v = atoi(xv);
        s_xf_cvtx = k_xf_var[v].cvtx; s_xf_cidx = k_xf_var[v].cidx; s_xf_fattr = k_xf_var[v].fattr; s_xf_probe = 0;
        host_log("GPU transform: variant %d (%s) forced", v, k_xf_var[v].name);
    }
    const char *sc = getenv("R3V_GL_SCALE");
    if (sc && atoi(sc) >= 1 && atoi(sc) <= 4) s_gl_scale = atoi(sc);
    s_glw = EFB_W * s_gl_scale; s_glh = EFB_H * s_gl_scale;
    glGenTextures(1, &s_efb_tex);
    glBindTexture(GL_TEXTURE_2D, s_efb_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, s_glw, s_glh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &s_efb_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, s_efb_depth);
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    int d24 = ext && strstr(ext, "GL_OES_packed_depth_stencil");
#ifdef __vita__
    d24 = 1;
#endif
    glRenderbufferStorage(GL_RENDERBUFFER, d24 ? GL_DEPTH24_STENCIL8_OES : GL_DEPTH_COMPONENT16, s_glw, s_glh);   /* (the stencil: shadow_op) */
    glGenFramebuffers(1, &s_efb_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_efb_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_efb_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_efb_depth);
#ifndef __vita__
    if (d24) glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, s_efb_depth);
#else
    /* Keep the EFB's depth across scenes. vitaGL ends the scene at every switch
     * to another framebuffer (each EFB copy) and by default neither stores the
     * depth buffer nor loads it back. A copy in the middle of a frame (the
     * water reflection in the first level's Globox area: the reflected scene
     * is drawn and copied to a texture first) left the rest of the frame
     * depth-tested against garbage: the main scene was rejected and only the
     * water with its reflection showed. */
    vglSetFramebufferStoreLoadMode(s_efb_fbo, GL_TRUE, GL_TRUE);
#endif
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { host_log("GL: EFB framebuffer incomplete (%04x)", (unsigned)st); return 0; }
    glViewport(0, 0, s_glw, s_glh);
    glClearColor(0, 0, 0, 1);
    glClearDepthf(1.0f);
    glClearStencil(31);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glGenBuffers(1, &s_vbo);
    glGenBuffers(1, &s_quad_vbo);
    s_blit_prog = gl_link(s_blit_vs, s_blit_fs, 0);
    s_blit_u_tex = glGetUniformLocation(s_blit_prog, "u_tex");
    s_blit_u_mode = glGetUniformLocation(s_blit_prog, "u_mode");
    gl_check("init");
    host_log("GL renderer: EFB %dx%d (scale %d), depth %d bits, vertex transform on the %s", s_glw, s_glh, s_gl_scale,
             d24 ? 24 : 16, s_gl_xf ? "GPU" : "CPU");
    if (!getenv("R3V_GL_NOTEST")) gl_selftest();
    return 1;
}

/* ------------------------------------------------------------ draws */

/* CPU-transform batches are indexed: each vertex is converted once */
static uint16_t *s_gli; static int s_gli_n;


/* Shadow of the GL state the batches set, so unchanged state is not sent
 * again: each GL call costs CPU time in vitaGL. Code that changes GL state
 * outside gl_state / gl_begin_batch (quads, copies, presentation, probes)
 * calls gls_reset. */
static struct {
    int valid;
    GLuint prog, fbo, tex[8];
    int unit, vp_w, vp_h;
    int zen, zfunc, zmask, blend, beq, bs, bd, cmask, cull, cullf, sc[4], sten, stfunc, stref, stop;
} G;
/* a Z texture's constant depth is set as the depth range (gl_state); kept out of
 * G, which is forgotten at every reset: clears must not inherit it (vitaGL draws
 * them as a quad through the viewport, depth range included) */
static int s_zrange_set;
static void gls_reset(void) { memset(&G, 0xFF, sizeof G); G.valid = 1; }   /* everything unknown */
static void gls_check(void) { if (G.valid != 1) gls_reset(); }
static void gls_unit(int u) { if (G.unit != u) { glActiveTexture(GL_TEXTURE0 + (GLenum)u); G.unit = u; } }
static void gls_bind_tex(int u, GLuint t) { if (G.tex[u] != t) { gls_unit(u); glBindTexture(GL_TEXTURE_2D, t); G.tex[u] = t; } }
static void gls_cap(GLenum cap, int on, int *cur) {
    if (*cur == on) return;
    *cur = on;
    if (on) glEnable(cap); else glDisable(cap);
}

/* Z textures (GXSetZTexture, BP 0xF4/0xF5): the texture of the last textured
 * TEV stage replaces (or adds to) the depth of each pixel. The Globox area
 * draws a full-screen quad that way, with colour writes off and a uniform
 * texture, to reset the depth buffer after rendering its reflection; without
 * it the quad wrote its own (near) depth and nothing drawn after passed the
 * depth test, leaving only the reflection on screen. A uniform texture with
 * "replace" is a constant depth: the draw gets that depth through the depth
 * range. Varying depth textures and "add" are not supported (logged once). */
static int ztex_const_depth(float *d) {
    uint32_t z2 = s_bp[0xF5];
    int op = (int)((z2 >> 2) & 3), type = (int)(z2 & 3);
    static int warned;
    if (op != 2) { if (!warned++) host_log("GL: Z texture \"add\" not supported"); return 0; }
    uint32_t gm = s_bp[0x00];
    int nst = (int)((gm >> 10) & 15) + 1, map = -1;
    for (int st = nst - 1; st >= 0 && map < 0; st--) {
        uint32_t o = (s_bp[0x28 + st / 2] >> ((st & 1) * 12)) & 0xFFF;
        if ((o >> 6) & 1) map = (int)(o & 7);
    }
    if (map < 0) return 0;
    static const uint8_t img0[8] = { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB };
    static const uint8_t img3[8] = { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 };
    static const uint8_t tlr[8] = { 0x98, 0x99, 0x9A, 0x9B, 0xB8, 0xB9, 0xBA, 0xBB };
    uint32_t i0 = s_bp[img0[map]];
    uint32_t w = (i0 & 0x3FF) + 1, h = ((i0 >> 10) & 0x3FF) + 1, fmt = (i0 >> 20) & 0xF;
    uint32_t addr = (s_bp[img3[map]] & 0xFFFFFF) << 5;
    if (w * h > 64 * 64 || (addr & 0x01FFFFFFu) + tex_bytes(fmt, w, h) > GK_MEM1_SIZE) {
        if (!warned++) host_log("GL: Z texture %ux%u not supported", (unsigned)w, (unsigned)h);
        return 0;
    }
    static uint32_t px[64 * 64];
    decode_texture(px, addr, fmt, w, h, s_bp[tlr[map]]);
    for (uint32_t i = 1; i < w * h; i++)
        if (px[i] != px[0]) { if (!warned++) host_log("GL: Z texture with varying depth not supported"); return 0; }
    uint32_t r = px[0] & 255, g = (px[0] >> 8) & 255, b = (px[0] >> 16) & 255, a = px[0] >> 24;
    uint32_t z = type == 0 ? a : type == 1 ? r + a * 256 : (r << 16) | (g << 8) | b;
    z = (z + (s_bp[0xF4] & 0xFFFFFF)) & 0xFFFFFF;
    *d = (float)z / 16777215.f;
    return 1;
}

static void gls_blend(int on, GLenum eq, GLenum bs, GLenum bd) {
    gls_cap(GL_BLEND, on, &G.blend);
    if (!on) return;
    if (G.beq != (int)eq) { glBlendEquation(eq); G.beq = (int)eq; }
    if (G.bs != (int)bs || G.bd != (int)bd) { glBlendFunc(bs, bd); G.bs = (int)bs; G.bd = (int)bd; }
}

static int s_sh_op;                                      /* the current batch: SH_... */
static int s_alpha_fill = 255;                           /* the constant alpha last written to the whole screen */
static void gls_stencil(int op, int dsta) {
    int func = op == SH_DARKEN ? 1 : 0, ref = op == SH_DARKEN ? 32 : dsta >= 0 ? dsta >> 2 : 0;
    int zp = op == SH_CONST ? 1 : op == SH_COUNT ? ((s_bp[0x41] >> 11) & 1 ? 3 : 2) : 0;
    static const GLenum ops[4] = { GL_KEEP, GL_REPLACE, GL_INCR, GL_DECR };
    int on = op == SH_CONST || op == SH_COUNT || op == SH_DARKEN;
    gls_cap(GL_STENCIL_TEST, on, &G.sten);
    if (!on) return;
    if (G.stfunc != func || G.stref != ref) { glStencilFunc(func ? GL_LEQUAL : GL_ALWAYS, ref, 0xFF); G.stfunc = func; G.stref = ref; }
    if (G.stop != zp) { glStencilOp(GL_KEEP, GL_KEEP, ops[zp]); G.stop = zp; }
}

static void gl_state(void) {
    gls_check();
    {   float zd = 0;
        int zc = ((s_bp[0xF5] >> 2) & 3) && ztex_const_depth(&zd);
        if (zc) { glDepthRangef(zd, zd); s_zrange_set = 1; }
        else if (s_zrange_set) { glDepthRangef(0.f, 1.f); s_zrange_set = 0; }
    }
    uint32_t zm = s_bp[0x40], cm = s_bp[0x41];
    int zen = zm & 1, zfunc = (int)((zm >> 1) & 7), zupd = (int)((zm >> 4) & 1);
    static const GLenum zf[8] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
    if (s_gl_view == 5) zen = 0;
    gls_cap(GL_DEPTH_TEST, zen, &G.zen);
    if (zen) {
        if (G.zfunc != zfunc) { glDepthFunc(zf[zfunc]); G.zfunc = zfunc; }
        if (G.zmask != zupd) { glDepthMask(zupd ? GL_TRUE : GL_FALSE); G.zmask = zupd; }
    }
    int alpha = efb_has_alpha();
    int cupd = (int)((cm >> 3) & 1), aupd = (int)((cm >> 4) & 1) && alpha;
    int dsta = dst_alpha_const();
    int blend = cm & 1, logic = (int)((cm >> 1) & 1), sub = (int)((cm >> 11) & 1);
    int dstf = (int)((cm >> 5) & 7), srcf = (int)((cm >> 8) & 7), lop = (int)((cm >> 12) & 15);
    static const GLenum sf[8] = { GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
    static const GLenum df[8] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
    int on = 1; GLenum eq = GL_FUNC_ADD, bs = GL_ONE, bd = GL_ZERO;
    s_sh_op = shadow_op();
    gls_stencil(s_sh_op, dsta);
    if (s_sh_op == SH_AND) s_sh_anded = 1;
    else if (s_sh_op == SH_CONST || s_sh_op == SH_COUNT) s_sh_anded = 0;
    if (dsta >= 0 && !cupd) { blend = logic = 0; s_alpha_fill = dsta; }     /* only the constant is written: the game does it for the whole screen */
    else if (dsta >= 0 && blend) aupd = 0;                /* (the shader's one alpha can't be both the constant and a factor: only the stencil gets it) */
    if (s_sh_op == SH_COUNT || s_sh_op == SH_AND) cupd = aupd = blend = logic = 0;
    if (s_sh_op == SH_DARKEN) { srcf = 4; dstf = 5; }     /* by the shader's alpha */
    if (blend && sub) { eq = GL_FUNC_REVERSE_SUBTRACT; bs = GL_ONE; bd = GL_ONE; }
    else if (blend) {
        bs = sf[srcf]; bd = df[dstf];
        if (!alpha) {                                     /* no alpha in the EFB: it reads as 1 */
            if (bs == GL_DST_ALPHA) bs = GL_ONE; else if (bs == GL_ONE_MINUS_DST_ALPHA) bs = GL_ZERO;
            if (bd == GL_DST_ALPHA) bd = GL_ONE; else if (bd == GL_ONE_MINUS_DST_ALPHA) bd = GL_ZERO;
        }
    } else if (logic && lop != 3) {
        switch (lop) {
        case 0: bs = GL_ZERO; bd = GL_ZERO; break;                  /* clear */
        case 5: bs = GL_ZERO; bd = GL_ONE; break;                   /* no-op */
        case 15: bs = GL_ONE; bd = GL_ONE; break;                   /* set (approximate) */
        default: bs = GL_ONE; bd = GL_ZERO; break;
        }
    } else on = 0;
    gls_blend(on, eq, bs, bd);
    int cmask = cupd | (aupd << 1);
    if (G.cmask != cmask) {
        GLboolean cw = cupd ? GL_TRUE : GL_FALSE;
        glColorMask(cw, cw, cw, aupd ? GL_TRUE : GL_FALSE);
        G.cmask = cmask;
    }
    int cull = (int)((s_bp[0x00] >> 14) & 3);
    gls_cap(GL_CULL_FACE, cull != 0, &G.cull);
    if (cull) {
        int cf = cull == 1 ? GL_BACK : cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK;
        if (G.cullf != cf) { glCullFace((GLenum)cf); G.cullf = cf; }
    }
    int sx0 = (int)(s_bp[0x20] >> 12 & 0x7FF) - 342, sy0 = (int)(s_bp[0x20] & 0x7FF) - 342;
    int sx1 = (int)(s_bp[0x21] >> 12 & 0x7FF) - 342, sy1 = (int)(s_bp[0x21] & 0x7FF) - 342;
    if (sx1 < sx0 || (s_bp[0x21] == 0 && s_bp[0x20] == 0)) { sx0 = 0; sy0 = 0; sx1 = EFB_W - 1; sy1 = EFB_H - 1; }
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    static int sc_on = -1;
    if (G.sc[0] == -1) sc_on = -1;                        /* shadow was reset */
    if (sc_on != 1) { glEnable(GL_SCISSOR_TEST); sc_on = 1; }
    int sc[4] = { sx0 * s_gl_scale, sy0 * s_gl_scale, (sx1 - sx0 + 1) * s_gl_scale, (sy1 - sy0 + 1) * s_gl_scale };
    if (memcmp(sc, G.sc, sizeof sc)) { glScissor(sc[0], sc[1], sc[2], sc[3]); memcpy(G.sc, sc, sizeof sc); }
}

static void gl_bind_efb(void) {
    gls_check();
    if (G.fbo != s_efb_fbo) { glBindFramebuffer(GL_FRAMEBUFFER, s_efb_fbo); G.fbo = s_efb_fbo; }
    if (G.vp_w != s_glw || G.vp_h != s_glh) { glViewport(0, 0, s_glw, s_glh); G.vp_w = s_glw; G.vp_h = s_glh; }
}

/* Batching: consecutive primitives are drawn with one call as long as no BP
 * register changed in between (vertices are already transformed, so XF and
 * CP changes do not matter). gl_flush issues the pending batch; it runs
 * before every BP write, EFB copy and presentation. */
static uint8_t *s_glv;                  /* packed vertices, GLV_STRIDE(s_batch_ntex) bytes each */
static int s_glv_n;                     /* count in vertices */
static int s_batch_ntex = -1;
static int s_copies_since_swap, s_draws_since_swap, s_force_frame;
static int s_rt_new_since_swap;         /* copy framebuffers made (each a vitaGL render target) */
/* Copies without a presented frame before the last frame is shown again: vitaGL
 * frees memory only when a frame is presented, and keeps at most 128 render
 * targets to free per frame. Copies reuse a framebuffer per size, so only new
 * sizes make render targets; before, every 48 copies counted, and the area with
 * 60 small copies a frame showed a frame again in each of its frames. */
#define COPIES_BEFORE_FRAME_END 1024
#define RT_BEFORE_FRAME_END 48
static void gl_force_frame_end(void);
static uint8_t *s_hv; static size_t s_hv_cap;    /* heap storage for a batch (s_glv, s_gli point here or in the rings) */
static uint16_t *s_hi; static size_t s_hi_cap;

/* GPU-mapped rings (Vita). A batch's vertices and indices are written straight
 * into memory the GPU reads, and the draw points vitaGL at it (vglBufferData):
 * before, every draw had glBufferData allocate two buffers, copy the data and
 * queue the previous buffers for freeing. Positions are virtual (they only
 * grow; the ring size divides 2^32); what the GPU may still read starts at the
 * position of four presented frames ago (vitaGL keeps three in flight). When
 * a batch does not fit (no frame presented for a long time) it goes to the
 * heap and the old copying path. R3V_GPU_RING=0 turns the rings off. */
#ifdef __vita__
typedef struct { uint8_t *base; uint32_t size, pos, m[4]; } gring;
static gring s_vr, s_ir;
static int s_ring_on = -1;
static GLuint s_rvbo, s_ribo;
static int s_batch_ring;                /* the current batch lives in the rings */
static uint32_t s_vb0, s_ib0;           /* its start (virtual positions) */
uint32_t gx_ring_misses;                /* stats: batches that did not fit in the rings */

static int gr_init(gring *r, uint32_t size) {
    r->base = (uint8_t *)vglAlloc(size, VGL_MEM_RAM);
    if (!r->base) return 0;
    r->size = size; r->pos = 0;
    for (int k = 0; k < 4; k++) r->m[k] = 0;
    return 1;
}
/* start of a block of n bytes at the head (the next lap if it would cross the end) */
static inline uint32_t gr_start(const gring *r, uint32_t n) {
    uint32_t s = (r->pos + 15u) & ~15u;
    if ((s & (r->size - 1)) + n > r->size) s = (s | (r->size - 1)) + 1;
    return s;
}
/* [start, start + n) is in one lap and clear of what the GPU may still read */
static inline int gr_fits(const gring *r, uint32_t start, uint32_t n) {
    return (start & (r->size - 1)) + n <= r->size && start + n - r->m[3] <= r->size;
}
static void gr_frame(gring *r) { r->m[3] = r->m[2]; r->m[2] = r->m[1]; r->m[1] = r->m[0]; r->m[0] = r->pos; }

/* room in the rings for count more vertices and ntri more triangles in the
 * batch (s_glv, s_gli set); 0: use the heap */
static void gl_flush(void);
static void gl_flush_body(void);
static int gl_ring_reserve(int count, int ntri) {
    if (s_ring_on < 0) {
        /* 32 + 8 MB, or half or a quarter of that when the GPU heap is short
         * (the translated code's memory is taken out of it at start-up) */
        uint32_t mb = 0;
        if (!(getenv("R3V_GPU_RING") && atoi(getenv("R3V_GPU_RING")) == 0))
            for (uint32_t v = 32; v >= 8 && !mb; v >>= 1) {
                if (!gr_init(&s_vr, v << 20)) continue;
                if (gr_init(&s_ir, (v / 4) << 20)) mb = v;
                else vglFree(s_vr.base);
            }
        s_ring_on = mb != 0;
        if (s_ring_on) { glGenBuffers(1, &s_rvbo); glGenBuffers(1, &s_ribo); host_log("GPU rings: on (%u + %u MB)", (unsigned)mb, (unsigned)mb / 4); }
        else host_log("GPU rings: off");
    }
    if (!s_ring_on) return 0;
    uint32_t st = (uint32_t)GLV_STRIDE(s_batch_ntex < 0 ? 8 : s_batch_ntex);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (s_glv_n == 0 && s_gli_n == 0) {             /* a new batch: place it */
            uint32_t vn = (uint32_t)count * st, in = (uint32_t)ntri * 6u;
            s_vb0 = gr_start(&s_vr, vn); s_ib0 = gr_start(&s_ir, in);
            if (!gr_fits(&s_vr, s_vb0, vn) || !gr_fits(&s_ir, s_ib0, in)) {
                s_batch_ring = 0;
                gx_ring_misses++;
                s_force_frame = 1;                      /* present again soon: frees the rings */
                return 0;
            }
            s_batch_ring = 1;
            s_glv = s_vr.base + (s_vb0 & (s_vr.size - 1));
            s_gli = (uint16_t *)(void *)(s_ir.base + (s_ib0 & (s_ir.size - 1)));
            return 1;
        }
        if (!s_batch_ring) return 0;                    /* this batch is on the heap */
        uint32_t vn = (uint32_t)(s_glv_n + count) * st, in = (uint32_t)(s_gli_n + ntri * 3) * 2u;
        if (gr_fits(&s_vr, s_vb0, vn) && gr_fits(&s_ir, s_ib0, in)) return 1;
        gl_flush();                                     /* draw what there is, go on further along */
    }
    return 0;
}
#endif

/* a frame was presented */
static void gl_frame_ended(void) {
    s_copies_since_swap = s_draws_since_swap = s_rt_new_since_swap = 0;
#ifdef __vita__
    if (s_ring_on > 0) { gr_frame(&s_vr); gr_frame(&s_ir); }
#endif
}

/* GPU transform batch: raw decoded vertices (variable stride) and indices */
#define XV_BASE 44                      /* pos, nrm, c0, c1, i0, i1, i2 */
static uint8_t *s_xv;
static uint16_t *s_xi;
static int s_xv_cap, s_xv_n, s_xi_cap, s_xi_n, s_xv_stride = XV_BASE, s_xv_ntx;
static GLuint s_ibo;

static int gl_xf_active(void) { return s_gl_xf; }
static int gl_xf_checking(void) { return s_xf_check > 0; }

/* GPU transform probe. The Vita's GPU drew no 3D with the GPU transform while
 * Mesa and Vita3K draw it right, so on the device the first 3D batches are
 * also drawn offscreen with the CPU transform and compared; alternatives are
 * tried and the first one that matches is kept, else the CPU transform is used.
 * R3V_XF_PROBE=0 skips it, =1 forces it (desktop). */
#define XF_FBASE 104                    /* float layout: pos 3, nrm 3, c0 4, c1 4, i0 4, i1 4, i2 4 */

/* the raw batch as floats only (variant s_xf_fattr) */
static float *gl_raw_floatify(int n, GLsizei *st_out) {
    static float *fb; static int cap;
    int fst = XF_FBASE / 4 + 2 * s_xv_ntx;
    if (cap < n * fst) { cap = n * fst + 4096; fb = (float *)realloc(fb, sizeof(float) * (size_t)cap); }
    for (int i = 0; i < n; i++) {
        const uint8_t *o = s_xv + (size_t)i * s_xv_stride;
        float *f = fb + (size_t)i * fst;
        memcpy(f, o, 24);                                /* pos, nrm */
        for (int k = 0; k < 8; k++) f[6 + k] = o[24 + k] * (1.0f / 255.0f);
        for (int k = 0; k < 12; k++) f[14 + k] = (float)o[32 + k];
        memcpy(f + 26, o + XV_BASE, (size_t)(8 * s_xv_ntx));
    }
    *st_out = (GLsizei)(fst * 4);
    return fb;
}

static const uint8_t *s_attr_base;      /* client arrays: base address added to the offsets */
#define AOFF(o) ((const void *)(s_attr_base + (size_t)(o)))
static void gl_raw_attribs(int fl, GLsizei st) {
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, st, AOFF(0));
    glEnableVertexAttribArray(3); glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, st, AOFF(12));
    if (fl) {
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, st, AOFF(24));
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, st, AOFF(40));
        for (int a = 4; a < 7; a++) { glEnableVertexAttribArray((GLuint)a); glVertexAttribPointer((GLuint)a, 4, GL_FLOAT, GL_FALSE, st, AOFF(56 + 16 * (a - 4))); }
    } else {
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, AOFF(24));
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, AOFF(28));
        for (int a = 4; a < 7; a++) { glEnableVertexAttribArray((GLuint)a); glVertexAttribPointer((GLuint)a, 4, GL_UNSIGNED_BYTE, GL_FALSE, st, AOFF(32 + 4 * (a - 4))); }
    }
    int tb = fl ? XF_FBASE : XV_BASE;
    for (int k = 0; k < 8; k++) {
        if (k < s_xv_ntx) {
            glEnableVertexAttribArray((GLuint)(7 + k));
            glVertexAttribPointer((GLuint)(7 + k), 2, GL_FLOAT, GL_FALSE, st, AOFF(tb + 8 * k));
        } else glDisableVertexAttribArray((GLuint)(7 + k));
    }
}

/* the current batch's draw call */
static void gl_draw_batch(GLsizei n, const void *ind) {
    if (s_sh_op == SH_AND) return;                       /* made when the shadows are darkened */
#ifdef __vita__
    extern SceGxmContext *gxm_context;                   /* (vitaGL's) */
    int noshade = s_sh_op == SH_COUNT && (s_bp[0xF3] >> 16 & 0x3F) == 0x3F;      /* no colour, no alpha test: the pixel shader needn't run */
    if (noshade) {
        sceGxmSetFrontFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_DISABLED);
        sceGxmSetBackFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_DISABLED);
    }
#endif
    glDrawElements(GL_TRIANGLES, n, GL_UNSIGNED_SHORT, ind);
#ifdef __vita__
    if (noshade) {
        sceGxmSetFrontFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
        sceGxmSetBackFragmentProgramEnable(gxm_context, SCE_GXM_FRAGMENT_PROGRAM_ENABLED);
    }
#endif
}
static void gl_flush_raw(void) {
    uint64_t t0 = host_time_us();
    host_gl_acquire();
    if (!s_ibo) glGenBuffers(1, &s_ibo);
    GLsizei st = (GLsizei)s_xv_stride;
    const void *vd = s_xv;
    if (s_xf_fattr) vd = gl_raw_floatify(s_xv_n, &st);
    if (s_xf_cvtx) { glBindBuffer(GL_ARRAY_BUFFER, 0); s_attr_base = (const uint8_t *)vd; }
    else {
        glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)s_xv_n * st, vd, GL_STREAM_DRAW);
        s_attr_base = NULL;
    }
    if (!s_xf_cidx) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)s_xi_n * 2, s_xi, GL_STREAM_DRAW);
    } else glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gl_raw_attribs(s_xf_fattr, st);
    gl_draw_batch(s_xi_n, s_xf_cidx ? (const void *)s_xi : (const void *)0);
    gx_draw_calls++;
    s_attr_base = NULL;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    gl_check("draw (GPU transform)");
    if (s_xf_check > 0) gl_xf_check();
    s_xv_n = 0; s_xi_n = 0;
    gx_glcall_us += host_time_us() - t0;
}

static void gl_flush_body(void);
static void gl_flush(void) {
    int ph = gx_phase;
    gx_phase = 3;
    gl_flush_body();
    gx_phase = ph;
}
static void gl_flush_body(void) {
    if (s_xv_n > 0 && s_xi_n > 0) gl_flush_raw();
    s_xv_n = 0; s_xi_n = 0;
    if (s_glv_n <= 0) {
#ifdef __vita__
        s_batch_ring = 0; s_gli_n = 0;
#endif
        return;
    }
    uint64_t t0 = host_time_us();
    host_gl_acquire();
    int ntex = s_batch_ntex;
    GLsizei st = GLV_STRIDE(ntex);
#ifdef __vita__
    int ring = s_batch_ring;
    if (ring) { glBindBuffer(GL_ARRAY_BUFFER, s_rvbo); vglBufferData(GL_ARRAY_BUFFER, s_glv); }
    else
#endif
    {
        glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)st * s_glv_n, s_glv, GL_STREAM_DRAW);
    }
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, st, (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)16);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, st, (void *)20);
    for (int t = 0; t < 8; t++) {
        if (t < ntex) {
            glEnableVertexAttribArray((GLuint)(3 + t));
            glVertexAttribPointer((GLuint)(3 + t), 3, GL_FLOAT, GL_FALSE, st, (void *)(24 + (size_t)t * 12));
        } else glDisableVertexAttribArray((GLuint)(3 + t));
    }
    for (int a = 11; a < 15; a++) glDisableVertexAttribArray((GLuint)a);
    if (!s_ibo) glGenBuffers(1, &s_ibo);
#ifdef __vita__
    if (ring) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ribo); vglBufferData(GL_ELEMENT_ARRAY_BUFFER, s_gli); }
    else
#endif
    {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)s_gli_n * 2, s_gli, GL_STREAM_DRAW);
    }
    gl_draw_batch(s_gli_n, (void *)0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
#ifdef __vita__
    if (ring) {                                         /* the data stays where it is: move the heads past it */
        s_vr.pos = s_vb0 + (uint32_t)st * (uint32_t)s_glv_n;
        s_ir.pos = s_ib0 + (uint32_t)s_gli_n * 2u;
        s_batch_ring = 0;
    }
#endif
    gx_draw_calls++;
    gl_check("draw");
    s_glv_n = 0; s_gli_n = 0;
    gx_glcall_us += host_time_us() - t0;
    if (++s_draws_since_swap > 4000) s_force_frame = 1;  /* acted on between batches (gl_batch_for) */
}

/* a BP register is about to change */
static void gl_bp_write(void) {
    if (s_glv_n || s_xv_n) gl_flush();
    s_gl_dirty = 1;
}

/* XF memory or registers are about to change: the GPU transform reads them */
static void gl_xf_write(void) {
    if (s_xv_n) { gl_flush(); }
    if (s_gl_xf) s_gl_dirty = 1;
    s_xf_gen++;
}

static void gl_upload_xf(tev_prog *p) {
    if (p->xf_gen == s_xf_gen) return;
    p->xf_gen = s_xf_gen;
    static float m[256], nm[128], lc[32], lp[32], ma[8], am[8], pr[8], vp[8];
    if (p->u_m != -1) { for (int i = 0; i < 256; i++) m[i] = xf_f((uint32_t)i); glUniform4fv(p->u_m, 64, m); }
    if (p->u_n != -1) {
        for (int j = 0; j < 32; j++) {
            for (int k = 0; k < 3; k++) nm[4 * j + k] = xf_f(0x400u + (uint32_t)(3 * j + k));
            nm[4 * j + 3] = 0;
        }
        glUniform4fv(p->u_n, 32, nm);
    }
    if (p->u_lc != -1 || p->u_lp != -1) {
        for (int L = 0; L < 8; L++) {
            uint32_t lb = 0x600u + (uint32_t)L * 16, c = s_xf[lb + 3];
            for (int k = 0; k < 4; k++) lc[4 * L + k] = ((c >> (24 - 8 * k)) & 255) / 255.f;
            for (int k = 0; k < 3; k++) lp[4 * L + k] = xf_f(lb + 10 + (uint32_t)k);
            lp[4 * L + 3] = 1;
        }
        if (p->u_lc != -1) glUniform4fv(p->u_lc, 8, lc);
        if (p->u_lp != -1) glUniform4fv(p->u_lp, 8, lp);
    }
    for (int ch = 0; ch < 2; ch++) {
        uint32_t mr = s_xf[0x100C + ch], ar = s_xf[0x100A + ch];
        for (int k = 0; k < 4; k++) { ma[4 * ch + k] = ((mr >> (24 - 8 * k)) & 255) / 255.f; am[4 * ch + k] = ((ar >> (24 - 8 * k)) & 255) / 255.f; }
    }
    if (p->u_mat != -1) glUniform4fv(p->u_mat, 2, ma);
    if (p->u_amb != -1) glUniform4fv(p->u_amb, 2, am);
    for (int i = 0; i < 6; i++) pr[i] = xf_f(0x1020u + (uint32_t)i);
    pr[6] = pr[7] = 0;
    if (p->u_proj != -1) glUniform4fv(p->u_proj, 2, pr);
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    vp[0] = 2.f * wd / EFB_W; vp[1] = 2.f * (xo - 342.f) / EFB_W;
    vp[2] = 2.f * ht / EFB_H; vp[3] = 2.f * (yo - 342.f) / EFB_H;
    vp[4] = 2.f * zr / 16777215.f; vp[5] = 2.f * fz / 16777215.f; vp[6] = vp[7] = 0;
    if (p->u_vp != -1) glUniform4fv(p->u_vp, 2, vp);
}

static void gl_tev_uniforms(tev_prog *p);

/* sets up program, uniforms, textures and fixed-function state for a batch */
static void gl_begin_batch(int ntex) {
    uint32_t gm = s_bp[0x00];
    int nst = (int)((gm >> 10) & 15) + 1, maps = 0;
    for (int s = 0; s < nst; s++) {
        uint32_t o = (s_bp[0x28 + s / 2] >> ((s & 1) * 12)) & 0xFFF;
        if ((o >> 6) & 1) maps |= 1 << (o & 7);
    }
    if (s_pcopy_n)                                       /* a texture of this batch is a copy still to be made */
        for (int m = 0; m < 8 && s_pcopy_n; m++) if (maps & (1 << m)) gl_copies_for_map(m);
    gl_bind_efb();
    tev_prog *p = tev_program();
    if (G.prog != p->prog) { glUseProgram(p->prog); G.prog = p->prog; }
    gl_tev_uniforms(p);
    for (int m = 0; m < 8; m++) if (maps & (1 << m)) {
        int w = 0, h = 0;
        uint16_t *wrap = NULL;
        GLuint t = gl_texture_for(m, &w, &h, &wrap);
        gls_bind_tex(m, t);
        if (t) { gls_unit(m); gl_sampler(m, t, w, h, wrap); }
    }
    gl_state();
    if (s_gl_xf) {
        gl_upload_xf(p);
        s_xv_ntx = xf_raw_texcoords(ntex);
        s_xv_stride = XV_BASE + 8 * s_xv_ntx;
    }
    s_batch_ntex = ntex;
    s_gl_dirty = 0;
}

static void gl_tev_uniforms(tev_prog *p) {
    float reg[16], k[16];
    for (int i = 0; i < 4; i++) {                        /* u_reg: PREV, C0, C1, C2 (BP 0xE0/0xE1 = PREV) */
        reg[4 * i + 0] = s_tevreg_init[i].r / 255.f; reg[4 * i + 1] = s_tevreg_init[i].g / 255.f;
        reg[4 * i + 2] = s_tevreg_init[i].b / 255.f; reg[4 * i + 3] = s_tevreg_init[i].a / 255.f;
        k[4 * i + 0] = s_konst[i].r / 255.f; k[4 * i + 1] = s_konst[i].g / 255.f;
        k[4 * i + 2] = s_konst[i].b / 255.f; k[4 * i + 3] = s_konst[i].a / 255.f;
    }
    if (p->u_reg != -1) glUniform4fv(p->u_reg, 4, reg);
    if (p->u_k != -1) glUniform4fv(p->u_k, 4, k);
    if (p->u_aref != -1) glUniform2f(p->u_aref, (float)(s_bp[0xF3] & 255), (float)((s_bp[0xF3] >> 8) & 255));
    if (p->u_dsta != -1) glUniform1f(p->u_dsta, (float)shadow_alpha() / 255.f);
    if (p->u_fog != -1) {
        uint32_t ab = ((s_bp[0xEE] >> 19) & 1) << 31 | ((s_bp[0xEE] >> 11) & 0xFF) << 23 | (s_bp[0xEE] & 0x7FF) << 12;
        uint32_t cb = ((s_bp[0xF1] >> 19) & 1) << 31 | ((s_bp[0xF1] >> 11) & 0xFF) << 23 | (s_bp[0xF1] & 0x7FF) << 12;
        float fa, fc;
        memcpy(&fa, &ab, 4); memcpy(&fc, &cb, 4);
        glUniform4f(p->u_fog, fa, fc, (float)(s_bp[0xEF] & 0xFFFFFF), (float)(s_bp[0xF0] & 31));
        uint32_t fcol = s_bp[0xF2];
        glUniform3f(p->u_fogcol, ((fcol >> 16) & 255) / 255.f, ((fcol >> 8) & 255) / 255.f, (fcol & 255) / 255.f);
    }
}


/* Debug: draw the batch again into two scratch framebuffers, once with the
 * GPU transform and once with the CPU one (xf_vertex), with depth, blending
 * and culling off, and compare the pictures. Logs batches that differ. */
gvtx *s_xchk;
static void gl_xf_check(void) {
    gls_reset();
    static GLuint fbo, tex[2], vbo2, vbo3, ibo2;
    static uint32_t *px[2];
    static int checked, reported;
    int probing = s_xf_probe > 0;
    if (!probing && (reported >= 20 || checked >= 20000)) return;
    if (probing && s_xf[0x1026] != 0) return;            /* the probe looks at 3D (perspective) batches */
    checked++;
    int W = EFB_W, H = EFB_H;
    if (!fbo) {
        glGenFramebuffers(1, &fbo); glGenTextures(2, tex); glGenBuffers(1, &vbo2); glGenBuffers(1, &vbo3); glGenBuffers(1, &ibo2);
        for (int i = 0; i < 2; i++) {
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            px[i] = (uint32_t *)malloc((size_t)W * H * 4);
        }
    }
    int n = s_xv_n;
    /* CPU-transformed copy of the batch */
    static glvtx *cv; static int ccap;
    if (ccap < n) { ccap = n + 4096; cv = (glvtx *)realloc(cv, sizeof(glvtx) * (size_t)ccap); }
    xf_prepare();
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    int ntex = s_batch_ntex;
    for (int i = 0; i < n; i++) { svtx sv; xf_vertex(&s_xchk[i], &sv); gl_vertex(&sv, &cv[i], wd, ht, zr, xo, yo, fz, ntex); }
    if (getenv("R3V_ZDUMP")) {                           /* depth range of this batch (debug) */
        float zmin = 1e30f, zmax = -1e30f, wmin = 1e30f, wmax = -1e30f;
        for (int i = 0; i < n; i++) {
            float z = cv[i].pos[2], w = cv[i].pos[3];
            if (w != 0) { float q = z / w; if (q < zmin) zmin = q; if (q > zmax) zmax = q; }
            if (w < wmin) wmin = w;
            if (w > wmax) wmax = w;
        }
        host_log("ZDUMP: zr %g fz %g p4 %g p5 %g proj %u: z/w %g..%g, w %g..%g", xf_f(0x101C), xf_f(0x101F),
                 xf_f(0x1024), xf_f(0x1025), (unsigned)s_xf[0x1026], zmin, zmax, wmin, wmax);
    }
    tev_prog *pg = tev_program();                  /* GPU-transform program (current key) */
    s_gl_xf = 0; tev_prog *pc = tev_program(); s_gl_xf = 1;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo2);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)s_xi_n * 2, s_xi, GL_STREAM_DRAW);
    /* variants: 0 as configured, 1 client-side indices, 2 float attributes */
    int nvar = probing ? XF_NVAR : 1, lit = 0, bad = 0, firstbad = -1, match[XF_NVAR] = { 0 };
    int bbox[XF_NVAR + 1][5];                            /* per picture: pixels, x0, y0, x1, y1 */
    for (int pass = -1; pass < nvar; pass++) {           /* -1: CPU reference */
        int out = pass < 0 ? 1 : 0;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[out], 0);
        glViewport(0, 0, W, H);
        glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
        int cidx = 0;
        if (pass >= 0) {
            int fl = probing ? k_xf_var[pass].fattr : s_xf_fattr;
            int cv2 = probing ? k_xf_var[pass].cvtx : s_xf_cvtx;
            cidx = probing ? k_xf_var[pass].cidx : s_xf_cidx;
            glUseProgram(pg->prog); gl_tev_uniforms(pg); pg->xf_gen = 0; gl_upload_xf(pg);
            GLsizei st = (GLsizei)s_xv_stride;
            const void *vd = s_xv;
            if (fl) vd = gl_raw_floatify(n, &st);
            if (cv2) { glBindBuffer(GL_ARRAY_BUFFER, 0); s_attr_base = (const uint8_t *)vd; }
            else {
                glBindBuffer(GL_ARRAY_BUFFER, vbo3);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)n * st, vd, GL_STREAM_DRAW);
                s_attr_base = NULL;
            }
            gl_raw_attribs(fl, st);
            s_attr_base = NULL;
        } else {
            glUseProgram(pc->prog); gl_tev_uniforms(pc);
            glBindBuffer(GL_ARRAY_BUFFER, vbo2);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(glvtx) * (size_t)n), cv, GL_STREAM_DRAW);
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(glvtx), (void *)offsetof(glvtx, pos));
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(glvtx), (void *)offsetof(glvtx, c0));
            glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(glvtx), (void *)offsetof(glvtx, c1));
            for (int t = 0; t < 8; t++) {
                if (t < ntex) { glEnableVertexAttribArray((GLuint)(3 + t)); glVertexAttribPointer((GLuint)(3 + t), 3, GL_FLOAT, GL_FALSE, sizeof(glvtx), (void *)(offsetof(glvtx, t) + (size_t)t * 12)); }
                else glDisableVertexAttribArray((GLuint)(3 + t));
            }
            for (int a = 11; a < 15; a++) glDisableVertexAttribArray((GLuint)a);
        }
        if (cidx) {
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glDrawElements(GL_TRIANGLES, s_xi_n, GL_UNSIGNED_SHORT, s_xi);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo2);
        } else glDrawElements(GL_TRIANGLES, s_xi_n, GL_UNSIGNED_SHORT, (void *)0);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px[out]);
        {   /* where this picture has pixels (diagnostics) */
            int *bb = bbox[pass + 1]; bb[0] = 0; bb[1] = W; bb[2] = H; bb[3] = -1; bb[4] = -1;
            for (int y = 0; y < H; y += 2) for (int x = 0; x < W; x += 2) if (px[out][y * W + x]) {
                bb[0]++; if (x < bb[1]) bb[1] = x; if (y < bb[2]) bb[2] = y; if (x > bb[3]) bb[3] = x; if (y > bb[4]) bb[4] = y;
            }
        }
        if (pass < 0) continue;
        int l = 0, b = 0, fb = -1;
        for (int i = 0; i < W * H; i++) {
            uint32_t a = px[0][i], c = px[1][i];
            if (a | c) l++;
            int d = 0;
            for (int k = 0; k < 32; k += 8) { int x = (int)((a >> k) & 255) - (int)((c >> k) & 255); if (x < 0) x = -x; if (x > d) d = x; }
            if (d > 24) { b++; if (fb < 0) fb = i; }
        }
        match[pass] = !(b > 16 && b * 50 > l);
        if (pass == 0) { lit = l; bad = b; firstbad = fb; }
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    static int nbad;
    if (!probing && checked % 2000 == 0) host_log("XF check: %d batches compared, %d differ", checked, nbad);
    if (!match[0] && (!probing || reported < 3)) {
        reported++; nbad++;
        const gvtx *g = &s_xchk[0];
        host_log("XF check: batch of %d vertices differs in %d of %d pixels (first at %d,%d: GPU %08x CPU %08x); "
                 "pnmtx %d texmtx0 %d, chans %u ctl %04x/%04x %04x/%04x, texgens %u tg0 %06x, proj %u, normal %.2f %.2f %.2f",
                 n, bad, lit, firstbad % W, firstbad / W, firstbad >= 0 ? (unsigned)px[0][firstbad] : 0u,
                 firstbad >= 0 ? (unsigned)px[1][firstbad] : 0u,
                 g->pnmtx, g->texmtx[0], (unsigned)(s_xf[0x1009] & 3), (unsigned)(s_xf[0x100E] & 0x7FFF), (unsigned)(s_xf[0x1010] & 0x7FFF),
                 (unsigned)(s_xf[0x100F] & 0x7FFF), (unsigned)(s_xf[0x1011] & 0x7FFF), (unsigned)(s_xf[0x103F] & 15),
                 (unsigned)(s_xf[0x1040] & 0xFFFFFF), (unsigned)s_xf[0x1026], g->nrm[0], g->nrm[1], g->nrm[2]);
    }
    if (probing && lit <= 200 && checked > 400) {        /* readback gives nothing (emulators): give up */
        host_log("GPU transform probe: no usable readback after %d batches, keeping the GPU transform", checked);
        s_xf_probe = 0;
        if (!getenv("R3V_XF_CHECK")) s_xf_check = 0;
    }
    int fix_new = 0;
    if (probing && lit > 200 && !s_xf_stages_done) {    /* stage diagnosis, once */
        int px_st[XF_NSTAGE], mis_st[XF_NSTAGE], view = s_gl_view, mn = (W * H + 3) / 4;
        uint8_t *masks = malloc((size_t)XF_NSTAGE * (size_t)mn);
        for (int st = 0; st < XF_NSTAGE; st++) {
            s_xf_stage = st; s_gl_view = 4;                  /* white: every drawn pixel counts */
            tev_prog *ps = tev_program();
            s_xf_stage = 0; s_gl_view = view;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[0], 0);
            glViewport(0, 0, W, H);
            glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
            glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
            glUseProgram(ps->prog); gl_tev_uniforms(ps); ps->xf_gen = 0; gl_upload_xf(ps);
            glBindBuffer(GL_ARRAY_BUFFER, 0); s_attr_base = s_xv;
            gl_raw_attribs(0, (GLsizei)s_xv_stride); s_attr_base = NULL;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            glDrawElements(GL_TRIANGLES, s_xi_n, GL_UNSIGNED_SHORT, s_xi);
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px[0]);
            int c = 0;
            for (int i = 0, j = 0; i < W * H; i += 4, j++) { c += px[0][i] != 0; if (masks) masks[st * mn + j] = px[0][i] != 0; }
            px_st[st] = c * 4;
        }
        s_xf_stages_done = 1;
        /* coverage reference: the "divided" stage (same screen positions as the real
         * shader, perspective division done in the shader) */
        for (int st = 0; st < XF_NSTAGE; st++) {
            int mis = 0;
            if (masks) for (int j = 0; j < mn; j++) mis += masks[st * mn + j] != masks[7 * mn + j];
            mis_st[st] = mis * 4;
        }
        free(masks);
        {   char line[400]; int k = snprintf(line, sizeof line, "GPU transform: pixels covered differently from the 'divided' stage:");
            for (int st = 0; st < XF_NSTAGE && k < (int)sizeof line - 16; st++) k += snprintf(line + k, sizeof line - (size_t)k, " %d", mis_st[st]);
            host_log("%s", line); }
        int ref_px = px_st[7];
        if (!s_xf_fix && ref_px > 400 && mis_st[0] * 5 > ref_px) {   /* the real shader is off: try the fixes */
            for (int f = 1; f <= 3 && !s_xf_fix; f++)
                if (mis_st[8 + f] * 20 < ref_px && px_st[8 + f] * 2 > ref_px) s_xf_fix = f;
            if (s_xf_fix) { fix_new = 1; host_log("GPU transform: using the fix '%s' (matches the CPU picture)", k_xf_fix_name[s_xf_fix]); }
            else host_log("GPU transform: no fix matches");
        }
        host_log("GPU transform stages (pixels; CPU %d): real %d, attributes only %d, +matrix %d, +projection %d, "
                 "z=0 %d, constant rows %d, baked constants %d, divided %d, old read-back %d, negated %d, z clamped %d, "
                 "z through z/w %d, positive w %d (fog %d)", bbox[0][0] * 4, px_st[0], px_st[1], px_st[2],
                 px_st[3], px_st[4], px_st[5], px_st[6], px_st[7], px_st[8], px_st[9], px_st[10], px_st[11], px_st[12], s_fog_vary);
    }
    if (probing && lit > 200 && !fix_new) {              /* a batch with enough pixels to judge */
        s_probe_n++;
        for (int v = 0; v < XF_NVAR; v++) s_probe_ok[v] += match[v];
        if (s_probe_n <= 3) {                            /* what the pictures look like, for diagnosis */
            char line[400]; int k = snprintf(line, sizeof line, "GPU transform probe: batch %d (%d vertices): CPU %d px [%d,%d-%d,%d]",
                                             s_probe_n, n, bbox[0][0], bbox[0][1], bbox[0][2], bbox[0][3], bbox[0][4]);
            for (int v = 0; v < XF_NVAR && k < (int)sizeof line - 40; v++)
                k += snprintf(line + k, sizeof line - (size_t)k, "; v%d %d px [%d,%d-%d,%d]%s", v, bbox[v + 1][0],
                              bbox[v + 1][1], bbox[v + 1][2], bbox[v + 1][3], bbox[v + 1][4], match[v] ? " ok" : "");
            host_log("%s", line);
        }
        if (--s_xf_probe == 0) {
            int pick = -1;
            for (int v = 0; v < XF_NVAR && pick < 0; v++) if (s_probe_ok[v] * 10 >= s_probe_n * 8) pick = v;
            char line[300]; int k = snprintf(line, sizeof line, "GPU transform probe: %d 3D batches matching the CPU transform:", s_probe_n);
            for (int v = 0; v < XF_NVAR; v++) k += snprintf(line + k, sizeof line - (size_t)k, " %s %d,", k_xf_var[v].name, s_probe_ok[v]);
            host_log("%s", line);
            if (pick >= 0) {
                s_xf_cvtx = k_xf_var[pick].cvtx; s_xf_cidx = k_xf_var[pick].cidx; s_xf_fattr = k_xf_var[pick].fattr;
                host_log("GPU transform probe: keeping the GPU transform (%s)", k_xf_var[pick].name);
                xf_probe_save(1, s_xf_fix, pick);
            } else { s_gl_xf = 0; host_log("GPU transform probe: no variant matches, switching to the CPU transform"); xf_probe_save(0, 0, 0); }
            if (!getenv("R3V_XF_CHECK")) s_xf_check = 0;
        }
    }
    s_gl_dirty = 1;
    gl_bind_efb();
}


/* Fast path for the GPU transform: decode a primitive's vertices straight
 * into the raw GPU layout, from a per-primitive plan (one step per attribute
 * present), starting each vertex from a template that holds the defaults.
 * Colours stay bytes; nothing is decoded that the shader will not read. */
enum { ST_MTX, ST_POS, ST_NRM, ST_COL, ST_TEX };
typedef struct { uint8_t kind, mode, fmt, cnt, arr, dst, skip, pad; float scale; } dstep;

static GLC_INLINE float rd_f(const uint8_t *q, int fmt, float scale) {
    switch (fmt) {
    case 0: return (float)q[0] * scale;
    case 1: return (float)(int8_t)q[0] * scale;
    case 2: return (float)(uint16_t)(q[0] << 8 | q[1]) * scale;
    case 3: return (float)(int16_t)(q[0] << 8 | q[1]) * scale;
    default: { uint32_t u = (uint32_t)q[0] << 24 | q[1] << 16 | q[2] << 8 | q[3]; float v; memcpy(&v, &u, 4); return v; }
    }
}

static void rd_col(const uint8_t *q, int fmt, uint8_t *o) {
    switch (fmt) {
    case 0: { uint16_t v = (uint16_t)(q[0] << 8 | q[1]); uint32_t c = c565(v); o[0] = (uint8_t)c; o[1] = (uint8_t)(c >> 8); o[2] = (uint8_t)(c >> 16); o[3] = 255; break; }
    case 1: case 2: o[0] = q[0]; o[1] = q[1]; o[2] = q[2]; o[3] = 255; break;
    case 3: { uint16_t v = (uint16_t)(q[0] << 8 | q[1]); o[0] = (uint8_t)(((v >> 12) & 15) * 17); o[1] = (uint8_t)(((v >> 8) & 15) * 17); o[2] = (uint8_t)(((v >> 4) & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break; }
    case 4: { uint32_t v = (uint32_t)q[0] << 16 | q[1] << 8 | q[2]; o[0] = (uint8_t)(((v >> 18) & 63) * 255 / 63); o[1] = (uint8_t)(((v >> 12) & 63) * 255 / 63); o[2] = (uint8_t)(((v >> 6) & 63) * 255 / 63); o[3] = (uint8_t)((v & 63) * 255 / 63); break; }
    default: o[0] = q[0]; o[1] = q[1]; o[2] = q[2]; o[3] = q[3]; break;
    }
}

/* decodes count vertices at data into s_xv (space already reserved) */
static void gl_decode_raw(int vat, const uint8_t *data, int count, int ntx, int stride) {
    const vat_t v = s_dec_vat;
    dstep st[24]; int ns = 0;
    uint8_t tmpl[XV_BASE + 64];
    memset(tmpl, 0, sizeof tmpl);
    float *tf = (float *)tmpl;
    tf[5] = 1.f;                                         /* normal (0, 0, 1) */
    memset(tmpl + 24, 255, 8);                           /* colours: white */
    uint32_t ma = s_cp[0x30], mb = s_cp[0x40];
    tmpl[32] = (uint8_t)(ma & 63);
    for (int t = 0; t < 4; t++) tmpl[33 + t] = (uint8_t)((ma >> (6 + 6 * t)) & 63);
    for (int t = 0; t < 4; t++) tmpl[37 + t] = (uint8_t)((mb >> (6 * t)) & 63);
    for (int i = 0; i < 9; i++) if (s_dec_mode[i]) { dstep d = { ST_MTX, 1, 0, 1, 0, (uint8_t)(32 + i), 0, 0, 0 }; st[ns++] = d; }
    int m;
    if ((m = s_dec_mode[9])) { dstep d = { ST_POS, (uint8_t)m, (uint8_t)v.posfmt, (uint8_t)(v.poscnt ? 3 : 2), 0, 0, 0, 0, v.posscale }; st[ns++] = d; }
    if ((m = s_dec_mode[10])) {
        float sc = v.nrmfmt == 1 ? 1.f / 64 : v.nrmfmt == 3 ? 1.f / 16384 : 1.f;
        dstep d = { ST_NRM, (uint8_t)m, (uint8_t)v.nrmfmt, 3, 1, 12, (uint8_t)(v.nrmcnt ? (v.nrmidx3 ? 2 : 6) : 0), 0, sc };
        st[ns++] = d;
    }
    for (int k = 0; k < 2; k++) if ((m = s_dec_mode[11 + k])) { dstep d = { ST_COL, (uint8_t)m, (uint8_t)v.colfmt[k], 4, (uint8_t)(2 + k), (uint8_t)(24 + 4 * k), 0, 0, 0 }; st[ns++] = d; }
    for (int t = 0; t < 8; t++) if ((m = s_dec_mode[13 + t])) {
        dstep d = { ST_TEX, (uint8_t)m, (uint8_t)v.texfmt[t], (uint8_t)(v.texcnt[t] ? 2 : 1), (uint8_t)(4 + t),
                    (uint8_t)(t < ntx ? XV_BASE + 8 * t : 255), 0, 0, v.texscale[t] };
        st[ns++] = d;
    }
    uint32_t base[12], astride[12];
    for (int a = 0; a < 12; a++) { base[a] = s_cp[0xA0 + a] & 0x03FFFFFF; astride[a] = s_cp[0xB0 + a] & 0xFF; }
    int vsize = vertex_size(vat);
    const uint8_t *p = data;
    uint8_t *o = s_xv + (size_t)s_xv_n * stride;
    for (int i = 0; i < count; i++, o += stride) {
        memcpy(o, tmpl, (size_t)stride);
        const uint8_t *q = p;
        for (int k = 0; k < ns; k++) {
            const dstep *d = &st[k];
            const uint8_t *src;
            if (d->mode == 1) src = q;
            else if (d->mode == 2) { src = gk_mem + ((base[d->arr] + (uint32_t)*q * astride[d->arr]) & 0x01FFFFFF); q += 1; }
            else { src = gk_mem + ((base[d->arr] + (uint32_t)(q[0] << 8 | q[1]) * astride[d->arr]) & 0x01FFFFFF); q += 2; }
            switch (d->kind) {
            case ST_MTX: o[d->dst] = (uint8_t)(src[0] & 63); q += 1; break;
            case ST_POS: case ST_NRM: case ST_TEX: {
                int cs = d->fmt <= 1 ? 1 : d->fmt <= 3 ? 2 : 4;
                if (d->dst != 255) {
                    float *f = (float *)(o + d->dst);
                    for (int c = 0; c < d->cnt; c++) f[c] = rd_f(src + c * cs, d->fmt, d->scale);
                }
                if (d->mode == 1) q += cs * (d->cnt + (d->kind == ST_NRM && d->skip == 6 ? 6 : 0));
                else if (d->kind == ST_NRM && d->skip == 2) q += d->mode == 2 ? 2 : 4;   /* NBT with 3 indices */
                break;
            }
            case ST_COL:
                rd_col(src, d->fmt, o + d->dst);
                if (d->mode == 1) q += color_size(d->fmt);
                break;
            }
        }
        p += vsize;
    }
}

/* GPU transform: append decoded vertices and the triangle indices of one primitive.
 * With data != NULL the vertices are decoded here (fast path); otherwise gs
 * holds them already decoded (used by the transform check). */
static void gl_draw_raw_any(int prim, const gvtx *gs, int vat, const uint8_t *data, int count);
static void gl_draw_raw(int prim, const gvtx *gs, int count) { gl_draw_raw_any(prim, gs, 0, NULL, count); }
static void gl_draw_raw_data(int prim, int vat, const uint8_t *data, int count) { gl_draw_raw_any(prim, NULL, vat, data, count); }

static void gl_draw_raw_any(int prim, const gvtx *gs, int vat, const uint8_t *data, int count) {
    host_gl_acquire();
    uint32_t gm = s_bp[0x00];
    int ntex = (int)(gm & 15);
    if (ntex > 8) ntex = 8;
    int nidx = 0;
    switch (prim) {
    case 0: case 1: nidx = (count / 4) * 6; break;
    case 2: nidx = (count / 3) * 3; break;
    case 3: case 4: nidx = count >= 3 ? (count - 2) * 3 : 0; break;
    default: return;                                    /* lines / points: not drawn yet */
    }
    if (nidx <= 0) return;
    if (s_gl_dirty || ntex != s_batch_ntex) {
        gl_flush();
        if (s_force_frame) gl_force_frame_end();         /* between batches: no state to keep */
        uint64_t t0 = host_time_us();
        gl_begin_batch(ntex);
        gx_glcall_us += host_time_us() - t0;
    }
    if (s_xv_n + count > 65535) gl_flush();             /* 16-bit indices */
    if (s_xv_cap < (s_xv_n + count) * s_xv_stride) {
        s_xv_cap = (s_xv_n + count) * s_xv_stride + 256 * 1024;
        s_xv = (uint8_t *)realloc(s_xv, (size_t)s_xv_cap);
    }
    if (s_xi_cap < s_xi_n + nidx) {
        s_xi_cap = s_xi_n + nidx + 64 * 1024;
        s_xi = (uint16_t *)realloc(s_xi, sizeof(uint16_t) * (size_t)s_xi_cap);
    }
    int ntx = s_xv_ntx, base = s_xv_n;
    uint8_t *o = s_xv + (size_t)s_xv_n * s_xv_stride;
    if (data) gl_decode_raw(vat, data, count, ntx, s_xv_stride);
    else for (int i = 0; i < count; i++, o += s_xv_stride) {
        const gvtx *g = &gs[i];
        float *f = (float *)o;
        f[0] = g->pos[0]; f[1] = g->pos[1]; f[2] = g->pos[2];
        f[3] = g->nrm[0]; f[4] = g->nrm[1]; f[5] = g->nrm[2];
        for (int k = 0; k < 4; k++) { o[24 + k] = col8(g->col[0][k]); o[28 + k] = col8(g->col[1][k]); }
        o[32] = (uint8_t)g->pnmtx;
        for (int t = 0; t < 7; t++) o[33 + t] = (uint8_t)g->texmtx[t];
        o[40] = (uint8_t)g->texmtx[7]; o[41] = o[42] = o[43] = 0;
        float *tx = (float *)(o + XV_BASE);
        for (int t = 0; t < ntx; t++) { tx[2 * t] = g->tex[t][0]; tx[2 * t + 1] = g->tex[t][1]; }
    }
    if (s_xf_check > 0 && gs) {
        static int cap;
        extern gvtx *s_xchk;
        if (cap < s_xv_n + count) { cap = s_xv_n + count + 4096; s_xchk = (gvtx *)realloc(s_xchk, sizeof(gvtx) * (size_t)cap); }
        memcpy(s_xchk + s_xv_n, gs, sizeof(gvtx) * (size_t)count);
    }
    s_xv_n += count;
    uint16_t *ix = s_xi + s_xi_n;
    #define T(a, b, c) do { *ix++ = (uint16_t)(base + (a)); *ix++ = (uint16_t)(base + (b)); *ix++ = (uint16_t)(base + (c)); } while (0)
    switch (prim) {
    case 0: case 1: for (int i = 0; i + 3 < count; i += 4) { T(i, i + 1, i + 2); T(i, i + 2, i + 3); } break;
    case 2: for (int i = 0; i + 2 < count; i += 3) T(i, i + 1, i + 2); break;
    case 3: for (int i = 0; i + 2 < count; i++) { if (i & 1) T(i + 1, i, i + 2); else T(i, i + 1, i + 2); } break;
    case 4: for (int i = 1; i + 1 < count; i++) T(0, i, i + 1); break;
    }
    #undef T
    s_xi_n = (int)(ix - s_xi);
    s_px_drawn += (uint32_t)count;
}

static void gl_reserve(int count, int ntri);
static void gl_emit_indices(int prim, int b, int count);
static int gl_prim_tris(int prim, int count);
static int gl_prim_tris(int prim, int count) {
    switch (prim) {
    case 0: case 1: return (count / 4) * 2;
    case 2: return count / 3;
    case 3: case 4: return count >= 3 ? count - 2 : 0;
    default: return 0;                                  /* lines / points: not drawn yet */
    }
}

/* the batch matches the current state and has room: returns its texture coordinate count */
static int gl_batch_for(int count, int ntri) {
    host_gl_acquire();
    int ntex = (int)(s_bp[0x00] & 15);
    if (ntex > 8) ntex = 8;
    if (s_gl_dirty || ntex != s_batch_ntex) {
        gl_flush();
        uint64_t t0 = host_time_us();
        gl_begin_batch(ntex);
        gx_glcall_us += host_time_us() - t0;
    }
    gl_reserve(count, ntri);
    return ntex;
}

static void gl_draw_primitive(int prim, const svtx *vs, int count) {
    int ntri = gl_prim_tris(prim, count);
    if (ntri <= 0) return;
    int ntex = gl_batch_for(count, ntri);
    float wd = xf_f(0x101A), ht = xf_f(0x101B), zr = xf_f(0x101C), xo = xf_f(0x101D), yo = xf_f(0x101E), fz = xf_f(0x101F);
    int b = s_glv_n, st = GLV_STRIDE(ntex);
    for (int i = 0; i < count; i++) {
        glvtx g;
        gl_vertex(&vs[i], &g, wd, ht, zr, xo, yo, fz, ntex);
        memcpy(s_glv + (size_t)(b + i) * st, &g, (size_t)st);
    }
    gl_emit_indices(prim, b, count);
}

/* room for count more vertices and ntri triangles in the batch */
static void gl_reserve(int count, int ntri) {
    if (s_glv_n + count > 65535) gl_flush();             /* 16-bit indices */
#ifdef __vita__
    if (gl_ring_reserve(count, ntri)) return;
#endif
    size_t need = (size_t)(s_glv_n + count) * GLV_STRIDE(8);
    if (s_hv_cap < need) {
        s_hv_cap = need + 4096 * GLV_STRIDE(8);
        s_hv = (uint8_t *)realloc(s_hv, s_hv_cap);
    }
    if (s_hi_cap < (size_t)(s_gli_n + ntri * 3)) {
        s_hi_cap = (size_t)(s_gli_n + ntri * 3) + 16384;
        s_hi = (uint16_t *)realloc(s_hi, sizeof(uint16_t) * s_hi_cap);
    }
    s_glv = s_hv; s_gli = s_hi;
}

/* triangles of a primitive whose count vertices start at batch vertex b */
static void gl_emit_indices(int prim, int b, int count) {
    uint16_t *q = s_gli + s_gli_n;
    #define T(a, c, d) do { q[0] = (uint16_t)(b + (a)); q[1] = (uint16_t)(b + (c)); q[2] = (uint16_t)(b + (d)); q += 3; } while (0)
    switch (prim) {
    case 0: case 1: for (int i = 0; i + 3 < count; i += 4) { T(i, i + 1, i + 2); T(i, i + 2, i + 3); } break;
    case 2: for (int i = 0; i + 2 < count; i += 3) T(i, i + 1, i + 2); break;
    case 3: for (int i = 0; i + 2 < count; i++) { if (i & 1) T(i + 1, i, i + 2); else T(i, i + 1, i + 2); } break;
    case 4: for (int i = 1; i + 1 < count; i++) T(0, i, i + 1); break;
    }
    #undef T
    int ni = (int)(q - (s_gli + s_gli_n));
    s_px_drawn += (uint32_t)ni;
    s_gli_n += ni;
    s_glv_n = b + count;
}

/* ------------------------------------------------------------ quads */

/* draw tex (with uv rect) into the current framebuffer area (x, y, w, h) of a
 * target of size tw x th; flip_v flips the picture vertically */
static void gl_quad(GLuint tex, float u0, float v0, float u1, float v1, int mode) {
    gls_reset();
    float q[4][8] = {
        { -1, -1, 0, 1, u0, v0, 0, 0 }, { 1, -1, 0, 1, u1, v0, 0, 0 },
        { -1, 1, 0, 1, u0, v1, 0, 0 }, { 1, 1, 0, 1, u1, v1, 0, 0 } };
    glUseProgram(s_blit_prog);
    glUniform1i(s_blit_u_tex, 0);
    glUniform1f(s_blit_u_mode, (float)mode);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindBuffer(GL_ARRAY_BUFFER, s_quad_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof q, q, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void *)16);
    for (int a = 2; a < 15; a++) glDisableVertexAttribArray((GLuint)a);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ------------------------------------------------------------ EFB copies */

static void gl_clear_rect(int x0, int y0, int w, int h) {
    gl_run_copies(0);
    gls_reset();
    gl_flush();
    s_gl_dirty = 1;
    uint32_t cm = s_bp[0x41], zm = s_bp[0x40];
    int cupd = (int)((cm >> 3) & 1), aupd = (int)((cm >> 4) & 1), zupd = (int)((zm >> 4) & 1);
    gl_bind_efb();
    if (s_zrange_set) { glDepthRangef(0.f, 1.f); s_zrange_set = 0; }
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0 * s_gl_scale, y0 * s_gl_scale, w * s_gl_scale, h * s_gl_scale);
    uint32_t ar = s_bp[0x4F], gb = s_bp[0x50];
    glClearColor((ar & 255) / 255.f, ((gb >> 8) & 255) / 255.f, (gb & 255) / 255.f, ((ar >> 8) & 255) / 255.f);
    glClearDepthf((float)(s_bp[0x51] & 0xFFFFFF) / 16777215.f);
    GLbitfield bits = 0;
    if (cupd || aupd) {
        glColorMask(cupd ? GL_TRUE : GL_FALSE, cupd ? GL_TRUE : GL_FALSE, cupd ? GL_TRUE : GL_FALSE, aupd ? GL_TRUE : GL_FALSE);
        bits |= GL_COLOR_BUFFER_BIT;
    }
    if (zupd) { glDepthMask(GL_TRUE); bits |= GL_DEPTH_BUFFER_BIT; }
    if (aupd && efb_has_alpha()) {                       /* the shadow counter, too */
        glClearStencil((GLint)((ar >> 10) & 63)); glStencilMask(0xFF); bits |= GL_STENCIL_BUFFER_BIT;
        s_sh_anded = 0;
    }
#ifdef __vita__
    /* vitaGL's clear writes all four channels, whatever the colour mask says: with only
     * the colour enabled it also wiped the alpha (and with it, all shadows) */
    if (cupd && !aupd) glClearColor((ar & 255) / 255.f, ((gb >> 8) & 255) / 255.f, (gb & 255) / 255.f, (float)s_alpha_fill / 255.f);
    if (!cupd) bits &= ~(GLbitfield)GL_COLOR_BUFFER_BIT;
#endif
    if (bits) glClear(bits);
}

/* Framebuffers for EFB copies, one per target size. With a single framebuffer
 * every copy of another size made vitaGL destroy and recreate its render
 * target and depth buffer; the old ones are only freed a few presented frames
 * later, and its per-frame list of render targets to free holds 128 with no
 * bounds check. A run of copies without a presented frame (an area loading)
 * could exhaust render targets or memory: sceGxmBeginScene then failed and
 * vitaGL wrote through a null uniform buffer (the crash of the device dump). */
#define COPY_FBOS 8
static struct { GLuint fbo; int w, h; uint32_t used; } s_cfbo[COPY_FBOS];
static uint32_t s_cfbo_clock;
static void gl_bind_copy_target(GLuint tex, int w, int h) {
    int pick = -1, lru = 0;
    for (int i = 0; i < COPY_FBOS; i++) {
        if (s_cfbo[i].fbo && s_cfbo[i].w == w && s_cfbo[i].h == h) { pick = i; break; }
        if (s_cfbo[i].used < s_cfbo[lru].used) lru = i;
    }
    if (pick < 0) {
        pick = lru;
        if (s_cfbo[pick].fbo) glDeleteFramebuffers(1, &s_cfbo[pick].fbo);
        glGenFramebuffers(1, &s_cfbo[pick].fbo);
        s_cfbo[pick].w = w; s_cfbo[pick].h = h;
        s_rt_new_since_swap++;
    }
    s_cfbo[pick].used = ++s_cfbo_clock;
    glBindFramebuffer(GL_FRAMEBUFFER, s_cfbo[pick].fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
}

/* Copies made later (R3V_DEFER_COPIES, default 1). On the Vita's GPU a copy of
 * the EFB means ending the EFB's scene (its colour and depth written out to
 * memory), a scene for the copy, and a new EFB scene that reads them back in.
 * One area of the game makes about 60 small copies (16x16) per frame: 60 of
 * those round trips took the GX thread to 110 ms per frame and the game,
 * which waits for the GX thread, to 7-9 fps (device log of round 23). Small
 * copies are now remembered and all made together, from the EFB as it is
 * then: when a draw is about to use one of them as a texture, before a copy
 * whose source overlaps one of theirs (the same corner of the EFB used over
 * and over), before any other copy or clear, and at the end of the frame (the
 * copy to the XFB ends the EFB's scene anyway). Copies that clear the EFB are
 * made at once, as before. */
#define DEFER_MAX_PIXELS (128 * 128)
static int s_defer_on = -1, s_defer_any, s_copy_every = 1;
uint32_t gx_copies_skipped, gx_copy_us;     /* stats: copies left out (R3V_COPY_EVERY); time making copies */
uint32_t gx_copies_deferred, gx_copy_runs, gx_copy_runs_use, gx_copy_runs_overlap, gx_copy_runs_draw;     /* stats */

static void gl_run_copies(int why) {
    if (!s_pcopy_n) return;
    uint64_t t0 = host_time_us();
    gls_reset();
    gl_flush();
    s_gl_dirty = 1;
    int n = s_pcopy_n;
    s_pcopy_n = 0;                                       /* (presenting, below, runs copies too) */
    for (int i = 0; i < n; i++) {
        pend_copy *p = &s_pcopy[i];
        efb_tex *e = &s_efbtex[p->e];
        int pw = (int)e->w * s_gl_scale, ph = (int)e->h * s_gl_scale;
        if (p->alloc) {
            glBindTexture(GL_TEXTURE_2D, e->tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        }
        gl_bind_copy_target(e->tex, pw, ph);
        glViewport(0, 0, pw, ph);
        gl_quad(s_efb_tex, p->u0, p->v0, p->u1, p->v1, p->mode);
        e->wrap = 0xFFFF;
        e->pending = 0;
    }
    gx_copy_runs++;
    if (why == 1) gx_copy_runs_use++;
    if (why == 2) gx_copy_runs_overlap++;
    if (why == 3) gx_copy_runs_draw++;
    gls_reset();
    gl_bind_efb();
    gl_check("copies made later");
    gx_copy_us += (uint32_t)(host_time_us() - t0);
    if (++s_copies_since_swap > COPIES_BEFORE_FRAME_END || s_rt_new_since_swap > RT_BEFORE_FRAME_END) gl_force_frame_end();
}

/* A draw is coming: waiting copies whose source it may draw over are made
 * first (R3V_DEFER_COPIES=1). Where it may draw: the viewport and the scissor
 * rectangle. With R3V_DEFER_COPIES=2 they wait anyway (faster when the game
 * draws between copies; an effect can then show what was drawn after it). */
static void gl_copies_before_draw(void) {
    if (s_defer_on != 1) return;
    float wd = xf_f(0x101A), ht = xf_f(0x101B), xo = xf_f(0x101D) - 342.f, yo = xf_f(0x101E) - 342.f;
    if (wd < 0) wd = -wd;
    if (ht < 0) ht = -ht;
    int vx0 = (int)(xo - wd), vx1 = (int)(xo + wd) + 1, vy0 = (int)(yo - ht), vy1 = (int)(yo + ht) + 1;
    int sx0 = (int)(s_bp[0x20] >> 12 & 0x7FF) - 342, sy0 = (int)(s_bp[0x20] & 0x7FF) - 342;
    int sx1 = (int)(s_bp[0x21] >> 12 & 0x7FF) - 342 + 1, sy1 = (int)(s_bp[0x21] & 0x7FF) - 342 + 1;
    if (sx1 <= sx0 || (s_bp[0x21] == 0 && s_bp[0x20] == 0)) { sx0 = 0; sy0 = 0; sx1 = EFB_W; sy1 = EFB_H; }
    int x0 = vx0 > sx0 ? vx0 : sx0, x1 = vx1 < sx1 ? vx1 : sx1, y0 = vy0 > sy0 ? vy0 : sy0, y1 = vy1 < sy1 ? vy1 : sy1;
    for (int i = 0; i < s_pcopy_n; i++) {
        pend_copy *p = &s_pcopy[i];
        if (x0 < p->x0 + p->w && p->x0 < x1 && y0 < p->y0 + p->h && p->y0 < y1) { gl_run_copies(3); return; }
    }
}

/* a batch is about to sample texture map m: a copy still waiting for it is made first */
static void gl_copies_for_map(int m) {
    static const uint8_t img0[8] = { 0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB };
    static const uint8_t img3[8] = { 0x94, 0x95, 0x96, 0x97, 0xB4, 0xB5, 0xB6, 0xB7 };
    uint32_t i0 = s_bp[img0[m]];
    uint32_t addr = ((s_bp[img3[m]] & 0xFFFFFF) << 5) & 0x01FFFFFF;
    uint32_t tw = (i0 & 0x3FF) + 1, th = ((i0 >> 10) & 0x3FF) + 1;
    for (int i = 0; i < s_pcopy_n; i++) {
        efb_tex *e = &s_efbtex[s_pcopy[i].e];
        if (e->addr == addr && e->w == tw && e->h == th) { gl_run_copies(1); return; }
    }
}

/* to a texture the game will sample: kept on the GPU, keyed by address */
uint32_t gx_efb_copies;                 /* stats: EFB copies to textures */
static void gl_copy_to_texture(uint32_t dst, int x0, int y0, int w, int h, int fmt, int half, int intensity, int clear) {
    gx_efb_copies++;
    dst &= 0x01FFFFE0u;
    int tw = half ? w / 2 : w, th = half ? h / 2 : h;
    if (tw < 1 || th < 1) return;
    /* conversion pass: EFB region -> texture (intensity formats, opaque formats) */
    /* copy formats: 0 R4/I4, 1 R8/I8, 2 RA4/IA4, 3 RA8/IA8 (intensity with bit 15
     * of the copy register, raw channels without), 4 RGB565, 5 RGB5A3, 6 RGBA8,
     * 7 A8, 8 R8, 9 G8, 10 B8, 11 RG8, 12 GB8 */
    static const signed char raw_mode[16] = { 4, 4, 10, 10, 3, 0, 0, 7, 4, 5, 6, 8, 9, 0, 0, 0 };
    int mode = raw_mode[fmt & 15];
    if (intensity && fmt <= 1) mode = 1;
    else if (intensity && fmt <= 3) mode = 2;
    float u0 = (float)x0 / EFB_W, u1 = (float)(x0 + w) / EFB_W, v0 = (float)y0 / EFB_H, v1 = (float)(y0 + h) / EFB_H;
    if (s_defer_on < 0) {
        const char *d = getenv("R3V_DEFER_COPIES");
        s_defer_on = d ? atoi(d) : 1;
        const char *ce = getenv("R3V_COPY_EVERY");
        s_copy_every = ce ? atoi(ce) : 2;      /* 2 by default since round 25 (the swamp: 11 -> 15 fps) */
        if (s_copy_every < 1) s_copy_every = 1;
        if (s_copy_every > 8) s_copy_every = 8;
        if (s_copy_every > 1) host_log("small copies: each repeated one made every %d frames (R3V_COPY_EVERY)", s_copy_every);
#ifndef __vita__
        s_defer_any = getenv("R3V_DEFER_ANY") && atoi(getenv("R3V_DEFER_ANY"));   /* tests: copies of any size wait */
        if (getenv("R3V_DUMP_COPIES") && atoi(getenv("R3V_DUMP_COPIES"))) s_defer_on = 0;
#endif
    }
    if (s_defer_on && !clear && (tw * th <= DEFER_MAX_PIXELS || s_defer_any)) {
        efb_tex *e = NULL;
        for (int i = 0; i < EFB_TEXS; i++) if (s_efbtex[i].tex && s_efbtex[i].addr == dst) e = &s_efbtex[i];
        /* R3V_COPY_EVERY=n (default 2): the same copy as last frame (same place, size and source
         * area) is made only every n-th frame; in between, the texture keeps the
         * last one. Spread over the frames by address, so each frame makes about
         * 1/n of them. */
        if (s_copy_every > 1 && e && e->sized && !e->pending && e->w == (uint32_t)tw && e->h == (uint32_t)th &&
            e->fmt == (uint32_t)fmt && e->sx == x0 && e->sy == y0 && e->sw == w && e->sh == h &&
            gx_frame_count - e->frame <= (uint32_t)s_copy_every &&
            (gx_frame_count + (dst >> 5) * 2654435761u % 64u) % (uint32_t)s_copy_every != 0) {
            gx_copies_skipped++;
            return;
        }
        /* The same EFB area as a waiting copy. With R3V_DEFER_COPIES=1 a draw that
         * could have changed it made the waiting copy already, so both see the same
         * picture and can wait together (the game copies each area twice in a row:
         * round 24's log). With 2, a draw since then may have changed it. */
        if (s_defer_on == 2)
            for (int i = 0; i < s_pcopy_n; i++) {
                pend_copy *p = &s_pcopy[i];
                if (p->seq != s_draw_seq && x0 < p->x0 + p->w && p->x0 < x0 + w && y0 < p->y0 + p->h && p->y0 < y0 + h) { gl_run_copies(2); break; }
            }
        if (e && e->pending) gl_run_copies(0);           /* (a second copy to the same place before the first was used) */
        if (!e) {
            e = &s_efbtex[s_efbtex_next];
            if (e->pending) gl_run_copies(0);            /* the slot is taken by a waiting copy */
            s_efbtex_next = (s_efbtex_next + 1) % EFB_TEXS;
        }
        if (!e->tex) glGenTextures(1, &e->tex);
        pend_copy *p = &s_pcopy[s_pcopy_n++];
        p->e = (int)(e - s_efbtex);
        p->x0 = x0; p->y0 = y0; p->w = w; p->h = h;
        p->u0 = u0; p->v0 = v0; p->u1 = u1; p->v1 = v1; p->mode = mode; p->seq = s_draw_seq;
        p->alloc = e->w != (uint32_t)tw || e->h != (uint32_t)th || e->addr != dst || !e->sized;
        e->addr = dst; e->w = (uint32_t)tw; e->h = (uint32_t)th; e->fmt = (uint32_t)fmt;
        e->pending = 1; e->sized = 1;
        e->sx = (int16_t)x0; e->sy = (int16_t)y0; e->sw = (int16_t)w; e->sh = (int16_t)h; e->frame = gx_frame_count;
        gx_copies_deferred++;
        goto log_kind;
    }
    gl_run_copies(0);
    uint64_t tc0 = host_time_us();
    gls_reset();
    gl_flush();
    s_gl_dirty = 1;
    efb_tex *e = NULL;
    for (int i = 0; i < EFB_TEXS; i++) if (s_efbtex[i].tex && s_efbtex[i].addr == dst) e = &s_efbtex[i];
    if (!e) { e = &s_efbtex[s_efbtex_next]; s_efbtex_next = (s_efbtex_next + 1) % EFB_TEXS; }
    if (!e->tex) glGenTextures(1, &e->tex);
    glBindTexture(GL_TEXTURE_2D, e->tex);
    if (e->w != (uint32_t)tw || e->h != (uint32_t)th || e->addr != dst || !e->sized) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw * s_gl_scale, th * s_gl_scale, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    e->addr = dst; e->w = (uint32_t)tw; e->h = (uint32_t)th; e->fmt = (uint32_t)fmt; e->sized = 1;
    e->sx = (int16_t)x0; e->sy = (int16_t)y0; e->sw = (int16_t)w; e->sh = (int16_t)h; e->frame = gx_frame_count;
    gl_bind_copy_target(e->tex, tw * s_gl_scale, th * s_gl_scale);
    glViewport(0, 0, tw * s_gl_scale, th * s_gl_scale);
    gl_quad(s_efb_tex, u0, v0, u1, v1, mode);
    e->wrap = 0xFFFF;                                     /* sampler state set at first use */
#ifndef __vita__
    {   /* R3V_DUMP_COPIES=1 (frame dump replays): every copy as a picture, with the EFB it came from */
        static int dc = -1, n;
        if (dc < 0) dc = getenv("R3V_DUMP_COPIES") && atoi(getenv("R3V_DUMP_COPIES"));
        if (dc) {
            int pw = tw * s_gl_scale, ph = th * s_gl_scale;
            uint8_t *px = (uint8_t *)malloc((size_t)(EFB_W * s_gl_scale) * (size_t)(EFB_H * s_gl_scale) * 4);
            char name[128];
            snprintf(name, sizeof name, "copy%02d_%08x_%dx%d_fmt%d%s%s_src%d,%d.ppm", n, (unsigned)dst, tw, th, fmt,
                     half ? "_half" : "", (s_bp[0x43] & 7) == 3 ? "_DEPTH" : "", x0, y0);
            glReadPixels(0, 0, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, px);
            FILE *o = fopen(name, "wb");
            if (o) { fprintf(o, "P6\n%d %d\n255\n", pw, ph); for (int y = 0; y < ph; y++) for (int x = 0; x < pw; x++) fwrite(px + ((size_t)y * pw + x) * 4, 1, 3, o); fclose(o); }
            gl_bind_efb();
            int ew = EFB_W * s_gl_scale, eh = EFB_H * s_gl_scale;
            glReadPixels(0, 0, ew, eh, GL_RGBA, GL_UNSIGNED_BYTE, px);
            snprintf(name, sizeof name, "copy%02d_efb.ppm", n);
            o = fopen(name, "wb");
            if (o) { fprintf(o, "P6\n%d %d\n255\n", ew, eh); for (int y = 0; y < eh; y++) for (int x = 0; x < ew; x++) fwrite(px + ((size_t)y * ew + x) * 4, 1, 3, o); fclose(o); }
            free(px);
            host_log("copy %d: to %08x %dx%d fmt %d%s from %d,%d; pixel format %u", n, (unsigned)dst, tw, th, fmt,
                     half ? " half" : "", x0, y0, (unsigned)(s_bp[0x43] & 7));
            n++;
        }
    }
#endif
    gl_bind_efb();
    gl_check("copy to texture");
    gx_copy_us += (uint32_t)(host_time_us() - tc0);
    if (++s_copies_since_swap > COPIES_BEFORE_FRAME_END || s_rt_new_since_swap > RT_BEFORE_FRAME_END) gl_force_frame_end();
log_kind:
    {   /* each kind of copy once in the log (diagnostics from device logs) */
        static uint32_t seen[32]; static int nseen;
        uint32_t key = (uint32_t)fmt | (uint32_t)intensity << 4 | (uint32_t)half << 5 | (s_bp[0x43] & 7) << 6 | (uint32_t)tw << 9 | (uint32_t)th << 20;
        int k = 0; while (k < nseen && seen[k] != key) k++;
        if (k == nseen && nseen < 32) {
            seen[nseen++] = key;
            host_log("GX: EFB copy to texture %dx%d%s, format %d%s, EFB pixel format %u%s", tw, th, half ? " (half size)" : "", fmt,
                     intensity ? " (intensity)" : "", (unsigned)(s_bp[0x43] & 7), (s_bp[0x43] & 7) == 3 ? " (depth copy: not supported)" : "");
        }
    }
}

/* XFB slots on the GPU: a texture per copied frame buffer */
static GLuint s_xfb_gltex[XFB_SLOTS];

static int s_xfb_glw[XFB_SLOTS], s_xfb_glh[XFB_SLOTS];

/* drawn with a quad (not glCopyTexImage2D): stays on the GPU everywhere */
static void gl_copy_to_xfb(int slot, int x0, int y0, int w, int h) {
    gl_run_copies(0);
    gls_reset();
    gl_flush();
    s_gl_dirty = 1;
    int tw = w * s_gl_scale, th = h * s_gl_scale;
    if (!s_xfb_gltex[slot]) glGenTextures(1, &s_xfb_gltex[slot]);
    glBindTexture(GL_TEXTURE_2D, s_xfb_gltex[slot]);
    if (s_xfb_glw[slot] != tw || s_xfb_glh[slot] != th) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        s_xfb_glw[slot] = tw; s_xfb_glh[slot] = th;
    }
    gl_bind_copy_target(s_xfb_gltex[slot], tw, th);
    glViewport(0, 0, tw, th);
    float u0 = (float)x0 / EFB_W, u1 = (float)(x0 + w) / EFB_W, v0 = (float)y0 / EFB_H, v1 = (float)(y0 + h) / EFB_H;
    gl_quad(s_efb_tex, u0, v0, u1, v1, 3);                /* the XFB has no alpha */
    gl_bind_efb();
    gl_check("copy to xfb");
}

/* ------------------------------------------------------------ presentation */

static GLuint s_last_tex;
static int s_last_w, s_last_h;
uint32_t gx_forced_frames;              /* stats: frames presented again to let vitaGL free memory */
static void gl_frame_ended(void);
static void gl_present_texture(GLuint tex, int w, int h) {
    gl_run_copies(0);
    int ph = gx_phase;
    gx_phase = 4;
    gls_reset();
    gl_flush();
    s_gl_dirty = 1;
    int sw = 0, sh = 0;
    host_gl_size(&sw, &sh);
    if (sw <= 0 || sh <= 0) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, sw, sh);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    /* 4:3 picture, letter/pillar-boxed; 16:9 with the widescreen option (hw.c),
     * except while the video player is loaded (its films are made for 4:3) */
    extern int gc_widescreen; extern volatile int gc_rel_linked;
    int ws = gc_widescreen && !gc_rel_linked;
    int vw = sw, vh = ws ? sw * 9 / 16 : sw * 3 / 4;
    if (vh > sh) { vh = sh; vw = ws ? sh * 16 / 9 : sh * 4 / 3; }
    glViewport((sw - vw) / 2, (sh - vh) / 2, vw, vh);
    (void)w; (void)h;
    gl_quad(tex, 0.f, 1.f, 1.f, 0.f, 0);                 /* row 0 at the top */
    host_gl_swap();
    gl_frame_ended();
    s_last_tex = tex; s_last_w = w; s_last_h = h;
    gl_bind_efb();
    gl_check("present");
    gx_phase = ph;
}

/* Show the last frame again. vitaGL frees memory (and reuses its per-frame
 * pools) only when a frame is presented; when the game keeps drawing and
 * copying without presenting (loading), this keeps that bounded. */
static void gl_force_frame_end(void) {
    static int busy;
    if (busy || !s_last_tex) { s_copies_since_swap = s_draws_since_swap = s_rt_new_since_swap = 0; return; }
    busy = 1;
    s_force_frame = 0;
    gl_present_texture(s_last_tex, s_last_w, s_last_h);
    gx_forced_frames++;
    busy = 0;
}

/* frames drawn by the CPU (videos): two textures used in turn, so the upload
 * never waits for the GPU to finish with the previous frame; their storage is
 * only reallocated when the size changes */
static void gl_present_pixels(const uint32_t *px, int w, int h) {
    gls_reset();
    static GLuint tex[2];
    static int tw[2], th[2], cur;
    cur ^= 1;
    if (!tex[cur]) glGenTextures(1, &tex[cur]);
    glBindTexture(GL_TEXTURE_2D, tex[cur]);
    if (tw[cur] != w || th[cur] != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        tw[cur] = w; th[cur] = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    gl_present_texture(tex[cur], w, h);
}
