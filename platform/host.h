/* Platform interface implemented by each host (vita, sdl, headless). */
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GameCube controller state in SI report layout. */
enum {
    PAD_LEFT = 0x0001, PAD_RIGHT = 0x0002, PAD_DOWN = 0x0004, PAD_UP = 0x0008,
    PAD_Z = 0x0010, PAD_R = 0x0020, PAD_L = 0x0040,
    PAD_A = 0x0100, PAD_B = 0x0200, PAD_X = 0x0400, PAD_Y = 0x0800, PAD_START = 0x1000,
};
typedef struct {
    uint16_t buttons;
    uint8_t  stick_x, stick_y, c_x, c_y;   /* 0x80 = centre */
    uint8_t  trig_l, trig_r;
    uint8_t  connected;
} host_pad;

void     host_init(int argc, char **argv);
void     host_shutdown(void);
uint64_t host_time_us(void);
/* on = 1 while the game writes its memory card: the PS Vita blocks its PS
 * button (going to the home screen or closing the app then could lose the
 * save); 0 when the card file is written. No effect elsewhere. */
void host_busy(int on);
void     host_idle_wait(void);       /* the guest is idle: sleep briefly (about 0.1 ms) */
void     host_sleep_us(uint32_t us);
void     host_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void     host_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
/* A warning the player has to see before the game starts (lines end with NULL):
 * a screen on the Vita, the log elsewhere. */
void     host_warning_screen(const char *const *lines);
int      host_should_quit(void);

void     host_poll_pad(int port, host_pad *out);

/* RGBA8888 (R in the lowest byte) frame from the renderer. */
void     host_present(const uint32_t *pixels, int w, int h, int stride);

/* Optional GPU path (OpenGL ES 2). host_gl_init returns 0 when the host has
 * no GL; the runtime then renders in software and calls host_present. With
 * GL the runtime draws into its own framebuffers, then draws the frame into
 * the default framebuffer (host_gl_size) and calls host_gl_swap. GL may be
 * used from any guest thread (one at a time): the runtime calls
 * host_gl_acquire before using GL on a thread and host_gl_release before that
 * thread blocks. Hosts whose GL is not tied to threads make these no-ops. */
int      host_gl_init(void);
void     host_gl_size(int *w, int *h);
void     host_gl_acquire(void);
void     host_gl_release(void);
void     host_gl_swap(void);

/* Interleaved signed 16-bit stereo, host endian. */
void     host_audio_push(const int16_t *samples, int frames, int rate);

/* Executable memory for the translator (R3V_XLATE builds): host_exec_alloc
 * returns a block (or NULL when the host cannot run generated code) that the
 * runtime fills with host_exec_copy, which also makes the new code visible
 * to the CPU. */
void    *host_exec_alloc(size_t size);
void     host_exec_copy(void *dst, const void *src, size_t size);
/* start-up timings of guest RAM for the log (Vita; elsewhere nothing) */
void     host_membench(void);
/* CPU performance counters of the calling (game) thread, logged every few
 * seconds (Vita; elsewhere nothing) */
void     host_pmu_tick(uint64_t now_us);
/* the game's main thread, before it runs the game: pinned to its core (Vita) */
void     host_game_thread_setup(void);
/* per-thread run time, preemptions and core moves, for the log (Vita) */
void     host_sched_report(void);

/* Game data: the user's own disc image (ISO/GCM). */
const char *host_disc_path(void);
const char *host_save_dir(void);

typedef struct host_file host_file;
host_file *host_fopen(const char *path, int write);
int64_t    host_fsize(host_file *f);
int64_t    host_fread(host_file *f, uint64_t off, void *buf, uint32_t len);
int64_t    host_fwrite(host_file *f, uint64_t off, const void *buf, uint32_t len);
void       host_fclose(host_file *f);

/* Threads are used as coroutines: exactly one guest thread runs at a time. */
typedef struct host_thread host_thread;
typedef struct host_sema host_sema;
host_thread *host_thread_create(void (*fn)(void *), void *arg, uint32_t stack_size);
/* A helper thread (GX thread, vertex workers) that starts on CPU core n: it must
 * not start on the guest's core, where a spinning guest would keep it from ever
 * running (the Vita does not time-slice threads of equal priority). */
host_thread *host_helper_create(void (*fn)(void *), void *arg, uint32_t stack_size, int core);
/* the same at a higher priority than the guest and the other helpers (DSP thread) */
host_thread *host_helper_create_hi(void (*fn)(void *), void *arg, uint32_t stack_size, int core);
/* Vita: 1 when the fourth core (core 3) can run the application's threads
 * (a kernel plugin opened it); host_helper_create(..., 3) falls back to core 2 */
int host_core3_open(void);
/* 0 when nothing is written to a log (Vita: R3V_LOG=0, the default): the perf
 * reports are skipped then */
int host_log_on(void);
host_sema   *host_sema_create(int initial);
/* Keeps the calling thread on CPU core n (Vita: user cores 0-2; elsewhere a
 * no-op). Guest threads run on core 0, helper threads on the others. */
void         host_thread_pin(int core);
/* zeroed memory for the guest's main RAM: on the Vita physically contiguous
 * memory, which the system maps with large pages, so the game's accesses all
 * over its 24 MB don't keep missing the TLB (4 KB pages cover only 512 KB) */
void        *host_alloc_guest_ram(uint32_t size);
void         host_sema_wait(host_sema *s);
void         host_sema_post(host_sema *s);
/* Calls fn(arg) roughly every period_us on a background thread. */
void         host_timer_start(void (*fn)(void *), void *arg, uint32_t period_us);

#ifdef __cplusplus
}
#endif
