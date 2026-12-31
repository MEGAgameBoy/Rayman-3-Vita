/*
 * PS Vita host.
 *   display : two 960x544 framebuffers in CDRAM; the 640x480 EFB is scaled
 *             to 725x544 (4:3, nearest) and centred
 *   input   : Cross=A Square=B Circle=X Triangle=Y L/R=L/R triggers,
 *             Select=Z, Start=Start, left stick=stick, right stick=C-stick
 *   audio   : 48 kHz BGM port, 32 kHz guest audio resampled
 *   files   : ux0:data/r3vita/*.iso (the user's own Rayman 3 disc image, PAL GRHP41)
 */
#include "../host.h"
#include "../audio_out.h"
#include <psp2/ctrl.h>
#include <psp2/shellutil.h>
#include <psp2/kernel/clib.h>
#include <psp2/display.h>
#include <psp2/audioout.h>
#include <psp2/power.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>

int gc_boot(const char *disc_path);
void gc_run(void);

/* generous heap: 24 MB MEM1 + 16 MB ARAM + EFB/Z + texture cache */
int _newlib_heap_size_user = 128 * 1024 * 1024;   /* desktop peak is under 90 MB; the rest is left to vitaGL */
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;

#define DATA_DIR "ux0:data/r3vita"
#define FB_W 960
#define FB_H 544
#define FB_SIZE (2 * 1024 * 1024)

static uint32_t *s_fb[2];
static int s_fb_cur;
static SceUID s_log_fd = -1;

/* ------------------------------------------------------------- display */

