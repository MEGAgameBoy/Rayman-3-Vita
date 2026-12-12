/* High-level emulation of the AX audio microcode (the DSP program the SDK's AX
 * library runs). Every 5 ms the CPU sends a command list: set up the mix
 * buffers, process the list of voice parameter blocks (PBs), write the mixed
 * samples out for the audio DMA. Each PB says where its sample data is in
 * ARAM (ADPCM, 16- or 8-bit PCM), how fast to play it, its volume ramps and
 * whether it loops. Here every running voice is decoded, resampled (linear),
 * mixed into left/right, and its PB written back with the new position; a
 * voice that reaches the end of a one-shot sample is stopped, which is how the
 * game learns that a sound or a line of dialogue has finished.
 *
 * Not emulated: the polyphase resampler (linear instead), aux buses and
 * effects, surround, initial time delay. Layouts follow the GameCube SDK
 * of this game (AXPB is 0xEC bytes, 93 words of fields, mixer control 16 bits). R3V_AXDUMP=n logs the first
 * n command lists and the PBs they reach. */
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>

uint8_t *gc_aram(void);

#define AX_SPMS 32                      /* samples per ms at 32 kHz */
#define AX_FRAME (5 * AX_SPMS)

/* PB word offsets */
enum {
    PB_NEXT_HI = 0, PB_NEXT_LO = 1, PB_SRC_TYPE = 4, PB_MIXER_CTRL = 6, PB_RUNNING = 7, PB_IS_STREAM = 8,
    PB_VOL_L = 9, PB_VOL_L_D = 10, PB_VOL_R = 11, PB_VOL_R_D = 12,
    PB_UPD_NUM = 34, PB_UPD_HI = 39, PB_UPD_LO = 40,
    PB_VE_VOL = 50, PB_VE_DELTA = 51,
    PB_LOOPING = 55, PB_FORMAT = 56, PB_LOOP_HI = 57, PB_LOOP_LO = 58, PB_END_HI = 59, PB_END_LO = 60,
    PB_CUR_HI = 61, PB_CUR_LO = 62,
    PB_COEFS = 63, PB_GAIN = 79, PB_PRED_SCALE = 80, PB_YN1 = 81, PB_YN2 = 82,
    PB_RATIO_HI = 83, PB_RATIO_LO = 84, PB_FRAC = 85, PB_LAST = 86,
    PB_LOOP_PRED_SCALE = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92,
    PB_WORDS = 118,                     /* 0xEC bytes: 93 words of fields, then padding */
    PB_FIELDS = 93
};

static int32_t s_left[AX_FRAME], s_right[AX_FRAME], s_surround[AX_FRAME];
static int s_dump;                      /* lists still to log */
static int s_dump_pbs = -1;             /* running PBs still to log */
uint32_t gc_ax_voices;                  /* stats: voice-frames processed */

static inline uint16_t rd16(uint32_t a) { a &= 0x01FFFFFEu; return (uint16_t)(gk_mem[a] << 8 | gk_mem[a + 1]); }
static inline void wr16(uint32_t a, uint16_t v) { a &= 0x01FFFFFEu; gk_mem[a] = (uint8_t)(v >> 8); gk_mem[a + 1] = (uint8_t)v; }
static inline uint8_t aram8(uint32_t a) { return gc_aram()[a & 0x00FFFFFFu]; }
static inline int16_t clamp16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }

/* the DSP accelerator: one sample from ARAM, handling the end of the sample */
typedef struct { uint16_t *pb; uint32_t cur, end, loop; int stopped; } acc;

static int16_t acc_sample(acc *a) {
    uint16_t *pb = a->pb;
    if (a->stopped) return 0;
    int32_t v;
    switch (pb[PB_FORMAT]) {
    case 0x00: {                                    /* 4-bit ADPCM, 14 samples per 8-byte frame */
        if ((a->cur & 15) == 0) { pb[PB_PRED_SCALE] = aram8((a->cur & ~15u) >> 1); a->cur += 2; }
        int ps = pb[PB_PRED_SCALE], scale = 1 << (ps & 15), ci = (ps >> 4) & 7;
        int32_t c1 = (int16_t)pb[PB_COEFS + 2 * ci], c2 = (int16_t)pb[PB_COEFS + 2 * ci + 1];
        int n = aram8(a->cur >> 1);
        n = (a->cur & 1) ? (n & 15) : (n >> 4);
        if (n >= 8) n -= 16;
        v = scale * n + ((0x400 + c1 * (int16_t)pb[PB_YN1] + c2 * (int16_t)pb[PB_YN2]) >> 11);
        v = clamp16(v);
        pb[PB_YN2] = pb[PB_YN1]; pb[PB_YN1] = (uint16_t)v;
        a->cur++;
        break;
    }
    case 0x0A:                                      /* 16-bit PCM */
        v = (int16_t)(aram8(a->cur * 2) << 8 | aram8(a->cur * 2 + 1));
        pb[PB_YN2] = pb[PB_YN1]; pb[PB_YN1] = (uint16_t)v;
        a->cur++;
        break;
    case 0x19:                                      /* 8-bit PCM */
        v = (int16_t)(aram8(a->cur) << 8);
        pb[PB_YN2] = pb[PB_YN1]; pb[PB_YN1] = (uint16_t)v;
        a->cur++;
        break;
    default:
        a->stopped = 1;
        pb[PB_RUNNING] = 0;
        return 0;
    }
    if (a->cur > a->end) {                          /* past the last sample */
        if (pb[PB_LOOPING]) {
            pb[PB_PRED_SCALE] = pb[PB_LOOP_PRED_SCALE];
            if (!pb[PB_IS_STREAM]) { pb[PB_YN1] = pb[PB_LOOP_YN1]; pb[PB_YN2] = pb[PB_LOOP_YN2]; }
            a->cur = a->loop;
        } else {
            pb[PB_RUNNING] = 0;                     /* one-shot sample done */
            a->stopped = 1;
        }
    }
    return (int16_t)v;
}

