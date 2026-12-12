/*
 * gcthreads: tests guest thread switching on the recompiled runtime.
 * Uses an OSSaveContext/OSLoadContext pair with the Dolphin OS context
 * layout (written here from the documented layout, not SDK code). The
 * recompile config marks OSSaveContext as a savepoint and replaces
 * OSLoadContext with the runtime's hle_OSLoadContext.
 *   phase 1: two threads alternate cooperatively, keeping running sums in
 *            callee-saved registers across every switch
 *   phase 2: thread A spins without yielding; a VI interrupt preempts it
 *            and switches to B; B releases A by switching back, which must
 *            resume A inside the interrupted loop
 * Result: one frame whose clear colour is green on success, red on failure
 * (blue channel = failure code).
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

#define R8(a)  (*(volatile u8 *)(a))
#define R16(a) (*(volatile u16 *)(a))
#define R32(a) (*(volatile u32 *)(a))

typedef struct Ctx {
    u32 gpr[32]; u32 cr, lr, ctr, xer;
    double fpr[32]; u32 fpscr_pad, fpscr, srr0, srr1;
    u16 mode, state; u32 gqr[8]; u32 pad; double psf[32];
} Ctx;

int OSSaveContext(Ctx *c);
void OSLoadContext(Ctx *c);

static Ctx ctx_main, ctx_a, ctx_b;
static Ctx *volatile cur;
static u8 stack_a[16384] __attribute__((aligned(16)));
static u8 stack_b[16384] __attribute__((aligned(16)));
static volatile char seq[64];
static volatile int nseq;
static volatile int preempt, flag_b, irq_switches;
static volatile u32 sum_a, sum_b;

static void set_current(Ctx *c) { cur = c; R32(0x800000D4) = (u32)c; }

__attribute__((noinline)) static void yield_to(Ctx *next) {
    if (OSSaveContext(cur) == 0) {
        set_current(next);
        OSLoadContext(next);
    }
}

static void thread_init(Ctx *c, void (*fn)(void), u8 *stack_top) {
    u32 msr;
    __asm__ volatile("mfmsr %0" : "=r"(msr));
    for (int i = 0; i < (int)sizeof *c; i++) ((u8 *)c)[i] = 0;
    c->srr0 = (u32)fn;
    c->srr1 = msr | 0x8000;                  /* threads run with EE on, as OSCreateThread sets */
    c->gpr[1] = (u32)stack_top - 64;
    c->lr = 0;
}

__attribute__((noinline)) static u32 mix(u32 x, u32 k) { return x * 2654435761u + k; }

static void thread_a(void) {
    register u32 acc = 1;                    /* lives in a callee-saved register */
    for (int i = 0; i < 5; i++) {
        seq[nseq++] = (char)('a' + i);
        acc = mix(acc, (u32)i);
        yield_to(&ctx_b);
    }
    sum_a = acc;
    /* phase 2: spin until B (which can only run by preemption) sets flag_b */
    preempt = 1;
    while (!flag_b) {}
    preempt = 0;
    seq[nseq++] = 'X';
    yield_to(&ctx_main);
    for (;;) {}
}

static void thread_b(void) {
    register u32 acc = 7;
    for (int i = 0; i < 5; i++) {
        seq[nseq++] = (char)('A' + i);
        acc = mix(acc, (u32)(i + 100));
        yield_to(&ctx_a);
    }
    sum_b = acc;
    /* resumed here only by the interrupt-driven switch in phase 2 */
    seq[nseq++] = 'P';
    flag_b = 1;
    yield_to(&ctx_a);
    for (;;) {}
}

void ext_handler(u32 exc, Ctx *ctx) {
    (void)exc; (void)ctx;
    u16 hi = R16(0xCC002030);
    if (hi & 0x8000) R16(0xCC002030) = hi & 0x7FFF;
    if (preempt && cur == &ctx_a) {
        irq_switches++;
        set_current(&ctx_b);
        OSLoadContext(&ctx_b);               /* does not return */
    }
}

static void bp(u32 v) { R8(0xCC008000) = 0x61; R32(0xCC008000) = v; }

void main_c(void) {
    R32(0x80003000 + 4 * 4) = (u32)ext_handler;
    set_current(&ctx_main);
    thread_init(&ctx_a, thread_a, stack_a + sizeof stack_a);
    thread_init(&ctx_b, thread_b, stack_b + sizeof stack_b);
    R16(0xCC002030) = 0x1000 | 0x0010; R16(0xCC002032) = 1;
    R32(0xCC003004) = 1u << 8;
    u32 msr; __asm__ volatile("mfmsr %0" : "=r"(msr)); msr |= 0x8000; __asm__ volatile("mtmsr %0" : : "r"(msr));

    yield_to(&ctx_a);                        /* runs both phases, comes back here */

    static const char want[] = "aAbBcCdDeEPX";
    u32 code = 0;
    for (int i = 0; want[i]; i++) if (seq[i] != want[i]) { code = 0x10 + i; break; }
    if (!code && nseq != 12) code = 0x40;
    u32 ea = 1, eb = 7;
    for (int i = 0; i < 5; i++) { ea = mix(ea, (u32)i); eb = mix(eb, (u32)(i + 100)); }
    if (!code && (sum_a != ea || sum_b != eb)) code = 0x50;
    if (!code && irq_switches != 1) code = 0x60 + irq_switches;
    u32 r = code ? 0xE0 : 0x20, g = code ? 0x20 : 0xC0, b = code;
    bp((0x49u << 24) | 0);
    bp((0x4Au << 24) | 639 | (479u << 10));
    bp((0x4Fu << 24) | (0xFFu << 8) | r);
    bp((0x50u << 24) | (g << 8) | b);
    bp((0x52u << 24) | (1u << 11));          /* clear only */
    bp((0x52u << 24) | (1u << 14));          /* then copy to XFB */
    for (;;) {}
}

__asm__(
    ".section .text.start\n.globl _start\n_start:\n"
    "  lis 1, 0x8170\n  stwu 1, -64(1)\n  bl main_c\n  b .\n"
    ".text\n"
    ".globl OSSaveContext\nOSSaveContext:\n"
    "  stmw 13, 52(3)\n  stw 0, 0(3)\n  stw 1, 4(3)\n  stw 2, 8(3)\n"
    "  li 0, 1\n  stw 0, 12(3)\n"
    "  mfcr 0\n  stw 0, 0x80(3)\n  mflr 0\n  stw 0, 0x84(3)\n  stw 0, 0x198(3)\n"
    "  mfctr 0\n  stw 0, 0x88(3)\n  mfxer 0\n  stw 0, 0x8C(3)\n"
    "  mfmsr 0\n  stw 0, 0x19C(3)\n  li 3, 0\n  blr\n"
    ".globl OSLoadContext\nOSLoadContext:\n"
    "  lwz 0, 0x80(3)\n  mtcrf 255, 0\n  lwz 0, 0x84(3)\n  mtlr 0\n"
    "  lwz 0, 0x198(3)\n  mtsrr0 0\n  lwz 0, 0x19C(3)\n  mtsrr1 0\n"
    "  lmw 13, 52(3)\n  lwz 0, 0(3)\n  lwz 1, 4(3)\n  lwz 2, 8(3)\n  lwz 3, 12(3)\n  rfi\n");
