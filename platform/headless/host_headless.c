#define _GNU_SOURCE
/*
 * Headless host for automated tests: no window, no audio.
 *   R3V_DISC     disc image path (or argv[1])
 *   R3V_FRAMES   number of presented frames after which to exit (default 3)
 *   R3V_OUT      directory where frames are written as PPM (default ".")
 *   R3V_OUT_EVERY write only every Nth frame (default 1; 0 writes none)
 *   R3V_PAD      buttons held on port 0: names (A+START) or a hex mask
 *   R3V_PAD_SCRIPT  timeline "frame:buttons,..." (see host_poll_pad)
 *   R3V_GL=1     render with the GPU (OpenGL ES 2 through EGL, offscreen),
 *                when built with EGL; frames are read back for R3V_OUT
 */
#include "../host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

int gc_boot(const char *disc_path);
void gc_run(void);

static const char *s_disc;
static int s_frames, s_max_frames = 3;
int r3v_headless_frame(void) { return s_frames; }          /* (gx.c: R3V_RASTER_FROM) */
static void prof_frame(int frame);
static clockid_t s_game_clock = CLOCK_PROCESS_CPUTIME_ID;   /* all threads' CPU time (R3V_CPU_LOG) */
static const char *s_out = ".";

void host_init(int argc, char **argv) {
    s_disc = argc > 1 ? argv[1] : getenv("R3V_DISC");
    if (getenv("R3V_FRAMES")) s_max_frames = atoi(getenv("R3V_FRAMES"));
    if (getenv("R3V_OUT")) s_out = getenv("R3V_OUT");
}
void host_shutdown(void) {}
int host_should_quit(void) { return 0; }
const char *host_disc_path(void) { return s_disc; }
const char *host_save_dir(void) { return s_out; }

/* R3V_PAD_SCRIPT="120:START,126:-,300:A+SUP": from presented frame N on,
 * hold the listed buttons until the next entry. Names: A B X Y Z L R START
 * UP DOWN LEFT RIGHT (d-pad), SUP SDOWN SLEFT SRIGHT (main stick), CUP CDOWN
 * CLEFT CRIGHT (C-stick), '-' for nothing, or a hex button mask. */
typedef struct { int frame; host_pad pad; } pad_step;
static pad_step s_script[256];
static int s_nscript = -1;

static void parse_pad(const char *tok, host_pad *p) {
    static const struct { const char *n; uint16_t b; } names[] = {
        {"A", PAD_A}, {"B", PAD_B}, {"X", PAD_X}, {"Y", PAD_Y}, {"Z", PAD_Z}, {"L", PAD_L},
        {"R", PAD_R}, {"START", PAD_START}, {"UP", PAD_UP}, {"DOWN", PAD_DOWN},
        {"LEFT", PAD_LEFT}, {"RIGHT", PAD_RIGHT} };
    memset(p, 0, sizeof *p);
    p->stick_x = p->stick_y = p->c_x = p->c_y = 0x80;
    p->connected = 1;
    char buf[128];
    snprintf(buf, sizeof buf, "%s", tok);
    for (char *t = strtok(buf, "+"); t; t = strtok(NULL, "+")) {
        int found = 0;
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!strcmp(t, names[i].n)) { p->buttons |= names[i].b; found = 1; }
        if (!strcmp(t, "SUP")) { p->stick_y = 0x80 + 100; found = 1; }
        if (!strcmp(t, "SDOWN")) { p->stick_y = 0x80 - 100; found = 1; }
        if (!strcmp(t, "SLEFT")) { p->stick_x = 0x80 - 100; found = 1; }
        if (!strcmp(t, "SRIGHT")) { p->stick_x = 0x80 + 100; found = 1; }
        if (!strcmp(t, "CUP")) { p->c_y = 0x80 + 100; found = 1; }
        if (!strcmp(t, "CDOWN")) { p->c_y = 0x80 - 100; found = 1; }
        if (!strcmp(t, "CLEFT")) { p->c_x = 0x80 - 100; found = 1; }
        if (!strcmp(t, "CRIGHT")) { p->c_x = 0x80 + 100; found = 1; }
        if (!found && strcmp(t, "-")) p->buttons |= (uint16_t)strtoul(t, NULL, 16);
    }
    if (p->buttons & PAD_L) p->trig_l = 255;
    if (p->buttons & PAD_R) p->trig_r = 255;
}

static void load_script(void) {
    s_nscript = 0;
    const char *sc = getenv("R3V_PAD_SCRIPT");
    if (!sc) return;
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", sc);
    char *save = NULL;
    for (char *e = strtok_r(buf, ",", &save); e && s_nscript < 256; e = strtok_r(NULL, ",", &save)) {
        char *colon = strchr(e, ':');
        if (!colon) continue;
        *colon = 0;
        s_script[s_nscript].frame = atoi(e);
        parse_pad(colon + 1, &s_script[s_nscript].pad);
        s_nscript++;
    }
    host_log("pad script: %d steps", s_nscript);
}

