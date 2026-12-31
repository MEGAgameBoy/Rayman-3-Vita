/*
 * GameCube hardware register model.
 *
 * Written from public register documentation (YAGCD and libogc headers).
 * Devices are modelled at the level the Dolphin SDK libraries touch them:
 * PI interrupt controller, VI timing and retrace interrupts, SI controller
 * polling, EXI (RTC/SRAM, no memory card yet), DI disc reads from the user's
 * image, CP/PE status with an always-idle GPU, the write-gather pipe feeding
 * the GX decoder, and DSP/ARAM/AI stubs (audio is not implemented yet).
 */
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *gk_mem;
static uint8_t *s_aram;
static uint8_t s_lc[0x4000];              /* locked L1 cache, 0xE0000000 */
static uint64_t s_tb_base_us;
static uint64_t s_tb_offset;

#define LOG_ONCE(...) do { static int once_; if (!once_) { once_ = 1; host_log(__VA_ARGS__); } } while (0)

void gc_mem_init(void) {
    /* Unchecked accessors (SMR/SMW) mask addresses to 25 bits, so a stray
     * pointer can reach up to 32 MB. The desktop backs all of it; the Vita
     * keeps 24 MB (25 MB of physically contiguous memory is what is free) and
     * relies on the game never going past its 24 MB, as on the hardware. */
    /* 64 bytes in front of guest RAM: the interrupt flag (gk_irq_flag) is
     * the last word of them, alone in its cache line */
#ifdef __vita__
    uint8_t *base = (uint8_t *)host_alloc_guest_ram(64 + GK_MEM1_SIZE + 64);
#else
    uint8_t *base = (uint8_t *)host_alloc_guest_ram(64 + 0x02000000u + 64);
#endif
    s_aram = (uint8_t *)calloc(1, 16 << 20);
    if (!base || !s_aram) host_fatal("out of memory allocating guest RAM");
    gk_mem = base + 64;
    s_tb_base_us = host_time_us();
}

uint8_t *gc_aram(void) { return s_aram; }

uint64_t gc_tb_now(void) {
    uint64_t us = host_time_us() - s_tb_base_us;
#if GC_TB_HZ == 40500000
    return s_tb_offset + ((us * 81u) >> 1);              /* 40.5 ticks per us, no 64-bit division (slow on ARM) */
#else
    return s_tb_offset + us * (GC_TB_HZ / 1000000u) + (us * (GC_TB_HZ % 1000000u)) / 1000000u;
#endif
}

/* Interrupts were enabled again (MSR EE 0 -> 1). Before, this always asked for
 * a check at the next loop back-edge, i.e. a full hardware tick (clock read,
 * GX events, VI, sound): code that disables and restores interrupts in a loop
 * (the video player's wait for a free buffer does it every pass) ran a tick
 * per pass. Now only when an interrupt is pending, or a check found something
 * due while interrupts were off; the 1 ms timer covers the rest. */
static int s_irq_deferred;
uint32_t gc_pi_cause(void);
static uint32_t s_pi_mask;
static int s_kick_always = -1;             /* R3V_KICK_ALWAYS=1: the old behaviour (comparisons) */
void gc_kick(void) {
    if (GK_UNLIKELY(s_kick_always < 0)) s_kick_always = getenv("R3V_KICK_ALWAYS") && atoi(getenv("R3V_KICK_ALWAYS"));
    if (s_kick_always || s_irq_deferred || (gc_pi_cause() & s_pi_mask & 0xFFFF)) { s_irq_deferred = 0; gk_irq_flag = 1; }
}

static uint64_t s_dec_target;   /* TB value at which DEC reaches zero */
static int s_dec_armed;

static int s_trace = -1;
CPU *gc_current_cpu(void);
static void si_poll_tick(void);

/* ======================================================= PI (interrupts) */

static uint32_t s_pi_cause_src;           /* level sources from devices */
static uint32_t s_pi_fifo_base, s_pi_fifo_end, s_pi_fifo_wp;

void gc_raise(int cause, int on) {
    uint32_t bit = 1u << cause;
    uint32_t old = s_pi_cause_src;
    s_pi_cause_src = on ? (old | bit) : (old & ~bit);
    if (on && !(old & bit)) gc_kick();
}

uint32_t gc_pi_cause(void) { return s_pi_cause_src | (1u << 16); /* reset switch released */ }

void gc_fifo_flush(void);
uint32_t gc_pi_read(uint32_t off, int size) {
    (void)size;
    switch (off) {
    case 0x00: return gc_pi_cause();
    case 0x04: return s_pi_mask;
    case 0x0C: return s_pi_fifo_base;
    case 0x10: return s_pi_fifo_end;
    case 0x14: gc_fifo_flush(); return s_pi_fifo_wp;       /* includes buffered pipe writes (display list sizes) */
    case 0x2C: return 0x246500B1;      /* console revision (retail, HW2) */
    default: return 0;
    }
}

void gc_pi_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    switch (off) {
    case 0x00: if (v & (1u << IRQ_RSW)) gc_raise(IRQ_RSW, 0); break;
    case 0x04: s_pi_mask = v; gc_kick(); break;
    case 0x0C: gc_fifo_flush(); s_pi_fifo_base = v & 0x03FFFFE0u; break;
    case 0x10: gc_fifo_flush(); s_pi_fifo_end = v & 0x03FFFFE0u; break;
    case 0x14: gc_fifo_flush(); s_pi_fifo_wp = v & 0x03FFFFE0u; break;
    case 0x24: break;                    /* reset control */
    default: break;
    }
}

/* ===================================================== write-gather pipe */

static uint16_t s_cp[0x40];

/* Write-gather pipe. Bytes always land in the CPU FIFO in memory (PI FIFO
 * registers). The GPU only sees them when that FIFO is also the one the CP
 * reads (same base): GXBeginDisplayList points the CPU FIFO at the list
 * buffer instead, and those bytes must not be drawn until the list is called.
 *
 * Writes are collected in s_gp and handed over in chunks (gc_fifo_flush): the
 * game writes every vertex index and register value through the pipe, a few
 * hundred thousand writes per frame in 3D, so a write is only a byte-swapped
 * store here. Chunks go out when the buffer fills and at every point where the
 * game could look at the result: CP/PE reads, FIFO register changes, VI ticks,
 * thread switches and idle waits. */
/* time profile categories for runtime work on the game thread (see
 * gc_prof_report): the mark is switched while the runtime works and put back
 * after, so the time is not charged to the translated function that called */
extern uint32_t *gc_prof_counts; extern int gc_prof_n;
enum { PROF_IRQ, PROF_PIPE, PROF_HW, PROF_ICALL, PROF_NCAT };
#define PROF_IN(k) uint32_t prof_saved_ = 0; \
    if (gc_prof_counts) { prof_saved_ = ((volatile uint32_t *)gk_mem)[-10]; ((volatile uint32_t *)gk_mem)[-10] = (uint32_t)gc_prof_n + (k); }
#define PROF_OUT() do { if (gc_prof_counts) ((volatile uint32_t *)gk_mem)[-10] = prof_saved_; } while (0)

static uint32_t s_fifo_detached;
#define GP_CAP 16384
static uint8_t s_gp[GP_CAP + 16];
/* the write position is shared with the generated code, which appends pipe
 * stores inline (gekko.h, GK_GP_PUT) and calls gc_fifo_flush when it passes
 * the limit */
gk_gp_ptrs gk_gp = { s_gp, s_gp + GP_CAP };
uint32_t gk_gp_writes;                          /* stats: bytes through the pipe */

static void fifo_flush(void);
void gc_fifo_flush(void) {
    if (gk_gp_wp == s_gp) return;
    PROF_IN(PROF_PIPE);
    fifo_flush();
    PROF_OUT();
}
static void fifo_flush(void) {
    uint32_t n = (uint32_t)(gk_gp_wp - s_gp);
    if (!n) return;
    gk_gp_wp = s_gp;
    gk_gp_writes += n;
    /* mirror into the memory FIFO so pointer bookkeeping in the game stays sane */
    if (s_pi_fifo_end > s_pi_fifo_base) {
        uint32_t done = 0;
        while (done < n) {
            uint32_t room = s_pi_fifo_end - s_pi_fifo_wp, k = n - done;
            if (s_pi_fifo_wp >= s_pi_fifo_end) { s_pi_fifo_wp = s_pi_fifo_base; continue; }
            if (k > room) k = room;
            if ((s_pi_fifo_wp & 0x01FFFFFFu) + k <= GK_MEM1_SIZE) memcpy(gk_mem + (s_pi_fifo_wp & 0x01FFFFFFu), s_gp + done, k);
            s_pi_fifo_wp += k; done += k;
            if (s_pi_fifo_wp >= s_pi_fifo_end) s_pi_fifo_wp = s_pi_fifo_base;
        }
    }
    uint32_t cp_base = ((uint32_t)s_cp[0x22 / 2] << 16 | s_cp[0x20 / 2]) & 0x03FFFFE0u;
    if (s_pi_fifo_end > s_pi_fifo_base && cp_base && (s_pi_fifo_base & 0x03FFFFE0u) != cp_base) {
        if (!s_fifo_detached++) host_log("GX: CPU FIFO %08x is not the GPU FIFO %08x (display list?)", (unsigned)s_pi_fifo_base, (unsigned)cp_base);
        return;
    }
    gx_feed(s_gp, n);
}

void gc_fifo_write(uint32_t v, int size) {
    uint8_t *d = gk_gp_wp;
    if (size == 4) { uint32_t b = __builtin_bswap32(v); memcpy(d, &b, 4); }
    else if (size == 2) { uint16_t b = __builtin_bswap16((uint16_t)v); memcpy(d, &b, 2); }
    else *d = (uint8_t)v;
    gk_gp_wp = d + size;
    if (gk_gp_wp >= gk_gp_lim) gc_fifo_flush();
}

/* ============================================================= CP / PE */

static uint16_t s_pe_ctrl, s_pe_token;

uint32_t gk_cp_reads, gk_pe_reads, gk_idle_calls;   /* stats */
uint32_t gc_cp_read(uint32_t off, int size) {
    (void)size;
    gk_cp_reads++;
    gc_fifo_flush();
    off &= 0x7E;
    switch (off) {
    case 0x00: return 0x000C;             /* GP idle for reads and commands */
    case 0x30: case 0x32: return 0;       /* read-write distance: always drained */
    case 0x38: return s_cp[0x34 / 2];     /* read pointer follows write pointer */
    case 0x3A: return s_cp[0x36 / 2];
    default: return s_cp[off / 2];
    }
}

void gc_cp_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    gc_fifo_flush();
    off &= 0x7E;
    s_cp[off / 2] = (uint16_t)v;
    if (off == 0x04) gc_raise(IRQ_CP, 0);
}

/* The GPU signals token and finish only after processing earlier commands,
 * so on hardware their interrupts never overlap; the SDK's handlers rely on
 * that (each acknowledges by writing back what it read). Raising both at the
 * same instant would let one handler acknowledge the other's interrupt, so a
 * second PE interrupt waits until the first is acknowledged. */
static int s_pe_finish_queued, s_pe_token_queued;

static void pe_raise_finish(void) { s_pe_ctrl |= 8; gc_raise(IRQ_PE_FINISH, 1); }
static void pe_raise_token(void) { s_pe_ctrl |= 4; gc_raise(IRQ_PE_TOKEN, 1); }

void gc_pe_finish(void) {
    if (!(s_pe_ctrl & 2)) return;
    if (s_pe_ctrl & 4) s_pe_finish_queued = 1;
    else pe_raise_finish();
}

void gc_pe_token(uint16_t tok, int irq) {
    s_pe_token = tok;
    if (!irq || !(s_pe_ctrl & 1)) return;
    if (s_pe_ctrl & 8) s_pe_token_queued = 1;
    else pe_raise_token();
}

void gx_drain_events(void);
int gx_busy(void);
int gx_events_pending(void);
extern uint64_t gk_idle_us;
uint32_t gc_pe_read(uint32_t off, int size) {
    gk_pe_reads++;
    gc_fifo_flush();
    gx_drain_events();                      /* GX thread: signals it has sent so far */
    (void)size;
    switch (off & 0xFE) {
    case 0x0A: return s_pe_ctrl;
    case 0x0E: {
        /* The game waits for draw sync tokens by reading this register in a
         * loop. With the GX thread still working, sleep a little instead of
         * spinning (counted as idle), until it sends something or runs dry. */
        static uint16_t last;
        if (s_pe_token == last && gx_busy()) {
            uint64_t t0 = host_time_us();
            for (int n = 0; n < 200 && gx_busy() && !gx_events_pending(); n++) host_sleep_us(20);
            gk_idle_us += host_time_us() - t0;
            gx_drain_events();
        }
        last = s_pe_token;
        return s_pe_token;
    }
    default: return 0;
    }
}

void gc_pe_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    if ((off & 0xFE) == 0x0A) {
        if (v & 4) { s_pe_ctrl &= ~4; gc_raise(IRQ_PE_TOKEN, 0); }
        if (v & 8) { s_pe_ctrl &= ~8; gc_raise(IRQ_PE_FINISH, 0); }
        s_pe_ctrl = (uint16_t)((s_pe_ctrl & 0xC) | (v & 3));
        if (s_pe_finish_queued && !(s_pe_ctrl & 4) && (s_pe_ctrl & 2)) { s_pe_finish_queued = 0; pe_raise_finish(); }
        else if (s_pe_token_queued && !(s_pe_ctrl & 8) && (s_pe_ctrl & 1)) { s_pe_token_queued = 0; pe_raise_token(); }
    }
}

/* ================================================================== VI */

static uint16_t s_vi[0x40];
static uint64_t s_vi_field_start;
static uint32_t s_vi_fields;

static uint64_t vi_field_us(void) { return 1000000ull * GC_VI_HZ_DEN / GC_VI_HZ_NUM; }

static void vi_update_irq(void) {
    int on = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t hi = s_vi[(0x30 + 4 * i) / 2];
        if ((hi & 0x8000) && (hi & 0x1000)) on = 1;
    }
    gc_raise(IRQ_VI, on);
}

uint32_t gc_vi_xfb_addr(void);

/* Frame pacing (R3V_FPS_LIMIT, default 30; 60 = no limit). The game shows a frame at the next
 * screen refresh after finishing it: a frame that takes a little longer than
 * two refreshes (33 ms) waits for the third, and the game drops from 30 fps
 * straight to 20 (then 15). Its logic follows the clock, not the frame count,
 * so it does not need the refreshes to be regular: when the game has finished
 * a frame (the GX thread made its copy to the XFB) and is idle waiting, and at
 * least 1/limit s has passed since the last new frame was shown, the next
 * refresh comes at once instead of on the 60 Hz grid. 0 keeps the grid. */
