/*
 * Start-up timings for the log (R3V_MEMBENCH=0 turns them off), and the
 * choice of memory for the translated code.
 *
 * The translated code runs from a VM block (sceKernelAllocMemBlockForVM);
 * the GCC-compiled generated C ran from the eboot's own text and was faster
 * on the device than its instruction count suggests the translated code
 * should be. These measurements say whether code in the VM block is fetched
 * as fast as code in the eboot, for footprints from inside the L1 cache to
 * far beyond the L2, and how fast data loads are from the heap, the VM block
 * and guest RAM. The memory block types (cacheability) are logged too.
 *
 * Code test: a chain of 32-byte blocks (5 adds, a count-down, a conditional
 * return, a branch to the block 37 places further on, so that sequential
 * prefetch does not help). The same machine code runs from the eboot text
 * and from the VM block. Data test: a pointer chase through nodes 32 bytes
 * apart in random order (latency of one load).
 */
#include "../host.h"
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "membench.h"

/* the eboot-text chains (ARM code, assembled below) */
extern int r3v_chain16k(int, int, int);
extern int r3v_chain128k(int, int, int);
extern int r3v_chain512k(int, int, int);
typedef int (*chain_fn)(int, int, int);

static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }

/* ns per 32-byte block of a chain of n blocks, run for about 4 ms */
static float time_chain(chain_fn f, int n) {
    f(0, 0, n);                                   /* one pass to warm the caches */
    int reps = 1;
    for (int tries = 0; tries < 12; tries++) {
        uint64_t t0 = now_us();
        f(0, 0, n * reps);
        uint64_t dt = now_us() - t0;
        if (dt >= 3000 || reps >= (1 << 22) / n * 64) return (float)dt * 1000.0f / ((float)n * (float)reps);
        reps = dt < 200 ? reps * 16 : (int)((double)reps * 4000.0 / (double)dt) + 1;
    }
    return -1;
}

/* the same chain written as data (for the VM block) */
static void gen_chain(uint32_t *w, int n, int s) {
    for (int i = 0; i < n; i++) {
        uint32_t *b = w + 8 * i;
        for (int k = 0; k < 5; k++) b[k] = 0xE2800001u;            /* add r0, r0, #1 */
        b[5] = 0xE2522001u;                                          /* subs r2, r2, #1 */
        b[6] = 0x012FFF1Eu;                                          /* bxeq lr */
        int t = (i + s) % n;
        int32_t off = (t - i) * 8 - 9;                               /* from word 7, pc + 8 */
        b[7] = 0xEA000000u | ((uint32_t)off & 0xFFFFFFu);            /* b */
    }
}

static void make_chase(uint8_t *base, int n) {
    uint32_t *perm = malloc((size_t)n * 4);
    if (!perm) return;
    for (int i = 0; i < n; i++) perm[i] = (uint32_t)i;
    uint32_t x = 2463534242u;
    for (int i = n - 1; i > 0; i--) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        uint32_t j = x % (uint32_t)(i + 1), t = perm[i];
        perm[i] = perm[j]; perm[j] = t;
    }
    for (int i = 0; i < n; i++) *(void **)(base + 32 * perm[i]) = base + 32 * perm[(i + 1) % n];
    free(perm);
}
static volatile uintptr_t s_sink;
__attribute__((noinline)) static void *chase(void *p, int steps) {
    void **q = (void **)p;
    while (steps-- > 0) q = (void **)*q;
    return q;
}
/* ns per load */
static float time_chase(uint8_t *base, int n) {
    void *p = chase(base, n);
    int steps = n;
    for (int tries = 0; tries < 12; tries++) {
        uint64_t t0 = now_us();
        p = chase(p, steps);
        uint64_t dt = now_us() - t0;
        if (dt >= 3000 || steps >= (1 << 26)) { s_sink = (uintptr_t)p; return (float)dt * 1000.0f / (float)steps; }
        steps = dt < 200 ? steps * 16 : (int)((double)steps * 4000.0 / (double)dt) + 1;
    }
    s_sink = (uintptr_t)p;
    return -1;
}

/* SceKernelMemBlockInfo, spelled out (its field names have changed between
 * SDK versions; the layout has not) */
typedef struct { uint32_t size; void *base; uint32_t mapped_size, memory_type, access, type; } blockinfo_t;
static void blockinfo(const char *what, void *addr) {
    blockinfo_t bi;
    memset(&bi, 0, sizeof bi);
    bi.size = sizeof bi;
    int r = sceKernelGetMemBlockInfoByAddr(addr, (SceKernelMemBlockInfo *)(void *)&bi);
    if (r < 0) host_log("memblock: %s at %p: error %08x", what, addr, (unsigned)r);
    else host_log("memblock: %s: type %08x, memory type %02x, access %x, %u KB at %p", what, (unsigned)bi.type,
                  (unsigned)bi.memory_type, (unsigned)bi.access, (unsigned)(bi.mapped_size >> 10), bi.base);
}

