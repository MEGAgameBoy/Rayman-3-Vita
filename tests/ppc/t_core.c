/* Freestanding PowerPC test program. Built with powerpc-linux-gnu-gcc,
 * run under qemu-ppc (reference) and as recompiled C (subject); stdout of the
 * two must match byte for byte. */
typedef unsigned int u32;
typedef int s32;
typedef unsigned long long u64;
typedef long long s64;

static long sys3(long n, long a, long b, long c) {
    register long r0 __asm__("r0") = n;
    register long r3 __asm__("r3") = a;
    register long r4 __asm__("r4") = b;
    register long r5 __asm__("r5") = c;
    __asm__ volatile("sc" : "+r"(r0), "+r"(r3), "+r"(r4), "+r"(r5) : : "memory", "cr0", "r6", "r7", "r8", "r9", "r10", "r11", "r12");
    return r3;
}

static char obuf[8192];
static int opos;
static void flush(void) { sys3(4, 1, (long)obuf, opos); opos = 0; }
static void putc_(char ch) { if (opos == sizeof obuf) flush(); obuf[opos++] = ch; }
static void puts_(const char *s) { while (*s) putc_(*s++); }
static void hex32(u32 v) { for (int i = 28; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]); }
static void hex64(u64 v) { hex32((u32)(v >> 32)); hex32((u32)v); }
static void dec(s64 v) {
    char t[24]; int n = 0; u64 u = v < 0 ? -(u64)v : (u64)v;
    if (v < 0) putc_('-');
    do { t[n++] = '0' + (char)(u % 10); u /= 10; } while (u);
    while (n) putc_(t[--n]);
}
static void line(const char *k, u32 v) { puts_(k); putc_('='); hex32(v); putc_('\n'); }

static volatile u32 vsrc[16] = { 1, 0x80000000u, 0x7FFFFFFFu, 0xFFFFFFFFu, 12345678, 0xDEADBEEFu,
                                 3, 0x55555555u, 0xAAAAAAAAu, 100, 0xFFFF0000u, 7, 0x0000FFFFu, 31, 32, 0x12345678u };

__attribute__((noinline)) static u32 rotl(u32 x, u32 n) { return (x << (n & 31)) | (x >> ((32 - n) & 31)); }

static void t_int(void) {
    u32 acc = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++) {
            u32 a = vsrc[i], b = vsrc[j];
            acc = acc * 31 + (a + b);
            acc ^= a - b;
            acc += a * b;
            acc ^= (u32)((s32)a >> (b & 31));
            acc += a >> (b & 31);
            acc ^= a << (b & 31);
            acc += b ? a / b : 0;
            acc ^= (b && !(a == 0x80000000u && b == 0xFFFFFFFFu)) ? (u32)((s32)a / (s32)b) : 0;
            acc += b ? a % b : 0;
            acc ^= (u32)(((u64)a * b) >> 32);
            acc += (u32)(((s64)(s32)a * (s32)b) >> 32);
            acc ^= rotl(a, b);
            acc += (a & 0x00FF00FFu) | ((b << 8) & 0xFF00FF00u);
            acc ^= (u32)__builtin_clz(a | 1) + (u32)(signed char)b + (u32)(short)a;
            acc += (s32)a < (s32)b ? 1 : 0;
            acc += a < b ? 2 : 0;
        }
    line("int.acc", acc);
}

static void t_int64(void) {
    u64 x = 0x0123456789ABCDEFull, y = 0xFEDCBA9876543210ull, acc = 0;
    for (int i = 0; i < 64; i++) {
        acc += x * y;
        acc ^= x / (y | 1);
        acc += (s64)x / (s64)((y >> 3) | 1);
        acc ^= x % ((y >> 7) | 1);
        acc += x << (i & 63);
        acc ^= (s64)y >> (i & 63);
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        y ^= x >> 17;
    }
    puts_("int64.acc="); hex64(acc); putc_('\n');
}

__attribute__((noinline)) static int sw(int k) {
    switch (k) {
    case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 47;
    case 4: return 51; case 5: return 68; case 6: return 71; case 7: return 89;
    case 8: return 93; case 9: return 104; case 10: return 1000; default: return -1;
    }
}

__attribute__((noinline)) static u32 sw2(u32 k, u32 v) {
    switch (k & 15) {
    case 0: v += 3; break; case 1: v ^= 0x55; break; case 2: v *= 7; break;
    case 3: v = rotl(v, 5); break; case 4: v -= 99; break; case 5: v >>= 2; break;
    case 6: v <<= 3; break; case 7: v = ~v; break; case 8: v |= 0x100; break;
    case 9: v &= 0xFFF0; break; case 10: v += v; break; case 11: v ^= v >> 3; break;
    case 12: v = v * v; break; case 13: v = (u32)-(s32)v; break; default: v += k; break;
    }
    return v;
}

static void t_switch(void) {
    s32 s = 0;
    for (int k = -2; k < 14; k++) s = s * 3 + sw(k);
    line("switch.a", (u32)s);
    u32 v = 1;
    for (u32 k = 0; k < 200; k++) v = sw2(k * 7 + (v & 3), v);
    line("switch.b", v);
}

typedef u32 (*op_fn)(u32, u32);
__attribute__((noinline)) static u32 op_add(u32 a, u32 b) { return a + b; }
__attribute__((noinline)) static u32 op_sub(u32 a, u32 b) { return a - b; }
__attribute__((noinline)) static u32 op_mul(u32 a, u32 b) { return a * b; }
__attribute__((noinline)) static u32 op_xor(u32 a, u32 b) { return a ^ b; }
static op_fn ops[4] = { op_add, op_sub, op_mul, op_xor };

