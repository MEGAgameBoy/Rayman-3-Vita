/*
 * gekko.h - runtime interface for code produced by gekkorecomp.
 *
 * Guest: IBM Gekko (PowerPC 750CXe derivative), big-endian, 32-bit.
 * Host:  any little-endian 32/64-bit target with a C11 compiler
 *        (PS Vita Cortex-A9, x86-64, ARM64).
 *
 * Memory modes
 *   default          GameCube map: MEM1 (24 MB) mirrored at 0x80000000 and
 *                    0xC0000000, hardware registers at 0xCC000000 and the
 *                    16 KB locked L1 cache at 0xE0000000 go through gk_mmio_*.
 *   GK_FLAT_MEMORY   a flat 4 GB guest space (64-bit hosts only); used by the
 *                    test harness to run ordinary PowerPC Linux programs.
 */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <setjmp.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__)
#define GK_LIKELY(x)   __builtin_expect(!!(x), 1)
#define GK_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define GK_INLINE      static inline __attribute__((always_inline))
#define GK_BSWAP16(x)  __builtin_bswap16(x)
#define GK_BSWAP32(x)  __builtin_bswap32(x)
#define GK_BSWAP64(x)  __builtin_bswap64(x)
#define GK_CLZ(x)      ((x) ? (uint32_t)__builtin_clz(x) : 32u)
#else
#error "gekko.h needs GCC or Clang"
#endif

#ifndef restrict
#ifdef __cplusplus
#define restrict __restrict
#endif
#endif

/* ------------------------------------------------------------------ CPU */

typedef struct { double ps0, ps1; } gk_fpr;

typedef struct CPU {
    uint32_t r[32];
    gk_fpr   f[32];
    uint8_t  cr[8];            /* CR fields: LT=8 GT=4 EQ=2 SO=1 */
    uint32_t lr, ctr;
    uint32_t xer_so, xer_ov, xer_ca, xer_bc;
    uint32_t fpscr;
    uint32_t gqr[8];
    uint32_t msr, srr0, srr1;
    uint32_t pc;               /* only kept up to date at sc / exceptions */
    uint32_t reserve, reserve_addr;
    uint32_t sr[16];
    uint32_t spr[1024];
    void    *host;             /* runtime-private per-thread data */
} CPU;

typedef void (*gk_func)(CPU* restrict c);
typedef struct { uint32_t addr; gk_func fn; } gk_func_entry;
/* A REL module recompiled at a fixed address: matched when the game links it */
typedef struct { uint32_t id, size, fnv, base, bss, bss_size; const char *name; } gk_rel_entry;
#ifdef R3V_XLATE
/* self-translating build (runtime/src/gc/xl_boot.c): filled at boot from the
 * player's disc and the game's config */
extern uint32_t gk_rel_count;
extern gk_rel_entry gk_rel_table[];
extern gk_func_entry *gk_func_table;
extern uint32_t gk_func_count;
extern uint32_t gk_image_entry, gk_image_bss_addr, gk_image_bss_size;
extern char gk_image_sha1[];
#else
extern const uint32_t gk_rel_count;
extern const gk_rel_entry gk_rel_table[];

extern const gk_func_entry gk_func_table[];
extern const uint32_t gk_func_count;
extern const uint32_t gk_image_entry, gk_image_bss_addr, gk_image_bss_size;
extern const char gk_image_sha1[];
#endif

/* Summary overflow in compare results. GK_NO_SO: the program never sets SO (no
 * OE-form instructions), so compares skip reading it. */
#ifdef GK_NO_SO
#define GK_SO(c) 0
#else
#define GK_SO(c) ((c)->xer_so & 1)
#endif

/* --------------------------------------------------------------- memory */

extern uint8_t *gk_mem;        /* host base of guest memory */

#define GK_MEM1_SIZE 0x01800000u

uint8_t  gk_mmio_read8(uint32_t ea);
uint16_t gk_mmio_read16(uint32_t ea);
uint32_t gk_mmio_read32(uint32_t ea);
uint64_t gk_mmio_read64(uint32_t ea);
void gk_mmio_write8(uint32_t ea, uint8_t v);
void gk_mmio_write16(uint32_t ea, uint16_t v);
void gk_mmio_write32(uint32_t ea, uint32_t v);
void gk_mmio_write64(uint32_t ea, uint64_t v);

