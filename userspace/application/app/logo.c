/* logo.c: the channels' logos: which there are (read once), the small ones of the last rows kept decoded, and the
 * thread that reads them from the satellite (../logo/) while the tuner happens to be there. */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "logo.h"
#include "mem.h"
#include "rec.h"
#include "tv.h"
#include "ui.h"
#include "../logo/fetch.h"
#include "../logo/lgdec.h"
#include "../logo/logopal.h"
#include "../logo/map.h"
#include "../logo/mem.h"

#define DIR_LOGOS	"/usr/share/logos"
#define LOGOS		512
#define SMALL		(LOGO_SMALL_W * LOGO_SMALL_H)
#define KEPT		13			/* a page of the list and a little, in one block of 64 KiB */

#define LOGO_KHZ	10719000		/* Hot Bird, vertical */
#define PID_PICTURES	4155
#define PID_TABLE	4160
#define ROUNDS		2			/* the first learns which there are, the second adds the large ones */
#define LOOK_MS		30000			/* the new ones are shown */
#define AGAIN_MS	60000			/* it ended with something missing */

static uint32_t have[LOGOS];			/* tsid << 16 | sid, sorted */
static int nhave;
static uint8_t *kept, *work;			/* decoded: KEPT small ones; one of either size */
static struct { uint32_t key, used; } slot[KEPT];
static uint32_t uses;
static uint8_t colour[16];

static const char *dir(void)
{
#ifdef GFX_HOST
	return getenv("APP_LOGOS") ? getenv("APP_LOGOS") : "/nonexist";
#else
	return DIR_LOGOS;
#endif
}

static int by_key(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

static void look(void)
{
	struct dirent *e;
	DIR *d = opendir(dir());
	char *end;

	nhave = 0;
	memset(slot, 0, sizeof(slot));
	while (d && nhave < LOGOS && (e = readdir(d))) {
		unsigned long tsid = strtoul(e->d_name, &end, 10), sid;

		if (end == e->d_name || *end != '_')
			continue;
		sid = strtoul(end + 1, &end, 10);
		if (!strcmp(end, ".lg") && tsid < 65536 && sid < 65536)
			have[nhave++] = tsid << 16 | sid;
	}
	if (d)
		closedir(d);
	qsort(have, nhave, sizeof(have[0]), by_key);
}

void logo_reserve(void)
{
	kept = mem_keep(KEPT * SMALL);
	work = mem_keep(LOGO_W * LOGO_H + LG_FILE_MAX + SMALL);
}

void logo_open(void)
{
	int i;

	for (i = 1; i < 16; i++)
		colour[i] = gfx_color(logo_pal[i]);
	if (kept && work)
		look();
}

int logo_any(void)
{
	return nhave && ui_logos();
}

int logo_has(const struct channel *c)
{
	uint32_t key = (uint32_t)c->tsid << 16 | c->sid;

	return logo_any() && bsearch(&key, have, nhave, sizeof(have[0]), by_key);
}

static int load(uint32_t key, int small, uint8_t *to)
{
	uint8_t *file = work + LOGO_W * LOGO_H;
	char path[96];
	int fd, n;

	snprintf(path, sizeof(path), "%s/%u_%u.lg", dir(), (unsigned int)(key >> 16), (unsigned int)(key & 65535));
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, file, LG_FILE_MAX);
	close(fd);
	memset(to, 0, small ? SMALL : LOGO_W * LOGO_H);
	return n > 0 && lg_decode(file, n, small, to, small ? LOGO_SMALL_W : LOGO_W);
}

/* of the logos' colours and what is behind them (0) the nearest to a sum of sixteen */
static uint8_t nearest(int r, int g, int b, uint32_t behind)
{
	int i, best = 0, least = 0x7FFFFFFF;

	for (i = 0; i < 16; i++) {
		uint32_t c = i ? logo_pal[i] : behind;
		int dr = (r >> 4) - (int)(c >> 16 & 255), dg = (g >> 4) - (int)(c >> 8 & 255), db = (b >> 4) - (int)(c & 255);
		int d = 2 * dr * dr + 4 * dg * dg + db * db;

		if (d < least) {
			least = d;
			best = i;
		}
	}
	return best;
}