static void fb_init(void) {
    for (int i = 0; i < 2; i++) {
        SceUID b = sceKernelAllocMemBlock("r3v_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, FB_SIZE, NULL);
        sceKernelGetMemBlockBase(b, (void **)&s_fb[i]);
        memset(s_fb[i], 0, FB_W * FB_H * 4);
    }
}

static void fb_flip(void) {
    SceDisplayFrameBuf f = { sizeof f, s_fb[s_fb_cur], FB_W, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, FB_W, FB_H };
    sceDisplaySetFrameBuf(&f, SCE_DISPLAY_SETBUF_NEXTFRAME);
    s_fb_cur ^= 1;
}

static int s_frames;                                     /* presented so far (R3V_PAD_SCRIPT) */
void host_present(const uint32_t *px, int w, int h, int stride) {
    s_frames++;
    static int xmap[FB_W];
    static int last_w;
    int out_h = FB_H, out_w = FB_H * 4 / 3;            /* 725 */
    int x0 = (FB_W - out_w) / 2;
    if (last_w != w) {
        for (int x = 0; x < out_w; x++) xmap[x] = x * w / out_w;
        last_w = w;
    }
    uint32_t *dst = s_fb[s_fb_cur];
    for (int y = 0; y < out_h; y++) {
        const uint32_t *src = px + (y * h / out_h) * stride;
        uint32_t *d = dst + y * FB_W + x0;
        for (int x = 0; x < out_w; x++) d[x] = src[xmap[x]] | 0xFF000000u;
    }
    fb_flip();
}

/* ------------------------------------------------------ GPU renderer */
#ifdef R3V_HAVE_GL
#include <vitaGL.h>
#include <psp2/io/stat.h>

/* vitaGL compiles the generated shaders on the console with Sony's runtime
 * shader compiler, which each user extracts from their own firmware
 * (ur0:data/libshacccg.suprx, the usual requirement of vitaGL ports). */
int host_gl_init(void) {
    SceIoStat st;
    if (sceIoGetstat("ur0:data/libshacccg.suprx", &st) < 0 &&
        sceIoGetstat("ur0:data/external/libshacccg.suprx", &st) < 0) {
        host_log("no ur0:data/libshacccg.suprx: using the slow software renderer");
        return 0;
    }
    /* Full float precision. "fastprecision" lets the compiler work in half floats
     * (about 3 significant digits, max 65504): the GPU transform then lost the
     * geometry entirely and fog, which works on 24-bit depth values, came out
     * solid. R3V_SHADER_FAST=1 brings the fast settings back for comparison. The
     * cache is keyed by shader source only, so each setting gets its own folder. */
    int fast = getenv("R3V_SHADER_FAST") && atoi(getenv("R3V_SHADER_FAST"));
    if (fast) vglSetupRuntimeShaderCompiler(SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
    else vglSetupRuntimeShaderCompiler(SHARK_OPT_DEFAULT, SHARK_ENABLE, SHARK_DISABLE, SHARK_DISABLE);
    const char *cache = fast ? DATA_DIR "/shader_cache_fast" : DATA_DIR "/shader_cache_full";
    sceIoMkdir(cache, 0777);                             /* compiled shaders, reused across runs */
    vglSetShaderCachePath(cache);
    host_log("shaders: %s precision, cache %s", fast ? "fast (reduced)" : "full", cache);
    /* Scenes per frame for the framebuffers' render targets (R3V_RT_SCENES, 1 to
     * 8, default 8; vitaGL's default is 1). Every copy of the EFB ends the EFB's
     * scene and starts two more (the copy, then the EFB again); with one scene
     * per frame each new scene on a render target waited for the GPU to finish
     * the one before, so the GX thread and the GPU took turns instead of
     * working side by side (the 60 small copies per frame of round 23's log). */
    {
        const char *e = getenv("R3V_RT_SCENES");
        int n = e ? atoi(e) : 8;
        if (n < 1) n = 1;
        if (n > 8) n = 8;
        vglSetupRenderTargetScenesNum(1, (uint8_t)n);
        host_log("render targets: %d scenes per frame for framebuffers", n);
    }
    /* vglInitExtended's result only says whether it had to lower the resolution
     * (GL_TRUE = fallback), not whether it worked */
    if (vglInitExtended(0, FB_W, FB_H, 8 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE))
        host_log("vitaGL: display resolution lowered by the system");
    host_log("vitaGL ready: %s", (const char *)glGetString(GL_RENDERER));
    vglWaitVblankStart(GL_FALSE);
    return 1;
}
void host_gl_size(int *w, int *h) { *w = FB_W; *h = FB_H; }
void host_gl_acquire(void) {}
void host_gl_release(void) {}
void host_gl_swap(void) { vglSwapBuffers(GL_FALSE); s_frames++; }
#else
int host_gl_init(void) { return 0; }
void host_gl_size(int *w, int *h) { *w = FB_W; *h = FB_H; }
void host_gl_acquire(void) {}
void host_gl_release(void) {}
void host_gl_swap(void) {}
#endif

/* ------------------------------------------------- minimal text screen */

/* 5x7 glyphs for ' '..'Z' and a few symbols; bit 4 of each row = leftmost. */
static const uint8_t k_font[][7] = {
    {0,0,0,0,0,0,0}, {4,4,4,4,4,0,4}, {10,10,0,0,0,0,0}, {10,31,10,10,31,10,0},
    {4,15,20,14,5,30,4}, {25,26,2,4,8,11,19}, {12,18,20,8,21,18,13}, {4,4,0,0,0,0,0},
    {2,4,8,8,8,4,2}, {8,4,2,2,2,4,8}, {0,4,21,14,21,4,0}, {0,4,4,31,4,4,0},
    {0,0,0,0,12,4,8}, {0,0,0,31,0,0,0}, {0,0,0,0,0,12,12}, {1,2,2,4,8,8,16},
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {31,2,4,2,1,17,14},
    {2,6,10,18,31,2,2}, {31,16,30,1,1,17,14}, {6,8,16,30,17,17,14}, {31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14}, {14,17,17,15,1,2,12}, {0,12,12,0,12,12,0}, {0,12,12,0,12,4,8},
    {2,4,8,16,8,4,2}, {0,0,31,0,31,0,0}, {8,4,2,1,2,4,8}, {14,17,1,2,4,0,4},
    {14,17,1,13,21,21,14}, {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
    {28,18,17,17,17,18,28}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16}, {14,17,16,23,17,17,15},
    {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14}, {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17},
    {16,16,16,16,16,16,31}, {17,27,21,21,17,17,17}, {17,17,25,21,19,17,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30},
    {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10},
    {17,17,10,4,10,17,17}, {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
};

static void draw_text(uint32_t *fb, int x, int y, const char *s, uint32_t col) {
    for (; *s; s++, x += 12) {
        int ch = *s;
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        if (ch == '_') ch = '-';
        if (ch < ' ' || ch > 'Z') ch = '?';
        const uint8_t *g = k_font[ch - ' '];
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] & (16 >> c))
                    for (int dy = 0; dy < 2; dy++)
                        for (int dx = 0; dx < 2; dx++)
                            fb[(y + 2 * r + dy) * FB_W + x + 2 * c + dx] = col;
    }
}

static char s_msg[12][80];
static int s_nmsg;

static void show_messages(uint32_t bg) {
    for (int k = 0; k < 2; k++) {
        uint32_t *fb = s_fb[s_fb_cur];
        for (int i = 0; i < FB_W * FB_H; i++) fb[i] = bg;
        draw_text(fb, 40, 40, "R3VITA - RAYMAN 3 RECOMPILED RUNTIME", 0xFFFFFFFFu);
        for (int i = 0; i < s_nmsg; i++) draw_text(fb, 40, 100 + 30 * i, s_msg[i], 0xFFE0E0E0u);
        fb_flip();
    }
}

/* ----------------------------------------------------------- logging */

/* The log file is written only with R3V_LOG=1 (config.txt). Until the config
 * is read, and always, the last lines are kept in memory: they go to the file
 * once it is open, and to log.txt anyway when there is a fatal error. */
#define RING_N 96
static char s_ring[RING_N][200];
static int s_ring_n, s_log_state = -1;      /* -1: not decided yet, 0: off, 1: on */
int host_log_on(void) { return s_log_state != 0; }

/* The file is written by a thread of its own: a write to the memory card takes 10 ms
 * and more, and the performance lines every five seconds froze the game for 150 to 200 ms
 * when the game's thread wrote them itself. */
#define LOGQ (64u * 1024)
static char s_logq[LOGQ];
static uint32_t s_logq_head, s_logq_tail;    /* bytes put in, bytes written */
static SceUID s_logq_lock = -1, s_logq_sema = -1, s_logq_file = -1;
static void logq_flush(void) {               /* any thread */
    if (s_logq_file < 0) return;
    sceKernelLockMutex(s_logq_file, 1, NULL);
    for (;;) {
        uint32_t h = __atomic_load_n(&s_logq_head, __ATOMIC_ACQUIRE), t = s_logq_tail;
        if (h == t || s_log_fd < 0) break;
        uint32_t o = t % LOGQ, n = h - t;
        if (n > LOGQ - o) n = LOGQ - o;
        sceIoWrite(s_log_fd, s_logq + o, n);
        __atomic_store_n(&s_logq_tail, t + n, __ATOMIC_RELEASE);
    }
    sceKernelUnlockMutex(s_logq_file, 1);
}
static int logq_entry(SceSize args, void *argp) {
    (void)args; (void)argp;
    for (;;) { sceKernelWaitSema(s_logq_sema, 1, NULL); logq_flush(); }
}
static void logq_start(void) {
    s_logq_lock = sceKernelCreateMutex("r3v_log", 0, 0, NULL);
    s_logq_file = sceKernelCreateMutex("r3v_logfile", 0, 0, NULL);
    s_logq_sema = sceKernelCreateSema("r3v_log", 0, 0, 1 << 20, NULL);
    SceUID t = sceKernelCreateThread("r3v_log", logq_entry, 0x10000100 + 30, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    if (s_logq_lock < 0 || s_logq_file < 0 || s_logq_sema < 0 || t < 0 || sceKernelStartThread(t, 0, NULL) < 0) s_logq_lock = -1;
}
static void logq_put(const char *d, uint32_t n) {
    if (s_logq_lock < 0) { sceIoWrite(s_log_fd, d, n); return; }
    sceKernelLockMutex(s_logq_lock, 1, NULL);
    if (s_logq_head + n - __atomic_load_n(&s_logq_tail, __ATOMIC_ACQUIRE) > LOGQ) logq_flush();     /* full */
    for (uint32_t k = 0; k < n; k++) s_logq[(s_logq_head + k) % LOGQ] = d[k];
    __atomic_store_n(&s_logq_head, s_logq_head + n, __ATOMIC_RELEASE);
    sceKernelUnlockMutex(s_logq_lock, 1);
    sceKernelSignalSema(s_logq_sema, 1);
}

static void log_open(int on) {
    s_log_state = on;
    if (!on || s_log_fd >= 0) return;
    s_log_fd = sceIoOpen(DATA_DIR "/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    int first = s_ring_n > RING_N ? s_ring_n - RING_N : 0;
    for (int i = first; s_log_fd >= 0 && i < s_ring_n; i++) {
        const char *l = s_ring[i % RING_N];
        sceIoWrite(s_log_fd, l, (SceSize)strlen(l));
    }
    if (s_log_fd >= 0) logq_start();
}
static void log_write(const char *pre, const char *fmt, va_list ap) {
    char buf[512];
    int n = snprintf(buf, sizeof buf, "%s", pre);
    n += vsnprintf(buf + n, sizeof buf - (size_t)n, fmt, ap);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    if (s_log_fd >= 0) logq_put(buf, (uint32_t)n);
    {   char *r = s_ring[s_ring_n++ % RING_N];
        size_t m = (size_t)n < sizeof s_ring[0] - 1 ? (size_t)n : sizeof s_ring[0] - 2;
        memcpy(r, buf, m); if (r[m - 1] != '\n') r[m++] = '\n'; r[m] = 0; }
    buf[n] = 0;
    sceClibPrintf("[r3vita] %s", buf);                  /* debug console (and emulators) */
    if (s_nmsg < 12) {
        size_t m = (size_t)(n - 1) < sizeof s_msg[0] - 1 ? (size_t)(n - 1) : sizeof s_msg[0] - 1;
        memcpy(s_msg[s_nmsg], buf, m); s_msg[s_nmsg][m] = 0; s_nmsg++;
    }
}

void host_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); log_write("", fmt, ap); va_end(ap); }

void host_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); log_write("FATAL: ", fmt, ap); va_end(ap);
    if (s_log_fd < 0) log_open(1);                      /* a fatal error is always written down */
    host_log("press START to exit");
    logq_flush();
    show_messages(0xFF301010u);
    SceCtrlData pad;
    do { sceCtrlPeekBufferPositive(0, &pad, 1); sceKernelDelayThread(16000); } while (!(pad.buttons & SCE_CTRL_START));
    sceKernelExitProcess(1);
    for (;;) {}
}

