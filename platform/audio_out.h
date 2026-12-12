/* Audio output shared by the hosts (audio_out.c): game bursts in, steady stream out. */
#pragma once
#include <stdint.h>
void ao_init(int out_rate);
void ao_push(const int16_t *s, int frames, int rate);   /* game thread */
void ao_pull(int16_t *out, int frames);                  /* audio thread: always fills out */
extern uint32_t ao_underruns, ao_stretched;
