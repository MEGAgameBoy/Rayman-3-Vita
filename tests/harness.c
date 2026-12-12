/*
 * Test harness: runs a recompiled PowerPC Linux ELF on the host.
 * Built with GK_FLAT_MEMORY. Implements just enough of the Linux syscall ABI
 * (write, exit, exit_group) for the test programs in tests/ppc.
 */
#define _GNU_SOURCE
#include "gekko.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>

uint8_t *gk_mem;
volatile uint32_t gk_irq_flag;

static void die(const char *msg, uint32_t a) {
    fprintf(stderr, "harness: %s 0x%08X\n", msg, a);
    exit(99);
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(98); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc(n);
    if (fread(raw, 1, n, f) != (size_t)n) { perror("read"); exit(98); }
    fclose(f);
    uint32_t shoff = be32(raw + 32);
    uint16_t shentsize = be16(raw + 46), shnum = be16(raw + 48);
    for (int i = 0; i < shnum; i++) {
        const uint8_t *sh = raw + shoff + i * shentsize;
        uint32_t type = be32(sh + 4), flags = be32(sh + 8), addr = be32(sh + 12);
        uint32_t off = be32(sh + 16), size = be32(sh + 20);
        if (!(flags & 2) || !size) continue;
        if (type == 8) memset(gk_mem + addr, 0, size);
        else memcpy(gk_mem + addr, raw + off, size);
    }
    free(raw);
}

void gk_sc(CPU* restrict c) {
    switch (c->r[0]) {
    case 1: case 234: fflush(stdout); exit((int)c->r[3]);
    case 4: {
        ssize_t w = write((int)c->r[3], gk_mem + c->r[4], c->r[5]);
        c->r[3] = (uint32_t)w; c->cr[0] &= ~1; break;
    }
    default: die("unsupported syscall", c->r[0]);
    }
}

void gk_unresolved(CPU* restrict c, uint32_t addr, const char *what) {
    (void)c; fprintf(stderr, "harness: unresolved %s\n", what); die("target", addr);
}
void gk_rfi(CPU* restrict c) { (void)c; die("rfi", 0); }
void gk_trap(CPU* restrict c, uint32_t addr) { (void)c; die("trap at", addr); }
void gk_illegal(CPU* restrict c, uint32_t addr, uint32_t w) { (void)c; (void)w; die("illegal insn at", addr); }
void gk_irq(CPU* restrict c) { (void)c; gk_irq_flag = 0; }
void gk_mtspr(CPU* restrict c, uint32_t spr, uint32_t v) { c->spr[spr & 1023] = v; }
void gk_set_msr(CPU* restrict c, uint32_t v) { c->msr = v; }
uint32_t gk_get_dec(CPU* restrict c) { (void)c; return 0; }
void gk_set_dec(CPU* restrict c, uint32_t v) { (void)c; (void)v; }
uint64_t gk_get_tb(CPU* restrict c) {
    (void)c; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 40500000ull + (uint64_t)ts.tv_nsec * 405 / 10000;
}
void gk_set_tb(CPU* restrict c, int u, uint32_t v) { (void)c; (void)u; (void)v; }
uint8_t  gk_mmio_read8(uint32_t a) { die("mmio", a); return 0; }
uint16_t gk_mmio_read16(uint32_t a) { die("mmio", a); return 0; }
uint32_t gk_mmio_read32(uint32_t a) { die("mmio", a); return 0; }
uint64_t gk_mmio_read64(uint32_t a) { die("mmio", a); return 0; }
void gk_mmio_write8(uint32_t a, uint8_t v) { (void)v; die("mmio", a); }
void gk_mmio_write16(uint32_t a, uint16_t v) { (void)v; die("mmio", a); }
void gk_mmio_write32(uint32_t a, uint32_t v) { (void)v; die("mmio", a); }
void gk_mmio_write64(uint32_t a, uint64_t v) { (void)v; die("mmio", a); }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s program.elf\n", argv[0]); return 2; }
    gk_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (gk_mem == MAP_FAILED) { perror("mmap 4G"); return 97; }
    load_elf(argv[1]);
    static CPU cpu;
    cpu.r[1] = 0x7FFF0000u;      /* stack */
    gk_func entry = gk_lookup(gk_image_entry);
    if (!entry) die("no function at entry", gk_image_entry);
    entry(&cpu);
    fprintf(stderr, "harness: entry returned\n");
    return 0;
}
