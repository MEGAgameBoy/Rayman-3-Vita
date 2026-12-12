/*
 * gcdemo: a tiny GameCube program written directly against hardware
 * registers (no Nintendo SDK). It is compiled for PowerPC, linked at
 * 0x80003100, turned into a DOL, packed into a disc image, recompiled with
 * gekkorecomp and run on the r3vita runtime. It exercises the same paths a
 * real game uses:
 *   - DI disc reads (finds tex.bin through the FST the loader placed in RAM)
 *   - external interrupts via the OS exception table at 0x80003000, VI
 *     retrace interrupts, MSR[EE]
 *   - SI controller polling
 *   - GX through the write-gather pipe: CP/XF/BP loads, a textured quad,
 *     a vertex-coloured triangle, a back-facing triangle that must be culled,
 *     EFB->XFB copies with clear
 * Each frame is checked pixel by pixel by tests/gcdemo/check.py.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef float f32;

#define R8(a)  (*(volatile u8 *)(a))
#define R16(a) (*(volatile u16 *)(a))
#define R32(a) (*(volatile u32 *)(a))
#define WGP8(v)  (R8(0xCC008000) = (u8)(v))
#define WGP16(v) (R16(0xCC008000) = (u16)(v))
#define WGP32(v) (R32(0xCC008000) = (u32)(v))
#define WGPF(v)  do { union { f32 f; u32 u; } x_ = { (v) }; WGP32(x_.u); } while (0)

static volatile u32 g_retraces;
static volatile u32 g_irqs;
static u8 g_tex[64 * 64 * 2] __attribute__((aligned(32)));
static u8 g_xfb[640 * 480 * 2] __attribute__((aligned(32)));

/* ---- exception handler: called with r3 = exception, r4 = context */
void ext_handler(u32 exc, u32 ctx) {
    (void)exc; (void)ctx;
    u32 cause = R32(0xCC003000) & R32(0xCC003004);
    g_irqs++;
    if (cause & (1u << 8)) {                 /* VI */
        u16 hi = R16(0xCC002030);
        if (hi & 0x8000) { R16(0xCC002030) = hi & 0x7FFF; g_retraces++; }
    }
}

static void enable_interrupts(void) {
    u32 msr;
    __asm__ volatile("mfmsr %0" : "=r"(msr));
    msr |= 0x8000;
    __asm__ volatile("mtmsr %0" : : "r"(msr));
}

/* ---- disc */
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static int di_read(void *dst, u32 off, u32 len) {
    R32(0xCC006000) = 0x2E;                  /* clear status */
    R32(0xCC006008) = 0xA8000000;
    R32(0xCC00600C) = off >> 2;
    R32(0xCC006010) = len;
    R32(0xCC006014) = (u32)dst & 0x01FFFFFF;
    R32(0xCC006018) = len;
    R32(0xCC00601C) = 3;                     /* DMA + start */
    while (R32(0xCC00601C) & 1) {}
    return (R32(0xCC006000) & 0x10) != 0;
}

static int load_file(const char *name, void *dst, u32 max) {
    const u8 *fst = (const u8 *)R32(0x80000038);
    u32 n = *(const u32 *)(fst + 8);
    const char *strs = (const char *)(fst + n * 12);
    for (u32 i = 1; i < n; i++) {
        const u8 *e = fst + i * 12;
        if (e[0] != 0) continue;
        u32 nameoff = *(const u32 *)e & 0xFFFFFF;
        if (streq(strs + nameoff, name)) {
            u32 off = *(const u32 *)(e + 4), len = *(const u32 *)(e + 8);
            if (len > max) len = max;
            return di_read(dst, off, (len + 31) & ~31u) ? (int)len : -1;
        }
    }
    return -1;
}

/* ---- GX helpers */
static void bp(u32 v) { WGP8(0x61); WGP32(v); }
static void cp(u8 reg, u32 v) { WGP8(0x08); WGP8(reg); WGP32(v); }
static void xf(u16 addr, u32 v) { WGP8(0x10); WGP32(addr); WGP32(v); }
static void xff(u16 addr, f32 v) { union { f32 f; u32 u; } x = { v }; xf(addr, x.u); }

static void gx_setup(void) {
    /* vertex format 0: pos xyz f32, color rgba8, tex0 st f32 (all direct) */
    cp(0x50, (1u << 9) | (1u << 13));
    cp(0x60, 1);
    cp(0x70, 1u | (4u << 1) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22) | (1u << 30));
    cp(0x30, 0 | (60u << 6));               /* pos matrix 0, tex0 identity */
    /* position matrix 0 = identity */
    static const f32 id[12] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0 };
    WGP8(0x10); WGP32((11u << 16) | 0);
    for (int i = 0; i < 12; i++) WGPF(id[i]);
    /* orthographic projection 640x480, z in [0,1] */
    xff(0x1020, 2.0f / 640); xff(0x1021, -1.0f); xff(0x1022, -2.0f / 480);
    xff(0x1023, 1.0f); xff(0x1024, -1.0f); xff(0x1025, -1.0f); xf(0x1026, 1);
    /* viewport */
    xff(0x101A, 320); xff(0x101B, -240); xff(0x101C, 16777215.0f);
    xff(0x101D, 320 + 342); xff(0x101E, 240 + 342); xff(0x101F, 16777215.0f);
    xf(0x1009, 1);                           /* one colour channel */
    xf(0x100E, 1); xf(0x1010, 1);            /* colour/alpha from vertex, no lighting */
    xf(0x103F, 1);                           /* one texgen */
    xf(0x1040, (5u << 7));                   /* regular, source TEX0, 2x4 */
    bp((0x20u << 24) | 342 | (342u << 12));             /* scissor */
    bp((0x21u << 24) | (479 + 342) | ((639u + 342) << 12));
    bp((0x40u << 24) | 0);                               /* no z */
    bp((0x41u << 24) | 0x18);                            /* colour+alpha update, no blend */
    bp((0xF3u << 24) | (7u << 16) | (7u << 19));         /* alpha compare: always */
    /* texture map 0: 64x64 RGB565 at g_tex, repeat */
    bp((0x80u << 24) | 1 | (1u << 2));
    bp((0x88u << 24) | 63 | (63u << 10) | (4u << 20));
    bp((0x94u << 24) | (((u32)g_tex & 0x01FFFFFF) >> 5));
}