/* a small logo at twice its size, in the large one's place: each new pixel lies a quarter of an old one from its middle */
static void twice(const uint8_t *from, uint8_t *to, uint32_t behind)
{
	int x, y;

	for (y = 0; y < LOGO_H; y++) {
		int y0 = y / 2, y1 = y & 1 ? y0 + 1 : y0 - 1;

		if (y1 < 0 || y1 >= LOGO_SMALL_H)
			y1 = y0;
		for (x = 0; x < LOGO_W; x++) {
			int x0 = x / 2, x1 = x & 1 ? x0 + 1 : x0 - 1, k, r = 0, g = 0, b = 0;
			static const uint8_t part[4] = { 9, 3, 3, 1 };
			uint8_t p[4];

			if (x1 < 0 || x1 >= LOGO_SMALL_W)
				x1 = x0;
			p[0] = from[y0 * LOGO_SMALL_W + x0] & 15;
			p[1] = from[y0 * LOGO_SMALL_W + x1] & 15;
			p[2] = from[y1 * LOGO_SMALL_W + x0] & 15;
			p[3] = from[y1 * LOGO_SMALL_W + x1] & 15;
			if (p[0] == p[1] && p[0] == p[2] && p[0] == p[3]) {
				*to++ = p[0];
				continue;
			}
			for (k = 0; k < 4; k++) {
				uint32_t c = p[k] ? logo_pal[p[k]] : behind;

				r += part[k] * (int)(c >> 16 & 255);
				g += part[k] * (int)(c >> 8 & 255);
				b += part[k] * (int)(c & 255);
			}
			*to++ = nearest(r, g, b, behind);
		}
	}
}

/* the banner's: the large one, or as long as the satellite has sent only the small one, that enlarged */
int logo_draw_large(struct gfx_surf *s, const struct channel *c, int x, int y, uint32_t behind)
{
	uint8_t *small = work + LOGO_W * LOGO_H + LG_FILE_MAX;
	const uint8_t *p = work;
	int i, k;

	if (logo_draw(s, c, x, y, 0))
		return 1;
	if (!logo_has(c) || x < 0 || y < 0 || x + LOGO_W > s->w || y + LOGO_H > s->h ||
	    !load((uint32_t)c->tsid << 16 | c->sid, 1, small))
		return 0;
	twice(small, work, behind);
	for (k = 0; k < LOGO_H; k++) {
		uint8_t *to = gfx_row(s, y + k) + x;

		for (i = 0; i < LOGO_W; i++, p++)
			if (*p)
				to[i] = colour[*p] + s->bank;
	}
	return 1;
}

int logo_draw(struct gfx_surf *s, const struct channel *c, int x, int y, int small)
{
	int w = small ? LOGO_SMALL_W : LOGO_W, h = small ? LOGO_SMALL_H : LOGO_H, i, k, old = 0;
	uint32_t key = (uint32_t)c->tsid << 16 | c->sid;
	const uint8_t *p = work;

	if (!logo_has(c) || x < 0 || y < 0 || x + w > s->w || y + h > s->h)
		return 0;
	if (small) {
		for (i = 0; i < KEPT && slot[i].key != key; i++)
			if (slot[i].used < slot[old].used)
				old = i;
		if (i == KEPT) {
			i = old;
			slot[i].key = 0;
			if (!load(key, 1, kept + i * SMALL))
				return 0;
			slot[i].key = key;
		}
		slot[i].used = ++uses;
		p = kept + i * SMALL;
	} else if (!load(key, 0, work)) {
		return 0;
	}
	for (k = 0; k < h; k++) {
		uint8_t *to = gfx_row(s, y + k) + x;

		for (i = 0; i < w; i++, p++)
			if (*p)
				to[i] = colour[*p & 15] + s->bank;
	}
	return 1;
}

