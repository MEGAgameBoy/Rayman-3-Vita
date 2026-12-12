/* Audio output shared by the hosts: the game hands over 32 kHz stereo in 5 ms
 * bursts (audio DMA blocks), the device wants a steady stream at its own rate.
 *
 *  - a ring buffer between the two, filled by the game thread and drained by
 *    the audio thread, with a target latency (R3V_AUDIO_LATENCY, ms, default
 *    150) that is built up before playing starts and again after a dropout;
 *  - stretching (R3V_AUDIO_STRETCH=1, off by default: on the device it
 *    sounded glitchy): when the game delivers less
 *    than real time (heavy scenes), the sound is slowed down without changing
 *    its pitch instead of breaking up. Overlap-add of 16 ms grains, each placed
 *    where it best matches the end of the previous one (WSOLA), up to 2x slower;
 *    at normal speed the grains line up exactly and the sound passes unchanged;
 *  - a resampler to the output rate that keeps its phase across calls (the old
 *    one restarted every 5 ms block, a 200 Hz rattle) and corrects small drifts
 *    in the buffer level by playing up to 2% faster or slower. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "audio_out.h"

#define RING (1 << 15)                  /* source frames (about 1 s at 32 kHz) */
#define GRAIN 512                       /* grain length, source frames (16 ms) */
#define OVL 128                         /* overlap between grains */
#define SEEK 96                         /* alignment search, +- frames */
#define MID 8192                        /* stretched frames waiting for the resampler */

static int16_t s_ring[RING * 2];
static volatile uint32_t s_wr;          /* frames written (game thread) */
static volatile uint32_t s_keep;        /* oldest frame the audio thread still needs */
static int s_src_rate = 32000, s_out_rate = 48000;
static uint32_t s_target = 3200;        /* latency target, source frames */
static int s_ms = 150;                  /* latency target, ms */
static int s_stretch = 1;

/* audio thread state */
static uint32_t s_ip;                   /* nominal input position of the next grain */
static int s_playing;
static int16_t s_tail[OVL * 2];         /* end of the last grain, not output yet */
static int s_have_tail;
static int16_t s_mid[MID * 2];
static uint32_t s_mid_rd, s_mid_wr;     /* frame counters into s_mid */
static uint32_t s_phase;                /* resampler position in s_mid, 16.16 */
static float s_win[OVL];
uint32_t ao_underruns, ao_stretched;    /* stats: dropouts, grains played slower */

void ao_init(int out_rate) {
    s_out_rate = out_rate;
    const char *e = getenv("R3V_AUDIO_LATENCY");
    int ms = e ? atoi(e) : 150;
    if (ms < 40) ms = 40;
    if (ms > 500) ms = 500;
    s_ms = ms;
    s_target = (uint32_t)(s_src_rate * ms / 1000);
    e = getenv("R3V_AUDIO_STRETCH");
    s_stretch = e && atoi(e) != 0;           /* off by default: on the device it sounded glitchy */
    for (int i = 0; i < OVL; i++) s_win[i] = (float)i / OVL;
}

void ao_push(const int16_t *s, int frames, int rate) {
    if (rate != s_src_rate && rate > 0) {   /* the game changed its rate: keep the latency in ms */
        s_src_rate = rate;
        s_target = (uint32_t)(rate * s_ms / 1000);
    }
    uint32_t w = s_wr, keep = __atomic_load_n(&s_keep, __ATOMIC_ACQUIRE);
    if (w - keep + (uint32_t)frames > RING - 16) return;        /* the audio thread is far behind: drop */
    for (int i = 0; i < frames; i++) {
        uint32_t k = (w + (uint32_t)i) & (RING - 1);
        s_ring[2 * k] = s[2 * i]; s_ring[2 * k + 1] = s[2 * i + 1];
    }
    __atomic_store_n(&s_wr, w + (uint32_t)frames, __ATOMIC_RELEASE);
}

static inline int16_t rs(uint32_t f, int ch) { return s_ring[2 * (f & (RING - 1)) + ch]; }

static void mid_put(int16_t l, int16_t r) {
    uint32_t k = s_mid_wr & (MID - 1);
    s_mid[2 * k] = l; s_mid[2 * k + 1] = r;
    s_mid_wr++;
}