#ifdef GK_FLAT_MEMORY
#define GK_FAST(ea, n) (1)
#define GK_HOST(ea)    (gk_mem + (uint32_t)(ea))
#else
/* Cached (0x8...) and uncached (0xC...) views share physical MEM1. */
#define GK_FAST(ea, n) (((ea) & 0x3FFFFFFFu) < GK_MEM1_SIZE)
#define GK_HOST(ea)    (gk_mem + ((ea) & 0x3FFFFFFFu))
#endif

GK_INLINE uint8_t MR8(uint32_t ea) {
    if (GK_LIKELY(GK_FAST(ea, 1))) return *GK_HOST(ea);
    return gk_mmio_read8(ea);
}
GK_INLINE uint16_t MR16(uint32_t ea) {
    if (GK_LIKELY(GK_FAST(ea, 2))) { uint16_t v; memcpy(&v, GK_HOST(ea), 2); return GK_BSWAP16(v); }
    return gk_mmio_read16(ea);
}
GK_INLINE uint32_t MR32(uint32_t ea) {
    if (GK_LIKELY(GK_FAST(ea, 4))) { uint32_t v; memcpy(&v, GK_HOST(ea), 4); return GK_BSWAP32(v); }
    return gk_mmio_read32(ea);
}
GK_INLINE uint64_t MR64(uint32_t ea) {
    if (GK_LIKELY(GK_FAST(ea, 8))) { uint64_t v; memcpy(&v, GK_HOST(ea), 8); return GK_BSWAP64(v); }
    return gk_mmio_read64(ea);
}
GK_INLINE void MW8(uint32_t ea, uint8_t v) {
    if (GK_LIKELY(GK_FAST(ea, 1))) { *GK_HOST(ea) = v; return; }
    gk_mmio_write8(ea, v);
}
GK_INLINE void MW16(uint32_t ea, uint16_t v) {
    if (GK_LIKELY(GK_FAST(ea, 2))) { v = GK_BSWAP16(v); memcpy(GK_HOST(ea), &v, 2); return; }
    gk_mmio_write16(ea, v);
}
GK_INLINE void MW32(uint32_t ea, uint32_t v) {
    if (GK_LIKELY(GK_FAST(ea, 4))) { v = GK_BSWAP32(v); memcpy(GK_HOST(ea), &v, 4); return; }
    gk_mmio_write32(ea, v);
}
GK_INLINE void MW64(uint32_t ea, uint64_t v) {
    if (GK_LIKELY(GK_FAST(ea, 8))) { v = GK_BSWAP64(v); memcpy(GK_HOST(ea), &v, 8); return; }
    gk_mmio_write64(ea, v);
}

/* Generated code (GK_GEN) uses its own accessors. Each function copies the
 * guest memory base into a local (GK_ENTER) so the compiler keeps it in a
 * register: a global would be reloaded after every guest store, since a store
 * through a byte pointer may alias it. Accesses relative to r1 (stack) or
 * r2/r13 (small data) always hit MEM1 and skip the MMIO check (S*), which
 * leaves a mask, a byte swap and the load or store. */
/* the write-gather pipe's buffer: write position and limit, side by side
 * (the translated code appends pipe stores with one base register) */
typedef struct { uint8_t *wp, *lim; } gk_gp_ptrs;
extern gk_gp_ptrs gk_gp;
#define gk_gp_wp (gk_gp.wp)
#define gk_gp_lim (gk_gp.lim)
void gc_fifo_flush(void);
#ifdef GK_GEN
#ifdef GK_FLAT_MEMORY                   /* test harness: the whole 32-bit space is guest memory */
#define GK_HOSTL(ea)   (gk_mb + (uint32_t)(ea))
#define GK_HOSTS(ea)   (gk_mb + (uint32_t)(ea))
#else
#define GK_HOSTL(ea)   (gk_mb + ((ea) & 0x3FFFFFFFu))
#ifdef GK_VERIFY_S                      /* desktop check of the unchecked accessors: report any that leave main RAM */
void gk_census_slow(void);
#define GK_HOSTS(ea)   ({ uint32_t s_ = (uint32_t)(ea); if (GK_UNLIKELY(!GK_FAST(s_, 1))) gk_census_slow(); gk_mb + (s_ & 0x01FFFFFFu); })
#else
#define GK_HOSTS(ea)   (gk_mb + ((ea) & 0x01FFFFFFu))
#endif
#endif
/* GK_CENSUS_ALL (desktop analysis builds): every slow-path access, the
 * write-gather pipe included, reports its call site (R3V_MMIO_CENSUS), so
 * tools/unchecked_scan.py can tell which functions ever leave main RAM. */