static void mix(int32_t *out, const int16_t *in, int n, uint16_t *pb, int vol_w, int ramp) {
    uint16_t vol = pb[vol_w];
    int16_t d = ramp ? (int16_t)pb[vol_w + 1] : 0;
    for (int i = 0; i < n; i++) {
        int32_t s = (int32_t)(((int64_t)in[i] * vol) >> 15);
        out[i] += clamp16(s);
        vol = (uint16_t)(vol + d);
    }
    pb[vol_w] = vol;
}

/* one ms of one voice into the buffers at offset ms * 32 */
static void voice_ms(uint16_t *pb, int ms) {
    if (!pb[PB_RUNNING]) return;
    acc a = { pb, (uint32_t)pb[PB_CUR_HI] << 16 | pb[PB_CUR_LO], (uint32_t)pb[PB_END_HI] << 16 | pb[PB_END_LO],
              (uint32_t)pb[PB_LOOP_HI] << 16 | pb[PB_LOOP_LO], 0 };
    int16_t smp[AX_SPMS];
    uint32_t ratio = (uint32_t)pb[PB_RATIO_HI] << 16 | pb[PB_RATIO_LO], pos = pb[PB_FRAC];
    int16_t *last = (int16_t *)&pb[PB_LAST];
    if (pb[PB_SRC_TYPE] == 2) {                     /* no resampling */
        for (int i = 0; i < AX_SPMS; i++) smp[i] = acc_sample(&a);
    } else {                                        /* linear (also stands in for the polyphase filter) */
        for (int i = 0; i < AX_SPMS; i++) {
            smp[i] = (int16_t)(last[2] + (((int32_t)last[3] - last[2]) * (int32_t)(pos & 0xFFFF) >> 16));
            pos += ratio;
            while (pos >= 0x10000) {
                last[0] = last[1]; last[1] = last[2]; last[2] = last[3];
                last[3] = acc_sample(&a);
                pos -= 0x10000;
            }
        }
        pb[PB_FRAC] = (uint16_t)pos;
    }
    pb[PB_CUR_HI] = (uint16_t)(a.cur >> 16); pb[PB_CUR_LO] = (uint16_t)a.cur;
    /* volume envelope */
    uint16_t ve = pb[PB_VE_VOL];
    int16_t ved = (int16_t)pb[PB_VE_DELTA];
    for (int i = 0; i < AX_SPMS; i++) { smp[i] = clamp16(((int32_t)smp[i] * ve) >> 15); ve = (uint16_t)(ve + ved); }
    pb[PB_VE_VOL] = ve;
    uint16_t mc = pb[PB_MIXER_CTRL];
    int ramp = (mc & 0x0004) != 0;
    if (mc & 0x0001) mix(s_left + ms * AX_SPMS, smp, AX_SPMS, pb, PB_VOL_L, ramp);
    if (mc & 0x0002) mix(s_right + ms * AX_SPMS, smp, AX_SPMS, pb, PB_VOL_R, ramp);
}

