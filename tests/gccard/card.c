/*
 * gccard: memory card protocol test, written against the EXI registers the
 * way the SDK's CARD library drives them (slot A = EXI channel 0, device 0).
 * Result: one frame, green on success; on failure red, with the failing step
 * number in the blue channel.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
#define R8(a)  (*(volatile u8 *)(a))
#define R32(a) (*(volatile u32 *)(a))
#define EXI0 0xCC006800u

static u8 g_page[128] __attribute__((aligned(32)));
static u8 g_back[512] __attribute__((aligned(32)));
static volatile u32 g_card_irqs;

void ext_handler(u32 exc, u32 ctx) {
    (void)exc; (void)ctx;
    u32 csr = R32(EXI0);
    if (csr & 0x2) { g_card_irqs++; R32(EXI0) = (csr & ~0x80Au) | 0x2; }   /* ack EXIINT */
}

static void sel(void) { R32(EXI0) = (R32(EXI0) & 0x405u) | (1u << 7) | (3u << 4); }
static void desel(void) { R32(EXI0) = R32(EXI0) & 0x405u; }
static void wait_tc(void) { while (R32(EXI0 + 0xC) & 1) {} }

static void imm_write(u32 data, int len) {
    R32(EXI0 + 0x10) = data;
    R32(EXI0 + 0xC) = ((u32)(len - 1) << 4) | (1u << 2) | 1u;
    wait_tc();
}
static u32 imm_read(int len) {
    R32(EXI0 + 0xC) = ((u32)(len - 1) << 4) | (0u << 2) | 1u;
    wait_tc();
    return R32(EXI0 + 0x10);
}
static void dma(void *buf, u32 len, int write) {
    R32(EXI0 + 0x4) = (u32)buf & 0x01FFFFE0u;
    R32(EXI0 + 0x8) = len;
    R32(EXI0 + 0xC) = ((u32)write << 2) | 2u | 1u;
    wait_tc();
}
static void addr_cmd(u8 op, u32 a) {             /* 5-byte read/program command */
    imm_write(((u32)op << 24) | (((a >> 17) & 0x7F) << 16) | (((a >> 9) & 0xFF) << 8) | ((a >> 7) & 3), 4);
    imm_write((a & 0x7F) << 24, 1);
}

static int wait_irqs(u32 n) {                      /* completion is asynchronous */
    for (u32 i = 0; i < 10000000u; i++) if (g_card_irqs >= n) return 1;
    return 0;
}

static void bp(u32 v) { R8(0xCC008000) = 0x61; R32(0xCC008000) = v; }

static u32 run(void) {
    if (!(R32(EXI0) & 0x1000)) return 1;                       /* card inserted bit */
    sel(); imm_write(0x00000000, 2); u32 id = imm_read(4); desel();
    if (id != 0x00000004) return 2;                            /* 4 Mbit card */
    sel(); imm_write(0x83000000, 2); u32 st = imm_read(1) >> 24; desel();
    if (st != 0x41) return 3;                                  /* unlocked | ready */
    sel(); imm_write(0x81010000, 2); desel();                  /* enable card interrupt */
    u32 a = 0x2000;
    sel(); imm_write(0xF1000000u | (((a >> 17) & 0x7F) << 16) | (((a >> 9) & 0xFF) << 8), 3); desel();
    if (!wait_irqs(1) || g_card_irqs != 1) return 4;                            /* erase completion interrupt */
    for (int i = 0; i < 128; i++) g_page[i] = (u8)(i * 7 + 3);
    sel(); addr_cmd(0xF2, a); dma(g_page, 128, 1); desel();
    if (!wait_irqs(2) || g_card_irqs != 2) return 5;                            /* program completion interrupt */
    sel(); addr_cmd(0x52, a); imm_write(0, 4); dma(g_back, 512, 0); desel();
    for (int i = 0; i < 128; i++) if (g_back[i] != (u8)(i * 7 + 3)) return 6;
    for (int i = 128; i < 512; i++) if (g_back[i] != 0xFF) return 7;
    /* a second page in the same sector, then read the sector start again */
    sel(); addr_cmd(0xF2, a + 0x80); dma(g_page, 128, 1); desel();
    sel(); addr_cmd(0x52, a); imm_write(0, 4); dma(g_back, 512, 0); desel();
    for (int i = 0; i < 128; i++) if (g_back[128 + i] != (u8)(i * 7 + 3)) return 8;
    return 0;
}

void main_c(void) {
    R32(0x80003000 + 4 * 4) = (u32)ext_handler;
    R32(0xCC003004) = 1u << 4;                                 /* PI: unmask EXI */
    R32(EXI0) = 0x1;                                           /* EXIINT mask on */
    u32 msr; __asm__ volatile("mfmsr %0" : "=r"(msr)); msr |= 0x8000; __asm__ volatile("mtmsr %0" : : "r"(msr));
    u32 code = run();
    u32 r = code ? 0xE0 : 0x20, g = code ? 0x20 : 0xC0;
    bp((0x49u << 24) | 0);
    bp((0x4Au << 24) | 639 | (479u << 10));
    bp((0x4Fu << 24) | (0xFFu << 8) | r);
    bp((0x50u << 24) | (g << 8) | code);
    bp((0x52u << 24) | (1u << 11));
    bp((0x52u << 24) | (1u << 14));
    for (;;) {}
}

__asm__(".section .text.start\n.globl _start\n_start:\n  lis 1, 0x8170\n  stwu 1, -64(1)\n  bl main_c\n  b .\n.text\n");