/* ------------------------------------------------------ time, threads */

uint64_t host_time_us(void) { return sceKernelGetProcessTimeWide(); }
void host_idle_wait(void) { sceKernelDelayThread(100); }
void host_sleep_us(uint32_t us) { sceKernelDelayThread(us); }
int host_should_quit(void) { return 0; }

struct host_thread { SceUID id; void (*fn)(void *); void *arg; };

/* Threads in the log (host_sched_report): how much each really ran, how often
 * it was preempted and moved between cores (the kernel's own counts) */
#define NREG 12
static struct { SceUID id; char name[20]; uint64_t clocks; uint32_t pre, ipre, moves; } s_reg[NREG];
static int s_nreg;
static uint64_t s_reg_t0;
static void reg_thread(SceUID id, const char *name) {
    if (s_nreg >= NREG || id < 0) return;
    s_reg[s_nreg].id = id;
    snprintf(s_reg[s_nreg].name, sizeof s_reg[s_nreg].name, "%s", name);
    SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
    if (sceKernelGetThreadInfo(id, &info) >= 0) {
        s_reg[s_nreg].clocks = info.runClocks; s_reg[s_nreg].pre = info.threadPreemptCount;
        s_reg[s_nreg].ipre = info.intrPreemptCount; s_reg[s_nreg].moves = (uint32_t)info.changeCpuCount;
    }
    s_nreg++;
}
void host_game_thread_setup(void) {
    SceUID me = sceKernelGetThreadId();
    int m = sceKernelGetThreadCpuAffinityMask(me);
    const char *e = getenv("R3V_PIN_GAME");
    if (!e || atoi(e) != 0) {
        /* all the game's threads on core 0: the main one too, away from the
         * GX thread (core 1) and the sound and vertex threads (core 2) */
        int r = sceKernelChangeThreadCpuAffinityMask(me, SCE_KERNEL_CPU_MASK_USER_0);
        host_log("game thread: on core 0 (allowed cores before: %x%s)", (unsigned)m, r < 0 ? ", change refused" : "");
    } else host_log("game thread: allowed cores %x (not pinned)", (unsigned)m);
    reg_thread(me, "game");
    s_reg_t0 = sceKernelGetProcessTimeWide();
}
void host_sched_report(void) {
    uint64_t now = sceKernelGetProcessTimeWide();
    double dt = (double)(now - s_reg_t0);
    if (!s_nreg || dt < 100000) return;
    char line[600];
    int o = snprintf(line, sizeof line, "perf:   threads:");
    for (int k = 0; k < s_nreg && o < 520; k++) {
        SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
        if (sceKernelGetThreadInfo(s_reg[k].id, &info) < 0) continue;
        uint64_t c = info.runClocks;
        uint32_t pre = info.threadPreemptCount, ipre = info.intrPreemptCount, mv = (uint32_t)info.changeCpuCount;
        if (c != s_reg[k].clocks)
            o += snprintf(line + o, sizeof line - (size_t)o, "%s %s ran %.0f%% (core %d), preempted %.0f/s (+%.0f/s by interrupts), moved %.0f/s",
                          k ? ";" : "", s_reg[k].name, 100.0 * (double)(c - s_reg[k].clocks) / dt, (int)info.lastExecutedCpuId,
                          (pre - s_reg[k].pre) * 1e6 / dt, (ipre - s_reg[k].ipre) * 1e6 / dt, (mv - s_reg[k].moves) * 1e6 / dt);
        s_reg[k].clocks = c; s_reg[k].pre = pre; s_reg[k].ipre = ipre; s_reg[k].moves = mv;
    }
    host_log("%s", line);
    s_reg_t0 = now;
}
struct host_sema { SceUID id; };

static int thread_entry(SceSize args, void *argp) {
    host_thread *t = *(host_thread **)argp;
    (void)args;
    t->fn(t->arg);
    return sceKernelExitDeleteThread(0);
}

host_thread *host_thread_create(void (*fn)(void *), void *arg, uint32_t stack_size) {
    host_thread *t = calloc(1, sizeof *t);
    t->fn = fn; t->arg = arg;
    /* guest threads run one at a time, all on core 0; cores 1 and 2 are for helpers (vertex workers) */
    t->id = sceKernelCreateThread("r3v_guest", thread_entry, 0x10000100, stack_size < 0x80000 ? 0x80000 : stack_size, 0, SCE_KERNEL_CPU_MASK_USER_0, NULL);
    if (t->id < 0) host_fatal("sceKernelCreateThread failed: %08x", t->id);
    {   static int n; char nm[20]; snprintf(nm, sizeof nm, "guest%d", ++n); if (n <= 4) reg_thread(t->id, nm); }
    sceKernelStartThread(t->id, sizeof t, &t);
    return t;
}

/* The Vita's fourth core (core 3) is the system's: an application's threads may
 * not run there unless a kernel plugin opens it (CapUnlocker or
 * CoreUnlocker80000H, both by GrapheneCt). Checked once by making a thread
 * there. R3V_CORE3=0 leaves it alone. */
#define CPU_MASK_CORE3 SCE_KERNEL_CPU_MASK_SYSTEM      /* 0x80000 */
/* the test thread: pins itself there (as the workers do) and says where it ran */
static volatile int s_core3_ran = -2;
static int core3_probe_entry(SceSize n, void *a) {
    (void)n; (void)a;
    SceUID me = sceKernelGetThreadId();
    sceKernelChangeThreadCpuAffinityMask(me, CPU_MASK_CORE3);
    sceKernelDelayThread(1000);
    SceKernelThreadInfo info; memset(&info, 0, sizeof info); info.size = sizeof info;
    int cpu = sceKernelGetThreadInfo(me, &info) >= 0 ? (int)info.currentCpuId : -1;
    __atomic_store_n(&s_core3_ran, cpu, __ATOMIC_RELEASE);
    return sceKernelExitDeleteThread(0);
}
int host_core3_open(void) {
    static int open = -1;
    if (open >= 0) return open;
    const char *e = getenv("R3V_CORE3");
    if (e && atoi(e) == 0) { host_log("fourth core: not used (R3V_CORE3=0)"); return open = 0; }
    SceUID id = sceKernelCreateThread("r3v_core3", core3_probe_entry, 0x10000100, 0x1000, 0, CPU_MASK_CORE3, NULL);
    if (id < 0) {
        open = 0;
        host_log("fourth core: closed to applications (%08x); the CapUnlocker or CoreUnlocker80000H plugin opens it", (unsigned)id);
        return open;
    }
    sceKernelStartThread(id, 0, NULL);
    for (int i = 0; i < 200 && __atomic_load_n(&s_core3_ran, __ATOMIC_ACQUIRE) == -2; i++) sceKernelDelayThread(1000);
    int ran = __atomic_load_n(&s_core3_ran, __ATOMIC_ACQUIRE);
    open = ran == 3;
    if (open) host_log("fourth core: open (a test thread ran there); a vertex worker goes there");
    else host_log("fourth core: a thread for it was accepted but ran on core %d; not used", ran);
    return open;
}