#ifdef GK_CENSUS_ALL
void gk_census_slow(void);
#define GK_SLOWHOOK() gk_census_slow()
#else
#define GK_SLOWHOOK() ((void)0)
#endif
#define GMR8(ea)  ({ uint32_t e_ = (ea); GK_LIKELY(GK_FAST(e_, 1)) ? *GK_HOSTL(e_) : (GK_SLOWHOOK(), gk_mmio_read8(e_)); })
#define GMR16(ea) ({ uint32_t e_ = (ea); uint16_t v_; if (GK_LIKELY(GK_FAST(e_, 2))) { memcpy(&v_, GK_HOSTL(e_), 2); v_ = GK_BSWAP16(v_); } else { GK_SLOWHOOK(); v_ = gk_mmio_read16(e_); } v_; })
#define GMR32(ea) ({ uint32_t e_ = (ea); uint32_t v_; if (GK_LIKELY(GK_FAST(e_, 4))) { memcpy(&v_, GK_HOSTL(e_), 4); v_ = GK_BSWAP32(v_); } else { GK_SLOWHOOK(); v_ = gk_mmio_read32(e_); } v_; })
#define GMR64(ea) ({ uint32_t e_ = (ea); uint64_t v_; if (GK_LIKELY(GK_FAST(e_, 8))) { memcpy(&v_, GK_HOSTL(e_), 8); v_ = GK_BSWAP64(v_); } else { GK_SLOWHOOK(); v_ = gk_mmio_read64(e_); } v_; })
#ifndef GK_FLAT_MEMORY
/* The write-gather pipe (0xCC008000): every GX command, register value and
 * vertex index the game sends goes through it, a few hundred thousand stores
 * per frame. Appended inline to the runtime's buffer instead of going through
 * two calls (gk_mmio_write*, then the pipe code). */
#define GK_PIPE(e) (((e) & 0x3FFF8000u) == 0x0C008000u)
#define GK_GP_PUT(T, b) do { uint8_t *p_ = gk_gp_wp; T b_ = (b); memcpy(p_, &b_, sizeof(T)); p_ += sizeof(T); gk_gp_wp = p_; \
    if (GK_UNLIKELY(p_ >= gk_gp_lim)) gc_fifo_flush(); } while (0)
#define GMW8(ea, v)  do { uint32_t e_ = (ea); uint8_t w_ = (uint8_t)(v); if (GK_LIKELY(GK_FAST(e_, 1))) *GK_HOSTL(e_) = w_; \
    else if (GK_SLOWHOOK(), GK_PIPE(e_)) GK_GP_PUT(uint8_t, w_); else gk_mmio_write8(e_, w_); } while (0)
#define GMW16(ea, v) do { uint32_t e_ = (ea); uint16_t w_ = (uint16_t)(v); if (GK_LIKELY(GK_FAST(e_, 2))) { w_ = GK_BSWAP16(w_); memcpy(GK_HOSTL(e_), &w_, 2); } \
    else if (GK_SLOWHOOK(), GK_PIPE(e_)) GK_GP_PUT(uint16_t, GK_BSWAP16(w_)); else gk_mmio_write16(e_, w_); } while (0)
#define GMW32(ea, v) do { uint32_t e_ = (ea); uint32_t w_ = (uint32_t)(v); if (GK_LIKELY(GK_FAST(e_, 4))) { w_ = GK_BSWAP32(w_); memcpy(GK_HOSTL(e_), &w_, 4); } \
    else if (GK_SLOWHOOK(), GK_PIPE(e_)) GK_GP_PUT(uint32_t, GK_BSWAP32(w_)); else gk_mmio_write32(e_, w_); } while (0)
