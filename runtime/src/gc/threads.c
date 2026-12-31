/*
 * Exceptions and guest-thread switching for statically recompiled code.
 *
 * Problem: Dolphin OS switches threads with OSSaveContext/OSLoadContext and
 * returns from exceptions with rfi, i.e. it resumes execution at arbitrary
 * saved PCs. Recompiled code can only resume where a host frame is waiting.
 *
 * Model: every guest thread runs on its own host thread (used purely as a
 * coroutine: exactly one runs at a time) with its own CPU struct. A guest
 * OSContext (address in guest memory) maps to a *resume record*: the owning
 * thread plus a jmp_buf inside a live host frame of that thread:
 *   - IRQ record:  set when an exception is delivered; resuming it returns
 *                  from the exception to the interrupted code.
 *   - SAVE record: set at call sites of OSSaveContext (the recompiler emits
 *                  GK_SAVEPOINT there); resuming makes OSSaveContext return 1.
 * hle_OSLoadContext(ctx) restores registers from ctx and longjmps to ctx's
 * record, switching host threads first if another thread owns it. A context
 * with no record is a new thread: it starts at ctx->srr0.
 *
 * A record is consumed when it is resumed (the frame it points into goes on
 * running and will return). So a host thread that owns no live record can
 * never be resumed again: its guest thread has exited (OSExitThread switched
 * away without saving). Such a host thread is reused for the next new thread,
 * restarting from the top of thread_body; this matters because games create
 * threads again and again on the same OSThread structures.
 *
 * A record can also go stale without being resumed: a thread cancelled by
 * another thread (OSCancelThread) never comes back, and the game may then
 * create a new thread in the same OSThread. A record is only used if the
 * context still holds what was saved into it: the stack pointer stored by
 * OSSaveContext (SAVE records) or the exception marker in srr0 (IRQ
 * records). A context rewritten by OSCreateThread fails that check, its stale
 * record is dropped, and it starts as a new thread.
 *
 * OSContext layout (Dolphin SDK): gpr[32] 0x000, cr 0x080, lr 0x084,
 * ctr 0x088, xer 0x08C, fpr[32] 0x090, fpscr 0x194, srr0 0x198, srr1 0x19C,
 * mode 0x1A0 (u16), state 0x1A2 (u16), gqr[8] 0x1A4, psf[32] 0x1C8.
 */
#include "gc.h"
#include <setjmp.h>
#include "r3v_setjmp.h"
#include <stdlib.h>
#include <string.h>

#define CTX_CR 0x80
#define CTX_LR 0x84
#define CTX_CTR 0x88
#define CTX_XER 0x8C
#define CTX_FPR 0x90
#define CTX_FPSCR 0x194
#define CTX_SRR0 0x198
#define CTX_SRR1 0x19C
#define CTX_STATE 0x1A2
#define CTX_GQR 0x1A4
#define CTX_PSF 0x1C8
#define STATE_FPSAVED 0x1
#define STATE_EXC 0x2

#define IRQ_MAGIC 0x7FF00000u
#define MAX_THREADS 64
#define MAX_RECORDS 256
#define MAX_IRQ_DEPTH 8

typedef struct gthread {
    CPU cpu;
    host_thread *ht;
    host_sema *sem;
    uint32_t start_ctx;
    uint32_t pending_ctx;
    int restart;                /* woken to start a new context from the top */
    r3v_jmp_buf restart_jb;
    int irq_depth;
    r3v_jmp_buf *irq_jb[MAX_IRQ_DEPTH];
    uint32_t irq_ctx[MAX_IRQ_DEPTH];
} gthread;

typedef struct { uint32_t ctx; gthread *owner; r3v_jmp_buf jb; int kind; int live; int depth; uint32_t sp; } record;

static gthread s_threads[MAX_THREADS];
static int s_nthreads;
static gthread *s_cur;
static record s_rec[MAX_RECORDS];
static uint32_t s_scratch_ctx = 0x80002800u;   /* used when the OS has no current context */

CPU *gc_current_cpu(void) { return &s_cur->cpu; }

static record *rec_find(uint32_t ctx) {
    for (int i = 0; i < MAX_RECORDS; i++)
        if (s_rec[i].live && s_rec[i].ctx == ctx) return &s_rec[i];
    return NULL;
}