/* one grain into s_mid; 0 if the ring does not hold enough yet */
static int grain(void) {
    uint32_t wr = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE);
    int32_t avail = (int32_t)(wr - s_ip);
    if (avail > (int32_t)(3 * s_target + GRAIN)) {               /* too much latency piled up: skip ahead */
        s_ip = wr - s_target;
        s_have_tail = 0;
        avail = (int32_t)s_target;
    }
    if (avail < GRAIN + SEEK) return 0;
    /* how much slower than real time: none while the buffer is comfortable,
     * then more as it empties, 2x when only one grain is left */
    float sf = 1.0f;
    int32_t hi = (int32_t)(s_target * 9 / 10), lo = GRAIN + SEEK;
    if (s_stretch && avail < hi) {
        sf = 1.0f + (float)(hi - avail) / (float)(hi - lo);
        if (sf > 2.0f) sf = 2.0f;
    }
    int best = 0;
    if (s_have_tail && sf > 1.001f) {                            /* align with the previous grain's end */
        float bc = -1e30f;
        for (int d = -SEEK; d <= SEEK; d += 2) {
            if ((int32_t)(s_ip + (uint32_t)d) - (int32_t)s_keep < 0) continue;
            float c = 0;
            for (int i = 0; i < OVL; i += 4)
                c += (float)(s_tail[2 * i] + s_tail[2 * i + 1]) * (float)(rs(s_ip + (uint32_t)(d + i), 0) + rs(s_ip + (uint32_t)(d + i), 1));
            if (c > bc) { bc = c; best = d; }
        }
        ao_stretched++;
    }
    uint32_t p = s_ip + (uint32_t)best;
    for (int i = 0; i < OVL; i++) {                              /* overlap: cross-fade from the old tail */
        int16_t l = rs(p + (uint32_t)i, 0), r = rs(p + (uint32_t)i, 1);
        if (s_have_tail) {
            float w = s_win[i];
            l = (int16_t)((float)s_tail[2 * i] * (1 - w) + (float)l * w);
            r = (int16_t)((float)s_tail[2 * i + 1] * (1 - w) + (float)r * w);
        }
        mid_put(l, r);
    }
    for (int i = OVL; i < GRAIN - OVL; i++) mid_put(rs(p + (uint32_t)i, 0), rs(p + (uint32_t)i, 1));
    for (int i = 0; i < OVL; i++) { s_tail[2 * i] = rs(p + (uint32_t)(GRAIN - OVL + i), 0); s_tail[2 * i + 1] = rs(p + (uint32_t)(GRAIN - OVL + i), 1); }
    s_have_tail = 1;
    s_ip += (uint32_t)((float)(GRAIN - OVL) / sf + 0.5f);       /* next grain's place in the input */
    __atomic_store_n(&s_keep, s_ip - SEEK, __ATOMIC_RELEASE);
    return 1;
}

void ao_pull(int16_t *out, int frames) {
    uint32_t wr = __atomic_load_n(&s_wr, __ATOMIC_ACQUIRE);
    if (!s_playing) {                                            /* build up the latency target first */
        if ((int32_t)(wr - s_ip) < (int32_t)s_target) { memset(out, 0, (size_t)frames * 4); return; }
        s_playing = 1;
    }
    /* small drift correction: up to 2% faster above the target, slower below */
    int32_t level = (int32_t)(wr - s_ip) + (int32_t)(s_mid_wr - s_mid_rd);
    float drift = 1.0f + 0.02f * ((float)level - (float)s_target) / (float)s_target;
    if (drift < 0.98f) drift = 0.98f;
    if (drift > 1.02f) drift = 1.02f;
    uint32_t step = (uint32_t)((double)s_src_rate / s_out_rate * drift * 65536.0);
    for (int i = 0; i < frames; i++) {
        while (s_mid_wr - s_mid_rd < 3) {
            if (!grain()) {                                       /* nothing left: dropout, rebuild the buffer */
                ao_underruns++;
                s_playing = 0;
                s_have_tail = 0;
                memset(out + 2 * i, 0, (size_t)(frames - i) * 4);
                return;
            }
        }
        uint32_t k0 = s_mid_rd & (MID - 1), k1 = (s_mid_rd + 1) & (MID - 1);
        int32_t f = (int32_t)(s_phase & 0xFFFF);
        out[2 * i] = (int16_t)(s_mid[2 * k0] + (((int32_t)s_mid[2 * k1] - s_mid[2 * k0]) * f >> 16));
        out[2 * i + 1] = (int16_t)(s_mid[2 * k0 + 1] + (((int32_t)s_mid[2 * k1 + 1] - s_mid[2 * k0 + 1]) * f >> 16));
        s_phase += step;
        s_mid_rd += s_phase >> 16;
        s_phase &= 0xFFFF;
    }
}
