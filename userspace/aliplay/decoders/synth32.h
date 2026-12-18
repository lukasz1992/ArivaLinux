/* synth32.h: the polyphase synthesis shared by mp2.c and mp3.c (synth32.c) */
#ifndef ALIPLAY_SYNTH32_H
#define ALIPLAY_SYNTH32_H

#include <stdint.h>
typedef int32_t s32;
typedef int16_t s16;

void synth32(const int32_t *x, int32_t *vc, unsigned int at, const int32_t *window, int64_t rnd, int16_t *out);

#endif