static record *rec_put(uint32_t ctx, int kind) {
    record *r = rec_find(ctx);
    if (!r) for (int i = 0; i < MAX_RECORDS && !r; i++) if (!s_rec[i].live) r = &s_rec[i];
    if (!r) host_fatal("too many live guest contexts");
    r->ctx = ctx; r->owner = s_cur; r->kind = kind; r->live = 1;
    r->depth = s_cur->irq_depth;
    return r;
}

/* ---- register transfer between CPU and a guest OSContext */

static void ctx_store(CPU *c, uint32_t ctx, uint32_t srr0) {
    for (int i = 0; i < 32; i++) MW32(ctx + 4 * i, c->r[i]);
    MW32(ctx + CTX_CR, gk_cr_pack(c));
    MW32(ctx + CTX_LR, c->lr);
    MW32(ctx + CTX_CTR, c->ctr);
    MW32(ctx + CTX_XER, gk_xer_pack(c));
    MW32(ctx + CTX_SRR0, srr0);
    MW32(ctx + CTX_SRR1, c->msr);
    for (int i = 0; i < 8; i++) MW32(ctx + CTX_GQR + 4 * i, c->gqr[i]);
    MW16(ctx + CTX_STATE, (uint16_t)(MR16(ctx + CTX_STATE) | STATE_EXC));
}

static void ctx_load(CPU *c, uint32_t ctx) {
    /* like the OS's own OSLoadContext: resuming clears the "saved by an
     * exception" flag, so the scheduler saves this context normally next time */
    uint16_t st = MR16(ctx + CTX_STATE);
    if (st & STATE_EXC) MW16(ctx + CTX_STATE, (uint16_t)(st & ~STATE_EXC));
    for (int i = 0; i < 32; i++) c->r[i] = MR32(ctx + 4 * i);
    gk_cr_unpack(c, MR32(ctx + CTX_CR), 0xFF);
    c->lr = MR32(ctx + CTX_LR);
    c->ctr = MR32(ctx + CTX_CTR);
    gk_xer_unpack(c, MR32(ctx + CTX_XER));
    c->srr0 = MR32(ctx + CTX_SRR0);
    c->srr1 = MR32(ctx + CTX_SRR1);
    for (int i = 0; i < 8; i++) c->gqr[i] = MR32(ctx + CTX_GQR + 4 * i);
    if (MR16(ctx + CTX_STATE) & STATE_FPSAVED) {
        for (int i = 0; i < 32; i++) {
            c->f[i].ps0 = GK_U2D(MR64(ctx + CTX_FPR + 8 * i));
            c->f[i].ps1 = GK_U2D(MR64(ctx + CTX_PSF + 8 * i));
        }
        c->fpscr = MR32(ctx + CTX_FPSCR);
    }
    c->msr = c->srr1;
}

/* ---- thread switching */

static void resume_self(void) __attribute__((noreturn));

#if defined(__arm__)
__attribute__((naked, noinline, used)) int r3v_setjmp(void *b) {
    __asm__("mov ip, sp\n\tstmia r0!, {r4-r11, ip, lr}\n\tvstmia r0!, {d8-d15}\n\tmovs r0, #0\n\tbx lr");
}
__attribute__((naked, noinline, used)) void r3v_longjmp(void *b, int v) {
    __asm__("ldmia r0!, {r4-r11, ip, lr}\n\tmov sp, ip\n\tvldmia r0!, {d8-d15}\n\tmovs r0, r1\n\tit eq\n\tmoveq r0, #1\n\tbx lr");
}
#endif

#if defined(__vita__)
#define GK_TLS_SET() ((void)0)                  /* no thread-local storage in Vita modules */
#else
__thread int gk_tls_guest;                  /* this host thread runs guest code (desktop profiling) */
#define GK_TLS_SET() (gk_tls_guest = 1)
#endif
uint64_t gk_switch_us;                      /* stats: from handing over to the other thread running */
static volatile uint64_t s_switch_t0;
static void thread_body(void *arg) {
    gthread *t = (gthread *)arg;
    GK_TLS_SET();
    host_sema_wait(t->sem);
    gk_switch_us += host_time_us() - s_switch_t0;
    setjmp(t->restart_jb);                  /* reused for a new thread: start over here */
    t->irq_depth = 0;
    CPU *c = &t->cpu;
    uint32_t ctx = t->pending_ctx;
    ctx_load(c, ctx);
    uint32_t entry = c->srr0, exit_lr = c->lr;
    if ((entry & 0xFFF00003u) == IRQ_MAGIC)
        host_fatal("context %08x resumed after its exception frame ended", (unsigned)ctx);
    gk_call(c, entry);
    /* thread function returned: continue at its LR (OSExitThread) */
    gk_call(c, exit_lr);
    { void gk_trace_dump(void (*)(const char *, ...), int); gk_trace_dump(host_log, 64); }
    host_fatal("guest thread %08x ran off its exit path (entry %08x, exit %08x, pc-ish lr %08x)",
               (unsigned)ctx, (unsigned)entry, (unsigned)exit_lr, (unsigned)c->lr);
}