static int s_fps_limit = -1;
static uint64_t s_limit_us, s_last_flip_us;
static uint32_t s_done_at_flip, s_vtx_at_flip;
uint32_t gc_vi_pulled;                      /* stats: refreshes brought forward */
extern uint32_t gx_frames_done;
static int s_in_idle;                       /* the game thread is in gk_idle (waiting) */
static int s_pace_old;                      /* R3V_PACE_OLD=1: the round-ten frame pacing (comparisons) */
static uint64_t s_last_field_us;            /* when the last refresh came */
static uint32_t s_pace_grace = 2;           /* R3V_PACE_GRACE: refreshes wait for a busy game up to this many times the limit */
/* R3V_FPS_LIMIT=auto: 30, and a steady 20 while the game cannot
 * keep 30 (frames that alternate between 1/30 and 1/20 s look worse than an
 * even 20). Down when half of the last 30 frames took longer than 36 ms; back
 * up when nine in ten of the last 60 were ready (the game waiting for its
 * refresh) within 30 ms. */
static int s_fps_auto;
static uint64_t s_idle_start_us, s_idle_exit_us;   /* the current idle stretch of the game thread */
static void fps_auto_frame(uint64_t interval, uint64_t ready) {
    static int n, slow, fit;
    if (!s_fps_auto) return;
    n++;
    if (s_fps_limit == 30) {
        slow += interval > 36000;
        if (n >= 30) { if (slow >= 15) { s_fps_limit = 20; host_log("frame pacing: 20 fps for now (heavy scene)"); } n = slow = fit = 0; }
    } else {
        fit += ready < 30000;
        if (n >= 60) { if (fit >= 54) { s_fps_limit = 30; host_log("frame pacing: back to 30 fps"); } n = slow = fit = 0; }
    }
    s_limit_us = 1000000u / (uint32_t)s_fps_limit - 300;
}
static void vi_pacing_init(void) {
    const char *e = getenv("R3V_FPS_LIMIT");
    s_fps_auto = e && !strcmp(e, "auto");
    s_fps_limit = !e || s_fps_auto ? 30 : atoi(e);
    if (s_fps_limit < 0) s_fps_limit = 0;
    if (s_fps_limit > 60) s_fps_limit = 60;
    s_limit_us = s_fps_limit ? 1000000u / (uint32_t)s_fps_limit - 300 : 0;
    s_pace_old = getenv("R3V_PACE_OLD") && atoi(getenv("R3V_PACE_OLD"));
    if (getenv("R3V_PACE_GRACE")) s_pace_grace = (uint32_t)atoi(getenv("R3V_PACE_GRACE"));
    if (s_fps_auto) host_log("frame pacing: auto (30 fps, a steady 20 in scenes too heavy for 30), frames shown when ready%s",
                             s_pace_old ? " (round-ten rule)" : "");
    else if (s_fps_limit) host_log("frame pacing: limit %d fps%s, frames shown when ready%s", s_fps_limit, e ? "" : " (the default)",
                                   s_pace_old ? " (round-ten rule)" : "");
    else host_log("frame pacing: off (60 Hz refresh, no limit)");
}
/* gk_idle: 1 when the next refresh should come now */
static uint32_t s_pull_why[6];
/* per frame (flip to flip): when the game first waited and when the GX thread
 * had finished drawing it, for the perf log's frame timeline */
uint32_t gc_tl_frames; uint64_t gc_tl_flip_us, gc_tl_game_us, gc_tl_gx_us;
static uint64_t s_tl_game, s_tl_gx;
uint32_t gc_pull_why(int i) { return s_pull_why[i]; }
static int s_vi_log_on = -1;
int gc_vi_pull(uint64_t now) {
    if (s_fps_limit < 0) vi_pacing_init();
    static int dbg = -1;
    if (dbg < 0) { dbg = getenv("R3V_PULL_DEBUG") != NULL; s_vi_log_on = getenv("R3V_VI_LOG") != NULL; }
    if (dbg) { static uint64_t t; if (now - t > 5000000) { t = now; host_log("pull: calls %u, no frame %u, limit %u, just %u, due %u",
        (unsigned)s_pull_why[0], (unsigned)s_pull_why[1], (unsigned)s_pull_why[2], (unsigned)s_pull_why[3], (unsigned)s_pull_why[4]); } }
    s_pull_why[0]++;
    if (!s_fps_limit || !s_vi_field_start) return 0;
    {   extern volatile int gc_rel_linked;
        if (gc_rel_linked) return 0; }                /* films keep the plain 60 Hz refresh */
    int gx_busy(void); extern uint32_t gx_vertices;
    int drawn = __atomic_load_n(&gx_vertices, __ATOMIC_ACQUIRE) != s_vtx_at_flip;
    if (s_last_flip_us && !s_tl_game) s_tl_game = now - s_last_flip_us + 1;
    if (s_last_flip_us && !s_tl_gx && drawn && !gx_busy()) s_tl_gx = now - s_last_flip_us + 1;
    if (dbg && s_vi_log_on) { static uint64_t lastlog; if (now - lastlog > 900) { lastlog = now;
        host_log("pull check at %llu: drawn %d busy %d, since flip %llu, since field %llu", (unsigned long long)now,
                 drawn, gx_busy(), (unsigned long long)(now - s_last_flip_us), (unsigned long long)(now - s_vi_field_start)); } }
    if (s_pace_old) {                                 /* round nine/ten: only once the GX thread had finished */
        int copied = __atomic_load_n(&gx_frames_done, __ATOMIC_ACQUIRE) != s_done_at_flip;
        if (!(copied || (drawn && !gx_busy()))) { s_pull_why[1]++; return 0; }
    }
    if (s_pace_old) {
        if (now - s_last_flip_us < s_limit_us) { s_pull_why[2]++; return 0; }
        if (now - s_vi_field_start < 2000) { s_pull_why[3]++; return 0; }
    } else {
        int pending = __atomic_load_n(&gx_frames_done, __ATOMIC_ACQUIRE) != s_done_at_flip;
        if (pending && now - s_last_flip_us < s_limit_us) { s_pull_why[2]++; return 0; }                    /* the limit */
        if (!pending && now - s_last_field_us < vi_field_us()) { s_pull_why[3]++; return 0; }               /* nothing new: 60 Hz grid */
        if (now - s_last_field_us < 2000) { s_pull_why[3]++; return 0; }                                     /* a refresh just came */
    }
    /* the game waits and the limit allows a frame: the refresh comes now */
    if (now - s_vi_field_start >= vi_field_us()) s_pull_why[4]++;                                            /* (was due anyway) */
    else { s_vi_field_start = now - vi_field_us(); gc_vi_pulled++; }
    return 1;
}

/* Widescreen. The game has a 16:9 option of its own (its flag at 805D873C),
 * but on its own it leaves the picture squeezed, text stretched and some
 * objects missing at the sides. With that option on, this applies the
 * corrections published for this version as "16:9 Aspect Ratio Fix" (RibShark,
 * Dolphin wiki): three scale factors set to 1 (and back to the game's values
 * when the option is turned off again), and the renderer shows the picture
 * 16:9 (the video player's films stay 4:3). R3V_WIDESCREEN: game (the default)
 * follows the game's option, 1 = always 16:9 (the option is kept on), 0 =
 * always 4:3 (the option is kept off). Only for GRHP41, and only if the values
 * found are the expected ones. */
int gc_widescreen;
static int s_ws_mode = -2;                  /* -1 follow the game, 0 always off, 1 always on; -2 not set up */
static int s_ws_ok, s_ws_last = -1;
/* R3V_PATCH=addr=value[,addr=value...] (hex, 32-bit words in guest RAM): held at
 * each video field, for trying values in the game's data (mods, analysis). */
static void patch_apply(void) {
    static int n = -1; static uint32_t a[32], v[32];
    if (n < 0) {
        n = 0;
        const char *e = getenv("R3V_PATCH");
        while (e && *e && n < 32) {
            char *end; unsigned long ad = strtoul(e, &end, 16);
            if (*end != '=') break;
            unsigned long va = strtoul(end + 1, &end, 16);
            if (ad >= 0x80000000ul && ad < 0x81800000ul && !(ad & 3)) { a[n] = (uint32_t)ad; v[n] = (uint32_t)va; n++; }
            e = *end == ',' ? end + 1 : end;
        }
        if (n) host_log("patch: %d words held (R3V_PATCH)", n);
    }
    for (int i = 0; i < n; i++) MW32(a[i], v[i]);
    /* R3V_GOTO=frame:Name[,frame:Name...] (tests): from that frame on, once, ask the
     * engine for another level (engine mode 6, "change level", and the next level's name) */
    static const char *g; static int g_init;
    if (!g_init) { g_init = 1; g = getenv("R3V_GOTO"); }
    if (g && *g) {
        extern uint32_t gx_frame_count;
        const char *c = strchr(g, ':');
        if (!c) { g = NULL; return; }
        if ((int)gx_frame_count >= atoi(g) && MR8(0x803E712Cu) == 9) {
            int k = 0;
            for (c++; *c && *c != ',' && k < 29; c++, k++) MW8(0x803E714Bu + (uint32_t)k, (uint8_t)*c);
            for (; k < 30; k++) MW8(0x803E714Bu + (uint32_t)k, 0);
            MW8(0x803E712Cu, 6);
            host_log("level: %s", g);
            g = *c == ',' ? c + 1 : NULL;
        }
    }
}

static void ws_apply(void) {
    if (s_ws_mode == -2) {
        const char *e = getenv("R3V_WIDESCREEN");
        s_ws_mode = !e || !*e || !strcmp(e, "game") ? -1 : atoi(e) != 0;
        char id[7]; gc_disc_game_id(id);
        s_ws_ok = !strcmp(id, "GRHP41") && MR32(0x805D9F70u) == 0x3F400000u && MR32(0x805DADB8u) == 0x3F400000u &&
                  MR32(0x805DAE98u) == 0x3FA66666u;
        if (!s_ws_ok) host_log("widescreen: not available for this version of the game");
        else host_log("widescreen: %s", s_ws_mode < 0 ? "follows the game's screen option" : s_ws_mode ? "always on (16:9)" : "always off (4:3)");
    }
    if (!s_ws_ok) { gc_widescreen = 0; return; }
    if (s_ws_mode >= 0) MW32(0x805D873Cu, (uint32_t)s_ws_mode);        /* the game's own option, held */
    int on = MR32(0x805D873Cu) == 1;
    if (on) { MW32(0x805D9F70u, 0x3F800000u); MW32(0x805DADB8u, 0x3F800000u); MW32(0x805DAE98u, 0x3F800000u); }
    else if (s_ws_last == 1) { MW32(0x805D9F70u, 0x3F400000u); MW32(0x805DADB8u, 0x3F400000u); MW32(0x805DAE98u, 0x3FA66666u); }
    if (on != s_ws_last && s_ws_last >= 0) host_log("widescreen: %s (the game's option)", on ? "16:9" : "4:3");
    s_ws_last = on;
    gc_widescreen = on;
}

void gc_vi_tick(uint64_t now) {
    if (!s_vi_field_start) s_vi_field_start = now;
    if (now - s_vi_field_start < vi_field_us()) return;
    /* the limit: after a new frame is shown, the next refresh waits until
     * 1/limit s has passed, so the game cannot show frames faster (its logic
     * follows the clock, it only runs fewer frames). Not while the video player
     * is loaded: films keep their own timing. */
    if (s_fps_limit < 0) vi_pacing_init();
    { extern volatile int gc_rel_linked;
      if (s_fps_limit > 0 && s_fps_limit < 60 && !gc_rel_linked && !s_pace_old) {
          /* This game waits for one refresh, then copies the frame it drew and
           * sets it as the next frame buffer, which the following refresh
           * shows. So the refresh that shows a frame is also the one that
           * starts the next: it should come when the game has finished
           * drawing and waits for it, and no sooner than 1/limit s after the
           * previous one. A refresh that came while the game was still
           * drawing showed the frame in the middle of the next one, and the
           * limit then counted from there: frames that took a little over
           * 1/30 s took 1/20 s (round ten's device log). While the game
           * works, refreshes wait (up to twice the limit, in case it polls
           * the refresh count without waiting). A refresh with no new frame
           * to show (the last copy was shown already) is not held by the
           * limit: it comes when the game waits, on the 60 Hz grid. */
          int pending = __atomic_load_n(&gx_frames_done, __ATOMIC_ACQUIRE) != s_done_at_flip;   /* a new frame to show */
          if (pending && now - s_last_flip_us < s_limit_us) return;
          if (!s_in_idle && now - s_last_field_us < s_pace_grace * s_limit_us) return;
      } else if (s_fps_limit > 0 && s_fps_limit < 60 && !gc_rel_linked && now - s_last_flip_us < s_limit_us) return; }
    s_vi_field_start += vi_field_us();
    if (now - s_vi_field_start > (s_pace_old ? 4 : 1) * vi_field_us()) s_vi_field_start = now;   /* fell behind (no burst of refreshes) */
    s_last_field_us = now;
    s_vi_fields++;
    ws_apply();
    patch_apply();
    { static int tl = -1; if (tl < 0) tl = getenv("R3V_VI_LOG") != NULL; if (tl) host_log("VI field %u at %llu us", (unsigned)s_vi_fields, (unsigned long long)now); }
    gc_fifo_flush();
    if ((s_vi_fields & 15) == 0) gx_perf_report();
    si_poll_tick();
    {   /* displayed frame buffer: PICCONF (0x48) words per line, VTR (0x00) active lines */
        int wpl = (s_vi[0x48 / 2] >> 8) & 0x7F, std = s_vi[0x48 / 2] & 0xFF;
        int acv = (s_vi[0x00 / 2] >> 4) & 0x3FF;
        int interlaced = !(s_vi[0x02 / 2] & 0x4);
        int width = wpl ? wpl * 16 : 640;
        uint32_t stride = std ? (uint32_t)std * 32 : (uint32_t)width * 2;
        int height = acv ? acv : 240;
        uint32_t bottom = ((((uint32_t)s_vi[0x24 / 2] << 16) | s_vi[0x26 / 2]) & 0x00FFFFFFu) << ((s_vi[0x24 / 2] & 0x1000) ? 5 : 0);
        uint32_t top = gc_vi_xfb_addr();
        if (interlaced && stride >= (uint32_t)width * 4 && bottom == top + stride / 2) { stride /= 2; height *= 2; }
        gx_vi_field(top, width, height, stride);
    }
    for (int i = 0; i < 4; i++) {
        uint16_t *hi = &s_vi[(0x30 + 4 * i) / 2];
        if (*hi & 0x1000) *hi |= 0x8000;
    }
    vi_update_irq();
}