/* R3V_AUTOSTEER=frame: from that frame on, steer the stick towards bright red
 * blobs on screen (the red lums of the first level's flight), for test runs
 * that need to get through it. Needs the GL renderer. */
static int s_steer_from = -2, s_steer_x = 0x80;
static int steer_on(void) {
    if (s_steer_from == -2) s_steer_from = getenv("R3V_AUTOSTEER") ? atoi(getenv("R3V_AUTOSTEER")) : -1;
    return s_steer_from >= 0 && s_frames >= s_steer_from;
}

void host_poll_pad(int port, host_pad *out) {
    memset(out, 0, sizeof *out);
    out->stick_x = out->stick_y = out->c_x = out->c_y = 0x80;
    if (port != 0) return;
    out->connected = 1;
    if (s_nscript < 0) load_script();
    if (s_nscript > 0) {
        for (int i = 0; i < s_nscript && s_script[i].frame <= s_frames; i++) *out = s_script[i].pad;
        if (steer_on()) out->stick_x = (uint8_t)s_steer_x;
        return;
    }
    const char *p = getenv("R3V_PAD");
    if (p) parse_pad(p, out);
}

static int frame_wanted(void) {
    static int every = -1;
    if (every < 0) every = getenv("R3V_OUT_EVERY") ? atoi(getenv("R3V_OUT_EVERY")) : 1;
    return every > 0 && s_frames % every == 0;
}

static void frame_done(int w, int h);

/* rows from top to bottom, or bottom to top (GL readback) */
static void write_frame(const uint32_t *px, int w, int h, int stride, int bottom_up) {
    char path[512];
    snprintf(path, sizeof path, "%s/frame%03d.ppm", s_out, s_frames);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        const uint32_t *row = px + (bottom_up ? h - 1 - y : y) * stride;
        for (int x = 0; x < w; x++) {
            uint32_t c = row[x];
            fputc(c & 255, f); fputc((c >> 8) & 255, f); fputc((c >> 16) & 255, f);
        }
    }
    fclose(f);
}

void host_present(const uint32_t *px, int w, int h, int stride) {
    if (frame_wanted()) write_frame(px, w, h, stride, 0);
    frame_done(w, h);
}

static void frame_done(int w, int h) {
    static uint64_t t0;
    uint64_t now = host_time_us();
    if (!t0) t0 = now;
    host_log("frame %d presented (%dx%d) at %.3f s", s_frames, w, h, (double)(now - t0) / 1e6);
    {   /* R3V_RAM_DUMP=frame[+count]:file (analysis runs): main RAM after that frame
         * (and the next count-1 frames, as file.N) */
        static int at = -2, cnt = 1; static const char *path;
        if (at == -2) {
            const char *e = getenv("R3V_RAM_DUMP"); at = -1;
            if (e && strchr(e, ':')) { at = atoi(e); if (strchr(e, '+') && strchr(e, '+') < strchr(e, ':')) cnt = atoi(strchr(e, '+') + 1); path = strchr(e, ':') + 1; }
        }
        if (at >= 0 && s_frames >= at && s_frames < at + cnt) {
            extern uint8_t *gk_mem;
            char name[512];
            if (cnt > 1) snprintf(name, sizeof name, "%s.%d", path, s_frames - at); else snprintf(name, sizeof name, "%s", path);
            FILE *f = fopen(name, "wb");
            if (f) { fwrite(gk_mem, 1, 0x01800000u, f); fclose(f); host_log("RAM written to %s", name); }
        }
    }
    {   /* R3V_CPU_LOG=from:to (analysis): CPU time per frame over those frames (all
         * threads: the game, GX, vertex workers, sound), to compare settings on the
         * same pad script */
        static int from = -2, to; static struct timespec c0; static uint64_t w0, m0, h0;
        extern uint32_t gk_pm_count __attribute__((weak));     /* analysis builds that count function entries */
        extern uint32_t gk_icalls, gk_icall_hits;
        if (from == -2) { const char *e = getenv("R3V_CPU_LOG"); from = -1; if (e && strchr(e, ':')) { from = atoi(e); to = atoi(strchr(e, ':') + 1); } }
        if (from >= 0 && (s_frames == from || s_frames == to)) {
            struct timespec c; clock_gettime(s_game_clock, &c);
            uint64_t m = &gk_pm_count ? gk_pm_count : 0, h = (uint64_t)gk_icalls + gk_icall_hits;
            if (s_frames == from) { c0 = c; w0 = now; m0 = m; h0 = h; }
            else {
                if (&gk_pm_count) host_log("cpu: %.0f function entries and returns, %.0f indirect calls per frame over frames %d-%d",
                                           (double)(m - m0) / (to - from), (double)(h - h0) / (to - from), from, to);
                host_log("cpu: %.3f ms of CPU per frame over frames %d-%d (%.1f%% of the wall time)",
                          ((c.tv_sec - c0.tv_sec) * 1e3 + (c.tv_nsec - c0.tv_nsec) / 1e6) / (to - from), from, to,
                          100.0 * ((c.tv_sec - c0.tv_sec) * 1e6 + (c.tv_nsec - c0.tv_nsec) / 1e3) / (double)(now - w0));
            }
        }
    }
    if (++s_frames >= s_max_frames) { fflush(stderr); exit(0); }
    prof_frame(s_frames);
    extern void xl_prof_frame(int frame) __attribute__((weak));
    if (xl_prof_frame) xl_prof_frame(s_frames);
}