static void t_fnptr(void) {
    u32 v = 0x1234;
    for (u32 i = 0; i < 100; i++) v = ops[(v ^ i) & 3](v, i * 2654435761u);
    line("fnptr", v);
}

__attribute__((noinline)) static u32 fib(u32 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
__attribute__((noinline)) static u32 ack(u32 m, u32 n) {
    if (m == 0) return n + 1;
    if (n == 0) return ack(m - 1, 1);
    return ack(m - 1, ack(m, n - 1));
}

static void t_recursion(void) {
    line("fib20", fib(20));
    line("ack23", ack(2, 3));
}

static u32 crc_table[256];
static void t_crc(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
    u32 crc = 0xFFFFFFFFu;
    const char *msg = "The quick brown fox jumps over the lazy dog";
    for (const char *p = msg; *p; p++) crc = crc_table[(crc ^ (unsigned char)*p) & 0xFF] ^ (crc >> 8);
    line("crc32", crc ^ 0xFFFFFFFFu);
}

static int cmp_u32(const void *a, const void *b) {
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}
static void qsort_(u32 *v, int n, int (*cmp)(const void *, const void *)) {
    if (n < 2) return;
    u32 p = v[n / 2]; int i = 0, j = n - 1;
    while (i <= j) {
        while (cmp(&v[i], &p) < 0) i++;
        while (cmp(&v[j], &p) > 0) j--;
        if (i <= j) { u32 t = v[i]; v[i] = v[j]; v[j] = t; i++; j--; }
    }
    qsort_(v, j + 1, cmp); qsort_(v + i, n - i, cmp);
}
static u32 arr[300];
static void t_sort(void) {
    u32 s = 12345;
    for (int i = 0; i < 300; i++) { s = s * 1103515245u + 12345u; arr[i] = s >> 8; }
    qsort_(arr, 300, cmp_u32);
    u32 h = 0; int ok = 1;
    for (int i = 0; i < 300; i++) { h = h * 33 + arr[i]; if (i && arr[i - 1] > arr[i]) ok = 0; }
    line("sort.ok", (u32)ok); line("sort.h", h);
}

struct bits { u32 a : 3, b : 7, c : 13, d : 9; };
static void t_bitfield(void) {
    volatile struct bits x = { 0 };
    u32 h = 0;
    for (u32 i = 0; i < 100; i++) {
        x.a = i; x.b = i * 3; x.c = i * 77; x.d = i ^ 0x1FF;
        h = h * 7 + x.a + x.b * 3 + x.c * 5 + x.d * 11;
        h ^= *(volatile u32 *)&x;
    }
    line("bitfield", h);
}

static volatile double vd[8] = { 1.5, -2.25, 3.0e10, 1.0 / 3.0, -0.0, 7.0, 1e-300, 123456.789 };
static volatile float vf[8] = { 1.5f, -2.25f, 3.0e10f, 0.333333f, -0.0f, 7.0f, 1e-30f, 123456.789f };

static void t_float(void) {
    double acc = 0.0; float facc = 0.0f;
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) {
            double a = vd[i], b = vd[j];
            acc += a * b - a / (b == 0.0 ? 1.0 : b);
            acc = acc * 0.999 + (a > b ? a : b);
            float fa = vf[i], fb = vf[j];
            facc += fa * fb;
            facc -= fa / (fb == 0.0f ? 1.0f : fb);
            facc = facc * 0.5f + fa;
        }
    union { double d; u64 u; } ud = { acc };
    union { float f; u32 u; } uf = { facc };
    puts_("float.d="); hex64(ud.u); putc_('\n');
    line("float.f", uf.u);
    s32 ints = 0;
    for (int i = 0; i < 8; i++) ints = ints * 3 + (s32)(vd[i] > 2e9 || vd[i] < -2e9 ? 0 : vd[i] * 100.0);
    line("float.toint", (u32)ints);
    double conv = 0;
    for (s32 k = -50; k < 50; k += 7) conv += (double)k * 0.125 + (double)(u32)(k * 1000003);
    ud.d = conv; puts_("float.conv="); hex64(ud.u); putc_('\n');
    float fm = 1.0f;
    for (int k = 0; k < 40; k++) fm = fm * 1.0625f + vf[k & 7] * 0.25f;
    uf.f = fm; line("float.madd", uf.u);
    double sq = 0;
    for (int k = 1; k < 50; k++) { double x = k, g = x; for (int it = 0; it < 30; it++) g = 0.5 * (g + x / g); sq += g; }
    ud.d = sq; puts_("float.sqrt="); hex64(ud.u); putc_('\n');
    puts_("float.dec="); dec((s64)(acc * 1000.0)); putc_('\n');
}

static void t_mem(void) {
    static unsigned char buf[256];
    for (int i = 0; i < 256; i++) buf[i] = (unsigned char)(i * 37);
    u32 h = 0;
    for (int i = 0; i < 250; i++) {
        h = h * 131 + *(volatile unsigned short *)(buf + (i & ~1));
        h ^= buf[i];
        h += (u32)*(volatile signed char *)(buf + i);
        h += (u32)*(volatile short *)(buf + (i & ~1));
    }
    for (int i = 0; i < 60; i++) ((volatile u32 *)buf)[i] = h + (u32)i;
    for (int i = 0; i < 60; i++) h ^= ((volatile u32 *)buf)[i] >> (i & 7);
    line("mem", h);
}

void _start_c(void) {
    t_int(); t_int64(); t_switch(); t_fnptr(); t_recursion(); t_crc();
    t_sort(); t_bitfield(); t_float(); t_mem();
    puts_("done\n");
    flush();
    sys3(1, 0, 0, 0);
}

/* r1 comes from the loader (qemu or the harness). */
__asm__(".globl _start\n_start:\n  stwu 1, -64(1)\n  bl _start_c\n  b .\n");