#else
#define GMW8(ea, v)  do { uint32_t e_ = (ea); uint8_t w_ = (uint8_t)(v); if (GK_LIKELY(GK_FAST(e_, 1))) *GK_HOSTL(e_) = w_; else gk_mmio_write8(e_, w_); } while (0)
#define GMW16(ea, v) do { uint32_t e_ = (ea); uint16_t w_ = (uint16_t)(v); if (GK_LIKELY(GK_FAST(e_, 2))) { w_ = GK_BSWAP16(w_); memcpy(GK_HOSTL(e_), &w_, 2); } else gk_mmio_write16(e_, w_); } while (0)
#define GMW32(ea, v) do { uint32_t e_ = (ea); uint32_t w_ = (uint32_t)(v); if (GK_LIKELY(GK_FAST(e_, 4))) { w_ = GK_BSWAP32(w_); memcpy(GK_HOSTL(e_), &w_, 4); } else gk_mmio_write32(e_, w_); } while (0)
#endif
#define GMW64(ea, v) do { uint32_t e_ = (ea); uint64_t w_ = (uint64_t)(v); if (GK_LIKELY(GK_FAST(e_, 8))) { w_ = GK_BSWAP64(w_); memcpy(GK_HOSTL(e_), &w_, 8); } else { GK_SLOWHOOK(); gk_mmio_write64(e_, w_); } } while (0)
#define SMR8(ea)  (*GK_HOSTS((uint32_t)(ea)))
#define SMR16(ea) ({ uint16_t v_; memcpy(&v_, GK_HOSTS((uint32_t)(ea)), 2); (uint16_t)GK_BSWAP16(v_); })
#define SMR32(ea) ({ uint32_t v_; memcpy(&v_, GK_HOSTS((uint32_t)(ea)), 4); GK_BSWAP32(v_); })
#define SMR64(ea) ({ uint64_t v_; memcpy(&v_, GK_HOSTS((uint32_t)(ea)), 8); GK_BSWAP64(v_); })
#define SMW8(ea, v)  do { *GK_HOSTS((uint32_t)(ea)) = (uint8_t)(v); } while (0)
#define SMW16(ea, v) do { uint16_t w_ = GK_BSWAP16((uint16_t)(v)); memcpy(GK_HOSTS((uint32_t)(ea)), &w_, 2); } while (0)
#define SMW32(ea, v) do { uint32_t w_ = GK_BSWAP32((uint32_t)(v)); memcpy(GK_HOSTS((uint32_t)(ea)), &w_, 4); } while (0)
#define SMW64(ea, v) do { uint64_t w_ = GK_BSWAP64((uint64_t)(v)); memcpy(GK_HOSTS((uint32_t)(ea)), &w_, 8); } while (0)
#endif

/* ------------------------------------------------------- integer helpers */

#define GK_ROTL(x, n) (((x) << (n)) | ((x) >> ((32u - (n)) & 31u)))

#define GK_SETCR0(c, v) do { int32_t s_ = (int32_t)(v); \
    (c)->cr[0] = (uint8_t)((s_ < 0 ? 8 : s_ > 0 ? 4 : 2) | GK_SO(c)); } while (0)
#define GK_CMPS(c, f, a, b) do { int32_t a_ = (int32_t)(a), b_ = (int32_t)(b); \
    (c)->cr[f] = (uint8_t)((a_ < b_ ? 8 : a_ > b_ ? 4 : 2) | GK_SO(c)); } while (0)
#define GK_CMPU(c, f, a, b) do { uint32_t a_ = (uint32_t)(a), b_ = (uint32_t)(b); \
    (c)->cr[f] = (uint8_t)((a_ < b_ ? 8 : a_ > b_ ? 4 : 2) | GK_SO(c)); } while (0)
#define GK_CRBIT_SET(c, bt, v) do { uint32_t sh_ = 3u - ((bt) & 3u); \
    (c)->cr[(bt) >> 2] = (uint8_t)(((c)->cr[(bt) >> 2] & ~(1u << sh_)) | (((v) & 1u) << sh_)); } while (0)

GK_INLINE uint32_t gk_cr_pack(const CPU* c) {
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint32_t)(c->cr[i] & 0xF) << (28 - 4 * i);
    return v;
}
GK_INLINE void gk_cr_unpack(CPU* c, uint32_t v, uint32_t crm) {
    for (int i = 0; i < 8; i++)
        if (crm & (0x80u >> i)) c->cr[i] = (uint8_t)((v >> (28 - 4 * i)) & 0xF);
}
GK_INLINE uint32_t gk_xer_pack(const CPU* c) {
    return (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29) | (c->xer_bc & 0x7F);
}
GK_INLINE void gk_xer_unpack(CPU* c, uint32_t v) {
    c->xer_so = (v >> 31) & 1; c->xer_ov = (v >> 30) & 1;
    c->xer_ca = (v >> 29) & 1; c->xer_bc = v & 0x7F;
}