uint32_t gc_vi_read(uint32_t off, int size) {
    if (size == 4) return (gc_vi_read(off, 2) << 16) | gc_vi_read(off + 2, 2);
    off &= 0x7E;
    if (off == 0x2C) {                    /* current vertical line */
        uint64_t t = host_time_us() - s_vi_field_start;
        uint32_t line = (uint32_t)(t * 263 / vi_field_us()) + 1;
        return line > 263 ? 263 : line;
    }
    if (off == 0x2E) return 1;            /* horizontal position */
    if (off == 0x6E) return 0;            /* VI clock: 27 MHz */
    return s_vi[off / 2];
}

void gc_vi_write(uint32_t off, uint32_t v, int size) {
    if (size == 4) { gc_vi_write(off, v >> 16, 2); gc_vi_write(off + 2, v & 0xFFFF, 2); return; }
    off &= 0x7E;
    if (off == 0x1E && s_vi[0x1E / 2] != (uint16_t)v) {   /* a new frame buffer: once per game frame */
        {   /* frame timeline stats: when the game and the GX thread finished, relative to the last flip */
            uint64_t now = host_time_us();
            if (s_last_flip_us && now - s_last_flip_us < 200000) {
                {   extern volatile int gc_rel_linked;
                    uint64_t ready = s_idle_start_us > s_last_flip_us ? s_idle_start_us - s_last_flip_us : now - s_last_flip_us;   /* the game's last wait began */
                    if (!gc_rel_linked && !s_pace_old) fps_auto_frame(now - s_last_flip_us, ready); }
                gc_tl_frames++; gc_tl_flip_us += now - s_last_flip_us;
                gc_tl_game_us += s_tl_game ? s_tl_game : now - s_last_flip_us;
                gc_tl_gx_us += s_tl_gx ? s_tl_gx : now - s_last_flip_us;
            }
            s_tl_game = s_tl_gx = 0;
        }
        s_last_flip_us = host_time_us();
        s_done_at_flip = __atomic_load_n(&gx_frames_done, __ATOMIC_ACQUIRE);
        { extern uint32_t gx_vertices; s_vtx_at_flip = __atomic_load_n(&gx_vertices, __ATOMIC_ACQUIRE); }
        static int slow = -1;                  /* R3V_GAME_SLOW=us: make every game frame longer (timing tests) */
        if (slow < 0) slow = getenv("R3V_GAME_SLOW") ? atoi(getenv("R3V_GAME_SLOW")) : 0;
        if (slow) { uint64_t t = host_time_us(); while (host_time_us() - t < (uint64_t)slow) { } }
        if (getenv("R3V_VI_LOG")) host_log("VI: frame buffer %04x at field %u, %llu us", (unsigned)v, (unsigned)s_vi_fields, (unsigned long long)host_time_us());
    }
    s_vi[off / 2] = (uint16_t)v;
    if (off >= 0x30 && off < 0x40) vi_update_irq();
}

uint32_t gc_vi_xfb_addr(void) {
    uint32_t top = ((uint32_t)s_vi[0x1C / 2] << 16) | s_vi[0x1E / 2];
    uint32_t a = top & 0x00FFFFFFu;
    if (top & 0x10000000u) a <<= 5;
    return a;
}

/* ================================================================== SI */

static uint32_t s_si_out[4], s_si_poll, s_si_comcsr, s_si_sr, s_si_exilk;
static uint8_t  s_si_buf[128];
static uint32_t s_si_rdst;      /* per-channel "new polled data" (bit c = channel c) */

/* SI interrupt: transfer complete (TCINT & TCINTMSK) or polled data ready
 * (RDSTINT & RDSTINTMSK). RDSTINT reads as set while any channel has unread
 * polled data. */
static void si_update_irq(void) {
    int tc = (s_si_comcsr & 0x80000000u) && (s_si_comcsr & 0x40000000u);
    int rd = s_si_rdst && (s_si_comcsr & 0x08000000u);
    gc_raise(IRQ_SI, tc || rd);
}

/* The host pads are read once per video field and cached: the game reads the
 * SI buffers and probes empty ports hundreds of times a second, and on the
 * Vita every host read is two system calls. */
static host_pad s_pad[4];
static int s_pad_valid;
static void pad_refresh(void) {
    for (int ch = 0; ch < 4; ch++) { memset(&s_pad[ch], 0, sizeof s_pad[ch]); host_poll_pad(ch, &s_pad[ch]); }
    s_pad_valid = 1;
}
static const host_pad *pad_get(int ch) { if (!s_pad_valid) pad_refresh(); return &s_pad[ch & 3]; }

/* Called once per video field: channels enabled in SIPOLL get new data. */
static void si_poll_tick(void) {
    pad_refresh();
    for (int ch = 0; ch < 4; ch++) {
        if (!(s_si_poll & (0x80u >> ch))) continue;
        if (s_pad[ch].connected) s_si_rdst |= 1u << ch;
    }
    si_update_irq();
}

static void si_pad_report(int ch, uint32_t *hi, uint32_t *lo) {
    host_pad p = *pad_get(ch);
    if (!p.connected) { *hi = 0x80000000u; *lo = 0; return; }   /* error: no response */
    uint32_t btn = (uint32_t)p.buttons | 0x0080u;                  /* "use origin" bit */
    *hi = (btn << 16) | ((uint32_t)p.stick_x << 8) | p.stick_y;
    *lo = ((uint32_t)p.c_x << 24) | ((uint32_t)p.c_y << 16) | ((uint32_t)p.trig_l << 8) | p.trig_r;
}

static void si_transfer(void) {
    int ch = (int)((s_si_comcsr >> 1) & 3);
    uint8_t cmd = s_si_buf[0];
    {   static int lg = -1; static int n; if (lg < 0) lg = getenv("R3V_SI_LOG") ? atoi(getenv("R3V_SI_LOG")) : 0;
        if (lg && n < lg) { n++; host_log("SI transfer ch %d cmd %02x len out %u in %u at field %u", ch, cmd, (unsigned)((s_si_comcsr >> 16) & 0x7F), (unsigned)((s_si_comcsr >> 8) & 0x7F), (unsigned)s_vi_fields); } }
    const host_pad *pp = pad_get(ch);
    if (!pp->connected) {
        s_si_sr |= 0x08u << (8 * (3 - ch));                        /* no response */
        s_si_comcsr |= 0x20000000u;                                /* COMERR */
    } else {
        switch (cmd) {
        case 0x00: case 0xFF:                                      /* type / reset */
            s_si_buf[0] = 0x09; s_si_buf[1] = 0x00; s_si_buf[2] = 0x00;
            break;
        case 0x41: case 0x42: {                                    /* origin / calibrate */
            uint8_t r[10] = { 0x00, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00, 0x00, 0x02, 0x02 };
            memcpy(s_si_buf, r, 10);
            break;
        }
        case 0x40: default: {
            uint32_t hi, lo; si_pad_report(ch, &hi, &lo);
            for (int i = 0; i < 4; i++) { s_si_buf[i] = (uint8_t)(hi >> (24 - 8 * i)); s_si_buf[4 + i] = (uint8_t)(lo >> (24 - 8 * i)); }
            break;
        }
        }
        s_si_comcsr &= ~0x20000000u;
    }
    s_si_comcsr &= ~1u;                                            /* TSTART done */
    s_si_comcsr |= 0x80000000u;                                    /* TCINT */
    si_update_irq();
}

uint32_t gc_si_read(uint32_t off, int size) {
    (void)size;
    if (off >= 0x80 && off < 0x100) {
        uint32_t o = off - 0x80;
        return ((uint32_t)s_si_buf[o] << 24) | ((uint32_t)s_si_buf[o + 1] << 16) |
               ((uint32_t)s_si_buf[o + 2] << 8) | s_si_buf[o + 3];
    }
    if (off < 0x30) {
        int ch = (int)(off / 12), reg = (int)(off % 12);
        if (reg == 0) return s_si_out[ch];
        uint32_t hi, lo; si_pad_report(ch, &hi, &lo);
        if (reg == 4 && (s_si_rdst & (1u << ch))) {       /* reading the buffer consumes the poll */
            s_si_rdst &= ~(1u << ch);
            si_update_irq();
        }
        return reg == 4 ? hi : lo;
    }
    switch (off) {
    case 0x30: return s_si_poll;
    case 0x34: return s_si_comcsr | (s_si_rdst ? 0x10000000u : 0);   /* RDSTINT */
    case 0x38: {                                   /* RDST bits per channel (ch0 = bit 29) */
        uint32_t rd = 0;
        for (int ch = 0; ch < 4; ch++) if (s_si_rdst & (1u << ch)) rd |= 0x20000000u >> (8 * ch);
        return s_si_sr | rd;
    }
    case 0x3C: return s_si_exilk;
    default: return 0;
    }
}

void gc_si_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    if (off >= 0x80 && off < 0x100) {
        uint32_t o = off - 0x80;
        for (int i = 0; i < 4; i++) s_si_buf[o + i] = (uint8_t)(v >> (24 - 8 * i));
        return;
    }
    if (off < 0x30) { if (off % 12 == 0) s_si_out[off / 12] = v; return; }
    switch (off) {
    case 0x30: s_si_poll = v; break;
    case 0x34:
        if (v & 0x80000000u) s_si_comcsr &= ~0x80000000u;        /* ack TCINT */
        s_si_comcsr = (s_si_comcsr & 0x80000000u) | (v & 0x6FFFFFFFu);   /* RDSTINT is read-only */
        if (v & 1) si_transfer();
        si_update_irq();
        break;
    case 0x38: s_si_sr &= ~(v & 0x0F0F0F0Fu); break;
    case 0x3C: s_si_exilk = v; break;
    default: break;
    }
}

/* ================================================================= EXI */

typedef struct { uint32_t csr, mar, len, cr, data; uint32_t cmd; int phase; } exi_ch;
static exi_ch s_exi[3];

/* EXI interrupt line: any channel with EXIINT, TCINT or EXTINT set and its
 * mask bit enabled. Re-evaluated whenever a status or mask bit changes, so an
 * interrupt that arrives while masked fires once the mask is enabled, and an
 * acknowledgement on one channel does not drop another channel's interrupt. */
static void exi_update_irq(void) {
    int on = 0;
    for (int i = 0; i < 3; i++) {
        uint32_t c = s_exi[i].csr;
        if (((c & 0x2) && (c & 0x1)) || ((c & 0x8) && (c & 0x4)) || ((c & 0x800) && (c & 0x400))) on = 1;
    }
    gc_raise(IRQ_EXI, on);
}
static uint8_t s_sram[64];

/* SRAM layout (OSSram + OSSramEx): 0x00 checksum, 0x02 inverse checksum,
 * 0x0C counter bias, 0x10 display offset, 0x11 ntd, 0x12 language, 0x13 flags,
 * 0x14 flash IDs of the two card slots (12 bytes each), 0x3A their checksums.
 * The card library checks flashIDCheckSum == ~sum(flashID) when it finds an
 * already-unlocked card, so the zero IDs need checksums 0xFF. */
static void sram_init(void) {
    memset(s_sram, 0, sizeof s_sram);
    s_sram[0x0C] = 0xFF; s_sram[0x0D] = 0xFF; s_sram[0x0E] = 0xFF; s_sram[0x0F] = 0x40; /* counter bias */
    s_sram[0x11] = 0x00;              /* ntd */
    s_sram[0x12] = 0x00;              /* language: English */
    s_sram[0x13] = 0x2C;              /* flags: stereo, IPL setup done */
    s_sram[0x3A] = 0xFF;              /* flash ID checksums (IDs are zero) */
    s_sram[0x3B] = 0xFF;
    /* checksums over 0x0C..0x13 as 16-bit words */
    uint16_t c1 = 0, c2 = 0;
    for (int i = 0x0C; i < 0x14; i += 2) {
        uint16_t w = (uint16_t)(s_sram[i] << 8 | s_sram[i + 1]);
        c1 += w; c2 += (uint16_t)~w;
    }
    s_sram[0] = (uint8_t)(c1 >> 8); s_sram[1] = (uint8_t)c1;
    s_sram[2] = (uint8_t)(c2 >> 8); s_sram[3] = (uint8_t)c2;
}

static uint32_t rtc_seconds(void) {
    return 0x2F000000u + (uint32_t)(host_time_us() / 1000000u);
}

/* ---- the I/O thread: disc reads and memory card writes off the game thread.
 * On the GameCube a disc read is a DMA the drive does while the game goes on;
 * here it was a file read on the game thread, and when the Vita's memory card
 * was slow to answer (a few times a minute, 50-400 ms) the whole game stopped
 * for it (round 26's log: "game thread blocked reading 8.4%" with 9 reads).
 * Now the read runs on this thread and the drive's interrupt comes when it is
 * done (R3V_DISC_ASYNC=0: on the game thread, as before). The memory card's
 * changes are written to its file here too. */
static host_sema *s_io_wake;
static volatile int s_io_di_req, s_io_di_done;
static struct { uint64_t off; uint32_t len, mar; } s_io_di;
static volatile int s_io_card_req;
static struct { host_file *file; uint32_t off, len; uint8_t *buf; } s_io_card;
static int s_disc_async = -1;
uint64_t gc_disc_us, gc_disc_bytes, gc_disc_max_us;     /* stats: time reading the disc image, longest read */
uint32_t gc_disc_reads;
uint64_t gc_card_write_us, gc_card_write_max_us;
static void io_main(void *arg) {
    (void)arg;
    for (;;) {
        host_sema_wait(s_io_wake);
        if (__atomic_load_n(&s_io_di_req, __ATOMIC_ACQUIRE)) {
            static int delay = -1;               /* R3V_DISC_DELAY=ms: a slow disc (tests; the Vita's memory card takes 2-20 ms, at times far more) */
            if (delay < 0) delay = getenv("R3V_DISC_DELAY") ? atoi(getenv("R3V_DISC_DELAY")) : 0;
            if (delay) host_sleep_us((uint32_t)delay * 1000);
            uint64_t t0 = host_time_us();
            if (!gc_disc_read(s_io_di.off, gk_mem + s_io_di.mar, s_io_di.len))
                host_log("DI: read failed off=%llx len=%x", (unsigned long long)s_io_di.off, (unsigned)s_io_di.len);
            uint64_t t = host_time_us() - t0;
            gc_disc_us += t; if (t > gc_disc_max_us) gc_disc_max_us = t;
            __atomic_store_n(&s_io_di_req, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&s_io_di_done, 1, __ATOMIC_RELEASE);
            gk_irq_flag = 1;                     /* the game thread finishes the command (gc_tick) */
        }
        if (__atomic_load_n(&s_io_card_req, __ATOMIC_ACQUIRE)) {
            uint64_t t0 = host_time_us();
            if (host_fwrite(s_io_card.file, s_io_card.off, s_io_card.buf, s_io_card.len) != (int64_t)s_io_card.len)
                host_log("memory card: writing the card file failed (offset %x, %u bytes)", (unsigned)s_io_card.off, (unsigned)s_io_card.len);
            uint64_t t = host_time_us() - t0;
            gc_card_write_us += t; if (t > gc_card_write_max_us) gc_card_write_max_us = t;
            __atomic_store_n(&s_io_card_req, 0, __ATOMIC_RELEASE);
        }
    }
}
static int io_start(void) {
    if (s_disc_async < 0) {
        const char *e = getenv("R3V_DISC_ASYNC");
        s_disc_async = !e || atoi(e) != 0;
        if (s_disc_async) {
            s_io_wake = host_sema_create(0);
            host_helper_create(io_main, NULL, 64 * 1024, host_core3_open() ? 3 : 2);
        }
    }
    return s_disc_async;
}