/* R3V_WAV=file: what the game plays, as raw 16-bit stereo (rate in the log) */
void host_audio_push(const int16_t *s, int frames, int rate) {
    static FILE *f; static int tried;
    if (!tried) {
        tried = 1;
        if (getenv("R3V_WAV")) { f = fopen(getenv("R3V_WAV"), "wb"); if (f) fprintf(stderr, "[r3vita] audio: %d Hz stereo s16 -> %s\n", rate, getenv("R3V_WAV")); }
    }
    if (f) fwrite(s, 4, (size_t)frames, f);
}

/* ---- offscreen GL (EGL, surfaceless Mesa or any pbuffer-capable EGL) */
#ifdef R3V_HAVE_EGL
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#define GL_W 640
#define GL_H 480
static EGLDisplay s_egl_dpy = EGL_NO_DISPLAY;
static EGLContext s_egl_ctx = EGL_NO_CONTEXT;
static EGLSurface s_egl_surf = EGL_NO_SURFACE;
static __thread int s_gl_current;

int host_gl_init(void) {
    const char *e = getenv("R3V_GL");
    if (!e || *e != '1') return 0;
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
#ifdef EGL_PLATFORM_SURFACELESS_MESA
    if (gpd) s_egl_dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
#endif
    if (s_egl_dpy == EGL_NO_DISPLAY) s_egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj, min;
    if (!eglInitialize(s_egl_dpy, &maj, &min)) { host_log("GL: EGL init failed"); return 0; }
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint at[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    if (!eglChooseConfig(s_egl_dpy, at, &cfg, 1, &n) || !n) { host_log("GL: no EGL config"); return 0; }
    EGLint ca[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    s_egl_ctx = eglCreateContext(s_egl_dpy, cfg, EGL_NO_CONTEXT, ca);
    EGLint pa[] = { EGL_WIDTH, GL_W, EGL_HEIGHT, GL_H, EGL_NONE };
    s_egl_surf = eglCreatePbufferSurface(s_egl_dpy, cfg, pa);
    if (s_egl_ctx == EGL_NO_CONTEXT || s_egl_surf == EGL_NO_SURFACE) { host_log("GL: no EGL context"); return 0; }
    host_gl_acquire();
    host_log("GL: %s, %s", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    return 1;
}
void host_gl_size(int *w, int *h) { *w = GL_W; *h = GL_H; }
void host_gl_acquire(void) {
    if (s_gl_current) return;
    if (!eglMakeCurrent(s_egl_dpy, s_egl_surf, s_egl_surf, s_egl_ctx)) host_fatal("GL: eglMakeCurrent failed (%x)", eglGetError());
    s_gl_current = 1;
}
void host_gl_release(void) {
    if (!s_gl_current) return;
    eglMakeCurrent(s_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    s_gl_current = 0;
}
void host_gl_swap(void) {
    static uint32_t px[GL_W * GL_H];
    int got = 0;
    if (frame_wanted()) {
        glReadPixels(0, 0, GL_W, GL_H, GL_RGBA, GL_UNSIGNED_BYTE, px); got = 1;
        write_frame(px, GL_W, GL_H, GL_W, 1);
    }
    if (steer_on()) {
        if (!got) glReadPixels(0, 0, GL_W, GL_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
        long sx = 0, n = 0;
        for (int y = GL_H / 4; y < GL_H * 3 / 4; y += 2)
            for (int x = 0; x < GL_W; x += 2) {
                uint32_t c = px[y * GL_W + x];
                int r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255;
                if (r > 150 && g < 70 && b < 90) { sx += x; n++; }
            }
        if (n > 6) {
            int d = (int)(sx / n) - GL_W / 2;
            int v = d * 160 / GL_W;
            s_steer_x = 0x80 + (v > 100 ? 100 : v < -100 ? -100 : v);
        } else s_steer_x = 0x80;
    }
    frame_done(GL_W, GL_H);
}
#else
int host_gl_init(void) { return 0; }
void host_gl_size(int *w, int *h) { *w = 0; *h = 0; }
void host_gl_acquire(void) {}
void host_gl_release(void) {}
void host_gl_swap(void) {}
#endif

/* R3V_PROF=file: sample the program counter every millisecond of CPU time and
 * write the samples (offsets into the executable) to the file at exit; see
 * tools/prof_report.py. Linux only, for finding hot spots. */
#if defined(__linux__)
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
#include <stdint.h>
#include <pthread.h>
static uintptr_t *s_prof_pc; static uint8_t *s_prof_tag; static volatile int s_prof_n; static const char *s_prof_out;
static pthread_t s_prof_main;
#define PROF_MAX (1 << 22)
/* tag: 0 another thread (GX, sound), 1 the game thread, 2 the game thread inside an interrupt handler */
static void prof_sig(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    int i = __sync_fetch_and_add(&s_prof_n, 1);
    if (i < PROF_MAX) { int gc_irq_depth(void); extern __thread int gk_tls_guest; s_prof_tag[i] = gk_tls_guest ? (gc_irq_depth() > 0 ? 2 : 1) : 0; }
#if defined(__x86_64__)
    if (i < PROF_MAX) s_prof_pc[i] = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#elif defined(__arm__)
    if (i < PROF_MAX) s_prof_pc[i] = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.arm_pc;
#endif
}
static void prof_dump(void) {
    extern char __executable_start;
    FILE *f = fopen(s_prof_out, "w");
    if (!f) return;
    int n = s_prof_n < PROF_MAX ? s_prof_n : PROF_MAX;
    for (int i = 0; i < n; i++) fprintf(f, "%lx %d\n", (unsigned long)(s_prof_pc[i] - (uintptr_t)&__executable_start), s_prof_tag[i]);
    fclose(f);
    /* the address map, to attribute samples outside the executable (base = __executable_start) */
    char mp[512]; snprintf(mp, sizeof mp, "%s.maps", s_prof_out);
    FILE *in = fopen("/proc/self/maps", "r"), *out = fopen(mp, "w");
    if (in && out) {
        fprintf(out, "base %lx\n", (unsigned long)(uintptr_t)&__executable_start);
        char line[512];
        while (fgets(line, sizeof line, in)) fputs(line, out);
    }
    if (in) fclose(in);
    if (out) fclose(out);
    fprintf(stderr, "[r3vita] profile: %d samples written to %s\n", n, s_prof_out);
}
static void prof_start(void) {
    s_prof_out = getenv("R3V_PROF");
    if (!s_prof_out) return;
    s_prof_pc = (uintptr_t *)malloc(sizeof(uintptr_t) * PROF_MAX);
    s_prof_tag = (uint8_t *)calloc(PROF_MAX, 1);
    s_prof_main = pthread_self();
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = prof_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    if (getenv("R3V_PROF_AFTER")) it.it_value.tv_sec = atoi(getenv("R3V_PROF_AFTER"));   /* seconds of CPU time first */
    if (!getenv("R3V_PROF_FRAME")) setitimer(ITIMER_PROF, &it, NULL);                  /* or from frame N on */
    atexit(prof_dump);
}
static void prof_frame(int frame) {
    static int at = -2;
    if (at == -2) at = s_prof_out && getenv("R3V_PROF_FRAME") ? atoi(getenv("R3V_PROF_FRAME")) : -1;
    if (frame != at) return;
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    setitimer(ITIMER_PROF, &it, NULL);
}
#else
static void prof_start(void) {}
static void prof_frame(int frame) { (void)frame; }
#endif

int main(int argc, char **argv) {
    prof_start();
    host_init(argc, argv);
    if (getenv("R3V_GXBENCH")) { void gx_bench(const char *); gx_bench(getenv("R3V_GXBENCH")); }
    if (getenv("R3V_GXREPLAY")) {               /* draw a frame dump from the Vita again */
        void gx_replay(const char *); void gc_hw_init(void); void gx_init(void);
        extern uint8_t *gk_mem;
        setenv("R3V_GX_THREAD", "0", 1);
        if (!gk_mem) gk_mem = (uint8_t *)calloc(1, 64 + 0x01800000 + 64) + 64;   /* gk_irq_flag in front */
        gc_hw_init(); gx_init();
        gx_replay(getenv("R3V_GXREPLAY"));
        return 0;
    }
    if (!s_disc) host_fatal("usage: %s disc.iso", argv[0]);
    if (!gc_boot(s_disc)) return 1;
    gc_run();
    return 0;
}

void host_busy(int on) { (void)on; }
