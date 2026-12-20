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
#include "ppc.h"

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
    uint32_t fn_irq;              /* void gk_irq(CPU *) */
    uint32_t fn_call, fn_jump;    /* void gk_call(CPU *, uint32_t), gk_jump(CPU *, uint32_t) */
    uint32_t fn_idiv, fn_udiv;    /* int32 a/b, uint32 a/b (b != 0) */
    uint32_t fn_idle;             /* void gk_idle(CPU *) (OS poll loops) */
    /* slow paths of the checked accessors, as GMR/GMW take them when the
     * address is outside main RAM: hardware registers, the write-gather pipe */
    uint32_t fn_slow_r8, fn_slow_r16, fn_slow_r32;     /* uint32_t f(uint32_t ea) */
    uint32_t fn_slow_w8, fn_slow_w16, fn_slow_w32;     /* void f(uint32_t ea, uint32_t v) */
    uint32_t helper[XH_COUNT];
    /* the write-gather pipe inline (0 = through fn_slow_w*): &gk_gp (write
     * position, limit) and void gc_fifo_flush(void) */
    uint32_t gp_ptrs, fn_fifo_flush;
} xl_env;

/* A call's register traffic. Translated functions keep r4-r11 and d8-d15
 * (the C ABI's saved registers); d16-d31 are free across calls. */
typedef struct xl_callsum {
    uint32_t uc_g, w_g;           /* GPRs to store before the call / that may change */
    uint64_t uc_l, w_l;           /* FPR lanes, the same (bit 2n: frN.ps0, 2n + 1: ps1) */
    int lr_free;                  /* the callee does not use the LR a bl sets: the bl leaves LR alone */
    int plain;                    /* translated code (not host code): its fast entry needs no r0 = CPU */
} xl_callsum;

/* Every translated function starts with a C entry (r0 = CPU, any r10/r11)
 * that sets up r10 = guest RAM and r11 = CPU and calls the fast entry, the
 * next instruction after it. Translated code calls each other's fast entry. */
#define XL_CENTRY_WORDS 7

typedef struct {
    uint32_t start, end;          /* guest function [start, end) */
    int unchecked;                /* loads/stores skip the hardware-register test */
    const uint32_t *addrs;        /* its reachable instructions, sorted (analyze.h); */
    int naddrs;                   /* NULL: every word of [start, end) */
    int id;                       /* profile mark (xl_ctx.profile_marks): the function's number */
} xl_func;

typedef struct {
    const xl_env *env;
    const uint8_t *(*guest_ptr)(uint32_t addr);   /* big-endian code words of the image */
    /* what a call or jump to guest address addr becomes (XR_*); for XR_ABS
     * the return value is the host address to call */
    uint32_t (*resolve)(void *user, uint32_t addr, int *kind);
    /* what a call to the function at `target` needs in the struct and may
     * change there (summary.h), as the generated C uses it; 0: not known (a
     * call then stores every cached register first and reloads all after) */
    int (*callsum)(void *user, uint32_t target, struct xl_callsum *out);
    int no_fpr_cache;             /* keep every FPR in the struct (for comparisons) */
    int no_flag_fusion;           /* branch on the CR byte even right after a compare */
    int no_cr_elim;               /* store every compare result (CR field), even unread ones */
    int no_mirror;                /* write ps1 with every single-precision result at once */
    int no_cold;                  /* tests: slow paths inline */
    int no_entry_live;            /* tests: the prologue loads every cached register */
    int no_loop_collapse;
    int no_jt_index;
    int no_forms;
    int no_pipe_inline;           /* tests: pipe stores through fn_slow_w* */
    /* device profile: each function stores its id (xl_func.id) at guest RAM
     * base - 40 on entry and after each call it makes; a timer samples it */
    int profile_marks;                 /* tests: add/subf, rlwinm, stwu through temporaries as before */              /* tests: switch tables as compare chains */         /* tests: run cache maintenance loops round by round */
    int flat_weights;             /* tests: register choice by plain use counts (no loop weighting) */
    int no_direct;                /* tests: loads and stores through r0 / r1 */
    int old_frame;                /* tests: every function pushes r3-r11 and sets r10/r11 itself */
    void (*on_insn)(void *user, uint32_t guest, size_t pos);   /* tests: where each instruction's code starts */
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
    /* profiling (tests under qemu, not the release): when prof_base is set, each
     * basic block counts its runs in the uint32_t at prof_base + 4 * block, and
     * prof lists every translated instruction with its block and code size */
    uint32_t prof_base, nblocks;
    struct xl_prof_ins { uint32_t guest, func, block; uint16_t op, words; } *prof;
    size_t nprof, capprof;
    size_t cold_words;            /* out-of-line words (slow paths) placed after epilogues so far */
} xl_ctx;

enum {
    XR_UNKNOWN,                   /* not a function start: gk_call / gk_jump at run time */
    XR_ABS,                       /* call the host address returned */
    XR_DEFER,                     /* a function translated into the same code: bl, patched later */
    XR_SAVEPOINT,                 /* OSSaveContext: if (GK_SAVEPOINT(c) == 0) f(c); f is called
                                   * at the host address returned, or through XR_DEFER if 0 */
};

/* what the translated code of one instruction reads and writes: guest GPRs,
 * and FPR lanes (bit 2n: frN.ps0, bit 2n + 1: frN.ps1) */
void xl_insn_gprs(const ppc_insn *i, uint32_t *rd, uint32_t *wr);
void xl_insn_lanes(const ppc_insn *i, uint64_t *rd, uint64_t *wr);

/* Patches the XR_DEFER sites in code placed at host address `base`;
 * host_of(target) gives each target's host address (ARM code). */
void xl_patch(xl_ctx *ctx, uint32_t *code, uint32_t base, uint32_t (*host_of)(void *user, uint32_t target), void *user);

/* Translates one function and appends it to ctx->code. Returns the word
 * offset of its entry, or -1 (ctx->error says why: an instruction or a
 * control-flow form this stage does not handle yet). */
long xl_translate(xl_ctx *ctx, const xl_func *f);