static const int k_sizes[] = { 16, 128, 512, 2048, 8192 };    /* KB */

#ifdef R3V_KUBRIDGE
SceUID kuKernelAllocMemBlock(const char *name, SceKernelMemBlockType type, SceSize size, void *opt);
void kuKernelFlushCaches(const void *ptr, SceSize len);
int kuKernelCpuUnrestrictedMemcpy(void *dst, const void *src, SceSize len);
#endif

/* writes code into one of the code memories: the VM block (VM domain open,
 * then synced) or kubridge's RX block (its unrestricted memcpy, then flushed) */
void vita_code_write(const vita_codemem *m, void *dst, const void *src, size_t n) {
    if (m->kind == 0) {
        sceKernelOpenVMDomain();
        memcpy(dst, src, n);
        sceKernelCloseVMDomain();
        sceKernelSyncVMDomain(m->block, dst, (SceSize)n);
    }
#ifdef R3V_KUBRIDGE
    else {
        kuKernelCpuUnrestrictedMemcpy(dst, src, (SceSize)n);
        kuKernelFlushCaches(dst, (SceSize)n);
    }
#endif
}

/* ns per block of the code chain of k_sizes[k] KB placed in memory m */
static float code_in(const vita_codemem *m, int k, uint32_t *scratch) {
    int n = k_sizes[k] * 32;
    static const chain_fn text[3] = { r3v_chain16k, r3v_chain128k, r3v_chain512k };
    const void *src = k < 3 ? (const void *)((uintptr_t)text[k] & ~1u) : NULL;
    if (!src) { if (!scratch) return -1; gen_chain(scratch, n, 37); src = scratch; }
    vita_code_write(m, m->base, src, (size_t)n * 32);
    return time_chain((chain_fn)(void *)m->base, n);
}

/* R3V_MEMBENCH=1: the timings (about 2 s at start-up). They showed the VM
 * block, a kubridge block and the eboot text run code at the same speed, so
 * they are off by default; the block types are always logged. */
static int s_enabled = -1;
static int enabled(void) {
    if (s_enabled < 0) { const char *e = getenv("R3V_MEMBENCH"); s_enabled = e && atoi(e) != 0; }
    return s_enabled;
}

int vita_membench_early(const vita_codemem *vm, const vita_codemem *ku) {
    int choice = ku && ku->base && !(vm && vm->base) ? 1 : 0;
    if (vm && vm->base) blockinfo("VM block", vm->base);
    if (ku && ku->base) blockinfo("kubridge RX block", ku->base);
    if (!enabled()) return choice;
    uint64_t t_start = now_us();
    int stack_probe;
    void *heap_probe = malloc(64);
    blockinfo("eboot text", (void *)(uintptr_t)r3v_chain16k);
    blockinfo("eboot data", (void *)&s_sink);
    blockinfo("heap", heap_probe);
    blockinfo("stack", &stack_probe);
    free(heap_probe);

    char line[300];
    int o;
    static const chain_fn text[3] = { r3v_chain16k, r3v_chain128k, r3v_chain512k };
    o = snprintf(line, sizeof line, "membench: code in the eboot, ns per block:");
    for (int k = 0; k < 3; k++) o += snprintf(line + o, sizeof line - (size_t)o, " %dK %.1f", k_sizes[k], (double)time_chain(text[k], k_sizes[k] * 32));
    host_log("%s", line);
    uint32_t *scratch = malloc(8u << 20);
    float t[2][5] = { { 0 } };
    const vita_codemem *mem[2] = { vm, ku };
    static const char *mname[2] = { "the VM block", "the kubridge block" };
    for (int w = 0; w < 2; w++) {
        const vita_codemem *m = mem[w];
        if (!m || !m->base) continue;
        o = snprintf(line, sizeof line, "membench: code in %s, ns per block:", mname[w]);
        for (int k = 0; k < 5; k++) {
            if (((size_t)k_sizes[k] << 10) > m->size) break;
            t[w][k] = code_in(m, k, scratch);
            o += snprintf(line + o, sizeof line - (size_t)o, " %dK %.1f", k_sizes[k], (double)t[w][k]);
        }
        host_log("%s", line);
    }
    /* the code goes where the big footprints run faster (the game runs
     * about 1-2 MB of code every frame) */
    if (vm && vm->base && ku && ku->base && t[0][3] > 0 && t[1][3] > 0) {
        choice = t[1][3] < 0.92f * t[0][3] || (t[1][2] < 0.92f * t[0][2] && t[1][3] <= t[0][3]);
        host_log("membench: the translated code goes in %s", mname[choice]);
    }
    /* data loads: heap, and the VM block */
    uint8_t *heap = malloc((8u << 20) + 64);
    if (heap) {
        uint8_t *h = (uint8_t *)(((uintptr_t)heap + 31) & ~(uintptr_t)31);
        o = snprintf(line, sizeof line, "membench: data loads from the heap, ns each:");
        for (int k = 0; k < 5; k++) { make_chase(h, k_sizes[k] * 32); o += snprintf(line + o, sizeof line - (size_t)o, " %dK %.1f", k_sizes[k], (double)time_chase(h, k_sizes[k] * 32)); }
        host_log("%s", line);
        if (vm && vm->base && scratch) {
            o = snprintf(line, sizeof line, "membench: data loads from the VM block, ns each:");
            for (int k = 0; k < 5 && ((size_t)k_sizes[k] << 10) <= vm->size; k++) {
                make_chase(h, k_sizes[k] * 32);              /* built in the heap, pointers moved to the block */
                for (int q = 0; q < k_sizes[k] * 32; q++) {
                    uint8_t *nx = *(uint8_t **)(h + 32 * q);
                    scratch[8 * q] = (uint32_t)(uintptr_t)(vm->base + (nx - h));
                }
                vita_code_write(vm, vm->base, scratch, (size_t)k_sizes[k] * 1024);
                o += snprintf(line + o, sizeof line - (size_t)o, " %dK %.1f", k_sizes[k], (double)time_chase(vm->base, k_sizes[k] * 32));
            }
            host_log("%s", line);
        }
        free(heap);
    }
    free(scratch);
    host_log("membench: %u ms", (unsigned)((now_us() - t_start) / 1000));
    return choice;
}

