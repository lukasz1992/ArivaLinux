/* pace.c: live sound at the broadcaster's pace (see pace.h) */
#include <stdint.h>
#include "pace.h"

#define WINDOW 5000		/* ms; the arrival is uneven, its least lag is not */
#define FAR 54000		/* 0.6 s too late: a break has added it, to work it off takes minutes */
#define MOST (4 * 64)		/* 0.4 %: not heard as a change of pitch */

void pace_again(struct pace *p, uint64_t now)
{
	p->windows = p->seen = 0;
	p->rate = 0;
	p->since = now;
	p->full = 0;
	p->over = 0;
}

/* most: what is kept at the most */
void pace_look(struct pace *p, int64_t lag, uint64_t now, int64_t most)
{
	int64_t err;

	if (lag < -20 * 90000 || lag > 20 * 90000)	/* a new timeline, the clock is not there yet */
		return;
	p->lag = lag;
	if (!p->since)
		p->since = now;
	if (!p->seen || lag < p->low)
		p->low = lag;
	p->seen = 1;
	if (now - p->since < WINDOW)
		return;
	p->since = now;
	p->seen = 0;
	if (++p->windows == 1)		/* the start settles */
		return;
	if (p->windows <= 3) {
		if (p->windows == 2 || p->low < p->base)
			p->base = p->low;
		if (p->base > most)
			p->base = most;
		if (p->low - p->base > FAR)
			p->over = p->low - p->base;
		return;
	}
	/* 20 ms too much take out 1 frame of 1024 */
	if (p->low - p->base > FAR)
		p->over = p->low - p->base;
	err = (p->low - p->base) / 90;
	err = err < 4 ? 0 : err * 64 / 20;
	p->rate = err > MOST ? MOST : (unsigned int)err;
}

int64_t pace_jump(struct pace *p, int full, uint64_t now)
{
	int64_t much = p->lag - (p->windows >= 3 ? p->base : 45000);

	if (p->over) {
		much = p->over;
		p->over = 0;
		p->rate = 0;
		p->seen = 0;
		p->since = now;
		return much;
	}
	/* what is kept is itself too much for this stream (breaks of the network have added to it): a quarter less */
	if (much < 27000 && p->windows >= 3 && p->lag > 45000)
		much = p->lag / 4;
	else if (much < 27000)
		much = 0;
	if (!full || !much) {
		p->full = 0;
		return 0;
	}
	if (!p->full)
		p->full = now;
	if (now - p->full < 1000)
		return 0;
	p->full = 0;
	if (p->windows >= 3 && p->base > p->lag - much)
		p->base = p->lag - much;
	p->rate = 0;
	p->seen = 0;
	p->since = now;
	return much;
}

static int16_t clip(int32_t v)
{
	return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

unsigned int pace_cut(struct pace *p, int16_t *pcm, unsigned int n)
{
	unsigned int m, cut, at = 0;
	uint32_t step, pos = 0;
	int32_t w[4][2];		/* the frames around the position: the output overwrites them */

	p->acc += n * p->rate;
	cut = p->acc >> 16;
	if (!cut || n < 64 || n > 8192 || cut > n / 16)
		return n;
	p->acc &= 65535;
	p->cut += cut;
	m = n - cut;
	step = (uint32_t)(((uint64_t)(n - 1) << 16) / (m - 1));
	for (int c = 0; c < 2; c++) {
		w[0][c] = w[1][c] = pcm[c];
		w[2][c] = pcm[2 + c];
		w[3][c] = pcm[4 + c];
	}
	for (unsigned int i = 0; i < m; i++, pos += step) {
		int32_t t, a, b, d, e;

		while (at < pos >> 16) {
			unsigned int in = ++at + 2 < n ? at + 2 : n - 1;

			for (int c = 0; c < 2; c++) {
				w[0][c] = w[1][c];
				w[1][c] = w[2][c];
				w[2][c] = w[3][c];
				w[3][c] = pcm[2 * in + (unsigned int)c];
			}
		}
		/* the cubic through the four (Lagrange), weights / 16384 */
		t = (int32_t)((pos & 65535) >> 2);
		a = (int32_t)((int64_t)t * (16384 - t) >> 14);		/* t (1 - t) */
		e = (int32_t)((int64_t)a * (16384 + t) >> 14) / 6;	/* t (1 - t) (1 + t) / 6 */
		b = (int32_t)((int64_t)a * (32768 - t) >> 14) / 6;	/* t (1 - t) (2 - t) / 6 */
		/* the weights add up to 1, and their first moment is t */
		d = t - b + 2 * e;
		for (int c = 0; c < 2; c++)
			pcm[2 * i + (unsigned int)c] = clip((-b * w[0][c] + (16384 + b + e - d) * w[1][c] +
							     d * w[2][c] - e * w[3][c] + 8192) >> 14);
	}
	return m;
}
