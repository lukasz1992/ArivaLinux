/* resample_test.c: host test of mp2_resample() (decoders/mp2.c) with the piece sizes of core/audio.c pcm_out().
   Build (ASan/UBSan):  make resample_test   (or see the Makefile rule); exit 0 = pass.
   1. every n up to 2048 at every rate, into a buffer of exactly n * 48000 / rate + 2 frames (+1 for the rounding of
      the step): ASan reports a write past it;
   2. pcm_out's rule (pieces of 1152 input frames, fewer below 16 kHz) never reaches the 3460-frame res buffer;
   3. the max argument holds: a small buffer gets at most max frames. */
#include <stdio.h>
#include <stdlib.h>
#include "mp2.h"

#define RES_FRAMES 3460		/* core/audio.c */

static int fails;

static void check(int cond, const char *what, unsigned int rate, int n, int k)
{
	if (!cond) {
		fprintf(stderr, "FAIL %s: rate %u n %d k %d\n", what, rate, n, k);
		fails++;
	}
}

int main(void)
{
	static const unsigned int rates[] = { 7350, 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
	s16 *in = calloc(2 * 2048, sizeof(s16));

	for (int i = 0; i < 2 * 2048; i++)
		in[i] = (s16)(i * 37);
	for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
		unsigned int rate = rates[r];

		/* 1: tight buffers, n = 1 .. 2048 */
		for (int n = 1; n <= 2048; n++) {
			int room = (int)((unsigned long)n * 48000 / rate) + 3;
			s16 *out = malloc(sizeof(s16) * 2 * (size_t)room);
			int k = mp2_resample(in, n, rate, out, room);

			check(k >= 0 && k <= room, "tight", rate, n, k);
			free(out);
		}
		/* 2: pcm_out's pieces into res, a whole AAC SBR frame (2048) and the most one aac_decode gives (8192) */
		for (int total = 1; total <= 8192; total = total < 2048 ? total + 1 : total * 2) {
			unsigned int max_in = rate >= 16000 ? 1152 : rate * 1152 / 16000;
			s16 *res = malloc(sizeof(s16) * 2 * RES_FRAMES);

			for (int at = 0; at < total;) {
				int part = total - at > (int)max_in ? (int)max_in : total - at;
				int k = mp2_resample(in + 2 * (at % 1024), part, rate, res, RES_FRAMES);

				check(k < RES_FRAMES, "pcm_out piece reached the res limit", rate, part, k);
				at += part;
			}
			free(res);
		}
		/* 3: max clamps */
		{
			s16 *out = malloc(sizeof(s16) * 2 * 100);
			int k = mp2_resample(in, 2048, rate, out, 100);

			check(k <= 100, "max", rate, 2048, k);
			free(out);
		}
	}
	free(in);
	printf("resample_test: %s\n", fails ? "FAIL" : "ok");
	return fails ? 1 : 0;
}