/* ---- memory card (EXI channel 0 = slot A, channel 1 = slot B; device 0)
 * Command set as used by the SDK's CARD library: 0x00 ID, 0x83 status,
 * 0x89 clear status, 0x81 interrupt enable, 0x52 read array (address in 4
 * bytes, then 4 latency bytes), 0xF2 page program (128-byte pages), 0xF1
 * sector erase (8 KB), 0xF4 chip erase. The card reports itself already
 * unlocked and ready (status 0x41), so the SDK skips its DSP-assisted unlock.
 * Backed by a 512 KB image file (59-block card, ID 4 = 4 Mbit), written back
 * after every program/erase. A new (or never formatted) card image is
 * formatted the way the SDK's CARDFormat does it, as Dolphin does too. */
#define CARD_SIZE (512u * 1024u)
#define CARD_SECTOR 0x2000u
typedef struct {
    int present;
    uint8_t *data;
    host_file *file;
    uint8_t cmd[8];
    int cmdlen;
    int nwritten;         /* bytes written in this select, after the command */
    uint32_t addr;
    int int_enabled;
    int dirty;
    uint32_t dlo, dhi;    /* changed bytes not yet in the file */
    uint64_t dtime;       /* when they last changed */
    uint64_t atime;       /* the last command of any kind */
    uint8_t *wbuf;        /* copy of the changes being written (I/O thread) */
} mcard;
static int s_card_busy;   /* the PS button is blocked: a save is going on */
static mcard s_card[2];

static void be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static void card_checksum(const uint8_t *p, int len, uint8_t *out) {
    uint16_t c = 0, ci = 0;
    for (int i = 0; i + 1 < len; i += 2) { uint16_t w = (uint16_t)(p[i] << 8 | p[i + 1]); c += w; ci += (uint16_t)~w; }
    if (c == 0xFFFF) c = 0;
    if (ci == 0xFFFF) ci = 0;
    be16(out, c); be16(out + 2, ci);
}

/* Header (block 0), two directories (1, 2) and two block maps (3, 4), as
 * CARDFormat writes them for flash ID 0, format time 0 and ANSI encoding. */
static void card_format(uint8_t *d) {
    memset(d, 0xFF, CARD_SIZE);
    uint8_t *h = d;
    int64_t rnd = 0;                                    /* format time */
    for (int i = 0; i < 12; i++) {
        rnd = (rnd * 1103515245 + 12345) >> 16;
        h[i] = (uint8_t)(0 + rnd);                      /* flashID[i] + rand */
        rnd = ((rnd * 1103515245 + 12345) >> 16) & 0x7FFF;
    }
    memset(h + 12, 0, 8);                               /* format time */
    memcpy(h + 20, s_sram + 0x0C, 4);                   /* counter bias */
    memset(h + 24, 0, 4); h[27] = s_sram[0x12];         /* language */
    memset(h + 28, 0, 4);                               /* VI DTV status */
    be16(h + 0x20, 0);                                  /* device ID */
    be16(h + 0x22, 4);                                  /* size in Mbit */
    be16(h + 0x24, 0);                                  /* encoding: ANSI */
    card_checksum(h, 0x1FC, h + 0x1FC);
    for (int i = 0; i < 2; i++) {                       /* directories: all entries free */
        uint8_t *dir = d + (1 + i) * CARD_SECTOR;
        be16(dir + 0x1FFA, (uint16_t)i);                /* update counter */
        card_checksum(dir, 0x1FFC, dir + 0x1FFC);
    }
    for (int i = 0; i < 2; i++) {                       /* block maps: 59 free blocks */
        uint8_t *bat = d + (3 + i) * CARD_SECTOR;
        memset(bat, 0, CARD_SECTOR);
        be16(bat + 4, (uint16_t)i);                     /* update counter */
        be16(bat + 6, (uint16_t)(CARD_SIZE / CARD_SECTOR - 5));
        be16(bat + 8, 4);                               /* last allocated block */
        card_checksum(bat + 4, 0x1FFC, bat);
    }
}

static int card_is_blank(const uint8_t *d) {
    for (uint32_t i = 0; i < 5 * CARD_SECTOR; i++) if (d[i] != 0xFF) return 0;
    return 1;
}

/* A card left by an interrupted save (see card_mark): of the two copies of the
 * directory (sectors 1, 2) and of the allocation table (3, 4) one has a bad
 * checksum. The card library is meant to fall back on the good copy, but this
 * game calls the card corrupted. Put the good copy over the bad one. */
static int card_block_ok(const uint8_t *b, int bat) {
    uint8_t ck[4];
    if (bat) { card_checksum(b + 4, 0x1FFC, ck); return !memcmp(ck, b, 4); }
    card_checksum(b, 0x1FFC, ck); return !memcmp(ck, b + 0x1FFC, 4);
}
static int card_repair(uint8_t *d) {
    int fixed = 0;
    for (int bat = 0; bat < 2; bat++) {
        uint8_t *a = d + (bat ? 3 : 1) * CARD_SECTOR, *b = a + CARD_SECTOR;
        int oa = card_block_ok(a, bat), ob = card_block_ok(b, bat);
        if (oa && !ob) { memcpy(b, a, CARD_SECTOR); fixed = 1; }
        else if (ob && !oa) { memcpy(a, b, CARD_SECTOR); fixed = 1; }
    }
    return fixed;
}

static void card_init(int slot) {
    mcard *c = &s_card[slot];
    const char *off = getenv(slot == 0 ? "R3V_NO_CARD_A" : "R3V_CARD_B");
    c->present = slot == 0 ? !(off && *off == '1') : (off && *off == '1');
    if (!c->present) return;
    c->data = (uint8_t *)malloc(CARD_SIZE);
    memset(c->data, 0xFF, CARD_SIZE);
    char path[512];
    snprintf(path, sizeof path, "%s/MemoryCard%c.raw", host_save_dir() ? host_save_dir() : ".", 'A' + slot);
    c->file = host_fopen(path, 1);
    if (c->file && host_fsize(c->file) >= (int64_t)CARD_SIZE) host_fread(c->file, 0, c->data, CARD_SIZE);
    if (card_is_blank(c->data)) {
        card_format(c->data);
        if (c->file) host_fwrite(c->file, 0, c->data, CARD_SIZE);
        host_log("memory card %c: formatted a new card", 'A' + slot);
    } else if (card_repair(c->data)) {
        if (c->file) host_fwrite(c->file, 0, c->data, 5 * CARD_SECTOR);
        host_log("memory card %c: a directory or allocation table copy was half written (an interrupted save); restored it from the other copy", 'A' + slot);
    }
    host_log("memory card %c: %s%s", 'A' + slot, path, c->file ? "" : " (cannot open: changes not saved)");
}

/* The card image file is written lazily: a save is hundreds of 128-byte page
 * programs, and writing the whole 512 KB image after each one (as before) took
 * long enough on the Vita's memory card that the game's card library ran out of
 * time in the middle of a save and left the card half written ("corrupted").
 * The changed range goes to the file once the card has been quiet for 0.3 s
 * (gc_card_flush, from the video refresh), in one write. */
/* The PS button stays blocked from the first change until the card has been
 * quiet for 2 s and everything is in the file: a save is many steps, and the
 * gaps between them could be longer than 0.3 s (the button came back in the
 * middle of a save). The file is written on the I/O thread (a write could
 * take tens of ms on the game thread). */
static void card_mark(mcard *c, uint32_t lo, uint32_t n) {
    if (lo >= CARD_SIZE) return;
    uint32_t hi = lo + n > CARD_SIZE ? CARD_SIZE : lo + n;
    if (!c->dirty) { c->dlo = lo; c->dhi = hi; }
    else { if (lo < c->dlo) c->dlo = lo; if (hi > c->dhi) c->dhi = hi; }
    if (!s_card_busy) { s_card_busy = 1; host_busy(1); }
    c->dirty = 1;
    c->dtime = c->atime = host_time_us();
}
static void card_flush(mcard *c, int now) {
    if (!c->dirty) return;
    if (c->file) {
        while (__atomic_load_n(&s_io_card_req, __ATOMIC_ACQUIRE)) host_sleep_us(500);   /* the last write first */
        if (!now && io_start()) {
            if (!c->wbuf) c->wbuf = (uint8_t *)malloc(CARD_SIZE);
            memcpy(c->wbuf, c->data + c->dlo, c->dhi - c->dlo);
            s_io_card.file = c->file; s_io_card.off = c->dlo; s_io_card.len = c->dhi - c->dlo; s_io_card.buf = c->wbuf;
            __atomic_store_n(&s_io_card_req, 1, __ATOMIC_RELEASE);
            host_sema_post(s_io_wake);
        } else if (host_fwrite(c->file, c->dlo, c->data + c->dlo, c->dhi - c->dlo) != (int64_t)(c->dhi - c->dlo))
            host_log("memory card: writing the card file failed");
    }
    c->dirty = 0;
}
void gc_card_flush(int force) {
    uint64_t now = host_time_us();
    for (int i = 0; i < 2; i++) {
        mcard *c = &s_card[i];
        if (c->dirty && (force || now - c->dtime > 300000)) card_flush(c, force);
    }
    if (force) while (__atomic_load_n(&s_io_card_req, __ATOMIC_ACQUIRE)) host_sleep_us(500);
    if (s_card_busy && !s_card[0].dirty && !s_card[1].dirty && !__atomic_load_n(&s_io_card_req, __ATOMIC_ACQUIRE) &&
        (force || (now - s_card[0].atime > 2000000 && now - s_card[1].atime > 2000000))) {
        s_card_busy = 0;
        host_busy(0);                           /* the PS button again */
    }
}

static uint32_t card_cmd_addr(const mcard *c) {
    return ((uint32_t)(c->cmd[1] & 0x7F) << 17) | ((uint32_t)c->cmd[2] << 9) |
           ((uint32_t)(c->cmd[3] & 3) << 7) | (c->cmd[4] & 0x7F);
}

static void card_write_bytes(mcard *c, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (c->cmdlen < 5 && (c->cmdlen == 0 || c->cmd[0] == 0x52 || c->cmd[0] == 0xF2 ||
                              c->cmd[0] == 0xF1 || c->cmd[0] == 0x81 || c->cmd[0] == 0x83 || c->cmd[0] == 0x00)) {
            c->cmd[c->cmdlen++] = b[i];
            if ((c->cmd[0] == 0x52 || c->cmd[0] == 0xF2) && c->cmdlen == 5) c->addr = card_cmd_addr(c);
            if (c->cmd[0] == 0xF1 && c->cmdlen == 3) c->addr = card_cmd_addr(c) & ~(CARD_SECTOR - 1);
            continue;
        }
        if (c->cmd[0] == 0xF2) {                    /* page program payload: wraps in its 128-byte page */
            uint32_t a = (c->addr & ~0x7Fu) | ((c->addr + (uint32_t)c->nwritten) & 0x7F);
            if (a < CARD_SIZE) { c->data[a] = b[i]; card_mark(c, a & ~0x7Fu, 128); }
        }
        c->nwritten++;                              /* includes 0x52 latency bytes */
    }
}

static void card_read_bytes(mcard *c, uint8_t *out, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint8_t v = 0;
        switch (c->cmdlen ? c->cmd[0] : 0xFF) {
        case 0x00: { static const uint8_t id[4] = { 0, 0, 0, 4 }; v = id[(c->nwritten++) & 3]; break; }
        case 0x83: v = 0x41; break;                 /* unlocked | ready */
        case 0x52: v = c->addr < CARD_SIZE ? c->data[c->addr] : 0xFF; c->addr++; break;
        default: v = 0; break;
        }
        out[i] = v;
    }
}

static int s_cardlog = -1;

static void card_deselect(int slot) {
    mcard *c = &s_card[slot];
    if (!c->present || !c->cmdlen) return;
    if (s_cardlog < 0) { const char *e = getenv("R3V_CARDLOG"); s_cardlog = e && *e == '1'; }
    if (s_cardlog)
        host_log("card %c: cmd %02x %02x%02x%02x%02x addr %06x, %d bytes after the command, irq %s",
                 'A' + slot, c->cmd[0], c->cmd[1], c->cmd[2], c->cmd[3], c->cmd[4], (unsigned)c->addr, c->nwritten,
                 c->int_enabled ? "on" : "off");
    int done_irq = 0;
    switch (c->cmd[0]) {
    case 0x81: c->int_enabled = c->cmdlen > 1 ? (c->cmd[1] & 1) : 0; break;
    case 0xF1: if (c->addr < CARD_SIZE) { memset(c->data + c->addr, 0xFF, CARD_SECTOR); card_mark(c, c->addr, CARD_SECTOR); } done_irq = 1; break;
    case 0xF4: memset(c->data, 0xFF, CARD_SIZE); card_mark(c, 0, CARD_SIZE); done_irq = 1; break;
    case 0xF2: done_irq = 1; break;
    default: break;
    }
    if (c->dirty) c->dtime = host_time_us();
    c->atime = host_time_us();
    if (done_irq && c->int_enabled) {               /* program/erase finished: card interrupt */
        exi_ch *e = &s_exi[slot];
        e->csr |= 0x2;                              /* EXIINT */
        exi_update_irq();
    }
    c->cmdlen = 0; c->nwritten = 0;
}

