/* On-device translator: Gekko (PowerPC) functions to ARM (A32) machine code.
 *
 * The VPK carries no game code. At first start it reads main.dol from the
 * player's own disc image and translates every function with this, the way
 * the PC builder's recompiler does, but straight to ARM code (no C compiler
 * on the Vita). The translated functions keep the generated C's calling
 * convention: void f(CPU *c), guest registers in the CPU struct at calls and
 * returns, so they run on the same runtime.
 *
 * Register use inside a translated function:
 *   r11 = CPU *c, r10 = guest RAM base (gk_mem), r4-r9 = cached guest GPRs,
 *   r0-r3, r12 and lr = temporaries.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* runtime helpers the translated code calls (host addresses in xl_env.helper) */
enum {
    XH_cr_pack, XH_cr_unpack, XH_xer_pack, XH_xer_unpack,   /* uint32_t (CPU *); void (CPU *, uint32_t[, int crm]) */
    XH_set_msr, XH_mtspr, XH_get_dec, XH_set_dec, XH_get_tb, XH_set_tb,
    XH_trap, XH_dcbz, XH_dcbi, XH_sc, XH_rfi, XH_illegal,
    XH_set_fpscr,                 /* void (CPU *, uint32_t) */
    XH_fctiw,                     /* uint64_t (CPU *, double, int truncate) */
    XH_fres, XH_frsqrte,          /* double (double) */
    XH_psq_l, XH_psq_st,          /* void (CPU *, int reg, uint32_t ea, int w, int i): quantized (non-float) types */
    XH_lswi, XH_stswi,            /* void (CPU *, int reg, uint32_t ea, uint32_t n) */
    XH_read64, XH_write64,        /* uint64_t (uint32_t ea); void (uint32_t ea, uint64_t v): slow 64-bit accesses */
    XH_savepoint, XH_setjmp,      /* void *gk_savepoint(CPU *, uint32_t ctx); int setjmp(jmp_buf) */
    XH_COUNT
};

typedef struct {
    /* host addresses the generated code calls or reads (absolute, A32 movw/movt) */
    uint32_t gk_mem_ptr;          /* &gk_mem */
    uint32_t irq_flag_ptr;        /* &gk_irq_flag */
    uint32_t fn_irq;              /* void gk_irq(CPU *) */
    uint32_t fn_call, fn_jump;    /* void gk_call(CPU *, uint32_t), gk_jump(CPU *, uint32_t) */
    uint32_t fn_idiv, fn_udiv;    /* int32 a/b, uint32 a/b (b != 0) */
    uint32_t fn_idle;             /* void gk_idle(CPU *) (OS poll loops) */
    /* slow paths of the checked accessors, as GMR/GMW take them when the
     * address is outside main RAM: hardware registers, the write-gather pipe */
    uint32_t fn_slow_r8, fn_slow_r16, fn_slow_r32;     /* uint32_t f(uint32_t ea) */
    uint32_t fn_slow_w8, fn_slow_w16, fn_slow_w32;     /* void f(uint32_t ea, uint32_t v) */
    uint32_t helper[XH_COUNT];
} xl_env;

typedef struct {
    uint32_t start, end;          /* guest function [start, end) */
    int unchecked;                /* loads/stores skip the hardware-register test */
    const uint32_t *addrs;        /* its reachable instructions, sorted (analyze.h); */
    int naddrs;                   /* NULL: every word of [start, end) */
} xl_func;

typedef struct {
    const xl_env *env;
    const uint8_t *(*guest_ptr)(uint32_t addr);   /* big-endian code words of the image */
    /* what a call or jump to guest address addr becomes (XR_*); for XR_ABS
     * the return value is the host address to call */
    uint32_t (*resolve)(void *user, uint32_t addr, int *kind);
    /* the ABI-saved GPRs (r2, r13, r14-r31) a known function may leave changed
     * (summary.h); NULL: all of them. After a call only the volatile cached
     * registers and these are reloaded, as the generated C does. */
    uint32_t (*clobbers)(void *user, uint32_t target);
    /* targets of the switch table at a bctr (sorted), or 0 if none is known */
    int (*jumptable)(void *user, uint32_t bctr, const uint32_t **targets);
    void *user;
    uint32_t *code;               /* output buffer (A32 words) */
    size_t n, cap;
    const char *error;            /* why the last function was refused */
    uint32_t error_addr;
    /* XR_DEFER call sites: bl/b at code[at] to the guest function `target`,
     * to patch once every function has its place (xl_patch) */
    struct xl_reloc { uint32_t at, target; } *relocs;
    size_t nrelocs, caprelocs;
} xl_ctx;

enum {
    XR_UNKNOWN,                   /* not a function start: gk_call / gk_jump at run time */
    XR_ABS,                       /* call the host address returned */
    XR_DEFER,                     /* a function translated into the same code: bl, patched later */
    XR_SAVEPOINT,                 /* OSSaveContext: if (GK_SAVEPOINT(c) == 0) f(c); f is called
                                   * at the host address returned, or through XR_DEFER if 0 */
};

/* Patches the XR_DEFER sites in code placed at host address `base`;
 * host_of(target) gives each target's host address (ARM code). */
void xl_patch(xl_ctx *ctx, uint32_t *code, uint32_t base, uint32_t (*host_of)(void *user, uint32_t target), void *user);

/* Translates one function and appends it to ctx->code. Returns the word
 * offset of its entry, or -1 (ctx->error says why: an instruction or a
 * control-flow form this stage does not handle yet). */
long xl_translate(xl_ctx *ctx, const xl_func *f);