static host_thread *helper_create(void (*fn)(void *), void *arg, uint32_t stack_size, int core, int prio) {
    host_thread *t = calloc(1, sizeof *t);
    t->fn = fn; t->arg = arg;
    if (core == 3 && !host_core3_open()) core = 2;
    if (core < 0 || core > 3) core = 1;
    t->id = sceKernelCreateThread("r3v_helper", thread_entry, prio, stack_size < 0x80000 ? 0x80000 : stack_size, 0,
                                  core == 3 ? CPU_MASK_CORE3 : SCE_KERNEL_CPU_MASK_USER_0 << core, NULL);
    if (t->id < 0) host_fatal("sceKernelCreateThread failed: %08x", t->id);
    {   char nm[20]; snprintf(nm, sizeof nm, "core%d helper", core); reg_thread(t->id, nm); }
    sceKernelStartThread(t->id, sizeof t, &t);
    return t;
}
host_thread *host_helper_create(void (*fn)(void *), void *arg, uint32_t stack_size, int core) {
    return helper_create(fn, arg, stack_size, core, 0x10000100);
}
host_thread *host_helper_create_hi(void (*fn)(void *), void *arg, uint32_t stack_size, int core) {
    return helper_create(fn, arg, stack_size, core, 0x10000100 - 8);   /* lower number = higher priority */
}

void *host_alloc_guest_ram(uint32_t size) {
    const char *e = getenv("R3V_PHYCONT");
    if (!e || atoi(e) != 0) {
        uint32_t sz = (size + 0xFFFFF) & ~0xFFFFFu;           /* whole megabytes */
        SceUID b = sceKernelAllocMemBlock("r3v_guest_ram", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW, sz, NULL);
        void *p = NULL;
        if (b >= 0 && sceKernelGetMemBlockBase(b, &p) >= 0 && p) {
            memset(p, 0, sz);
            host_log("guest RAM: %u MB of physically contiguous memory", (unsigned)(sz >> 20));
            return p;
        }
        host_log("guest RAM: no contiguous memory (%08x), using the heap", (unsigned)b);
    }
    return calloc(1, size);
}

void host_thread_pin(int core) {
    if (core == 3) {        /* the fourth core, when a plugin opened it; else core 2 */
        sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), host_core3_open() ? CPU_MASK_CORE3 : SCE_KERNEL_CPU_MASK_USER_2);
        return;
    }
    if (core < 0 || core > 2) return;
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0 << core);
}

host_sema *host_sema_create(int initial) {
    host_sema *s = malloc(sizeof *s);
    s->id = sceKernelCreateSema("r3v_sema", 0, initial, 1, NULL);
    return s;
}
void host_sema_wait(host_sema *s) { sceKernelWaitSema(s->id, 1, NULL); }
void host_sema_post(host_sema *s) { sceKernelSignalSema(s->id, 1); }

typedef struct { void (*fn)(void *); void *arg; uint32_t period; } timer_args;
static int timer_entry(SceSize args, void *argp) {
    timer_args *a = *(timer_args **)argp;
    (void)args;
    for (;;) { sceKernelDelayThread(a->period); a->fn(a->arg); }
    return 0;
}
void host_timer_start(void (*fn)(void *), void *arg, uint32_t period_us) {
    timer_args *a = malloc(sizeof *a);
    a->fn = fn; a->arg = arg; a->period = period_us;
    /* on core 1 (the GX thread's), so that its 1 kHz wake-ups never interrupt the game thread on core 0 */
    SceUID id = sceKernelCreateThread("r3v_timer", timer_entry, 0x10000100 - 8, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_1, NULL);
    sceKernelStartThread(id, sizeof a, &a);
}

/* ------------------------------------------------------------- files */

/* A read or write that fails is tried once more on a newly opened file: after
 * the Vita has slept, a file opened before can stop working (memory card
 * adapters especially), and a save written then was lost or half written. */
struct host_file { SceUID fd; int write; char path[256]; };
host_file *host_fopen(const char *path, int write) {
    SceUID fd = sceIoOpen(path, write ? (SCE_O_RDWR | SCE_O_CREAT) : SCE_O_RDONLY, 0777);
    if (fd < 0) return NULL;
    host_file *f = malloc(sizeof *f);
    f->fd = fd; f->write = write;
    snprintf(f->path, sizeof f->path, "%s", path);
    return f;
}
static int file_reopen(host_file *f, int r) {
    static int n;
    if (n++ < 8) host_log("file: %s failed (%08x), opening it again", f->path, (unsigned)r);
    sceIoClose(f->fd);
    f->fd = sceIoOpen(f->path, f->write ? (SCE_O_RDWR | SCE_O_CREAT) : SCE_O_RDONLY, 0777);
    return f->fd >= 0;
}
int64_t host_fsize(host_file *f) { return sceIoLseek(f->fd, 0, SCE_SEEK_END); }
int64_t host_fread(host_file *f, uint64_t off, void *buf, uint32_t len) {
    int r = sceIoPread(f->fd, buf, len, (SceOff)off);
    if (r != (int)len && file_reopen(f, r)) r = sceIoPread(f->fd, buf, len, (SceOff)off);
    return r;
}
int64_t host_fwrite(host_file *f, uint64_t off, const void *buf, uint32_t len) {
    int r = sceIoPwrite(f->fd, buf, len, (SceOff)off);
    if (r != (int)len && file_reopen(f, r)) r = sceIoPwrite(f->fd, buf, len, (SceOff)off);
    return r;
}
void host_fclose(host_file *f) { sceIoClose(f->fd); free(f); }

const char *host_save_dir(void) { return DATA_DIR; }

/* Executable memory for the translator (R3V_XLATE): a VM block, written with
 * the VM domain open and synced to the instruction cache afterwards (as JIT
 * emulators do on the Vita; the app is built UNSAFE for it). It is reserved
 * at start-up, before vitaGL takes its share of the memory: at boot time the
 * request failed (0x80024302, no free physical pages).
 * With the kubridge kernel plugin loaded (the one Android ports use), an
 * ordinary RX block is reserved as well, the start-up timings compare code
 * run from each, and the faster one keeps the code (R3V_CODEMEM=vm or
 * kubridge forces one); the other is freed before vitaGL starts. */