uint32_t gk_thread_switches;                /* stats */
static void switch_to(gthread *t, uint32_t ctx) {
    gk_thread_switches++;
    gthread *self = s_cur;
    gc_fifo_flush();                        /* commands written so far belong to this thread's frame */
    gx_gl_thread_switch();                  /* let the next thread take the GL context */
    t->pending_ctx = ctx;
    s_cur = t;
    s_switch_t0 = host_time_us();
    host_sema_post(t->sem);
    host_sema_wait(self->sem);
    gk_switch_us += host_time_us() - s_switch_t0;
    /* we were resumed: s_cur == self, self->pending_ctx is ours */
    if (self->restart) { self->restart = 0; longjmp(self->restart_jb, 1); }
    resume_self();
}

/* Resuming a record unwinds every host frame deeper than the one it was set
 * in: exception frames entered after it are abandoned (the OS switched
 * threads from inside an interrupt). Drop their records and restore the
 * exception nesting level, otherwise interrupts would stop being delivered. */
static void drop_abandoned(gthread *self, const record *target) {
    int d = target->depth;
    for (int i = 0; i < MAX_RECORDS; i++) {
        record *x = &s_rec[i];
        if (!x->live || x->owner != self || x == target) continue;
        if (x->depth > d || (target->kind == 1 && x->kind == 2 && x->depth >= d)) x->live = 0;
    }
    if (target->kind == 1) self->irq_depth = d;
}

static void resume_self(void) {
    gthread *self = s_cur;
    uint32_t ctx = self->pending_ctx;
    record *r = rec_find(ctx);
    if (!r || r->owner != self) host_fatal("resume of context %08x without a live record", (unsigned)(ctx));
    CPU *c = &self->cpu;
    ctx_load(c, ctx);
    if (r->kind == 1) c->r[3] = 1;             /* OSSaveContext returns 1 when resumed */
    drop_abandoned(self, r);
    if (r->kind == 1) r->live = 0;             /* consumed: the savepoint's frame runs on */
    longjmp(r->jb, 1);
}

static gthread *new_thread(uint32_t ctx) {
    if (s_nthreads >= MAX_THREADS) host_fatal("too many guest threads");
    gthread *t = &s_threads[s_nthreads++];
    memset(t, 0, sizeof *t);
    t->start_ctx = ctx;
    t->sem = host_sema_create(0);
    t->cpu.msr = s_cur->cpu.msr;
    t->ht = host_thread_create(thread_body, t, 256 * 1024);
    return t;
}

static int rec_valid(const record *r) {
    if (r->kind == 1) return MR32(r->ctx + 4) == r->sp;
    return MR32(r->ctx + CTX_SRR0) == (IRQ_MAGIC | (uint32_t)(r->depth << 2));
}

void hle_OSLoadContext(CPU *restrict c) {
    uint32_t ctx = c->r[3];
    record *r = rec_find(ctx);
    if (r && !rec_valid(r)) { r->live = 0; r = NULL; }  /* thread re-created in this OSThread */
    if (r && r->owner == s_cur) {
        s_cur->pending_ctx = ctx;
        resume_self();
    }
    if (r) { switch_to(r->owner, ctx); return; }
    /* a context nobody is waiting in: a new thread. Reuse a host thread whose
     * guest thread has exited (it owns no record, so nothing can resume it). */
    for (int i = 1; i < s_nthreads; i++) {
        gthread *t = &s_threads[i];
        if (t == s_cur || !t->ht) continue;
        int owns = 0;
        for (int k = 0; k < MAX_RECORDS && !owns; k++) owns = s_rec[k].live && s_rec[k].owner == t;
        if (owns) continue;
        t->start_ctx = ctx;
        t->restart = 1;
        t->cpu.msr = s_cur->cpu.msr;
        switch_to(t, ctx);
        return;
    }
    gthread *t = new_thread(ctx);
    switch_to(t, ctx);
}