static void exi_transfer(int ch) {
    exi_ch *e = &s_exi[ch];
    int dev = (int)((e->csr >> 7) & 7);       /* CS0/CS1/CS2 one-hot */
    int imm = !(e->cr & 2);
    int rw = (int)((e->cr >> 2) & 3);         /* 0 read, 1 write, 2 rw */
    int len = (int)(((e->cr >> 4) & 3) + 1);
    if (ch == 0 && dev == 2) {                /* IPL ROM / RTC / SRAM */
        if (imm && rw == 1 && e->phase == 0) {
            e->cmd = e->data; e->phase = 1;
        } else if (e->phase == 1) {
            uint32_t addr = (e->cmd >> 6) & 0x00FFFFFF;
            if ((e->cmd & 0x7FFFFF00u) == 0x20000000u) {           /* RTC */
                e->data = rtc_seconds();
            } else if ((e->cmd & 0x7FFFFF00u) == 0x20000100u) {    /* SRAM */
                if (imm) {
                    e->data = 0;
                    for (int i = 0; i < len; i++) e->data |= (uint32_t)s_sram[i] << (24 - 8 * i);
                } else {
                    for (uint32_t i = 0; i < e->len && i < 64; i++) gk_mem[(e->mar + i) & 0x01FFFFFF] = s_sram[i];
                }
            } else if (!imm) {
                (void)addr;                    /* IPL ROM font reads: zero-filled */
                memset(gk_mem + (e->mar & 0x01FFFFFF), 0, e->len);
            } else e->data = 0;
        }
    } else if (ch < 2 && dev == 1 && s_card[ch].present) {
        mcard *c = &s_card[ch];
        if (imm) {
            uint8_t b[4];
            if (rw == 1 || rw == 2) {
                for (int i = 0; i < len; i++) b[i] = (uint8_t)(e->data >> (24 - 8 * i));
                card_write_bytes(c, b, (uint32_t)len);
            }
            if (rw == 0 || rw == 2) {
                card_read_bytes(c, b, (uint32_t)len);
                e->data = 0;
                for (int i = 0; i < len; i++) e->data |= (uint32_t)b[i] << (24 - 8 * i);
            }
        } else {
            uint8_t *m = gk_mem + (e->mar & 0x01FFFFFF);
            uint32_t n = e->len;
            if ((e->mar & 0x01FFFFFF) + n > GK_MEM1_SIZE) n = GK_MEM1_SIZE - (e->mar & 0x01FFFFFF);
            if (rw == 1) card_write_bytes(c, m, n);
            else card_read_bytes(c, m, n);
        }
    } else {
        /* absent device: reads as zero, ID 0 */
        if (imm) e->data = 0;
        else memset(gk_mem + (e->mar & 0x01FFFFFF), 0, e->len);
    }
    e->cr &= ~1u;
    e->csr |= 0x8;                             /* TCINT */
    exi_update_irq();
}

uint32_t gc_exi_read(uint32_t off, int size) {
    (void)size;
    int ch = (int)(off / 0x14), reg = (int)(off % 0x14);
    if (ch > 2) return 0;
    exi_ch *e = &s_exi[ch];
    switch (reg) {
    case 0x00: return e->csr | ((ch < 2 && s_card[ch].present) ? 0x1000u : 0);   /* EXT: card inserted */
    case 0x04: return e->mar;
    case 0x08: return e->len;
    case 0x0C: return e->cr;
    case 0x10: return e->data;
    }
    return 0;
}

void gc_exi_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    int ch = (int)(off / 0x14), reg = (int)(off % 0x14);
    if (ch > 2) return;
    exi_ch *e = &s_exi[ch];
    switch (reg) {
    case 0x00: {
        uint32_t old = e->csr;
        uint32_t ack = v & 0x80A;                  /* write-1-clear interrupt bits */
        e->csr = (v & ~0x80Au) | (old & 0x80Au & ~ack);
        if ((old & 0x80) && !(e->csr & 0x80) && ch < 2) card_deselect(ch);
        if (!(e->csr & 0x380)) e->phase = 0;       /* deselect ends a command */
        (void)ack;
        exi_update_irq();
        break;
    }
    case 0x04: e->mar = v & 0x03FFFFE0u; break;
    case 0x08: e->len = v & 0x03FFFFE0u; break;
    case 0x0C: e->cr = v; if (v & 1) exi_transfer(ch); break;
    case 0x10: e->data = v; break;
    }
}

/* ================================================================== DI */

static uint32_t s_di[10];   /* SR CVR CMD0 CMD1 CMD2 MAR LEN CR IMM CFG */
static int s_di_busy;       /* a read is on the I/O thread */
uint64_t gc_disc_wait_us;   /* stats: time the game thread waited for the disc (reads on it, or polling a busy drive) */

static void di_done(void) {
    if (s_di[7] & 2) s_di[6] = 0;                  /* DMA transfers always complete */
    s_di[7] &= ~1u;
    s_di[0] |= 0x10;                               /* TCINT */
    if (s_di[0] & 0x08) gc_raise(IRQ_DI, 1);
}
/* the read on the I/O thread is done: the command ends (from gc_tick) */
static void di_check(void) {
    if (!s_di_busy || !__atomic_load_n(&s_io_di_done, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_io_di_done, 0, __ATOMIC_RELAXED);
    s_di_busy = 0;
    s_di[5] = s_io_di.mar + s_io_di.len;
    s_di[6] = 0;
    di_done();
}

static void di_command(void) {
    while (s_di_busy) {                            /* (a new command before the last read ended: let it end) */
        di_check();
        if (s_di_busy) host_sleep_us(100);
    }
    uint32_t cmd = s_di[2];
    switch (cmd >> 24) {
    case 0xA8: {                                   /* read */
        uint64_t off = (uint64_t)s_di[3] << 2;
        uint32_t len = s_di[4];
        uint32_t mar = s_di[5] & 0x01FFFFE0u;
        if ((cmd & 0xC0) == 0x40) {                /* disc ID read */
            off = 0; len = 0x20;
        }
        if (mar + len > GK_MEM1_SIZE) len = GK_MEM1_SIZE - mar;
        gc_disc_bytes += len; gc_disc_reads++;
        if (io_start()) {
            s_io_di.off = off; s_io_di.len = len; s_io_di.mar = mar;
            s_di_busy = 1;
            __atomic_store_n(&s_io_di_req, 1, __ATOMIC_RELEASE);
            host_sema_post(s_io_wake);
        } else {
            uint64_t t0 = host_time_us();
            if (!gc_disc_read(off, gk_mem + mar, len)) host_log("DI: read failed off=%llx len=%x", (unsigned long long)off, (unsigned)(len));
            uint64_t t = host_time_us() - t0;
            gc_disc_us += t; gc_disc_wait_us += t; if (t > gc_disc_max_us) gc_disc_max_us = t;
        }
        if (s_trace > 0) {
            const char *gc_disc_file_at(uint64_t off, uint32_t *rel);
            uint32_t rel = 0; const char *f = gc_disc_file_at(off, &rel);
            static uint64_t last_end; static const char *last_f;
            if (f != last_f || off != last_end)          /* log runs of sequential reads once */
                host_log("DI read %s +0x%x len 0x%x -> %08x", f ? f : "(system area)", (unsigned)(f ? rel : off), (unsigned)len, (unsigned)mar);
            last_f = f; last_end = off + len;
        }
        if (s_di_busy) return;                     /* ends in di_check */
        s_di[5] = mar + len;
        s_di[6] = 0;
        break;
    }
    case 0x12: {                                   /* inquiry: drive revision/date */
        static const uint8_t inq[32] = { 0x00, 0x00, 0x00, 0x02, 0x20, 0x02, 0x04, 0x02, 0x61 };
        uint32_t mar = s_di[5] & 0x01FFFFE0u;
        memcpy(gk_mem + mar, inq, 32);
        s_di[5] = mar + 32; s_di[6] = 0; s_di[8] = 0;
        break;
    }
    case 0xE0: s_di[8] = 0; break;                 /* request error: none */
    case 0xE1: case 0xE2: s_di[8] = 0; break;      /* audio streaming: unsupported */
    case 0xE3: case 0xE4: case 0xAB: break;        /* stop motor, audio cfg, seek */
    default: LOG_ONCE("DI: unhandled command %08x", (unsigned)cmd); break;
    }
    di_done();
}

uint32_t gc_di_read(uint32_t off, int size) {
    (void)size;
    if (s_di_busy) {                               /* the game polls the drive: finish if the read is done */
        di_check();
        if (s_di_busy && (off == 0x1C || off == 0x00)) {     /* still busy: a short wait, not a hot loop */
            uint64_t t0 = host_time_us();
            host_sleep_us(200);
            di_check();
            gc_disc_wait_us += host_time_us() - t0;
        }
    }
    if (off / 4 < 10) return off == 0x04 ? (s_di[1] & ~1u) : s_di[off / 4];  /* lid closed */
    return 0;
}

void gc_di_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    uint32_t r = off / 4;
    if (r >= 10) return;
    if (r == 0) {                                  /* DISR: bits 2,4,6 are W1C */
        uint32_t ack = v & 0x54;
        s_di[0] = (v & 0x2A) | (s_di[0] & 0x54 & ~ack);
        if (ack & 0x10) gc_raise(IRQ_DI, 0);
        if (!(s_di[0] & 0x54)) gc_raise(IRQ_DI, 0);
        return;
    }
    if (r == 1) { s_di[1] = (s_di[1] & ~4u & ~(v & 4)) | (v & 2); return; }
    s_di[r] = v;
    if (r == 7 && (v & 1)) di_command();
}

/* ============================================== DSP / ARAM / AI (stubs) */

static uint16_t s_dsp_cpu_mbox[2], s_dsp_dsp_mbox[2];
static uint16_t s_dsp_csr;
static uint32_t s_ar_mm, s_ar_ar, s_ar_cnt;
static uint32_t s_ai_dma_start, s_ai_dma_ctrl, s_ai_dma_left;
static uint64_t s_ai_next_us;
static uint32_t s_ai_owed;                  /* audio blocks due but not handed over yet */
static int s_ai_fix = 1;                    /* R3V_AI_REPEAT=1: the old behaviour (repeat late blocks) */
static int s_dsp_booted;

/* the last DSP events, for the stall report: kind<<28 | value */
static uint32_t s_dsp_ev[64][2];
static unsigned s_dsp_evn;
static void dsp_ev(uint32_t kind, uint32_t v) {
    static int live = -1;                  /* R3V_DSP_LOG=1, or =s: 0.3 s of events from s seconds after start */
    static uint64_t t_on, t_start;
    if (live < 0) {
        const char *e = getenv("R3V_DSP_LOG");
        live = e != NULL; t_start = host_time_us(); t_on = e ? (uint64_t)atoi(e) * 1000000ull : 0;
        if (t_on <= 1000000ull) t_on = 0;
    }
    if (live) {
        uint64_t t = host_time_us() - t_start;
        if (!t_on || (t >= t_on && t < t_on + 300000)) {
            static const char *nm[] = { "?", "cpu mail", "dsp mail", "csr write", "answer", "read low", "ai block", "drain" };
            host_log("dsp %8.3f ms %s %08x (booted %d, mbox %04x%04x, csr %04x)", t / 1000.0, nm[kind & 7], (unsigned)v, s_dsp_booted,
                     s_dsp_dsp_mbox[0], s_dsp_dsp_mbox[1], s_dsp_csr);
        }
    }
    unsigned i = s_dsp_evn++ & 63;
    s_dsp_ev[i][0] = kind; s_dsp_ev[i][1] = v;
}
void gc_dsp_dump(void) {
    static const char *names[] = { "?", "cpu mail", "dsp mail", "csr write", "answer", "read low", "irq on", "drain" };
    unsigned n = s_dsp_evn < 64 ? s_dsp_evn : 64;
    char line[400]; int o = 0;
    for (unsigned k = 0; k < n; k++) {
        unsigned i = (s_dsp_evn - n + k) & 63;
        o += snprintf(line + o, sizeof line - (size_t)o, "%s %08x; ", names[s_dsp_ev[i][0] & 7], (unsigned)s_dsp_ev[i][1]);
        if (o > 300 || k == n - 1) { host_log("dsp: %s", line); o = 0; }
    }
}

static void dsp_mail_to_cpu(uint32_t m) {
    dsp_ev(2, m);
    s_dsp_dsp_mbox[0] = (uint16_t)(m >> 16) | 0x8000;
    s_dsp_dsp_mbox[1] = (uint16_t)m;
}

static void dsp_update_irq(void) {
    int on = ((s_dsp_csr & 0x08) && (s_dsp_csr & 0x10)) ||   /* AID */
             ((s_dsp_csr & 0x20) && (s_dsp_csr & 0x40)) ||   /* AR  */
             ((s_dsp_csr & 0x80) && (s_dsp_csr & 0x100));    /* DSP */
    gc_raise(IRQ_DSP, on);
}

/* DSP task boot (ROM loader) protocol: the CPU sends 0x80F3xxxx commands,
 * each followed by one parameter word; 0x80F3D001 is followed by the start
 * address, after which the uploaded microcode announces itself with
 * 0xDCD10000. Afterwards (AX microcode) each command list from the CPU
 * (0xBABEnnnn size, then its address) is run by ax.c and answered with
 * 0xDCD10002. R3V_AX=0 leaves command lists unanswered (no sound; voices never
 * finish, which stalls cutscenes that wait for dialogue). */
static int s_dsp_param_left, s_dsp_start_next;
int gc_ax_cmdlist(uint32_t addr, uint32_t size);
uint64_t gc_ax_us;                              /* stats: time in the AX emulation */

/* The AX lists run on their own thread (core 2, beside the vertex worker, at a
 * higher priority) like the real DSP runs beside the CPU: the game thread only
 * queues them, and gets the "done" mail (and the interrupt) at its next check.
 * The audio library touches the voice blocks only after that mail, as with the
 * hardware. R3V_DSP_THREAD=0 runs them on the game thread. */
#define AXQ 16
static struct { uint32_t addr, size; } s_axq[AXQ];
static volatile uint32_t s_axq_head, s_axq_tail;    /* lists queued / taken */
static volatile uint32_t s_ax_done, s_ax_told;      /* lists finished / answered */
static host_sema *s_ax_wake;
static int s_ax_thread = -1;

static void ax_thread_main(void *arg) {
    (void)arg;
    host_thread_pin(2);
    for (;;) {
        host_sema_wait(s_ax_wake);
        while (s_axq_tail != __atomic_load_n(&s_axq_head, __ATOMIC_ACQUIRE)) {
            uint32_t t = s_axq_tail;
            uint64_t t0 = host_time_us();
            gc_ax_cmdlist(s_axq[t % AXQ].addr, s_axq[t % AXQ].size);
            gc_ax_us += host_time_us() - t0;
            __atomic_store_n(&s_ax_done, s_ax_done + 1, __ATOMIC_RELEASE);   /* before the tail: ax_drain */
            __atomic_store_n(&s_axq_tail, t + 1, __ATOMIC_RELEASE);
            gk_irq_flag = 1;                        /* the game thread answers at its next check */
        }
    }
}