void vita_membench_guest(uint8_t *guest_ram) {
    if (!enabled() || !guest_ram) return;
    blockinfo("guest RAM", guest_ram);
    uint8_t *g = guest_ram + 0x00800000u;           /* 8 MB that nothing uses yet: checked, then cleared again */
    int clear = 1;
    for (size_t i = 0; i < (8u << 20) / 4 && clear; i++) clear = ((uint32_t *)g)[i] == 0;
    if (!clear) return;
    char line[300];
    int o = snprintf(line, sizeof line, "membench: data loads from guest RAM, ns each:");
    for (int k = 0; k < 5; k++) { make_chase(g, k_sizes[k] * 32); o += snprintf(line + o, sizeof line - (size_t)o, " %dK %.1f", k_sizes[k], (double)time_chase(g, k_sizes[k] * 32)); }
    host_log("%s", line);
    memset(g, 0, 8u << 20);
}

/* The eboot-text chains: n blocks of 32 bytes, block i branching to block
 * (i + s) mod n. r2 counts the blocks still to run; r0 is scratch. */
__asm__(
    ".macro R3VCHAIN n, s\n"
    "  .set r3v_ci, 0\n"
    "  .rept \\n\n"
    "    add r0, r0, #1\n"
    "    add r0, r0, #1\n"
    "    add r0, r0, #1\n"
    "    add r0, r0, #1\n"
    "    add r0, r0, #1\n"
    "    subs r2, r2, #1\n"
    "    bxeq lr\n"
    "    .if r3v_ci + \\s < \\n\n"
    "      b . + (\\s * 32) - 28\n"
    "    .else\n"
    "      b . + ((\\s - \\n) * 32) - 28\n"
    "    .endif\n"
    "    .set r3v_ci, r3v_ci + 1\n"
    "  .endr\n"
    ".endm\n"
    ".pushsection .text.r3v_chains, \"ax\", %progbits\n"
    ".arm\n"
    ".balign 32\n"
    ".global r3v_chain16k\n.type r3v_chain16k, %function\nr3v_chain16k:\n  R3VCHAIN 512, 37\n.size r3v_chain16k, . - r3v_chain16k\n"
    ".balign 32\n"
    ".global r3v_chain128k\n.type r3v_chain128k, %function\nr3v_chain128k:\n  R3VCHAIN 4096, 37\n.size r3v_chain128k, . - r3v_chain128k\n"
    ".balign 32\n"
    ".global r3v_chain512k\n.type r3v_chain512k, %function\nr3v_chain512k:\n  R3VCHAIN 16384, 37\n.size r3v_chain512k, . - r3v_chain512k\n"
#ifdef __thumb__
    ".thumb\n"
#endif
    ".popsection\n"
);