/* ------------------------------------------------------------ FP helpers */

GK_INLINE uint64_t GK_D2U(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
GK_INLINE double   GK_U2D(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
GK_INLINE uint32_t GK_F2U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
GK_INLINE float    GK_U2F(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

/* Round to single precision (result kept as double, as the FPRs do). */
#define GK_FS(x) ((double)(float)(x))

/* The 750's single-precision multiplier only uses 25 bits of frC's mantissa.
 * GK_FAST_FP (the Vita build) skips this and the bit-exact single<->double
 * conversions below: on the Cortex-A9 each of them moves the value between the
 * VFP and the integer registers, which stalls, and they sit in nearly every
 * floating-point instruction of the game. Results differ from the hardware
 * only in the last bit of some products and for denormals and signalling NaNs. */
#ifdef GK_FAST_FP
#define GK_F25(d) (d)
#else
#define GK_F25(d) gk_f25(d)
#endif
GK_INLINE double gk_f25(double d) {
    uint64_t u = GK_D2U(d);
    u = (u & 0xFFFFFFFFF8000000ull) + (u & 0x8000000ull);
    return GK_U2D(u);
}

/* The Vita's Cortex-A9 (VFPv3) has no fused multiply-add; libm fma() would be
 * emulated in software, so use multiply-then-add there. Rare last-bit
 * differences against hardware are the accepted trade-off. */
#if defined(__vita__) || defined(GK_NO_FUSED_FMA)
#define GK_FMA(a, b, c) ((a) * (b) + (c))
#else
#define GK_FMA(a, b, c) fma((a), (b), (c))
#endif

GK_INLINE double gk_neg_nonnan(double x) { return x != x ? x : -x; }

#ifdef GK_FAST_FP
GK_INLINE uint64_t gk_conv_to_double(uint32_t v) { float f; memcpy(&f, &v, 4); return GK_D2U((double)f); }
GK_INLINE uint32_t gk_conv_to_single(uint64_t x) { float f = (float)GK_U2D(x); uint32_t u; memcpy(&u, &f, 4); return u; }
#else
/* PowerPC floating-point load conversion (single -> double), bit exact,
 * including denormals and signalling NaNs (Programming Environments Manual,
 * "Floating-Point Load Instructions"). */
GK_INLINE uint64_t gk_conv_to_double(uint32_t v) {
    uint64_t x = v;
    uint32_t exp = (v >> 23) & 0xFF;
    uint64_t frac = v & 0x007FFFFFu;
    if (exp > 0 && exp < 255) {
        uint64_t y = !(exp >> 7);
        uint64_t z = (y << 61) | (y << 60) | (y << 59);
        return ((x & 0xC0000000u) << 32) | z | ((x & 0x3FFFFFFFu) << 29);
    }
    if (exp == 0 && frac != 0) {
        uint64_t e = 1023 - 126;
        do { frac <<= 1; e -= 1; } while ((frac & 0x00800000u) == 0);
        return ((x & 0x80000000u) << 32) | (e << 52) | ((frac & 0x007FFFFFu) << 29);
    }
    {
        uint64_t y = exp >> 7;
        uint64_t z = (y << 61) | (y << 60) | (y << 59);
        return ((x & 0xC0000000u) << 32) | z | ((x & 0x3FFFFFFFu) << 29);
    }
}

/* PowerPC floating-point store conversion (double -> single), bit exact. */
GK_INLINE uint32_t gk_conv_to_single(uint64_t x) {
    uint32_t exp = (uint32_t)((x >> 52) & 0x7FF);
    if (exp > 896 || (x & 0x7FFFFFFFFFFFFFFFull) == 0)
        return (uint32_t)(((x >> 32) & 0xC0000000u) | ((x >> 29) & 0x3FFFFFFFu));
    if (exp >= 874) {
        uint32_t t = (uint32_t)(0x80000000u | ((x & 0x000FFFFFFFFFFFFFull) >> 21)) >> (905 - exp);
        return (uint32_t)((x >> 32) & 0x80000000u) | t;
    }
    return (uint32_t)(((x >> 32) & 0xC0000000u) | ((x >> 29) & 0x3FFFFFFFu));
}
#endif

GK_INLINE void gk_fcmp(CPU* c, int f, double a, double b) {
    uint8_t v = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
    c->cr[f] = v;
    c->fpscr = (c->fpscr & ~0xF000u) | ((uint32_t)v << 12);
}
/* Value forms for generated code that keeps CR fields in locals */
GK_INLINE uint32_t gk_fcmpv(CPU* c, double a, double b) {
    uint32_t v = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
    c->fpscr = (c->fpscr & ~0xF000u) | (v << 12);
    return v;
}
#define GK_SETCR0V(c, v) ({ int32_t s_ = (int32_t)(v); (uint32_t)((s_ < 0 ? 8 : s_ > 0 ? 4 : 2) | GK_SO(c)); })
#define GK_CMPSV(c, a, b) ({ int32_t a_ = (int32_t)(a), b_ = (int32_t)(b); (uint32_t)((a_ < b_ ? 8 : a_ > b_ ? 4 : 2) | GK_SO(c)); })
#define GK_CMPUV(c, a, b) ({ uint32_t a_ = (uint32_t)(a), b_ = (uint32_t)(b); (uint32_t)((a_ < b_ ? 8 : a_ > b_ ? 4 : 2) | GK_SO(c)); })
#define GK_CRBIT_SETL(f, bt, v) do { uint32_t sh_ = 3u - ((bt) & 3u); (f) = ((f) & ~(1u << sh_)) | (((v) & 1u) << sh_); } while (0)

/* fctiw/fctiwz: saturating convert; high word as observed on hardware. */
GK_INLINE uint64_t gk_fctiw(CPU* c, double b, int truncate) {
    int32_t i;
    if (b != b || b >= 2147483648.0) i = 0x7FFFFFFF;
    else if (b < -2147483648.0) i = (int32_t)0x80000000u;
    else {
        double r;
        unsigned rn = truncate ? 1 : (c->fpscr & 3);
        switch (rn) {
        case 0: r = nearbyint(b); break;           /* host default: nearest-even */
        case 1: r = trunc(b); break;
        case 2: r = ceil(b); break;
        default: r = floor(b); break;
        }
        i = (int32_t)r;
    }
    uint64_t res = 0xFFF8000000000000ull | (uint32_t)i;
    if (i == 0 && signbit(b)) res |= 0x100000000ull;
    return res;
}

double gk_fres(double b);
double gk_frsqrte(double b);
void   gk_set_fpscr(CPU* c, uint32_t v);

/* ---------------------------------------------- quantized load / store */

extern const float gk_dequant[64];
extern const float gk_quant[64];

GK_INLINE double gk_psq_read1(uint32_t type, uint32_t scale, uint32_t ea) {
    switch (type) {
    case 4: return (double)((float)MR8(ea) * gk_dequant[scale]);
    case 5: return (double)((float)MR16(ea) * gk_dequant[scale]);
    case 6: return (double)((float)(int8_t)MR8(ea) * gk_dequant[scale]);
    case 7: return (double)((float)(int16_t)MR16(ea) * gk_dequant[scale]);
    default: return GK_U2D(gk_conv_to_double(MR32(ea)));
    }
}

GK_INLINE void gk_psq_l(CPU* c, int d, uint32_t ea, int w, int i) {
    uint32_t g = c->gqr[i];
    uint32_t type = (g >> 16) & 7, scale = (g >> 24) & 0x3F;
    uint32_t sz = (type == 4 || type == 6) ? 1 : (type == 5 || type == 7) ? 2 : 4;
    double v0 = gk_psq_read1(type, scale, ea);
    double v1 = w ? 1.0 : gk_psq_read1(type, scale, ea + sz);
    c->f[d].ps0 = v0;
    c->f[d].ps1 = v1;
}

GK_INLINE void gk_psq_write1(uint32_t type, uint32_t scale, uint32_t ea, double v) {
    float s = (float)v * gk_quant[scale];
    switch (type) {
    case 4: MW8(ea, (uint8_t)(s < 0.f ? 0.f : s > 255.f ? 255.f : s)); break;
    case 5: MW16(ea, (uint16_t)(s < 0.f ? 0.f : s > 65535.f ? 65535.f : s)); break;
    case 6: MW8(ea, (uint8_t)(int8_t)(s < -128.f ? -128.f : s > 127.f ? 127.f : s)); break;
    case 7: MW16(ea, (uint16_t)(int16_t)(s < -32768.f ? -32768.f : s > 32767.f ? 32767.f : s)); break;
    default: MW32(ea, gk_conv_to_single(GK_D2U(v))); break;
    }
}

/* value forms for generated code that keeps FPRs in locals */
#define GK_PSQ_LV(x0, x1, c, ea, w, i) do { uint32_t g_ = (c)->gqr[i]; \
    uint32_t t_ = (g_ >> 16) & 7, s_ = (g_ >> 24) & 0x3F; \
    uint32_t z_ = (t_ == 4 || t_ == 6) ? 1 : (t_ == 5 || t_ == 7) ? 2 : 4; \
    double v0_ = gk_psq_read1(t_, s_, (ea)); \
    double v1_ = (w) ? 1.0 : gk_psq_read1(t_, s_, (ea) + z_); \
    (x0) = v0_; (x1) = v1_; } while (0)
GK_INLINE void gk_psq_stv(CPU* c, double v0, double v1, uint32_t ea, int w, int i) {
    uint32_t g = c->gqr[i];
    uint32_t type = g & 7, scale = (g >> 8) & 0x3F;
    uint32_t sz = (type == 4 || type == 6) ? 1 : (type == 5 || type == 7) ? 2 : 4;
    gk_psq_write1(type, scale, ea, v0);
    if (!w) gk_psq_write1(type, scale, ea + sz, v1);
}

GK_INLINE void gk_psq_st(CPU* c, int s, uint32_t ea, int w, int i) {
    uint32_t g = c->gqr[i];
    uint32_t type = g & 7, scale = (g >> 8) & 0x3F;
    uint32_t sz = (type == 4 || type == 6) ? 1 : (type == 5 || type == 7) ? 2 : 4;
    gk_psq_write1(type, scale, ea, c->f[s].ps0);
    if (!w) gk_psq_write1(type, scale, ea + sz, c->f[s].ps1);
}

#if defined(GK_GEN) && !defined(GK_FLAT_MEMORY)
/* In generated code: when the GQR says float (types 0-3: no conversion, the
 * scale is unused), a paired-single load or store is two plain 32-bit
 * accesses through the function's local memory base, like any other load or
 * store (and a store to the gather pipe takes its inline path). The helpers
 * above go through the global gk_mem, which the compiler reloads (two loads)
 * after every guest store, plus a GQR decode and a switch per half. Paired
 * singles are in every float-heavy function's prologue and epilogue (saving
 * f14-f31) and in the vector maths. */
#undef GK_PSQ_LV
#define GK_PSQ_LV(x0, x1, c, ea, w, i) do { uint32_t g_ = (c)->gqr[i]; uint32_t el_ = (ea); \
    if (GK_LIKELY(!(g_ & 0x40000u))) { \
        (x0) = GK_U2D(gk_conv_to_double(GMR32(el_))); \
        (x1) = (w) ? 1.0 : GK_U2D(gk_conv_to_double(GMR32(el_ + 4))); \
    } else { \
        uint32_t t_ = (g_ >> 16) & 7, s_ = (g_ >> 24) & 0x3F; \
        uint32_t z_ = (t_ == 4 || t_ == 6) ? 1 : 2; \
        double v0_ = gk_psq_read1(t_, s_, el_); \
        double v1_ = (w) ? 1.0 : gk_psq_read1(t_, s_, el_ + z_); \
        (x0) = v0_; (x1) = v1_; \
    } } while (0)
#define gk_psq_stv(c, v0, v1, ea, w, i) do { uint32_t g_ = (c)->gqr[i]; uint32_t es_ = (ea); double a_ = (v0), b_ = (v1); \
    if (GK_LIKELY(!(g_ & 4u))) { \
        GMW32(es_, gk_conv_to_single(GK_D2U(a_))); \
        if (!(w)) GMW32(es_ + 4, gk_conv_to_single(GK_D2U(b_))); \
    } else (gk_psq_stv)(c, a_, b_, es_, w, i); } while (0)