static void process_pbs(uint32_t addr) {
    uint16_t pb[PB_WORDS];
    int guard = 0;
    while (addr && guard++ < 256) {
        uint32_t a = addr & 0x01FFFFFFu;
        if (a + 2 * PB_WORDS > GK_MEM1_SIZE) break;
        for (int i = 0; i < PB_WORDS; i++) pb[i] = rd16(a + 2 * i);
        static int shown;
        if (pb[PB_RUNNING] && shown < s_dump_pbs && ++shown)
            host_log("AX PB %08x: next %04x%04x src %u mix %04x run %u stream %u volLR %04x %04x ve %04x fmt %02x loop %u %04x%04x end %04x%04x cur %04x%04x ratio %04x%04x",
                     (unsigned)addr, pb[0], pb[1], pb[PB_SRC_TYPE], pb[PB_MIXER_CTRL], pb[PB_RUNNING], pb[PB_IS_STREAM], pb[PB_VOL_L], pb[PB_VOL_R],
                     pb[PB_VE_VOL], pb[PB_FORMAT], pb[PB_LOOPING], pb[PB_LOOP_HI], pb[PB_LOOP_LO], pb[PB_END_HI], pb[PB_END_LO],
                     pb[PB_CUR_HI], pb[PB_CUR_LO], pb[PB_RATIO_HI], pb[PB_RATIO_LO]);
        uint32_t upd = ((uint32_t)pb[PB_UPD_HI] << 16 | pb[PB_UPD_LO]) & 0x01FFFFFFu;
        uint32_t ui = 0;
        if (pb[PB_RUNNING]) gc_ax_voices++;
        for (int ms = 0; ms < 5; ms++) {
            for (uint32_t k = 0; k < pb[PB_UPD_NUM + ms] && upd; k++, ui++) {   /* parameter changes due in this ms */
                uint16_t off = rd16(upd + 4 * ui), val = rd16(upd + 4 * ui + 2);
                if (off < PB_WORDS) pb[off] = val;
            }
            voice_ms(pb, ms);
        }
        for (int i = 0; i < PB_FIELDS; i++) wr16(a + 2 * i, pb[i]);
        addr = (uint32_t)pb[PB_NEXT_HI] << 16 | pb[PB_NEXT_LO];
    }
}

static void setup(uint32_t addr) {
    int32_t *bufs[3] = { s_left, s_right, s_surround };
    for (int b = 0; b < 3; b++) {
        uint32_t w = addr + 6u * (uint32_t)b;
        int32_t v = (int32_t)((uint32_t)rd16(w) << 16 | rd16(w + 2));
        int16_t d = (int16_t)rd16(w + 4);
        for (int i = 0; i < AX_FRAME; i++) { bufs[b][i] = v; v += d; }
    }
}

static void output(uint32_t surround_addr, uint32_t lr_addr) {
    uint32_t s = surround_addr & 0x01FFFFFFu, o = lr_addr & 0x01FFFFFFu;
    if (s + 4 * AX_FRAME <= GK_MEM1_SIZE)
        for (int i = 0; i < AX_FRAME; i++) { uint32_t v = (uint32_t)s_surround[i]; wr16(s + 4 * i, (uint16_t)(v >> 16)); wr16(s + 4 * i + 2, (uint16_t)v); }
    if (o + 4 * AX_FRAME <= GK_MEM1_SIZE)
        for (int i = 0; i < AX_FRAME; i++) {          /* the audio DMA expects right, left */
            wr16(o + 4 * i, (uint16_t)clamp16(s_right[i]));
            wr16(o + 4 * i + 2, (uint16_t)clamp16(s_left[i]));
        }
}

/* runs one command list; returns 0 if it contained something not understood */
int gc_ax_cmdlist(uint32_t addr, uint32_t size) {
    if (s_dump_pbs < 0) { s_dump_pbs = getenv("R3V_AXDUMP") ? atoi(getenv("R3V_AXDUMP")) : 0; s_dump = s_dump_pbs; }
    uint32_t a = addr & 0x01FFFFFFu, end = a + size, pb_addr = 0;
    int ok = 1;
    if (s_dump > 0) {
        char line[400]; int n = snprintf(line, sizeof line, "AX list %08x (%u bytes):", (unsigned)addr, (unsigned)size);
        for (uint32_t i = 0; i < size / 2 && i < 40 && n < 360; i++) n += snprintf(line + n, sizeof line - n, " %04x", rd16(a + 2 * i));
        host_log("%s", line);
    }
#define ARG32() (a += 4, (uint32_t)rd16(a - 4) << 16 | rd16(a - 2))
    while (a + 2 <= end) {
        uint16_t cmd = rd16(a); a += 2;
        switch (cmd) {
        case 0x00: setup(ARG32()); break;                          /* initial mix buffer values */
        case 0x02: pb_addr = ARG32(); break;                       /* first PB */
        case 0x03: process_pbs(pb_addr); break;                    /* run the voices */
        case 0x07: (void)ARG32(); break;                           /* main L/R from memory: not needed */
        case 0x0A: (void)ARG32(); break;                           /* compressor table */
        case 0x0E: { uint32_t s = ARG32(), lr = ARG32(); output(s, lr); break; }
        case 0x0F: a = end; break;                                 /* end */
        case 0x12: a += 2; break;                                  /* one word (volume) */
        default: {
            static int warned;
            if (warned++ < 8) host_log("AX: unknown command %04x in list %08x", cmd, (unsigned)addr);
            ok = 0; a = end;
            break;
        }
        }
    }
#undef ARG32
    if (s_dump > 0) s_dump--;
    return ok;
}