static int ax_thread_queue(uint32_t addr, uint32_t size) {
    if (s_ax_thread < 0) {
        const char *e = getenv("R3V_DSP_THREAD");
        s_ax_thread = !e || atoi(e) != 0;
        if (s_ax_thread) {
            s_ax_wake = host_sema_create(0);
            host_helper_create_hi(ax_thread_main, NULL, 128 * 1024, 2);
            host_log("DSP thread: on (core 2)");
        }
    }
    if (!s_ax_thread) return 0;
    uint32_t h = s_axq_head;
    if (h - __atomic_load_n(&s_axq_tail, __ATOMIC_ACQUIRE) >= AXQ) return 0;     /* full: run it here */
    s_axq[h % AXQ].addr = addr; s_axq[h % AXQ].size = size;
    __atomic_store_n(&s_axq_head, h + 1, __ATOMIC_RELEASE);
    host_sema_post(s_ax_wake);
    return 1;
}

/* game thread: answer the lists the DSP thread has finished. Like the real
 * DSP, never over an unread mail and only from running microcode (not halted,
 * not before its boot). At the intro video the game halts the DSP, then resets
 * it, then leaves it halted: an answer posted between the halt and the reset
 * raised a DSP interrupt whose mail the reset then cleared, and the game's DSP
 * handler polled the empty mailbox forever with interrupts off (Vita3K: about
 * one start in two). */
static void ax_answer(void) {
    if (s_ax_thread <= 0) return;
    uint32_t d = __atomic_load_n(&s_ax_done, __ATOMIC_ACQUIRE);
    if (d == s_ax_told) return;
    if (!s_dsp_booted || (s_dsp_csr & 4) || (s_dsp_dsp_mbox[0] & 0x8000)) return;  /* halted, or later */
    s_ax_told = d;
    dsp_ev(4, d);
    dsp_mail_to_cpu(0xDCD10002u);
    s_dsp_csr |= 0x80;
    dsp_update_irq();
}

/* a reset or reboot: let the DSP thread finish what it has, and drop the
 * answers, which belong to the microcode that was stopped */
static void ax_drain(void) {
    if (s_ax_thread <= 0) return;
    dsp_ev(7, s_axq_head - s_axq_tail);
    uint64_t t0 = host_time_us();
    while (__atomic_load_n(&s_axq_tail, __ATOMIC_ACQUIRE) != s_axq_head && host_time_us() - t0 < 200000) host_sleep_us(50);
    s_ax_told = __atomic_load_n(&s_ax_done, __ATOMIC_ACQUIRE);
}

static void dsp_cpu_mail(uint32_t m) {
    dsp_ev(1, m);
    static int logged;
    if (s_trace > 0 && logged < 64) { host_log("DSP mail from CPU: %08x", (unsigned)m); logged++; }
    if (!s_dsp_booted) {
        if (s_dsp_param_left) {                    /* parameter word of a boot command */
            s_dsp_param_left = 0;
            if (s_dsp_start_next) {
                s_dsp_start_next = 0;
                s_dsp_booted = 1;
                dsp_mail_to_cpu(0xDCD10000u);      /* microcode running */
                s_dsp_csr |= 0x80;
                dsp_update_irq();
            }
            return;
        }
        if ((m >> 16) == 0x80F3) {
            s_dsp_param_left = 1;
            s_dsp_start_next = (m == 0x80F3D001u);
        }
        return;
    }
    static uint32_t ax_size;
    if ((m >> 16) == 0xBABE) {                     /* AX: command list size; its address follows */
        ax_size = m & 0xFFFF;
        s_dsp_param_left = 2;
        return;
    }
    if (s_dsp_param_left == 2) {                   /* AX command list address: run it (ax.c) */
        s_dsp_param_left = 0;
        static int ax_on = -1;
        if (ax_on < 0) ax_on = !getenv("R3V_AX") || atoi(getenv("R3V_AX")) != 0;
        if (!ax_on) return;
        if (ax_thread_queue(m, ax_size)) return;   /* runs on the DSP thread, answered when done */
        uint64_t t0 = host_time_us();
        gc_ax_cmdlist(m, ax_size);
        gc_ax_us += host_time_us() - t0;
        dsp_mail_to_cpu(0xDCD10002u);              /* "yield": list done, the CPU prepares the next frame */
        s_dsp_csr |= 0x80;
        dsp_update_irq();
        return;
    }
    if (m == 0xCDD10000u) {                        /* AX: resume request */
        dsp_mail_to_cpu(0xDCD10001u);
        s_dsp_csr |= 0x80;
        dsp_update_irq();
        return;
    }
    if (m == 0xCDD10003u) return;                  /* AX: continue (a command list follows) */
    if (m & 0x80000000u) {                         /* command header; its address word follows */
        s_dsp_param_left = 1;
        return;
    }
    if (s_dsp_param_left) s_dsp_param_left = 0;
    dsp_mail_to_cpu(0xDCD10004u);
    s_dsp_csr |= 0x80;
    dsp_update_irq();
}

uint32_t gc_dsp_read(uint32_t off, int size) {
    if (size == 4) return (gc_dsp_read(off, 2) << 16) | gc_dsp_read(off + 2, 2);
    ax_answer();
    switch (off & 0xFE) {
    case 0x00: return s_dsp_cpu_mbox[0];
    case 0x02: return s_dsp_cpu_mbox[1];
    case 0x04: return s_dsp_dsp_mbox[0];
    case 0x06: { uint16_t v = s_dsp_dsp_mbox[1]; if (s_dsp_dsp_mbox[0] & 0x8000) dsp_ev(5, v); s_dsp_dsp_mbox[0] &= 0x7FFF; return v; }
    case 0x0A: return s_dsp_csr & ~0x0601u;      /* reset done, no DMA/init busy; HALT reads back */
    case 0x12: return 0x0043;                     /* ARAM size config */
    case 0x16: return 0x0001;                     /* ARAM ready */
    case 0x1A: return 0;
    case 0x20: return s_ar_mm >> 16;
    case 0x22: return s_ar_mm & 0xFFFF;
    case 0x24: return s_ar_ar >> 16;
    case 0x26: return s_ar_ar & 0xFFFF;
    case 0x28: return s_ar_cnt >> 16;
    case 0x2A: return s_ar_cnt & 0xFFFF;
    case 0x30: return s_ai_dma_start >> 16;
    case 0x32: return s_ai_dma_start & 0xFFFF;
    case 0x36: return s_ai_dma_ctrl;
    case 0x3A: return s_ai_dma_left;
    default: return 0;
    }
}

void gc_dsp_write(uint32_t off, uint32_t v, int size) {
    if (size == 4) { gc_dsp_write(off, v >> 16, 2); gc_dsp_write(off + 2, v & 0xFFFF, 2); return; }
    v &= 0xFFFF;
    switch (off & 0xFE) {
    case 0x00: s_dsp_cpu_mbox[0] = (uint16_t)v; break;
    case 0x02: s_dsp_cpu_mbox[1] = (uint16_t)v;
        dsp_cpu_mail(((uint32_t)s_dsp_cpu_mbox[0] << 16) | v);   /* bit 31 is part of the mail */
        s_dsp_cpu_mbox[0] &= 0x7FFF; break;
    case 0x0A: {
        if ((v & 0x0805) || (v & 0x80)) dsp_ev(3, v | (uint32_t)s_dsp_csr << 16);
        uint16_t ack = (uint16_t)(v & 0xA8);
        int was_halted = (s_dsp_csr & 4) != 0;
        s_dsp_csr = (uint16_t)((v & ~0xA8u) | (s_dsp_csr & 0xA8 & ~ack));
        if (v & 1) {                               /* reset: mailboxes cleared, and with them */
            ax_drain();                            /* the DSP interrupt they raised: else the */
            s_dsp_booted = 0; s_dsp_csr &= ~1u;    /* game's handler waits for a mail that is gone */
            s_dsp_csr &= ~0x80u;
            s_dsp_dsp_mbox[0] = s_dsp_dsp_mbox[1] = 0;
        }
        if (was_halted && !(s_dsp_csr & 4)) {      /* released from halt: boot code says hello */
            ax_drain();
            s_dsp_booted = 0; s_dsp_param_left = 0; s_dsp_start_next = 0;
            dsp_mail_to_cpu(0x8071FEEDu);
        }
        dsp_update_irq();
        break;
    }
    case 0x20: s_ar_mm = (s_ar_mm & 0xFFFF) | (v << 16); break;
    case 0x22: s_ar_mm = (s_ar_mm & 0xFFFF0000u) | (v & 0xFFE0); break;
    case 0x24: s_ar_ar = (s_ar_ar & 0xFFFF) | (v << 16); break;
    case 0x26: s_ar_ar = (s_ar_ar & 0xFFFF0000u) | (v & 0xFFE0); break;
    case 0x28: s_ar_cnt = (s_ar_cnt & 0xFFFF) | (v << 16); break;
    case 0x2A: {
        s_ar_cnt = (s_ar_cnt & 0xFFFF0000u) | (v & 0xFFE0);
        uint32_t n = s_ar_cnt & 0x7FFFFFFFu;
        uint32_t mm = s_ar_mm & 0x01FFFFFFu, ar = s_ar_ar;
        if (mm + n > GK_MEM1_SIZE) n = GK_MEM1_SIZE - mm;
        /* ARAM ignores address lines above its 16 MB: addresses wrap, which
         * is what the SDK's size probe detects */
        for (uint32_t done = 0; done < n; ) {
            uint32_t a = (ar + done) & 0x00FFFFFFu;
            uint32_t chunk = n - done;
            if (a + chunk > (16u << 20)) chunk = (16u << 20) - a;
            if (s_ar_cnt & 0x80000000u) memcpy(gk_mem + mm + done, s_aram + a, chunk);
            else memcpy(s_aram + a, gk_mem + mm + done, chunk);
            done += chunk;
        }
        if (s_trace > 0) { static int k; if (k++ < 24) host_log("ARAM DMA %s mm=%08x ar=%08x n=%x", (s_ar_cnt & 0x80000000u) ? "ARAM->MEM" : "MEM->ARAM", (unsigned)mm, (unsigned)ar, (unsigned)n); }
        s_ar_cnt &= 0x80000000u;
        s_dsp_csr |= 0x20;
        dsp_update_irq();
        break;
    }
    case 0x30: s_ai_dma_start = (s_ai_dma_start & 0xFFFF) | (v << 16); break;
    case 0x32: s_ai_dma_start = (s_ai_dma_start & 0xFFFF0000u) | (v & 0xFFE0); break;
    case 0x36:
        if ((v & 0x8000) && !(s_ai_dma_ctrl & 0x8000)) {
            s_ai_dma_left = v & 0x7FFF; s_ai_next_us = 0; s_ai_owed = 0;
            static int rd = -1; if (rd < 0) { rd = 1; s_ai_fix = !(getenv("R3V_AI_REPEAT") && atoi(getenv("R3V_AI_REPEAT"))); }
        }
        s_ai_dma_ctrl = (uint16_t)v;
        break;
    default: break;
    }
}

uint32_t gc_ai_blocks, gc_ai_missed, gc_ai_dropped;  /* stats: audio blocks played, before the game took the last, skipped */
uint32_t gc_ax_lists(void) { return __atomic_load_n(&s_ax_done, __ATOMIC_RELAXED); }
void gc_dsp_tick(uint64_t now) {
    ax_answer();
    if (!(s_ai_dma_ctrl & 0x8000)) return;
    uint32_t blocks = s_ai_dma_ctrl & 0x7FFF;
    uint64_t dur = (uint64_t)blocks * 32 / 4 * 1000000ull / 32000u;   /* 32 kHz stereo s16 */
    if (!dur) dur = 1000;
    /* Blocks fall due in real time, but each is handed over only once the game
     * has taken the previous one (acknowledged the audio interrupt and set up
     * its next buffer). Before, a block due while the game thread was late
     * (the device log showed bursts of 3 after 15 ms gaps, even on the desktop)
     * repeated the buffer already played and raised an interrupt the game
     * never saw: the game mixed about one frame in three, the sound crackled
     * and its streams (voices) ran slower than the picture, out of sync in
     * cutscenes. Now late blocks are owed and follow as soon as the game is
     * ready; the output buffer's latency absorbs the delay. Up to 200 ms are
     * owed; beyond that the sound skips ahead. */
    if (!s_ai_next_us) s_ai_next_us = now + dur;
    while (now >= s_ai_next_us && s_ai_owed < 40) { s_ai_owed++; s_ai_next_us += dur; }
    if (now >= s_ai_next_us + 200000) { gc_ai_dropped += (uint32_t)((now - s_ai_next_us) / dur); s_ai_next_us = now + dur; }
    if (!s_ai_owed) return;
    if (s_ai_fix) {
        static uint64_t wait_since;
        if (s_dsp_csr & 0x08) return;              /* the game has not taken the last block yet */
        /* and has not finished mixing the next one: AX skips a frame when the
         * DSP's answer for the last list is still unread. Not more than 20 ms
         * (a game that stops reading the DSP must still get its blocks). */
        int busy = (s_dsp_csr & 0x80) || (s_dsp_dsp_mbox[0] & 0x8000) ||
                   __atomic_load_n(&s_axq_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&s_axq_tail, __ATOMIC_ACQUIRE) ||
                   s_ax_told != __atomic_load_n(&s_ax_done, __ATOMIC_ACQUIRE);
        if (busy) { if (!wait_since) wait_since = now; if (now - wait_since < 20000) return; }
        wait_since = 0;
    }
    s_ai_owed--;
    /* push the buffer the game prepared (big-endian s16 stereo) */
    uint32_t src = s_ai_dma_start & 0x01FFFFE0u;
    uint32_t bytes = blocks * 32;
    static int16_t tmp[8192];
    uint32_t frames = bytes / 4;
    if (frames * 2 > sizeof tmp / 2) frames = sizeof tmp / 4;
    for (uint32_t i = 0; i < frames * 2; i++) {     /* memory holds right, left: swap to left, right */
        uint32_t j = i ^ 1;
        uint16_t w = (uint16_t)(gk_mem[src + 2 * j] << 8 | gk_mem[src + 2 * j + 1]);
        tmp[i] = (int16_t)w;
    }
    host_audio_push(tmp, (int)frames, 32000);
    gc_ai_blocks++;
    if (s_dsp_csr & 0x08) gc_ai_missed++;           /* the previous one was not handled yet */
    dsp_ev(6, src);
    s_dsp_csr |= 0x08;
    dsp_update_irq();
}

