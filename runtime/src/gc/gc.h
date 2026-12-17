/* Internal interfaces of the GameCube runtime. */
#pragma once
#include "gekko.h"
#include "../../../platform/host.h"

/* ---- clocks */
#define GC_CPU_HZ   486000000u
#define GC_BUS_HZ   162000000u
#define GC_TB_HZ    (GC_BUS_HZ / 4)          /* time base / decrementer */
#define GC_VI_HZ_NUM 60000u                  /* NTSC field rate 59.94 Hz */
#define GC_VI_HZ_DEN 1001u

/* ---- PI interrupt causes (INTSR bit numbers) */
enum {
    IRQ_PI_ERR = 0, IRQ_RSW = 1, IRQ_DI = 2, IRQ_SI = 3, IRQ_EXI = 4, IRQ_AI = 5,
    IRQ_DSP = 6, IRQ_MI = 7, IRQ_VI = 8, IRQ_PE_TOKEN = 9, IRQ_PE_FINISH = 10,
    IRQ_CP = 11, IRQ_DEBUG = 12, IRQ_HSP = 13,
};

/* ---- exceptions (Dolphin OS numbering, handler table at 0x80003000) */
enum { EXC_SYSTEM_RESET = 0, EXC_MACHINE_CHECK, EXC_DSI, EXC_ISI, EXC_EXTERNAL,
       EXC_ALIGNMENT, EXC_PROGRAM, EXC_FP_UNAVAIL, EXC_DECREMENTER, EXC_SYSCALL,
       EXC_TRACE, EXC_PERF_MON, EXC_BREAKPOINT, EXC_RESERVED, EXC_THERMAL };

#define MSR_EE 0x8000u
#define MSR_FP 0x2000u
#define MSR_IR 0x0020u
#define MSR_DR 0x0010u
#define MSR_RI 0x0002u


/* ---- core */
void     gc_mem_init(void);
uint8_t *gc_aram(void);
uint64_t gc_tb_now(void);
void     gc_raise(int cause, int on);        /* set/clear a PI interrupt source */
uint32_t gc_pi_cause(void);
void     gc_kick(void);                      /* request an interrupt check */
void     gc_tick(void);                      /* time-driven devices (VI, DEC, AI) */

/* ---- devices: register file access, offset relative to device base */
uint32_t gc_cp_read(uint32_t off, int size);
void     gc_cp_write(uint32_t off, uint32_t v, int size);
uint32_t gc_pe_read(uint32_t off, int size);
void     gc_pe_write(uint32_t off, uint32_t v, int size);
uint32_t gc_vi_read(uint32_t off, int size);
void     gc_vi_write(uint32_t off, uint32_t v, int size);
void     gc_vi_tick(uint64_t now_us);
uint32_t gc_pi_read(uint32_t off, int size);
void     gc_pi_write(uint32_t off, uint32_t v, int size);
uint32_t gc_dsp_read(uint32_t off, int size);
void     gc_dsp_write(uint32_t off, uint32_t v, int size);
void     gc_dsp_tick(uint64_t now_us);
uint32_t gc_di_read(uint32_t off, int size);
void     gc_di_write(uint32_t off, uint32_t v, int size);
uint32_t gc_si_read(uint32_t off, int size);
void     gc_si_write(uint32_t off, uint32_t v, int size);
uint32_t gc_exi_read(uint32_t off, int size);
void     gc_exi_write(uint32_t off, uint32_t v, int size);
uint32_t gc_ai_read(uint32_t off, int size);
void     gc_ai_write(uint32_t off, uint32_t v, int size);
void     gc_fifo_write(uint32_t v, int size);  /* write-gather pipe */

/* ---- disc */
int      gc_disc_open(const char *path);
int      gc_disc_read(uint64_t off, void *dst, uint32_t len);
uint32_t gc_disc_u32(uint64_t off);
void     gc_disc_game_id(char out[7]);
int      gc_disc_file(int i, const char **path, uint32_t *off, uint32_t *size);
void     gc_sha1(const uint8_t *data, size_t len, char hex[41]);

/* ---- graphics */
void     gx_init(void);
void     gx_feed(const uint8_t *data, uint32_t len);   /* command stream bytes */
void     gx_reset_fifo_state(void);
extern uint32_t gx_frame_count;
void gx_vi_field(uint32_t xfb, int width, int height, uint32_t stride);   /* CPU-drawn XFB check */
void gx_gl_thread_switch(void);
void gc_fifo_flush(void);
void gx_perf_report(void);                  /* logs fps and time split every 5 s */                   /* push a partial gather-pipe burst to the GPU */             /* before a guest thread switch: release GL */

/* ---- exceptions / threads */
void     gc_exception(CPU *c, int exc);                 /* deliver an exception */
void     gc_threads_init(CPU *main_cpu);
CPU     *gc_current_cpu(void);
void     hle_OSLoadContext(CPU *restrict c);
/* REL modules recompiled at fixed addresses (rel.c) */
void     hle_OSLink(CPU *restrict c, gk_func orig);
void     hle_OSUnlink(CPU *restrict c, gk_func orig);
uint32_t gc_rel_reserved_low(void);     /* lowest fixed module address, or ~0 */
int      gc_rfi_to(CPU *restrict c, uint32_t srr0);

/* ---- boot */
int      gc_boot(const char *disc_path);
void     gc_run(void);

/* big-endian helpers for host-side access to guest memory */
static inline uint32_t gc_r32(uint32_t ea) { return MR32(ea); }
static inline void gc_w32(uint32_t ea, uint32_t v) { MW32(ea, v); }
static inline uint8_t *gc_host_ptr(uint32_t ea) { return gk_mem + (ea & 0x01FFFFFFu); }