#include "membench.h"
static vita_codemem s_vm = { 0, -1, NULL, 0 }, s_ku = { 1, -1, NULL, 0 }, *s_code;
#ifdef R3V_KUBRIDGE
SceUID kuKernelAllocMemBlock(const char *name, SceKernelMemBlockType type, SceSize size, void *opt);
int _vshKernelSearchModuleByName(const char *name, int *unk);
#endif
#ifdef R3V_XLATE
static void exec_reserve(void) {
    static const unsigned mb[] = { 16, 14, 12, 10, 8, 6, 4 };
    const char *want = getenv("R3V_CODEMEM");
    for (size_t k = 0; k < sizeof mb / sizeof mb[0]; k++) {
        SceUID b = sceKernelAllocMemBlockForVM("r3v_code", (SceSize)mb[k] << 20);
        if (b < 0) { host_log("executable memory: %u MB not available (%08x)", mb[k], (unsigned)b); continue; }
        void *base;
        if (sceKernelGetMemBlockBase(b, &base) < 0) { sceKernelFreeMemBlock(b); continue; }
        s_vm.block = b; s_vm.base = (uint8_t *)base; s_vm.size = (size_t)mb[k] << 20;
        host_log("executable memory: %u MB reserved for the translated code", mb[k]);
        break;
    }
    s_code = s_vm.base ? &s_vm : NULL;
#ifdef R3V_KUBRIDGE
    int unk[2];
    /* kubridge only on request (R3V_CODEMEM=kubridge) or to time it (R3V_MEMBENCH=1):
     * its block ran code no faster than the VM block (log fc9131ff) */
    const char *mbe = getenv("R3V_MEMBENCH");
    if (!(want && !strcmp(want, "kubridge")) && !(mbe && atoi(mbe) != 0)) { }
    else if (_vshKernelSearchModuleByName("kubridge", unk) < 0) host_log("executable memory: kubridge is not loaded");
    else {
        size_t size = s_vm.base ? s_vm.size : (size_t)16 << 20;
        SceUID b = kuKernelAllocMemBlock("r3v_code_rx", 0x0C20D050 /* USER_RX */, (SceSize)size, NULL);
        if (b < 0) {                         /* with an options block, as the Android ports pass one */
            uint32_t opt[22];
            memset(opt, 0, sizeof opt);
            opt[0] = sizeof opt;
            b = kuKernelAllocMemBlock("r3v_code_rx", 0x0C20D050, (SceSize)size, opt);
        }
        void *base = NULL;
        if (b >= 0 && sceKernelGetMemBlockBase(b, &base) >= 0) {
            s_ku.block = b; s_ku.base = (uint8_t *)base; s_ku.size = size;
            host_log("executable memory: kubridge RX block of %u MB", (unsigned)(size >> 20));
        } else {
            if (b >= 0) sceKernelFreeMemBlock(b);
            host_log("executable memory: kubridge block not available (%08x)", (unsigned)b);
        }
    }
#endif
    int ku = vita_membench_early(s_vm.base ? &s_vm : NULL, s_ku.base ? &s_ku : NULL);
    if (s_ku.base && want && !strcmp(want, "kubridge")) ku = 1;
    if (ku && s_ku.base) {
        s_code = &s_ku;
        if (s_vm.base) { sceKernelFreeMemBlock(s_vm.block); s_vm.base = NULL; s_vm.block = -1; }
    } else if (s_ku.base) { sceKernelFreeMemBlock(s_ku.block); s_ku.base = NULL; s_ku.block = -1; }
    if (s_code) host_log("executable memory: the code goes in the %s", s_code->kind ? "kubridge RX block" : "VM block");
}
#endif
void *host_exec_alloc(size_t size) {
    if (s_code && size <= s_code->size) return s_code->base;
    SceKernelFreeMemorySizeInfo mi;
    mi.size = sizeof mi;
    sceKernelGetFreeMemorySize(&mi);
    host_log("executable memory: %u KB needed, %u KB reserved (free now: user %d MB)", (unsigned)(size >> 10),
             (unsigned)(s_code ? s_code->size >> 10 : 0), mi.size_user >> 20);
    return NULL;
}
void host_exec_copy(void *dst, const void *src, size_t size) {
    if (s_code) vita_code_write(s_code, dst, src, size);
}
void host_membench(void) {
    extern uint8_t *gk_mem;
    vita_membench_guest(gk_mem);
}

/* The disc image: any .iso or .gcm in ux0:data/r3vita (or R3V_DISC) whose
 * disc ID is GRHP41, the European Rayman 3 this port is made for. What was
 * found instead goes into s_disc_why for the error screen. */
static char s_disc_found[256];
static char s_disc_why[6][80];
static int s_disc_nwhy;
static void disc_why(const char *fmt, const char *a, const char *b) {
    if (s_disc_nwhy < 6) snprintf(s_disc_why[s_disc_nwhy++], sizeof s_disc_why[0], fmt, a, b);
}
static int ends_with(const char *n, const char *ext) {
    size_t a = strlen(n), b = strlen(ext);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) {
        char c = n[a - b + i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != ext[i]) return 0;
    }
    return 1;
}
static int disc_check(const char *path, const char *name) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) { disc_why("%s: cannot be opened%s", name, ""); return 0; }
    char hdr[0x210]; memset(hdr, 0, sizeof hdr);
    int got = sceIoRead(fd, hdr, sizeof hdr);
    sceIoClose(fd);
    char id[7]; memcpy(id, hdr, 6); id[6] = 0;
    for (int i = 0; i < 6; i++) if ((unsigned char)id[i] < 32 || (unsigned char)id[i] > 126) id[i] = '?';
    if (got < (int)sizeof hdr) { disc_why("%s: too small to be a disc image%s", name, ""); return 0; }
    if (!memcmp(hdr + 0x200, "NKIT", 4)) { disc_why("%s: NKit image, convert it back to a full .iso%s", name, ""); return 0; }
    if (!strcmp(id, "GRHP41")) return 1;
    if (!memcmp(id, "GRH", 3)) disc_why("%s: Rayman 3 of another region (%s): the PAL one (GRHP41) is needed", name, id);
    else disc_why("%s: not Rayman 3 (disc ID %s)", name, id);
    return 0;
}
const char *host_disc_path(void) {
    if (s_disc_found[0]) return s_disc_found;
    const char *e = getenv("R3V_DISC");
    if (e && *e) {
        if (disc_check(e, e)) { snprintf(s_disc_found, sizeof s_disc_found, "%s", e); return s_disc_found; }
        return NULL;
    }
    SceUID d = sceIoDopen(DATA_DIR);
    if (d >= 0) {
        SceIoDirent de;
        while (sceIoDread(d, &de) > 0) {
            const char *n = de.d_name;
            if (SCE_S_ISDIR(de.d_stat.st_mode)) continue;
            if (ends_with(n, ".rvz") || ends_with(n, ".ciso") || ends_with(n, ".gcz") || ends_with(n, ".wbfs") || ends_with(n, ".wia")) {
                disc_why("%s: compressed image; convert it to .iso with Dolphin%s", n, "");
                continue;
            }
            if (!ends_with(n, ".iso") && !ends_with(n, ".gcm")) continue;
            char path[300];
            snprintf(path, sizeof path, DATA_DIR "/%s", n);
            if (disc_check(path, n)) { snprintf(s_disc_found, sizeof s_disc_found, "%s", path); break; }
        }
        sceIoDclose(d);
    }
    if (s_disc_found[0]) return s_disc_found;
    {   /* app0:disc.iso exists only in the self-test demo VPK (no game data) */
        SceIoStat st;
        if (sceIoGetstat("app0:disc.iso", &st) >= 0) return "app0:disc.iso";
    }
    return NULL;
}