static uint32_t s_ai_cr, s_ai_vr, s_ai_it;
uint32_t gc_ai_read(uint32_t off, int size) {
    (void)size;
    switch (off) {
    case 0x00: return s_ai_cr;
    case 0x04: return s_ai_vr;
    case 0x08: return (uint32_t)(host_time_us() * 48 / 1000);   /* sample counter */
    case 0x0C: return s_ai_it;
    }
    return 0;
}
void gc_ai_write(uint32_t off, uint32_t v, int size) {
    (void)size;
    switch (off) {
    case 0x00: s_ai_cr = v & ~0x28u; if (v & 8) gc_raise(IRQ_AI, 0); break;
    case 0x04: s_ai_vr = v; break;
    case 0x0C: s_ai_it = v; break;
    }
}

/* ======================================================= MMIO dispatch */

/* R3V_TRACE=1 logs hardware register accesses (each distinct register,
 * direction and value at most a few times) with the guest return address. */
static void trace(const char *dir, uint32_t ea, uint32_t v, int size) {
    if (s_trace < 0) { const char *e = getenv("R3V_TRACE"); s_trace = e && *e == '1'; }
    if (!s_trace || (ea & 0xFFFF8000u) == 0xCC008000u) return;
    static uint32_t seen_k[4096]; static uint8_t seen_n[4096];
    uint32_t k = (ea & 0xFFFF) * 31u + v * 7u + (dir[0] == 'W');
    uint32_t hsh = (k ^ (k >> 13)) & 4095;
    if (seen_k[hsh] == k && seen_n[hsh] >= 3) return;
    if (seen_k[hsh] != k) { seen_k[hsh] = k; seen_n[hsh] = 0; }
    seen_n[hsh]++;
    host_log("%s%d %08x = %08x  (lr %08x)", dir, size * 8, (unsigned)ea, (unsigned)v, (unsigned)gc_current_cpu()->lr);
}

uint32_t gk_lc_access, gk_lc_dma_bytes;     /* stats */
static uint32_t mmio_read_(uint32_t ea, int size);
/* R3V_REG_STATS=1: the log's perf report lists the registers the game reads
 * and writes most (each one counted by address and direction). */
static int s_reg_stats = -1;
static struct { uint32_t key, n; } s_reg_cnt[256];
static void reg_count(uint32_t ea, int w) {
    uint32_t k = (ea & ~3u) | (uint32_t)w, h = ((k >> 2) * 2654435761u) >> 24;
    for (int i = 0; i < 256; i++, h = (h + 1) & 255)
        if (s_reg_cnt[h].key == k || !s_reg_cnt[h].key) { s_reg_cnt[h].key = k; s_reg_cnt[h].n++; return; }
}
static void reg_report(void) {
    if (s_reg_stats <= 0) return;
    char line[512]; int len = 0;
    uint32_t total = 0;
    for (int i = 0; i < 256; i++) total += s_reg_cnt[i].n;
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int i = 0; i < 256; i++) if (s_reg_cnt[i].n && (best < 0 || s_reg_cnt[i].n > s_reg_cnt[best].n)) best = i;
        if (best < 0) break;
        len += snprintf(line + len, sizeof line - (size_t)len, " %c%08x %u", (s_reg_cnt[best].key & 1) ? 'W' : 'R',
                        (unsigned)(s_reg_cnt[best].key & ~3u), (unsigned)s_reg_cnt[best].n);
        s_reg_cnt[best].n = 0;
    }
    host_log("perf:   registers (%u accesses):%s", (unsigned)total, line);
    memset(s_reg_cnt, 0, sizeof s_reg_cnt);
}
/* the register being served, for the time profile's breakdown of
 * [hardware registers] by register (gc_timer_cb, gc_prof_report) */
static volatile uint32_t s_reg_cur;
static struct { uint32_t key, n; } s_reg_samp[64];
static uint32_t mmio_read(uint32_t ea, int size) {
    PROF_IN(PROF_HW);
    s_reg_cur = ea & ~3u;
    if (GK_UNLIKELY(s_reg_stats)) { if (s_reg_stats < 0) { const char *e = getenv("R3V_REG_STATS"); s_reg_stats = e && atoi(e) > 0; } if (s_reg_stats) reg_count(ea, 0); }
    uint32_t v = mmio_read_(ea, size);
    PROF_OUT();
    return v;
}
static void mmio_write_(uint32_t ea, uint32_t v, int size);
static void mmio_write(uint32_t ea, uint32_t v, int size) {
    PROF_IN(PROF_HW);
    s_reg_cur = (ea & ~3u) | 1u;
    if (GK_UNLIKELY(s_reg_stats)) { if (s_reg_stats < 0) { const char *e = getenv("R3V_REG_STATS"); s_reg_stats = e && atoi(e) > 0; } if (s_reg_stats) reg_count(ea, 1); }
    mmio_write_(ea, v, size);
    PROF_OUT();
}
static uint32_t mmio_read_(uint32_t ea, int size) {
    uint32_t p = ea & 0x3FFFFFFFu;
    if ((ea >> 28) == 0xE && (ea & 0x0FFFFFFF) < sizeof s_lc) {
        gk_lc_access++;
        uint32_t o = ea & 0x3FFF, v = 0;
        for (int i = 0; i < size; i++) v = (v << 8) | s_lc[(o + i) & 0x3FFF];
        return v;
    }
    if ((p & 0xFFFF0000u) == 0x0C000000u) {
        uint32_t o = p & 0xFFFF;
        if (o < 0x1000) return gc_cp_read(o, size);
        if (o < 0x2000) return gc_pe_read(o - 0x1000, size);
        if (o < 0x3000) return gc_vi_read(o - 0x2000, size);
        if (o < 0x4000) return gc_pi_read(o - 0x3000, size);
        if (o < 0x5000) return 0;                                     /* MI */
        if (o < 0x6000) return gc_dsp_read(o - 0x5000, size);
        if (o < 0x6400) return gc_di_read(o - 0x6000, size);
        if (o < 0x6800) return gc_si_read(o - 0x6400, size);
        if (o < 0x6C00) return gc_exi_read(o - 0x6800, size);
        if (o < 0x7000) return gc_ai_read(o - 0x6C00, size);
    }
    {
        static int n;
        if (n++ < 4) {
            host_log("unmapped read%d at %08x", size * 8, (unsigned)ea);
            void gk_trace_dump(void (*)(const char *, ...), int); gk_trace_dump(host_log, 32);
        }
    }
    return 0;
}

static void mmio_write_(uint32_t ea, uint32_t v, int size) {
    uint32_t p = ea & 0x3FFFFFFFu;
    if ((ea >> 28) == 0xE && (ea & 0x0FFFFFFF) < sizeof s_lc) {
        uint32_t o = ea & 0x3FFF;
        gk_lc_access++;
        for (int i = 0; i < size; i++) s_lc[(o + i) & 0x3FFF] = (uint8_t)(v >> (8 * (size - 1 - i)));
        return;
    }
    if ((p & 0xFFFF0000u) == 0x0C000000u) {
        uint32_t o = p & 0xFFFF;
        if (o >= 0x8000) { gc_fifo_write(v, size); return; }
        if (o < 0x1000) { gc_cp_write(o, v, size); return; }
        if (o < 0x2000) { gc_pe_write(o - 0x1000, v, size); return; }
        if (o < 0x3000) { gc_vi_write(o - 0x2000, v, size); return; }
        if (o < 0x4000) { gc_pi_write(o - 0x3000, v, size); return; }
        if (o < 0x5000) return;
        if (o < 0x6000) { gc_dsp_write(o - 0x5000, v, size); return; }
        if (o < 0x6400) { gc_di_write(o - 0x6000, v, size); return; }
        if (o < 0x6800) { gc_si_write(o - 0x6400, v, size); return; }
        if (o < 0x6C00) { gc_exi_write(o - 0x6800, v, size); return; }
        if (o < 0x7000) { gc_ai_write(o - 0x6C00, v, size); return; }
    }
    LOG_ONCE("unmapped write%d at %08x = %08x", size * 8, (unsigned)ea, (unsigned)v);
}

/* R3V_MMIO_CENSUS=file (desktop): which recompiled code takes the slow memory
 * path (hardware registers, locked cache, anything outside main RAM), written
 * at exit as return-address offsets with counts (tools/prof_report.py style). */
#if !defined(__vita__)
#define CENSUS_N 4096
static uintptr_t s_cen_pc[CENSUS_N]; static uint32_t s_cen_n[CENSUS_N]; static int s_cen_on = -1;
static void census_dump(void) {
    extern char __executable_start;
    FILE *f = fopen(getenv("R3V_MMIO_CENSUS"), "w"); if (!f) return;
    for (int i = 0; i < CENSUS_N; i++) if (s_cen_pc[i]) fprintf(f, "%lx %u\n", (unsigned long)(s_cen_pc[i] - (uintptr_t)&__executable_start), (unsigned)s_cen_n[i]);
    fclose(f);
}
static void census(uintptr_t pc) {
    if (s_cen_on < 0) { s_cen_on = getenv("R3V_MMIO_CENSUS") != NULL; if (s_cen_on) atexit(census_dump); }
    if (!s_cen_on) return;
    uint32_t h = (uint32_t)(pc >> 1) * 2654435761u >> 20;
    for (int k = 0; k < 64; k++) { uint32_t i = (h + (uint32_t)k) & (CENSUS_N - 1);
        if (s_cen_pc[i] == pc) { s_cen_n[i]++; return; }
        if (!s_cen_pc[i]) { s_cen_pc[i] = pc; s_cen_n[i] = 1; return; } }
}
#define CENSUS() census((uintptr_t)__builtin_return_address(0))
/* called from the generated code's slow paths in GK_CENSUS_ALL builds: the
 * return address is inside the recompiled function itself */
__attribute__((noinline)) void gk_census_slow(void) { census((uintptr_t)__builtin_return_address(0)); }
#else
void gk_census_slow(void) {}
#define CENSUS() ((void)0)
#endif
uint8_t  gk_mmio_read8(uint32_t ea) { CENSUS(); uint32_t v = mmio_read(ea, 1); trace("R", ea, v, 1); return (uint8_t)v; }
uint16_t gk_mmio_read16(uint32_t ea) { CENSUS(); uint32_t v = mmio_read(ea, 2); trace("R", ea, v, 2); return (uint16_t)v; }
uint32_t gk_mmio_read32(uint32_t ea) { CENSUS(); uint32_t v = mmio_read(ea, 4); trace("R", ea, v, 4); return v; }
uint64_t gk_mmio_read64(uint32_t ea) { return ((uint64_t)mmio_read(ea, 4) << 32) | mmio_read(ea + 4, 4); }
/* The write-gather pipe (0xCC008000) carries every GX command and immediate
 * vertex, so it skips the generic dispatch. */
#define GATHER_PIPE(ea) (((ea) & 0x3FFF8000u) == 0x0C008000u)
void gk_mmio_write8(uint32_t ea, uint8_t v) { CENSUS(); if (GATHER_PIPE(ea)) { gc_fifo_write(v, 1); return; } trace("W", ea, v, 1); mmio_write(ea, v, 1); }
void gk_mmio_write16(uint32_t ea, uint16_t v) { CENSUS(); if (GATHER_PIPE(ea)) { gc_fifo_write(v, 2); return; } trace("W", ea, v, 2); mmio_write(ea, v, 2); }
void gk_mmio_write32(uint32_t ea, uint32_t v) { CENSUS(); if (GATHER_PIPE(ea)) { gc_fifo_write(v, 4); return; } trace("W", ea, v, 4); mmio_write(ea, v, 4); }
void gk_mmio_write64(uint32_t ea, uint64_t v) {
    if (GATHER_PIPE(ea)) { gc_fifo_write((uint32_t)(v >> 32), 4); gc_fifo_write((uint32_t)v, 4); return; }
    mmio_write(ea, (uint32_t)(v >> 32), 4); mmio_write(ea + 4, (uint32_t)v, 4);
}

/* ============================================== CPU services (GameCube) */

uint32_t gk_get_dec(CPU *restrict c) { (void)c; return (uint32_t)(s_dec_target - gc_tb_now()); }
void gk_set_dec(CPU *restrict c, uint32_t v) {
    (void)c;
    s_dec_target = gc_tb_now() + v;
    s_dec_armed = !(v & 0x80000000u);
}
uint32_t gk_tb_reads, gk_irq_n;         /* stats */
uint64_t gk_get_tb(CPU *restrict c) { (void)c; gk_tb_reads++; return gc_tb_now(); }
void gk_set_tb(CPU *restrict c, int upper, uint32_t v) {
    (void)c;
    uint64_t now = gc_tb_now();
    uint64_t want = upper ? (((uint64_t)v << 32) | (uint32_t)now) : ((now & 0xFFFFFFFF00000000ull) | v);
    s_tb_offset += want - now;
}

void gk_mtspr(CPU *restrict c, uint32_t spr, uint32_t v) {
    c->spr[spr & 1023] = v;
    if (spr == 923 && (v & 2)) {                    /* DMA_L trigger: locked cache DMA */
        uint32_t u = c->spr[922];
        uint32_t mem = u & 0xFFFFFFE0u, lc = v & 0xFFFFFFE0u;
        uint32_t n = ((((u & 0x1F) << 2) | ((v >> 2) & 3)) ?: 128) * 32;
        uint32_t lo = lc & 0x3FFF;
        if (lo + n > sizeof s_lc) n = sizeof s_lc - lo;
        gk_lc_dma_bytes += n;
        if (v & 0x10) memcpy(s_lc + lo, gk_mem + (mem & 0x01FFFFFF), n);   /* load */
        else memcpy(gk_mem + (mem & 0x01FFFFFF), s_lc + lo, n);           /* store */
        c->spr[923] &= ~3u;
    }
}

void gk_set_msr(CPU *restrict c, uint32_t v) {
    uint32_t old = c->msr;
    c->msr = v;
    if ((v & MSR_EE) && !(old & MSR_EE)) gc_kick();
}

extern uint32_t gc_exc_count[16];
void gc_tick(void) {
    gx_drain_events();
    uint64_t now = host_time_us();
    di_check();
    gc_card_flush(0);
    static uint64_t last_report;
    if (s_trace > 0 && now - last_report > 2000000) {
        last_report = now;
        host_log("stats: ext=%u dec=%u sc=%u  pi_cause=%05x mask=%05x  dec_armed=%d dec_left=%d  msr=%08x",
                 (unsigned)gc_exc_count[EXC_EXTERNAL], (unsigned)gc_exc_count[EXC_DECREMENTER], (unsigned)gc_exc_count[EXC_SYSCALL],
                 (unsigned)gc_pi_cause(), (unsigned)s_pi_mask, s_dec_armed, (int)(s_dec_target - gc_tb_now()), (unsigned)gc_current_cpu()->msr);
        { char head[64]; uint32_t gx_pending(char *, int); uint32_t n = gx_pending(head, 24);
          if (n) host_log("gx: %u bytes pending, head %s", (unsigned)n, head); }
#ifdef GK_TRACE_CALLS
        { void gk_trace_dump(void (*)(const char *, ...), int); gk_trace_dump(host_log, 48); }
#endif
    }
    gc_fifo_flush();
    gc_vi_tick(now);
    gc_dsp_tick(now);
    host_pmu_tick(now);
}

