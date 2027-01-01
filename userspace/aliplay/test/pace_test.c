/* pace_test.c: host test of core/pace.c.  gcc -fsanitize=address,undefined -Icore test/pace_test.c core/pace.c -lm */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pace.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

/* hours of a broadcast on a card of hz: 1152-frame blocks arriving with up to jitter ms of delay */
static void run(double hz, int jitter, double stall_at, double stall, double hours)
{
	struct pace p = { 0 };
	static int16_t b[2 * 1152];
	double t = 0, played = 0, worst = 0, end = 0;	/* s: true time, media time written */
	double start = 0;

	while (t < hours * 3600) {
		double wrote, lag;

		if (stall_at && t > stall_at) { t += stall; stall_at = 0; }
		lag = t - start + .3 - played - (rand() % (jitter + 1)) / 1000.;
		pace_look(&p, (int64_t)(lag * 90000), (uint64_t)(t * 1000) + 1, 90000);
		played += pace_jump(&p, 0, (uint64_t)(t * 1000) + 1) / 90000.;
		wrote = pace_cut(&p, b, 1152);
		played += 1152 / 48000.;
		t += wrote / hz;
		end = t - start + .3 - played;
		if (t > hours * 1800 && fabs(end - .3) > worst)
			worst = fabs(end - .3);
	}
	printf("%.0f Hz, jitter %d ms, stall %.1f s: %.0f ms behind at the end (300 at the start), worst drift of the second half %.0f ms\n",
	       hz, jitter, stall, end * 1000, worst * 1000);
	CHECK(worst < .1, "drift");
}

int main(void)
{
	struct pace p;
	int64_t j;

	run(47948, 0, 0, 0, 1.5);
	run(47948, 60, 0, 0, 1.5);
	run(47900, 60, 0, 0, 1.5);
	run(48000, 60, 0, 0, 1.5);
	run(47948, 60, 600, 2, 1.5);
	for (unsigned int n = 1; n <= 3460; n++)		/* tight buffers, every length, every amount */
		for (unsigned int r = 0; r <= 256; r += 64) {
			int16_t *b = malloc(4 * n);
			unsigned int m;

			for (unsigned int i = 0; i < 2 * n; i++)
				b[i] = i & 2 ? 32767 : -32768;
			memset(&p, 0, sizeof(p));
			p.rate = r;
			p.acc = 65535;
			m = pace_cut(&p, b, n);
			CHECK(m <= n && m + n / 16 + 1 >= n, "length %u -> %u", n, m);
			free(b);
		}
	for (int f = 1000; f <= 10000; f += 3000) {		/* a tone stays one: against the ideal one */
		static int16_t b[2 * 1152];
		double err = 0, all = 0, x = 0;

		memset(&p, 0, sizeof(p));
		p.rate = 72;
		for (int k = 0; k < 200; k++) {
			unsigned int m, before = 0;

			for (int i = 0; i < 1152; i++)
				b[2 * i] = b[2 * i + 1] = (int16_t)lrint(20000 * sin(2 * M_PI * f * (k * 1152. + i) / 48000));
			before = 1152;
			m = pace_cut(&p, b, 1152);
			for (unsigned int i = 0; i < m; i++) {
				double at = k * 1152. + (m == before ? i : i * 1151. / (m - 1));
				double want = 20000 * sin(2 * M_PI * f * at / 48000);

				err += (b[2 * i] - want) * (b[2 * i] - want);
				all += want * want;
				x += b[2 * i] != b[2 * i + 1];
			}
		}
		printf("%d Hz: error %.1f dB\n", f, 10 * log10(err / all));
		CHECK(err < all / (f <= 4000 ? 1000 : 30) && !x, "tone %d", f);
	}
	memset(&p, 0, sizeof(p));				/* the jump */
	p.windows = 9; p.base = 27000; p.lag = 270000;
	j = pace_jump(&p, 1, 1000); CHECK(!j, "at once");
	j = pace_jump(&p, 0, 1500); CHECK(!j, "not full");
	j = pace_jump(&p, 1, 1600); CHECK(!j, "too early");
	j = pace_jump(&p, 1, 2700); CHECK(j == 243000, "jump %lld", (long long)j);
	memset(&p, 0, sizeof(p));				/* after a break: all that waited comes at once */
	pace_again(&p, 1);
	j = 0;
	for (int t = 1; t < 30000 && !j; t += 24) {
		pace_look(&p, 260000, (uint64_t)t, 117000);
		j = pace_jump(&p, 0, (uint64_t)t);
		if (j)
			printf("after a break: %lld ms jumped after %d ms\n", (long long)j / 90, t);
	}
	CHECK(j == 143000 && p.base == 117000, "after a break: %lld", (long long)j);
	memset(&p, 0, sizeof(p)); p.windows = 9;
	p.lag = 180000; p.base = 175000;			/* too much is kept */
	j = pace_jump(&p, 1, 3000); CHECK(!j, "too early");
	j = pace_jump(&p, 1, 4100); CHECK(j == 45000 && p.base == 135000, "less kept: %lld", (long long)j);
	p.lag = 30000; p.base = 27000;
	j = pace_jump(&p, 1, 9000) | pace_jump(&p, 1, 19000); CHECK(!j, "a full ring without delay");
	puts(fails ? "FAILED" : "ok");
	return !!fails;
}