#endif

/* ------------------------------------------------------ runtime services */

void gk_call(CPU* restrict c, uint32_t addr);     /* indirect call */
void gk_jump(CPU* restrict c, uint32_t addr);     /* untracked direct transfer */
gk_func gk_lookup(uint32_t addr);

/* In the generated code each indirect call site keeps the last target it
 * called and the compiled function for it: most sites (C++ virtual calls,
 * callbacks) always call the same function, so the call is one compare instead
 * of the lookup. Only one guest thread runs at a time, so the pair cannot be
 * torn. Key 1 never matches (targets are word aligned). */
typedef struct { uint32_t k0, k1; gk_func f0, f1; } gk_call_site;
void gk_call_miss(CPU* restrict c, uint32_t addr, gk_call_site *s);
#if defined(GK_GEN) && !defined(GK_NO_CALL_CACHE)
#ifdef GK_CALL_CACHE_STATS
extern uint32_t gk_icall_hits;
#define GK_IC_HIT() (gk_icall_hits++)
#else
#define GK_IC_HIT() ((void)0)
#endif
#define gk_call(c_, a_) do { static gk_call_site gk_ics_ = { 1, 1, 0, 0 }; uint32_t gk_ica_ = (a_); \
    if (GK_LIKELY(gk_ica_ == gk_ics_.k0)) { GK_IC_HIT(); gk_ics_.f0(c_); } \
    else if (gk_ica_ == gk_ics_.k1) { GK_IC_HIT(); gk_ics_.f1(c_); } \
    else gk_call_miss((c_), gk_ica_, &gk_ics_); } while (0)