/* A message screen before the game starts: the lines, then "X: continue,
 * START: exit" (or only START for an error the game cannot start with). */
static void notice(uint32_t bg, const char *const *lines, int can_continue) {
    for (int k = 0; k < 2; k++) {
        uint32_t *fb = s_fb[s_fb_cur];
        for (int i = 0; i < FB_W * FB_H; i++) fb[i] = bg;
        draw_text(fb, 40, 40, "RAYMAN 3 VITA", 0xFFFFFFFFu);
        int y = 100;
        for (int i = 0; lines[i]; i++, y += 28) draw_text(fb, 40, y, lines[i], 0xFFE8E8E8u);
        draw_text(fb, 40, FB_H - 60, can_continue ? "X: CONTINUE     START: EXIT" : "START: EXIT", 0xFFFFFFFFu);
        fb_flip();
    }
    SceCtrlData pad;
    do { sceCtrlPeekBufferPositive(0, &pad, 1); sceKernelDelayThread(16000); } while (pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_START));
    for (;;) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & SCE_CTRL_START) sceKernelExitProcess(0);
        if (can_continue && (pad.buttons & SCE_CTRL_CROSS)) break;
        sceKernelDelayThread(16000);
    }
    for (int k = 0; k < 2; k++) {                       /* back to black for the start of the game */
        memset(s_fb[s_fb_cur], 0, FB_W * FB_H * 4);
        fb_flip();
    }
}

void host_warning_screen(const char *const *lines) {
    for (int i = 0; lines[i]; i++) if (*lines[i]) host_log("%s", lines[i]);
    notice(0xFF302810u, lines, 1);
}

/* Before the game starts: the disc image (an error without it), the game code
 * file (a warning, in the self-translating build) and the fourth core (an
 * error that can be skipped: the game runs without it, slower). */
static const char *startup_checks(void) {
    const char *disc = host_disc_path();
    if (!disc) {
        const char *l[16]; int n = 0;
        static char tmp[8][80];
        l[n++] = "NO RAYMAN 3 DISC IMAGE FOUND.";
        l[n++] = "";
        l[n++] = "Copy your own Rayman 3 disc image (PAL / Europe, GRHP41)";
        l[n++] = "as a .iso file into ux0:data/r3vita/ (any file name).";
        if (s_disc_nwhy) { l[n++] = ""; l[n++] = "Files found there:"; }
        for (int i = 0; i < s_disc_nwhy && n < 14; i++) { snprintf(tmp[i], sizeof tmp[i], " %s", s_disc_why[i]); l[n++] = tmp[i]; }
        l[n] = NULL;
        for (int i = 0; i < n; i++) host_log("%s", l[i]);
        notice(0xFF301010u, l, 0);
    }
    host_log("disc: %s", disc);
#ifdef R3V_XLATE
    {   const char *cf = getenv("R3V_CODE_FILE");
        SceIoStat st;
        if (!(cf && !strcmp(cf, "0")) && sceIoGetstat(cf && *cf ? cf : DATA_DIR "/r3v_code.bin", &st) < 0) {
            static const char *const l[] = {
                "WARNING: THE GAME CODE FILE IS MISSING.",
                "",
                "ux0:data/r3vita/r3v_code.bin was not found. Without it the",
                "game is translated every time it starts: a longer start and",
                "a slower game.",
                "",
                "Make it on your PC from your disc image with",
                "Rayman3Vita_code_builder.py (see the guide on the GitHub",
                "page), then copy it into ux0:data/r3vita/.",
                "",
                "(R3V_CODE_FILE=0 in config.txt hides this message.)",
                NULL };
            host_log("warning: no game code file (r3v_code.bin)");
            notice(0xFF302810u, l, 1);
        }
    }
#endif
    {   SceIoStat st;
        if (sceIoGetstat("ur0:data/libshacccg.suprx", &st) < 0 && sceIoGetstat("ur0:data/external/libshacccg.suprx", &st) < 0) {
            static const char *const l[] = {
                "THE SHADER COMPILER (libshacccg.suprx) IS MISSING.",
                "",
                "Without ur0:data/libshacccg.suprx the game can only draw with",
                "the CPU, which is far too slow to play.",
                "",
                "To install it: install and run the ShaRKBR33D app (it gets the",
                "file for you), then start the game again.",
                NULL };
            host_log("error: no ur0:data/libshacccg.suprx (shader compiler)");
            notice(0xFF301010u, l, 1);
        }
    }
    {   const char *c3 = getenv("R3V_CORE3");
        if (!(c3 && atoi(c3) == 0) && !host_core3_open()) {
            static const char *const l[] = {
                "THE CAPUNLOCKER PLUGIN IS MISSING.",
                "",
                "The game uses the Vita's fourth CPU core, which only the",
                "CapUnlocker plugin opens. Without it the game runs slower.",
                "",
                "To install it: copy CapUnlocker.skprx into ur0:tai/, add the line",
                "  ur0:tai/CapUnlocker.skprx",
                "under *KERNEL in ur0:tai/config.txt, then restart the Vita.",
                "",
                "(R3V_CORE3=0 in config.txt hides this message.)",
                NULL };
            host_log("error: the CapUnlocker plugin is missing (fourth core closed)");
            notice(0xFF301010u, l, 1);
        }
    }
    return disc;
}

/* ------------------------------------------------------------- input */

/* Vita stick -> GameCube stick. The GameCube's sticks move inside an octagonal
 * gate and reach about 0.79 (main) and 0.72 (C) of the full byte range on the
 * axes, less between the notches; games are tuned to that. The Vita's sticks
 * have a much shorter throw, so the same output comes from a smaller movement:
 * R3V_STICK_CURVE (default 1.5) bends the response so small and middle tilts give
 * less, and full tilt still gives the full range (1.0 = linear). There is a
 * round dead zone of R3V_STICK_DEADZONE (default 12 of 128) for the Vita's
 * centre noise, and the rest of the travel is rescaled so output starts at 0. */
#include <math.h>
static float s_stick_curve = -1, s_stick_dz = 12;
static void map_stick(uint8_t vx, uint8_t vy, float gate, uint8_t *ox, uint8_t *oy) {
    if (s_stick_curve < 0) {
        const char *e = getenv("R3V_STICK_CURVE");
        s_stick_curve = e && atof(e) > 0.1f ? (float)atof(e) : 1.5f;
        e = getenv("R3V_STICK_DEADZONE");
        if (e) s_stick_dz = (float)atof(e);
        if (s_stick_dz < 0) s_stick_dz = 0;
        if (s_stick_dz > 100) s_stick_dz = 100;
    }
    float x = (float)vx - 127.5f, y = 127.5f - (float)vy;     /* GC: up is positive */
    float r = sqrtf(x * x + y * y);
    *ox = *oy = 128;
    if (r <= s_stick_dz) return;
    float t = (r - s_stick_dz) / (127.5f - s_stick_dz);
    if (t > 1) t = 1;
    t = powf(t, s_stick_curve);
    /* octagon: full radius at the eight notches, cos(22.5 deg) of it between them */
    float a = atan2f(y, x), seg = fmodf(a + 8 * (float)M_PI, (float)M_PI / 4) - (float)M_PI / 8;
    float rad = gate * 127.f * cosf((float)M_PI / 8) / cosf(seg);
    float k = t * rad / r;
    int gx = (int)lrintf(128 + x * k), gy = (int)lrintf(128 + y * k);
    *ox = (uint8_t)(gx < 1 ? 1 : gx > 255 ? 255 : gx);
    *oy = (uint8_t)(gy < 1 ? 1 : gy > 255 ? 255 : gy);
}