/* Called at loop back-edges when gk_irq_flag is set. */
/* Where the game thread spends its time, for device logs (no cost in the
 * generated code): every check at a loop back-edge (about once per ms, when
 * the timer has fired) records the address it was called from, i.e. a loop in
 * a recompiled function. gc_hot_report() logs the top ones as offsets from
 * gk_irq; tools/hot_report.py turns them into function names. */
#define HOT_N 512
static uintptr_t s_hot_pc[HOT_N];
static uint32_t s_hot_n[HOT_N], s_hot_total, s_hot_irq;
static volatile int s_hot_tick;
__attribute__((weak)) uint32_t xl_guest_of_host(uintptr_t pc);   /* xl_boot.c, in the self-translating build */
static void hot_sample(uintptr_t pc) {
    uint32_t h = (uint32_t)(pc >> 2) * 2654435761u >> 23;     /* 9 bits */
    for (int k = 0; k < 8; k++) {
        uint32_t i = (h + (uint32_t)k) & (HOT_N - 1);
        if (s_hot_pc[i] == pc) { s_hot_n[i]++; s_hot_total++; return; }
        if (!s_hot_pc[i]) { s_hot_pc[i] = pc; s_hot_n[i] = 1; s_hot_total++; return; }
    }
}
void gc_hot_report(void) {
    if (s_hot_total < 50) return;
    int top[8]; int nt = 0;
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int i = 0; i < HOT_N; i++) {
            if (!s_hot_pc[i]) continue;
            int used = 0; for (int j = 0; j < nt; j++) if (top[j] == i) used = 1;
            if (!used && (best < 0 || s_hot_n[i] > s_hot_n[best])) best = i;
        }
        if (best < 0) break;
        top[nt++] = best;
    }
    char line[400]; int o = snprintf(line, sizeof line, "perf:   game loops (%u samples, %u%% in interrupts):", (unsigned)s_hot_total, (unsigned)(100u * s_hot_irq / s_hot_total));
    for (int j = 0; j < nt && o < 360; j++) {
        uint32_t g = xl_guest_of_host ? xl_guest_of_host(s_hot_pc[top[j]]) : 0;   /* translated code: its guest function */
        if (g) o += snprintf(line + o, sizeof line - (size_t)o, " f%08X %u%%", (unsigned)g, (unsigned)(100u * s_hot_n[top[j]] / s_hot_total));
        else o += snprintf(line + o, sizeof line - (size_t)o, " %+ld %u%%", (long)((intptr_t)s_hot_pc[top[j]] - (intptr_t)(uintptr_t)&gk_irq),
                           (unsigned)(100u * s_hot_n[top[j]] / s_hot_total));
    }
    host_log("%s", line);
    memset(s_hot_pc, 0, sizeof s_hot_pc); memset(s_hot_n, 0, sizeof s_hot_n); s_hot_total = 0; s_hot_irq = 0;
}
uint32_t gc_irq_by_cause[16];
extern uint32_t gx_frame_count;
static void irq_(CPU *restrict c);
__attribute__((noinline)) void gk_irq(CPU *restrict c) {
    PROF_IN(PROF_IRQ);
    if (s_hot_tick) {                       /* time-driven: only the timer's own ticks are sampled */
        s_hot_tick = 0;
        if (!s_in_idle) { extern int gc_irq_depth(void); hot_sample((uintptr_t)__builtin_return_address(0)); s_hot_irq += gc_irq_depth() > 0; }
    }
    irq_(c);
    PROF_OUT();
}
static void irq_(CPU *restrict c) {
    gk_irq_n++;
    gk_irq_flag = 0;
    {   static int slow = -1;                  /* R3V_GAME_LOAD=us: busy time added per millisecond of game code (timing tests) */
        static uint32_t from, until; extern uint32_t gx_frame_count;
        if (slow < 0) { slow = getenv("R3V_GAME_LOAD") ? atoi(getenv("R3V_GAME_LOAD")) : 0; from = getenv("R3V_GAME_LOAD_FROM") ? (uint32_t)atoi(getenv("R3V_GAME_LOAD_FROM")) : 0;
                        until = getenv("R3V_GAME_LOAD_UNTIL") ? (uint32_t)atoi(getenv("R3V_GAME_LOAD_UNTIL")) : ~0u; }
        if (slow && !s_in_idle && gx_frame_count >= from && gx_frame_count < until) { uint64_t t = host_time_us(); while (host_time_us() - t < (uint64_t)slow) { } }
    }
    gc_tick();
    if (!(c->msr & MSR_EE)) { s_irq_deferred = 1; return; }
    if (s_dec_armed && (int64_t)(gc_tb_now() - s_dec_target) >= 0) {
        s_dec_armed = 0;
        gc_exception(c, EXC_DECREMENTER);
        return;
    }
    {   uint32_t pc_ = gc_pi_cause() & s_pi_mask & 0xFFFF;
        if (pc_) {
            for (int b = 0; b < 16; b++) if (pc_ & (1u << b)) gc_irq_by_cause[b]++;
#ifdef GK_TRACE_CALLS
            extern uint32_t gk_trace_ring[1024]; extern uint32_t gk_trace_pos;
            uint32_t tp0 = gk_trace_pos;
#endif
            gc_exception(c, EXC_EXTERNAL);
#ifdef GK_TRACE_CALLS
            {   static int nlog; static int want = -1; if (want < 0) want = getenv("R3V_IRQ_TRACE") ? atoi(getenv("R3V_IRQ_TRACE")) : 0;
                if (want && (pc_ & (1u << want)) && nlog < 12 && gx_frame_count > 1500) {
                    nlog++; uint32_t n = gk_trace_pos - tp0; char l[1200]; int o = snprintf(l, sizeof l, "irq cause %x: %u calls:", (unsigned)pc_, (unsigned)n);
                    for (uint32_t k = 0; k < n && k < 120 && o < 1150; k++) o += snprintf(l + o, sizeof l - (size_t)o, " %x", (unsigned)gk_trace_ring[(tp0 + k) & 1023]);
                    host_log("%s", l);
                }
            }
#endif
        }
    }
}

/* Device time profile (self-translating build): the translated code stores
 * the running function's number at guest RAM base - 40 (on entry and after
 * each call it makes); the 1 kHz timer samples it. */
uint32_t *gc_prof_counts; int gc_prof_n;
static uint32_t s_prof_total, s_prof_idle;
__attribute__((weak)) uint32_t xl_func_start(int id);
/* generated code compiled with profile marks (the PC-built code): the profile
 * is on unless R3V_PROFILE=0; its numbers are gk_func_table indices */
void gc_prof_enable(int n) {
    const char *pe = getenv("R3V_PROFILE");
    if (gc_prof_counts || (pe && atoi(pe) == 0) || n <= 0) return;
    gc_prof_counts = (uint32_t *)calloc((size_t)n + 16, 4);
    if (gc_prof_counts) gc_prof_n = n;
}
static uint32_t prof_name(int id) {
    uint32_t a = xl_func_start ? xl_func_start(id) : 0;      /* translated code */
    if (!a && id >= 0 && (uint32_t)id < gk_func_count) a = gk_func_table[id].addr;
    return a;
}
void gc_prof_report(void) {
    reg_report();
    if (!gc_prof_counts || s_prof_total < 200) return;
    int top[14], nt = 0;
    for (int k = 0; k < 14; k++) {
        int best = -1;
        for (int i = 0; i < gc_prof_n + PROF_NCAT; i++) {
            if (!gc_prof_counts[i]) continue;
            int used = 0; for (int j = 0; j < nt; j++) if (top[j] == i) used = 1;
            if (!used && (best < 0 || gc_prof_counts[i] > gc_prof_counts[best])) best = i;
        }
        if (best < 0) break;
        top[nt++] = best;
    }
    char line[480];
    int o = snprintf(line, sizeof line, "perf:   time profile (%u samples, idle %u%%):", (unsigned)s_prof_total, (unsigned)(100u * s_prof_idle / s_prof_total));
    static const char *cat[PROF_NCAT] = { "[interrupt checks]", "[pipe flushes]", "[hardware registers]", "[indirect call lookups]" };
    for (int j = 0; j < nt && o < 440; j++) {
        if (top[j] >= gc_prof_n) o += snprintf(line + o, sizeof line - (size_t)o, " %s %.1f%%", cat[top[j] - gc_prof_n], 100.0 * gc_prof_counts[top[j]] / s_prof_total);
        else o += snprintf(line + o, sizeof line - (size_t)o, " f%08X %.1f%%", (unsigned)prof_name(top[j]),
                           100.0 * gc_prof_counts[top[j]] / s_prof_total);
    }
    host_log("%s", line);
    {   /* the runtime's share as a whole */
        uint32_t rt = 0; for (int k = 0; k < PROF_NCAT; k++) rt += gc_prof_counts[gc_prof_n + k];
        o = snprintf(line, sizeof line, "perf:   runtime work on the game thread: %.1f%% of samples (", 100.0 * rt / s_prof_total);
        for (int k = 0; k < PROF_NCAT; k++) o += snprintf(line + o, sizeof line - (size_t)o, "%s%s %.1f%%", k ? ", " : "", cat[k], 100.0 * gc_prof_counts[gc_prof_n + k] / s_prof_total);
        host_log("%s)", line);
    }
    if (gc_prof_counts[gc_prof_n + PROF_HW] >= 10) {   /* which registers that time went to */
        o = snprintf(line, sizeof line, "perf:   hardware register time by register:");
        for (int k = 0; k < 6; k++) {
            int best = -1;
            for (int i = 0; i < 64; i++) if (s_reg_samp[i].n && (best < 0 || s_reg_samp[i].n > s_reg_samp[best].n)) best = i;
            if (best < 0) break;
            o += snprintf(line + o, sizeof line - (size_t)o, " %c%08x %.1f%%", (s_reg_samp[best].key & 1) ? 'W' : 'R',
                          (unsigned)(s_reg_samp[best].key & ~3u), 100.0 * s_reg_samp[best].n / s_prof_total);
            s_reg_samp[best].n = 0;
        }
        host_log("%s", line);
    }
    memset((void *)s_reg_samp, 0, sizeof s_reg_samp);
    memset(gc_prof_counts, 0, sizeof *gc_prof_counts * (size_t)(gc_prof_n + PROF_NCAT));
    s_prof_total = s_prof_idle = 0;
}
void gc_timer_cb(void *arg) {
    (void)arg;
    if (gc_prof_counts && gk_mem) {
        if (s_in_idle) s_prof_idle++;
        else {
            uint32_t id = ((volatile uint32_t *)gk_mem)[-10];
            if (id < (uint32_t)gc_prof_n + PROF_NCAT) gc_prof_counts[id]++;
            if (id == (uint32_t)gc_prof_n + PROF_HW) {
                uint32_t k = s_reg_cur, h = ((k >> 2) * 2654435761u) >> 26;
                for (int i = 0; i < 64; i++, h = (h + 1) & 63)
                    if (s_reg_samp[h].key == k || !s_reg_samp[h].key) { s_reg_samp[h].key = k; s_reg_samp[h].n++; break; }
            }
        }
        s_prof_total++;
    }
    s_hot_tick = 1; gk_irq_flag = 1;
}

uint64_t gk_idle_us;                        /* time the guest spent idle (stats) */
#if !defined(__vita__)
#include <time.h>
/* R3V_CPUBENCH=from,to (desktop): CPU time the game thread used between two
 * presented frames, for comparing code generation changes */
static void cpubench(void) {
    static int from = -2, to; static uint64_t t0;
    if (from == -2) { const char *e = getenv("R3V_CPUBENCH"); from = -1; if (e) { from = atoi(e); const char *k = strchr(e, ','); to = k ? atoi(k + 1) : from + 600; } }
    if (from < 0) return;
    struct timespec ts; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
    if (!t0 && gx_frame_count >= (uint32_t)from) t0 = now;
    if (t0 && gx_frame_count >= (uint32_t)to) { host_log("cpubench: game thread %.3f s of CPU for frames %d-%d", (double)(now - t0) / 1e6, from, to); from = -1; }
}
#else
static void cpubench(void) {}
#endif
void gk_idle(CPU *restrict c) {
    gk_idle_calls++;
    cpubench();
    {   uint64_t t = host_time_us(); if (t - s_idle_exit_us > 500) s_idle_start_us = t; }
    s_in_idle = 1;
    gc_fifo_flush();                        /* the GPU may owe us an interrupt */
    gx_drain_events();
    if (!gk_irq_flag) {
        uint64_t t0 = host_time_us();
        int gc_vi_pull(uint64_t);
        while (!gk_irq_flag) {
            if (gc_vi_pull(host_time_us())) break;
            host_idle_wait();
        }
        gk_idle_us += host_time_us() - t0;
        static int tl = -1; if (tl < 0) tl = getenv("R3V_VI_LOG") != NULL;
        if (tl && host_time_us() - t0 > 1000) host_log("idle %llu..%llu us (%llu)", (unsigned long long)t0, (unsigned long long)host_time_us(), (unsigned long long)(host_time_us() - t0));
    }
    gk_irq(c);
    s_in_idle = 0;
    s_idle_exit_us = host_time_us();
}

void gk_sc(CPU *restrict c) { gc_exception(c, EXC_SYSCALL); }
void gk_trap(CPU *restrict c, uint32_t addr) { c->pc = addr; host_log("trap at %08x", (unsigned)addr); gc_exception(c, EXC_PROGRAM); }
void gk_illegal(CPU *restrict c, uint32_t addr, uint32_t w) {
    (void)c; host_fatal("illegal instruction %08x at %08x (add it to the config if this is data)", (unsigned)(w), (unsigned)(addr));
}
void gk_unresolved(CPU *restrict c, uint32_t addr, const char *what) {
    host_fatal("unresolved %s to %08x (lr=%08x). Add it to [functions] extra in the game config.", what, (unsigned)addr, (unsigned)c->lr);
}

static void card_flush_at_exit(void) { gc_card_flush(1); }
void gc_hw_init(void) {
    sram_init();
    card_init(0);
    card_init(1);
    atexit(card_flush_at_exit);
    s_vi_field_start = 0;
    host_timer_start(gc_timer_cb, NULL, 1000);
}