#endif

void gk_sc(CPU* restrict c);
void gk_rfi(CPU* restrict c);
void gk_trap(CPU* restrict c, uint32_t addr);
void gk_illegal(CPU* restrict c, uint32_t addr, uint32_t word);
void gk_irq(CPU* restrict c);
void gk_mtspr(CPU* restrict c, uint32_t spr, uint32_t v);
void gk_set_msr(CPU* restrict c, uint32_t v);
uint32_t gk_get_dec(CPU* restrict c);
void gk_set_dec(CPU* restrict c, uint32_t v);
uint64_t gk_get_tb(CPU* restrict c);
void gk_set_tb(CPU* restrict c, int upper, uint32_t v);
void gk_dcbz(CPU* restrict c, uint32_t ea);
void gk_dcbi(CPU* restrict c, uint32_t ea);
void gk_lswi(CPU* restrict c, int rd, uint32_t ea, uint32_t nb);
void gk_stswi(CPU* restrict c, int rs, uint32_t ea, uint32_t nb);

/* Polled at loop back-edges; set asynchronously by the runtime's timer and
 * threads. It is the word just below guest RAM (gc_mem_init leaves a cache
 * line there for it alone), so translated code reads it relative to the RAM
 * base register, and no other thread's data shares its cache line. */
#define gk_irq_flag (((volatile uint32_t *)gk_mem)[-1])
/* Emitted at call sites of the OS context-save routine (config [hle] savepoints).
 * Evaluates to 0 on the normal path and to non-zero when the saved context is
 * resumed later (the runtime longjmps back here). */
void *gk_savepoint(CPU* restrict c, uint32_t ctx);
#define GK_SAVEPOINT(c) setjmp(*(jmp_buf *)gk_savepoint((c), (c)->r[3]))

/* Optional call tracing for bring-up: build with -DGK_TRACE_CALLS. */
#ifdef GK_TRACE_CALLS
extern uint32_t gk_trace_ring[1024];
extern uint32_t gk_trace_pos;
#define GK_TRACE_ENTER(a) (gk_trace_ring[gk_trace_pos++ & 1023] = (a))
#else
#define GK_TRACE_ENTER(a) ((void)0)
#endif
#ifdef GK_GEN
#define GK_ENTER(a) uint8_t *const restrict gk_mb = (GK_TRACE_ENTER(a), gk_mem); (void)gk_mb
#else
#define GK_ENTER(a) GK_TRACE_ENTER(a)
#endif

#define GK_IRQ_CHECK(c) do { if (GK_UNLIKELY(gk_irq_flag)) gk_irq(c); } while (0)
/* Back-edge of a loop that only an interrupt can end (the OS idle loop): wait for one. */
void gk_idle(CPU* restrict c);
#define GK_IDLE(c) gk_idle(c)

#ifdef __cplusplus
}
#endif