/* Called at OSSaveContext call sites (see GK_SAVEPOINT): returns the jmp_buf
 * to setjmp on for this context. */
void *gk_savepoint(CPU *restrict c, uint32_t ctx) {
    record *r = rec_put(ctx, 1);
    r->sp = c->r[1];
    return &r->jb;
}

/* ---- exceptions */

uint32_t gc_exc_count[16];

uint64_t gc_exc_us;                     /* stats: time inside exception handlers (outermost) */
static int s_exc_nest;
static void gc_exception_body(CPU *c, int exc);
void gc_exception(CPU *c, int exc) {
    if (s_exc_nest++) { gc_exception_body(c, exc); s_exc_nest--; return; }
    uint64_t t0 = host_time_us();
    gc_exception_body(c, exc);
    gc_exc_us += host_time_us() - t0;
    s_exc_nest--;
}
static void gc_exception_body(CPU *c, int exc) {
    gc_exc_count[exc & 15]++;
    uint32_t handler = MR32(0x80003000u + 4u * (uint32_t)exc);
    if (!handler || !gk_lookup(handler)) {
        static int warned[16];
        if (!warned[exc & 15]) { warned[exc & 15] = 1; host_log("exception %d with no handler, ignored", exc); }
        return;
    }
    gthread *self = s_cur;
    if (self->irq_depth >= MAX_IRQ_DEPTH) return;
    uint32_t ctx = MR32(0x800000D4u);
    if (!ctx) ctx = s_scratch_ctx;
    int depth = self->irq_depth;
    uint32_t magic = IRQ_MAGIC | (uint32_t)(depth << 2);

    CPU saved = *c;
    ctx_store(c, ctx, magic);
    record *r = rec_put(ctx, 2);
    r->depth = depth;
    self->irq_jb[depth] = &r->jb;
    self->irq_ctx[depth] = ctx;
    self->irq_depth++;

    c->srr0 = magic;
    c->srr1 = c->msr;
    c->msr &= ~(MSR_EE | MSR_RI);
    c->r[3] = (uint32_t)exc;
    c->r[4] = ctx;
    if (setjmp(r->jb) == 0) {
        gk_call(c, handler);
        /* handler returned with blr (not through rfi): restore everything */
        CPU *cur = &s_cur->cpu;
        *cur = saved;
    }
    /* resumed through rfi / OSLoadContext: registers come from the context */
    self = s_cur;
    self->irq_depth = depth;
    record *rr = rec_find(ctx);
    if (rr && rr->owner == self && rr->kind == 2) rr->live = 0;
}

void gk_rfi(CPU *restrict c) {
    if ((c->srr0 & 0xFFF00003u) == IRQ_MAGIC) {
        gthread *self = s_cur;
        int depth = (int)((c->srr0 >> 2) & 0xFF);
        if (depth >= self->irq_depth) host_fatal("rfi to stale exception frame");
        c->msr = c->srr1;
        record *r = rec_find(self->irq_ctx[depth]);
        if (r && r->owner == self && r->kind == 2) drop_abandoned(self, r);
        longjmp(*self->irq_jb[depth], 1);
    }
    /* Physical code addresses (MMU-off "real mode" calls) run the same code
     * as their cached virtual alias. */
    uint32_t t = c->srr0;
    if (t < GK_MEM1_SIZE) t |= 0x80000000u;
    c->msr = c->srr1;
    /* rfi back to the return address: a return that also changes MSR (the
     * second half of a real-mode call). The recompiled frames unwind. */
    uint32_t lr = c->lr < GK_MEM1_SIZE ? (c->lr | 0x80000000u) : c->lr;
    if (t == lr) return;
    /* otherwise a transfer to a function start (code after the rfi is dead) */
    gk_call(c, t);
}

void gc_threads_init(CPU *main_cpu) {
    (void)main_cpu;
    s_nthreads = 1;
    memset(&s_threads[0], 0, sizeof s_threads[0]);
    s_threads[0].sem = host_sema_create(0);
    s_cur = &s_threads[0];
    GK_TLS_SET();
}

CPU *gc_main_cpu(void) { return &s_threads[0].cpu; }
int gc_irq_depth(void) { return s_cur ? s_cur->irq_depth : 0; }