static void tev_textured(void) {
    bp((0x00u << 24) | 1 | (1u << 4) | (0u << 10) | (0u << 14));
    bp((0xC0u << 24) | 15 | (10u << 4) | (8u << 8) | (15u << 12) | (1u << 19));   /* tex * ras */
    bp((0xC1u << 24) | (7u << 4) | (5u << 7) | (4u << 10) | (7u << 13) | (1u << 19));
    bp((0x28u << 24) | (1u << 6));
}

static void tev_colour(u32 cull) {
    bp((0x00u << 24) | 1 | (1u << 4) | (0u << 10) | (cull << 14));
    bp((0xC0u << 24) | 10 | (15u << 4) | (15u << 8) | (15u << 12) | (1u << 19));  /* ras */
    bp((0xC1u << 24) | 5 | (7u << 4) | (7u << 7) | (7u << 10) | (1u << 19));
    bp((0x28u << 24) | 0);
}

static void vtx(f32 x, f32 y, u32 rgba, f32 s, f32 t) {
    WGPF(x); WGPF(y); WGPF(-0.5f); WGP32(rgba); WGPF(s); WGPF(t);
}

static void draw_frame(u32 frame, u32 buttons) {
    tev_textured();
    WGP8(0x80); WGP16(4);                    /* quad (clockwise on screen) */
    vtx(40, 40, 0xFFFFFFFF, 0, 0);
    vtx(296, 40, 0xFFFFFFFF, 2, 0);
    vtx(296, 296, 0xFFFFFFFF, 2, 2);
    vtx(40, 296, 0xFFFFFFFF, 0, 2);
    tev_colour(1);                           /* cull back faces */
    WGP8(0x90); WGP16(3);                    /* clockwise: front, drawn */
    vtx(360 + frame * 8, 60, 0xFF0000FF, 0, 0);
    vtx(600, 300, 0x00FF00FF, 0, 0);
    vtx(360, 300, 0x0000FFFF, 0, 0);
    WGP8(0x90); WGP16(3);                    /* counter-clockwise: back, culled */
    vtx(60, 340, 0xFFFF00FF, 0, 0);
    vtx(60, 460, 0xFFFF00FF, 0, 0);
    vtx(300, 460, 0xFFFF00FF, 0, 0);
    /* copy to XFB and clear; clear colour encodes frame and pad state */
    bp((0x49u << 24) | 0);
    bp((0x4Au << 24) | 639 | (479u << 10));
    bp((0x4Bu << 24) | (((u32)g_xfb & 0x01FFFFFF) >> 5));
    bp((0x4Du << 24) | (640 * 2 / 32));
    u32 r = (buttons & 0x0100) ? 0xC0 : 0x10;          /* A held: red-ish */
    bp((0x4Fu << 24) | (0xFFu << 8) | r);
    bp((0x50u << 24) | ((0x20u + frame * 0x10) << 8) | 0x40);
    bp((0x51u << 24) | 0xFFFFFF);
    bp((0x52u << 24) | (1u << 14) | (1u << 11));
    R32(0xCC00201C) = 0x10000000 | (((u32)g_xfb & 0x01FFFFFF) >> 5);
}

void main_c(void) {
    /* exception table entry 4 (external interrupt) -> ext_handler */
    R32(0x80003000 + 4 * 4) = (u32)ext_handler;
    int n = load_file("tex.bin", g_tex, sizeof g_tex);
    if (n != (int)sizeof g_tex) {               /* failure shows as a magenta screen */
        for (u32 i = 0; i < sizeof g_tex; i += 2) { g_tex[i] = 0xF8; g_tex[i + 1] = 0x1F; }
    }
    /* VI: DI0 enabled; PI: unmask VI; then enable interrupts */
    R16(0xCC002030) = 0x1000 | 0x0010;
    R16(0xCC002032) = 0x0001;
    R32(0xCC003004) = 1u << 8;
    enable_interrupts();
    gx_setup();
    /* first retrace must arrive through the interrupt path */
    for (u32 frame = 0; frame < 1000; frame++) {
        u32 start = g_retraces;
        while (g_retraces == start) {}
        u32 pad = R32(0xCC006404) >> 16;
        draw_frame(frame, pad);
    }
    for (;;) {}
}

__asm__(
    ".section .text.start\n"
    ".globl _start\n"
    "_start:\n"
    "  lis 1, 0x8170\n"
    "  stwu 1, -64(1)\n"
    "  bl main_c\n"
    "  b .\n"
    ".text\n");