#ifdef R3V_HAVE_GL
void gx_gl_next_view(void);
#endif

#include "../pad_script.h"

void host_poll_pad(int port, host_pad *o) {
    memset(o, 0, sizeof *o);
    o->stick_x = o->stick_y = o->c_x = o->c_y = 0x80;
    if (port != 0) return;
    SceCtrlData p;
    sceCtrlPeekBufferPositive(0, &p, 1);
    o->connected = 1;
    uint32_t b = p.buttons;
    if (b & SCE_CTRL_CROSS) o->buttons |= PAD_A;
    if (b & SCE_CTRL_SQUARE) o->buttons |= PAD_B;
    if (b & SCE_CTRL_CIRCLE) o->buttons |= PAD_X;
    if (b & SCE_CTRL_TRIANGLE) o->buttons |= PAD_Y;
    if (b & SCE_CTRL_START) o->buttons |= PAD_START;
    if (b & SCE_CTRL_SELECT) o->buttons |= PAD_Z;
    if (b & SCE_CTRL_LTRIGGER) { o->buttons |= PAD_L; o->trig_l = 255; }
    if (b & SCE_CTRL_RTRIGGER) { o->buttons |= PAD_R; o->trig_r = 255; }
    if (b & SCE_CTRL_UP) o->buttons |= PAD_UP;
    if (b & SCE_CTRL_DOWN) o->buttons |= PAD_DOWN;
    if (b & SCE_CTRL_LEFT) o->buttons |= PAD_LEFT;
    if (b & SCE_CTRL_RIGHT) o->buttons |= PAD_RIGHT;
    map_stick(p.lx, p.ly, 0.79f, &o->stick_x, &o->stick_y);
    map_stick(p.rx, p.ry, 0.72f, &o->c_x, &o->c_y);
    pad_script(s_frames, o);                /* (test runs) */
}

/* ------------------------------------------------------------- audio */

/* the buffering, stretching and resampling live in audio_out.c */
static int s_audio_port = -1;

static int audio_entry(SceSize args, void *argp) {
    (void)args; (void)argp;
    static int16_t buf[2][256 * 2];
    int k = 0;
    for (;;) {
        ao_pull(buf[k], 256);
        sceAudioOutOutput(s_audio_port, buf[k]);
        k ^= 1;
    }
    return 0;
}

void host_audio_push(const int16_t *s, int frames, int rate) {
    if (s_audio_port >= 0) ao_push(s, frames, rate);
}

/* -------------------------------------------------------------- main */

/* ux0:data/r3vita/config.txt: one NAME=value per line, set as environment
 * variables before anything reads them (the same switches as on desktop,
 * e.g. R3V_GL_XF=0 to transform vertices on the CPU). '#' starts a comment. */
/* Written on first run, and again when it comes from an older version (see
 * load_config). Only the settings a player may want; the others (docs/SETTINGS.md)
 * still work when added by hand. Every value is the default. */
#define CONFIG_VERSION_LINE "# Rayman 3 Vita settings, version 2\n"
static const char k_config_template[] =
    CONFIG_VERSION_LINE
    "# One setting per line: NAME=value. Change the value after the = sign.\n"
    "# A line starting with # is a comment. Delete this file to get the defaults back.\n"
    "\n"
    "# Log file for bug reports (ux0:data/r3vita/log.txt): 1 = write it, 0 = don't\n"
    "R3V_LOG=0\n"
    "\n"
    "# Highest frame rate: 30, 20, or 0 for the game's own 60 Hz timing\n"
    "R3V_FPS_LIMIT=30\n"
    "\n"
    "# Frameskip: 0 = off, 1 to 4 = draw one frame in 2 to 5, auto = only when\n"
    "# drawing is what slows the game down\n"
    "R3V_FRAMESKIP=0\n"
    "\n"
    "# Widescreen: game = follow the game's own screen option (16:9 in the game's\n"
    "# options menu turns it on), 1 = always 16:9, 0 = always 4:3\n"
    "R3V_WIDESCREEN=game\n"
    "\n"
    "# Effects made of small copies of the picture (the swamp) updated every n-th\n"
    "# frame: 1 = every frame (slower there), 2 = every other frame\n"
    "R3V_COPY_EVERY=2\n"
    "\n"
    "# Fourth CPU core (needs the CapUnlocker plugin): 1 = use it, 0 = don't (and\n"
    "# don't warn about the plugin)\n"
    "R3V_CORE3=1\n"
    "\n"
    "# 3D resolution: 1 = the GameCube's, 2 = twice as sharp (slower)\n"
    "R3V_GL_SCALE=1\n"
    "\n"
    "# Sound: 1 = on, 0 = off\n"
    "R3V_AX=1\n"
    "\n"
    "# Sound buffer in milliseconds (more = fewer crackles, more delay; 40 to 500)\n"
    "R3V_AUDIO_LATENCY=150\n"
    "\n"
    "# When the game runs below full speed: 1 = play the sound slower at the same\n"
    "# pitch (can sound warbly), 0 = let it break up\n"
    "R3V_AUDIO_STRETCH=0\n"
    "\n"
    "# Analog sticks: response curve (1.0 = straight; higher = finer small tilts)\n"
    "# and dead zone (of 128)\n"
    "R3V_STICK_CURVE=1.5\n"
    "R3V_STICK_DEADZONE=12\n";

/* settings whose meaning changed: not carried over from an older config */
static const char *const k_config_reset[] = { "R3V_WIDESCREEN=", NULL };

/* An older config (no version line, or another one): kept as config_old.txt and
 * replaced with the template, with the values the player had turned on for the
 * template's settings; other settings they had turned on go at the end. */