/* ---- from the satellite -------------------------------------------------------------------------------------- */
#define STACK		(20 * 1024)
#define LIMIT		(192 * 1024)		/* bytes of flash, with what jffs2 adds to each file */
#define SECONDS		1500			/* two rounds */

static volatile int busy, stop, result;		/* busy: the thread is there; result: lf_run()'s */
static int started, asked;			/* asked: from the menu, not to wait for the night */
static uint32_t looked, not_before;

/* the services of the channel list when the thread was started: only their logos are kept */
#define LISTED	(MEM_BLOCK / sizeof(uint32_t))
static uint32_t *listed;
static unsigned int nlisted;

static int wants(unsigned int tsid, unsigned int sid)
{
	unsigned int i;

	for (i = 0; i < nlisted && listed[i] != (tsid << 16 | sid); i++)
		;
	return i < nlisted;
}

static int list_taken(void)
{
	struct channel *c;

	listed = mem_block(MEM_BLOCK);
	for (nlisted = 0; listed && nlisted < LISTED && (c = db_nth(LIST_ALL, nlisted)); nlisted++)
		listed[nlisted] = (uint32_t)c->tsid << 16 | c->sid;
	map_wants = wants;
	return nlisted > 0;
}

static void list_given(void)
{
	mem_release(listed, MEM_BLOCK);
	listed = NULL;
}

static void *fetch(void *arg)
{
	(void)arg;
#ifndef GFX_HOST
	nice(10);				/* of this thread only (Linux) */
#endif
	sync();					/* what is unsaved goes first: this may take the memory for it */
	result = lf_take() ? -1 : lf_run(dir(), LIMIT, SECONDS, &stop);
	lf_give();
	list_given();
	busy = 0;
	return NULL;
}

void logo_wanted(void)
{
	db_set("logo_rounds", ROUNDS);
	not_before = 0;
}

void logo_now(void)
{
	logo_wanted();
	asked = 1;
	tv_pids();
}

int logo_count(void)
{
	return nhave;
}

int logo_fetching(void)
{
	return !db_get("logo_rounds", ROUNDS) ? 0 : busy ? 2 : 1;
}

static int missing_at(const struct tp *tp)
{
	return tp->khz == LOGO_KHZ && !tp->pol_h && ui_logos() && db_get("logo_rounds", ROUNDS);
}

int logo_night(const struct tp *tp)
{
	return ui_night() && missing_at(tp);
}

int logo_pids(const struct tp *tp, uint16_t *pid)
{
	if (!missing_at(tp) || rec_active() || !(asked || tv_logo_turn()))
		return 0;
	pid[0] = PID_PICTURES;
	pid[1] = PID_TABLE;
	return 2;
}

void logo_tick(uint32_t now)
{
	const struct tp *tp = tv_tuned();
	pthread_attr_t a;
	uint16_t pid[2];
	pthread_t th;
	int here = tp && logo_pids(tp, pid);

	if (started) {
		if (!busy) {
			started = 0;
			look();
			/* a full round, even with a picture that cannot be used: not every night for that one */
			if (result >= 0 && db_get("logo_rounds", ROUNDS))
				db_set("logo_rounds", db_get("logo_rounds", ROUNDS) - 1);
			if (!db_get("logo_rounds", ROUNDS))
				asked = 0;
			else
				not_before = (now + AGAIN_MS) | 1;
		} else if (!here) {
			stop = 1;
		} else if (now - looked > LOOK_MS) {
			looked = now;
			look();
		}
		return;
	}
	if (!here || !kept || !work || (not_before && (int32_t)(now - not_before) < 0))
		return;
	tv_pids();		/* a recording may have begun and ended since the channel's stream was asked for */
	looked = now;
	stop = 0;
	busy = 1;
	pthread_attr_init(&a);
	pthread_attr_setguardsize(&a, 0);
	pthread_attr_setstacksize(&a, STACK);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	started = list_taken() && !pthread_create(&th, &a, fetch, NULL);
	pthread_attr_destroy(&a);
	if (!started) {
		list_given();
		busy = 0;
		not_before = (now + AGAIN_MS) | 1;
	}
}