static void config_rewrite(const char *have) {
    FILE *o = fopen(DATA_DIR "/config_old.txt", "w");
    if (o) { fputs(have, o); fclose(o); }
    size_t cap = sizeof k_config_template + strlen(have) + 256, n = 0;
    char *out = malloc(cap);
    if (!out) return;
    char extra[4096]; size_t ne = 0; extra[0] = 0;
    /* the player's active NAME=value lines */
    char names[64][40]; char vals[64][96]; int nv = 0;
    for (const char *p = have; *p && nv < 64;) {
        const char *e = strchr(p, '\n'); size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
        const char *eq = memchr(p, '=', len);
        if (!strncmp(p, "R3V_", 4) && eq && (size_t)(eq - p) < 39) {
            size_t kl = (size_t)(eq - p);
            memcpy(names[nv], p, kl); names[nv][kl] = 0;
            size_t vl = len - kl - 1 < 95 ? len - kl - 1 : 95;
            memcpy(vals[nv], eq + 1, vl); vals[nv][vl] = 0;
            int reset = 0;
            for (int r = 0; k_config_reset[r]; r++) if (!strncmp(p, k_config_reset[r], strlen(k_config_reset[r]))) reset = 1;
            if (!reset) nv++;
        }
        p += e ? (size_t)(e - p) + 1 : strlen(p);
    }
    for (const char *p = k_config_template; *p;) {
        const char *e = strchr(p, '\n'); size_t len = e ? (size_t)(e - p + 1) : strlen(p);
        const char *eq = memchr(p, '=', len);
        int done = 0;
        if (!strncmp(p, "R3V_", 4) && eq)
            for (int i = 0; i < nv; i++)
                if (strlen(names[i]) == (size_t)(eq - p) && !strncmp(p, names[i], (size_t)(eq - p))) {
                    n += (size_t)snprintf(out + n, cap - n, "%s=%s\n", names[i], vals[i]);
                    names[i][0] = 0; done = 1; break;
                }
        if (!done) { memcpy(out + n, p, len); n += len; out[n] = 0; }
        p += len;
    }
    for (int i = 0; i < nv; i++)
        if (names[i][0] && ne + strlen(names[i]) + strlen(vals[i]) + 4 < sizeof extra)
            ne += (size_t)snprintf(extra + ne, sizeof extra - ne, "%s=%s\n", names[i], vals[i]);
    if (ne && n + ne + 64 < cap) n += (size_t)snprintf(out + n, cap - n, "\n# Other settings\n%s", extra);
    FILE *f = fopen(DATA_DIR "/config.txt", "w");
    if (f) { fputs(out, f); fclose(f); }
    free(out);
    host_log("config: config.txt was from an older version: rewritten with your settings (the old one is config_old.txt)");
}


static void load_config(void) {
    FILE *f = fopen(DATA_DIR "/config.txt", "r");
    if (!f) {
        if ((f = fopen(DATA_DIR "/config.txt", "w"))) { fputs(k_config_template, f); fclose(f); }
        return;
    }
    {   /* a config from an older version: rewritten (config_rewrite) */
        char *have = malloc(65536);
        if (have) {
            size_t got = fread(have, 1, 65535, f);
            have[got] = 0;
            fclose(f);
            f = NULL;
            if (strncmp(have, CONFIG_VERSION_LINE, strlen(CONFIG_VERSION_LINE)) && got < 65535) config_rewrite(have);
            free(have);
        }
        if (f) rewind(f);
        else if (!(f = fopen(DATA_DIR "/config.txt", "r"))) return;
    }
    char line[256];
    int active = 0, commented = 0;
    while (fgets(line, sizeof line, f)) {
        char *b = line;
        if ((unsigned char)b[0] == 0xEF && (unsigned char)b[1] == 0xBB && (unsigned char)b[2] == 0xBF) b += 3;   /* UTF-8 BOM */
        while (*b == ' ' || *b == '\t') b++;
        char *e = b + strlen(b);
        while (e > b && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        char *eq = strchr(b, '=');
        if (b[0] == '#') { if (eq && !strncmp(b + 1, "R3V_", 4)) commented++; continue; }
        if (!eq) continue;
        *eq = 0;
        {   /* "NAME = value" works too */
            char *ne = eq; while (ne > b && (ne[-1] == ' ' || ne[-1] == '\t')) *--ne = 0;
            char *v = eq + 1; while (*v == ' ' || *v == '\t') v++;
            setenv(b, v, 1);
            host_log("config: %s=%s", b, v);
            active++;
        }
    }
    fclose(f);
    (void)active; (void)commented;
}

void host_init(int argc, char **argv) {
    (void)argc; (void)argv;
    host_thread_pin(0);                     /* the first guest thread: core 0, like the others */
    /* the standard maximum clocks (the "power modes" of commercial games only
     * raise the GPU, to 166 MHz, at the cost of WLAN or brightness; 222 MHz is
     * above that); an overclocking plugin may raise them further */
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceIoMkdir(DATA_DIR, 0777);
    {   /* first lines of every log: build and memory left after the heap was reserved */
        SceKernelFreeMemorySizeInfo mi;
        mi.size = sizeof mi;
        sceKernelGetFreeMemorySize(&mi);
#ifndef R3V_VERSION
#define R3V_VERSION "unknown"
#endif
        host_log("r3vita " R3V_VERSION " (built " __DATE__ " " __TIME__ "), heap %d MB; free: user %d MB, cdram %d MB, phycont %d MB",
                 _newlib_heap_size_user >> 20, mi.size_user >> 20, mi.size_cdram >> 20, mi.size_phycont >> 20);
        host_log("clocks: CPU %d MHz, bus %d MHz, GPU %d MHz (crossbar %d MHz)", scePowerGetArmClockFrequency(),
                 scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
    }
    load_config();
    {   const char *lg = getenv("R3V_LOG");
        log_open(lg ? atoi(lg) != 0 : 0); }
#ifdef R3V_XLATE
    exec_reserve();
#endif
    fb_init();
    ao_init(48000);
    s_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 256, 48000, SCE_AUDIO_OUT_MODE_STEREO);
    if (s_audio_port >= 0) {
        /* high priority so it is never late; on core 2, away from the game */
        SceUID t = sceKernelCreateThread("r3v_audio", audio_entry, 0x10000100 - 16, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
        sceKernelStartThread(t, 0, NULL);
    }
}

void host_shutdown(void) { logq_flush(); if (s_log_fd >= 0) sceIoClose(s_log_fd); }

int main(int argc, char **argv) {
    host_init(argc, argv);
    const char *disc = startup_checks();
    if (getenv("R3V_GXREPLAY")) {           /* tests: draw a frame dump over and over */
        void gx_replay(const char *); void gc_hw_init(void); void gx_init(void);
        extern uint8_t *gk_mem;
        setenv("R3V_GX_THREAD", "0", 1);
        if (!gk_mem) gk_mem = (uint8_t *)memalign(64, 64 + 0x01800000 + 64) + 64;
        memset(gk_mem - 64, 0, 64 + 0x01800000 + 64);
        gc_hw_init(); gx_init();
        for (;;) gx_replay(getenv("R3V_GXREPLAY"));
    }
    if (!gc_boot(disc)) host_fatal("boot failed, see ux0:data/r3vita/log.txt");
    s_nmsg = 0;
    gc_run();
    host_fatal("game exited");
    return 0;
}

/* Block the PS button (and its quick menu) while the memory card is being
 * written: closing the app in the middle of a save left half-written cards. */
void host_busy(int on) {
    static int inited, locked;
    if (!inited) { inited = 1; sceShellUtilInitEvents(0); }
    if (on && !locked) {
        if (sceShellUtilLock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN | SCE_SHELL_UTIL_LOCK_TYPE_QUICK_MENU) >= 0) locked = 1;
    } else if (!on && locked) {
        sceShellUtilUnlock(SCE_SHELL_UTIL_LOCK_TYPE_PS_BTN | SCE_SHELL_UTIL_LOCK_TYPE_QUICK_MENU);
        locked = 0;
    }
}
