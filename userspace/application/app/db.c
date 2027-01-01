/*
 * db.c: the database, as text files in CONF_DIR (on the flash overlay; written to a new file and renamed).  Channels
 * live in blocks of 64: no-MMU, a big array would need a big contiguous block.
 */
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "db.h"
#include "../dvb/epg.h"
#include "mem.h"

#ifndef CONF_DIR
#define CONF_DIR "/etc/application"
#endif
#define BLOCK 64
#define SETTINGS 64

struct sat sats[SATS];
int nsats;
struct tp *tps;				/* TPS of them, taken by db_load() */
int ntps;
int db_diseqc = 1;

static struct channel **order;			/* the order of the lists (CHANNELS), taken by db_load() */
static int nchannels;
static struct channel **freed, *block;		/* freed: CHANNELS of them, taken by db_load() */
static int nfreed, used = BLOCK;
static struct { char name[16]; int value; } settings[SETTINGS];
static int nsettings, dirty, restart_wait, frozen, channels_dirty;

static const char *conf_dir(void)
{
#ifdef GFX_HOST
	const char *e = getenv("APP_CONF");

	if (e)
		return e;
#endif
	return CONF_DIR;
}

static FILE *conf_open(const char *name, const char *mode)
{
	char path[256];

	snprintf(path, sizeof(path), "%s/%s", conf_dir(), name);
	return fopen(path, mode);
}

FILE *db_save_begin(const char *name)
{
	char tmp[64];

	if (frozen)
		return NULL;
	mkdir(conf_dir(), 0755);
	snprintf(tmp, sizeof(tmp), "%s.new", name);
	return conf_open(tmp, "w");
}

void db_conf_path(const char *name, char *out, size_t n)
{
	snprintf(out, n, "%s/%s", conf_dir(), name);
}

int db_frozen(void)
{
	return frozen;
}

void db_freeze(void)
{
	frozen = 1;
}

void db_utf8_cut(char *s)
{
	size_t n = strlen(s), i = n;
	unsigned char c;

	while (i && (s[i - 1] & 0xC0) == 0x80)
		i--;
	if (!i)
		return;
	c = s[i - 1];
	if (c >= 0xC0 && n - (i - 1) < (size_t)(c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2))
		s[i - 1] = 0;
}

int db_save_end(FILE *f, const char *name)
{
	char from[256], to[256];
	int bad = ferror(f) | fflush(f) | fsync(fileno(f));

	bad |= fclose(f);
	snprintf(from, sizeof(from), "%s/%s.new", conf_dir(), name);
	snprintf(to, sizeof(to), "%s/%s", conf_dir(), name);
	if (bad || rename(from, to)) {
		perror(to);
		return -1;
	}
	return 0;
}

static int kept_n = -1, kept_free;	/* (editing: see below) */

static struct channel *alloc_channel(void)
{
	/* while the list is edited, those free before it stay as they are: a discard counts on them */
	if (nfreed > (kept_n >= 0 ? kept_free : 0))
		return freed[--nfreed];
	if (used == BLOCK) {
		void *p = mem_keep(BLOCK * sizeof(*block));

		if (!p)
			return NULL;
		block = p;
		used = 0;
	}
	return &block[used++];
}

struct channel *db_add(const struct channel *c)
{
	struct channel *x = nchannels < CHANNELS ? alloc_channel() : NULL;

	if (x) {
		*x = *c;
		order[nchannels++] = x;
	}
	return x;
}

static int in_list(int kind, const struct channel *c)
{
	if (LIST_SAT(kind) >= 0 && c->tp.sat != LIST_SAT(kind))
		return 0;
	kind = LIST_KIND(kind);
	if (kind == LIST_ALL)
		return 1;
	if (c->flags & CH_HIDDEN)
		return 0;
	if (kind == LIST_FAV)
		return !!(c->flags & CH_FAV);
	return !!(c->flags & CH_RADIO) == (kind == LIST_RADIO);
}

int db_count(int kind)
{
	int i, n = 0;

	for (i = 0; i < nchannels; i++)
		n += in_list(kind, order[i]);
	return n;
}

/* the favourites have an order of their own */
static int fav_before(int a, int b)
{
	unsigned int x = order[a]->fav ? order[a]->fav : 0x10000, y = order[b]->fav ? order[b]->fav : 0x10000;

	return x != y ? x < y : a < b;
}

static int fav_rank(int i)
{
	int j, n = 0;

	for (j = 0; j < nchannels; j++)
		n += in_list(LIST_FAV, order[j]) && fav_before(j, i);
	return n;
}

/* the places of the favourites, in their order; -1: too many for the table */
#define FAVS 512
static int by_fav(const void *a, const void *b)
{
	int x = *(const uint16_t *)a, y = *(const uint16_t *)b;

	return fav_before(x, y) ? -1 : 1;
}

static int favourites(uint16_t at[FAVS])
{
	int i, n = 0;

	for (i = 0; i < nchannels; i++)
		if (in_list(LIST_FAV, order[i])) {
			if (n == FAVS)
				return -1;
			at[n++] = i;
		}
	qsort(at, n, sizeof(at[0]), by_fav);
	return n;
}

struct channel *db_by_sid(uint16_t tsid, uint16_t sid)
{
	int i;

	for (i = 0; i < nchannels; i++)
		if (order[i]->sid == sid && order[i]->tsid == tsid)
			return order[i];
	return NULL;
}

struct channel *db_nth(int kind, int n)
{
	int i;

	if (kind == LIST_FAV) {
		uint16_t at[FAVS];
		int count = favourites(at);

		if (count >= 0)
			return n >= 0 && n < count ? order[at[n]] : NULL;
		for (i = 0; i < nchannels; i++)
			if (in_list(kind, order[i]) && fav_rank(i) == n)
				return order[i];
		return NULL;
	}
	for (i = 0; i < nchannels; i++)
		if (in_list(kind, order[i]) && !n--)
			return order[i];
	return NULL;
}

/* for the guide (dvb/epg.h): it keeps more days of these */
int epg_favourite(uint16_t tsid, uint16_t sid)
{
	int i;

	for (i = 0; i < nchannels; i++)
		if (order[i]->sid == sid && order[i]->tsid == tsid && order[i]->flags & CH_FAV)
			return 1;
	return 0;
}

void db_sids(uint8_t bits[8192])
{
	int i;

	memset(bits, 0, 8192);
	for (i = 0; i < nchannels; i++)
		bits[order[i]->sid >> 3] |= 1 << (order[i]->sid & 7);
}

int db_index(int kind, const struct channel *c)
{
	int i, n = 0;

	for (i = 0; i < nchannels; i++) {
		if (order[i] == c)
			return !in_list(kind, c) ? -1 : kind == LIST_FAV ? fav_rank(i) : n;
		n += in_list(kind, order[i]);
	}
	return -1;
}

static int last_number(void)
{
	int i, last = 0;

	for (i = 0; i < nchannels; i++)
		if (order[i]->lcn > last)
			last = order[i]->lcn;
	return last;
}

int db_number(int kind, const struct channel *c)
{
	int i, n = 0, last = kind == LIST_FAV ? 0 : last_number();

	if (!in_list(kind, c))
		return 0;
	kind = LIST_KIND(kind);
	if (kind == LIST_FAV)
		return db_index(kind, c) + 1;
	if (last && c->lcn)
		return c->lcn;
	for (i = 0; i < nchannels; i++) {
		n += in_list(kind, order[i]) && (!last || !order[i]->lcn);
		if (order[i] == c)
			return last + n;
	}
	return 0;
}

struct channel *db_by_number(int kind, int number)
{
	int i, n = kind == LIST_FAV ? 0 : last_number();
	int numbered = n != 0;

	if (kind == LIST_FAV)
		return number > 0 ? db_nth(kind, number - 1) : NULL;
	for (i = 0; i < nchannels; i++) {
		if (!in_list(LIST_KIND(kind), order[i]))
			continue;
		/* (two satellites' operators may give the same number: on a satellite's list its own channel) */
		if ((numbered && order[i]->lcn ? order[i]->lcn == number : ++n == number) && in_list(kind, order[i]))
			return order[i];
	}
	return NULL;
}

static int position(const struct channel *c)
{
	int i;

	for (i = 0; i < nchannels; i++)
		if (order[i] == c)
			return i;
	return -1;
}

void db_delete(struct channel *c)
{
	int i = position(c);

	if (i < 0)
		return;
	memmove(&order[i], &order[i + 1], (--nchannels - i) * sizeof(order[0]));
	if (nfreed < CHANNELS)
		freed[nfreed++] = c;
}

static int twins(const struct channel *a, const struct channel *b)
{
	int i;

	if (a->tp.sat != b->tp.sat || a->tp.khz != b->tp.khz ||
	    a->tp.pol_h != b->tp.pol_h || a->es.vpid != b->es.vpid || a->es.naudio != b->es.naudio || strcmp(a->name, b->name))
		return 0;
	for (i = 0; i < a->es.naudio; i++)
		if (a->es.audio[i].pid != b->es.audio[i].pid)
			return 0;
	return a->es.vpid || a->es.naudio;
}

int db_drop_twins(void (*gone)(struct channel *c, struct channel *kept))
{
	const uint8_t marks = CH_FAV | CH_LOCKED | CH_RENAMED;
	int i, j, n = 0;

	for (i = 0; i < nchannels; i++)
		for (j = i + 1; j < nchannels; j++) {
			struct channel *keep = order[i], *drop = order[j];

			if (!twins(keep, drop))
				continue;
			/* the first of the list stays (the lower number) and takes over what the user marked on the other */
			keep->flags |= drop->flags & marks;
			if (!keep->fav)
				keep->fav = drop->fav;
			db_delete(drop);
			if (gone)
				gone(drop, keep);
			n++;
			j--;
		}
	return n;
}

void db_move(int kind, struct channel *a, int delta)
{
	int at = db_index(kind, a);
	struct channel *b = at < 0 || at + delta < 0 ? NULL : db_nth(kind, at + delta);
	int i, j;
	uint16_t n;

	if (!b)
		return;
	if (kind == LIST_FAV) {
		uint16_t places[FAVS];
		int count = favourites(places);

		for (i = 0; i < count; i++)		/* numbered anew: no two alike, none without */
			order[places[i]]->fav = i + 1;
		for (i = 0; count < 0 && i < nchannels; i++)	/* (too many for that) */
			if (in_list(kind, order[i]) && !order[i]->fav) {
				int k, last = 0;

				for (k = 0; k < nchannels; k++)
					if (order[k]->flags & CH_FAV && order[k]->fav > last)
						last = order[k]->fav;
				order[i]->fav = last + 1;
			}
		n = a->fav, a->fav = b->fav, b->fav = n;
		return;
	}
	i = position(a), j = position(b);
	order[i] = b;
	order[j] = a;
	n = a->lcn, a->lcn = b->lcn, b->lcn = n;	/* the numbers stay where they were */
}

void db_fav_toggle(struct channel *c)
{
	c->flags ^= CH_FAV;
	c->fav = 0;
}

/* a copy of every channel and of the order, in blocks as the channels are */
struct kept { struct channel *at; struct channel was; };
static struct kept *kept[CHANNELS / BLOCK];

static void kept_drop(void)
{
	int i;

	for (i = 0; i < CHANNELS / BLOCK; i++)
		if (kept[i]) {
			mem_release(kept[i], BLOCK * sizeof(**kept));
			kept[i] = NULL;
		}
	kept_n = -1;
}

int db_edit_open(void)
{
	return kept_n >= 0;
}

static const struct kept *kept_nth(int i)
{
	return &kept[i / BLOCK][i % BLOCK];
}

/* is a favourite of this number and place behind that one in their list?  No number: at the end */
static int after(unsigned int fav, int place, const struct channel *that, int that_place)
{
	unsigned int f = fav ? fav : 0x10000, g = that && that->fav ? that->fav : 0x10000;

	return !that || f > g || (f == g && place > that_place);
}

/* does the list differ from the copy in what the editor changes (the streams of the channel watched may have moved on) */
int db_edit_changed(void)
{
	const uint8_t marks = CH_FAV | CH_HIDDEN | CH_LOCKED | CH_RENAMED;
	int i, last_was = -1, last_now = -1;

	if (kept_n < 0)
		return 0;
	if (nchannels != kept_n)
		return 1;
	for (i = 0; i < kept_n; i++) {
		const struct channel *was = &kept_nth(i)->was, *now = order[i];

		if (kept_nth(i)->at != now || strcmp(was->name, now->name) || (was->flags ^ now->flags) & marks || was->lcn != now->lcn)
			return 1;
	}
	/* the favourites: their order, not their numbers (moving one gives them all new ones) */
	for (;;) {
		int a = -1, b = -1;

		for (i = 0; i < kept_n; i++) {
			const struct channel *was = &kept_nth(i)->was, *now = order[i];

			if (!(now->flags & CH_FAV))
				continue;
			if (after(was->fav, i, last_was < 0 ? NULL : &kept_nth(last_was)->was, last_was) &&
			    (a < 0 || after(kept_nth(a)->was.fav, a, was, i)))
				a = i;
			if (after(now->fav, i, last_now < 0 ? NULL : order[last_now], last_now) &&
			    (b < 0 || after(order[b]->fav, b, now, i)))
				b = i;
		}
		if (a != b)
			return 1;
		if (a < 0)
			return 0;
		last_was = last_now = a;
	}
}

/* nothing was changed: the copy goes, the list is written once more later (it may have been saved half way) */
void db_edit_drop(void)
{
	kept_drop();
	channels_dirty = 1;
}

int db_edit_begin(void)
{
	int i;

	if (kept_n >= 0)
		return 0;
	for (i = 0; i < nchannels; i++) {
		if (i % BLOCK == 0) {
			void *p = mem_block(BLOCK * sizeof(**kept));

			if (!p) {
				kept_drop();
				return -1;
			}
			kept[i / BLOCK] = p;
		}
		kept[i / BLOCK][i % BLOCK] = (struct kept){ order[i], *order[i] };
	}
	kept_n = nchannels;
	kept_free = nfreed;
	return 0;
}

void db_edit_end(int keep, void (*gone)(struct channel *c))
{
	int i;

	if (kept_n < 0)
		return;
	if (keep) {
		for (i = 0; i < kept_n; i++)
			if (gone && position(kept[i / BLOCK][i % BLOCK].at) < 0)
				gone(kept[i / BLOCK][i % BLOCK].at);
	} else {
		int j, k;

		/* those added since (by a scan) are free again; some were taken from the free ones, which are back */
		nfreed = kept_free;
		for (i = 0; i < nchannels; i++) {
			for (j = 0; j < kept_n && kept[j / BLOCK][j % BLOCK].at != order[i]; j++)
				;
			for (k = 0; j == kept_n && k < kept_free && freed[k] != order[i]; k++)
				;
			if (j == kept_n && k == kept_free && nfreed < CHANNELS)
				freed[nfreed++] = order[i];
		}
		for (i = 0; i < kept_n; i++) {
			order[i] = kept[i / BLOCK][i % BLOCK].at;
			*order[i] = kept[i / BLOCK][i % BLOCK].was;
		}
		nchannels = kept_n;
	}
	kept_drop();
	db_save_channels();	/* also over what was saved for another reason meanwhile */
}

static int name_order(const void *a, const void *b)
{
	const unsigned char *x = (const void *)(*(struct channel *const *)a)->name;
	const unsigned char *y = (const void *)(*(struct channel *const *)b)->name;

	/* numbers by their value: TVN 7 before TVN 24 */
	while (*x && *y) {
		int c;

		if (isdigit(*x) && isdigit(*y)) {
			char *ex, *ey;
			unsigned long m = strtoul((const char *)x, &ex, 10), n = strtoul((const char *)y, &ey, 10);

			if (m != n)
				return m < n ? -1 : 1;
			x = (const void *)ex, y = (const void *)ey;
			continue;
		}
		c = tolower(*x) - tolower(*y);
		if (c)
			return c;
		x++, y++;
	}
	return *x - *y;
}

/* one list by name, 0: no memory.  The other lists keep their order and their numbers */
int db_sort(int kind)
{
	size_t size = (nchannels + 1) * (sizeof(*order) + sizeof(uint16_t));
	struct channel **list = mem_block(size);
	uint16_t *number = (uint16_t *)(list + nchannels + 1);	/* of one satellite's: they stay where they are */
	int i, n = 0, k = 0, numbers = 0;

	if (!list)
		return 0;
	for (i = 0; i < nchannels; i++)
		if (in_list(kind, order[i])) {
			number[n] = order[i]->lcn;
			list[n++] = order[i];
		} else if (order[i]->lcn)
			numbers = 1;
	qsort(list, n, sizeof(*list), name_order);
	for (i = 0; i < n; i++)
		if (kind == LIST_FAV)
			list[i]->fav = i + 1;
		else if (LIST_SAT(kind) >= 0)
			list[i]->lcn = number[i];
		else		/* 1, 2, 3; written out when others have numbers: those without come after them all */
			list[i]->lcn = numbers ? i + 1 : 0;
	for (i = 0; kind != LIST_FAV && i < nchannels; i++)
		if (in_list(kind, order[i]))
			order[i] = list[k++];
	mem_release(list, size);
	return 1;
}

void db_renumber(int (*number)(const struct channel *c))
{
	int i, j;

	for (i = 0; i < nchannels; i++)
		order[i]->lcn = number(order[i]);
	/* insertion by number: the list is mostly in the transponders' order, a few hundred long */
	for (i = 1; i < nchannels; i++) {
		struct channel *c = order[i];

		if (!c->lcn)
			continue;
		for (j = i; j > 0 && (!order[j - 1]->lcn || order[j - 1]->lcn > c->lcn); j--)
			order[j] = order[j - 1];
		order[j] = c;
	}
}

struct channel *db_find(const struct channel *like)
{
	int i;

	for (i = 0; i < nchannels; i++) {
		struct channel *c = order[i];

		if (c->sid == like->sid && c->tsid == like->tsid && c->onid == like->onid && c->tp.sat == like->tp.sat)
			return c;
	}
	return NULL;
}

int db_port_of(const struct tp *tp)
{
	return db_diseqc && tp->sat < nsats ? sats[tp->sat].port : -1;
}

void db_tp_delete(int i)
{
	if (i >= 0 && i < ntps)
		memmove(&tps[i], &tps[i + 1], (--ntps - i) * sizeof(tps[0]));
}

/* ---- settings ------------------------------------------------------------------------------------------------ */
int db_get(const char *name, int def)
{
	int i;

	for (i = 0; i < nsettings; i++)
		if (!strcmp(settings[i].name, name))
			return settings[i].value;
	return def;
}

void db_set(const char *name, int value)
{
	int i;

	for (i = 0; i < nsettings && strcmp(settings[i].name, name); i++)
		;
	if (i == SETTINGS)
		return;
	if (i < nsettings && settings[i].value == value)
		return;
	dirty = restart_wait = 1;
	if (i == nsettings)
		snprintf(settings[nsettings++].name, sizeof(settings[0].name), "%s", name);
	settings[i].value = value;
}

void db_channels_changed(void)
{
	channels_dirty = 1;
}

/* what waits to be written: before the program ends, standby, a restart, a backup */
void db_save_settings(void)
{
	FILE *f;
	int i;

	if (channels_dirty)
		db_save_channels();
	f = db_save_begin("settings");
	if (!f) {
		restart_wait = 1;
		return;
	}
	for (i = 0; i < nsettings; i++)
		fprintf(f, "%s=%d\n", settings[i].name, settings[i].value);
	if (!db_save_end(f, "settings"))
		dirty = 0;
	else
		restart_wait = 1;	/* tried again a while later */
}

void db_remember(const char *what, const struct channel *c)
{
	static const char *const part[3] = { "sat", "ts", "sid" };
	int v[3] = { c ? c->tp.sat : -1, c ? (int)((uint32_t)c->onid << 16 | c->tsid) : 0, c ? c->sid : -1 }, i;
	char name[16];

	for (i = 0; i < 3; i++) {
		snprintf(name, sizeof(name), "%s.%s", what, part[i]);
		db_set(name, v[i]);
	}
}

struct channel *db_recall(const char *what)
{
	struct channel like;
	char name[16];
	uint32_t ts;
	int sat;

	snprintf(name, sizeof(name), "%s.sat", what);
	sat = db_get(name, -1);
	if (sat < 0)
		return NULL;
	memset(&like, 0, sizeof(like));
	like.tp.sat = sat;
	snprintf(name, sizeof(name), "%s.ts", what);
	ts = db_get(name, 0);
	like.onid = ts >> 16, like.tsid = ts & 0xFFFF;
	snprintf(name, sizeof(name), "%s.sid", what);
	like.sid = db_get(name, 0);
	return db_find(&like);
}

/* not at once: zapping through the channels must not write the flash at every step */
void db_tick(uint32_t now)
{
	static uint32_t changed;

	if (restart_wait)
		changed = now, restart_wait = 0;
	if (channels_dirty == 1)
		channels_dirty = 2, changed = now;
	if ((dirty || channels_dirty) && now - changed > 10000)
		db_save_settings();
}

static void load_settings(void)
{
	FILE *f = conf_open("settings", "r");
	char line[64], *eq;

	while (f && fgets(line, sizeof(line), f))
		if ((eq = strchr(line, '='))) {
			*eq = 0;
			db_set(line, atoi(eq + 1));
		}
	if (f)
		fclose(f);
}

/* ---- satellites and transponders ----------------------------------------------------------------------------- */
static void parse_tp(const char *line)
{
	unsigned int sat, mhz, ksym, s2, mod, fec;
	char pol;

	if (ntps < TPS && sscanf(line, "%u|%u|%c|%u|%u|%u|%u", &sat, &mhz, &pol, &ksym, &s2, &mod, &fec) == 7 && sat < SATS)
		tps[ntps++] = (struct tp){ sat, pol == 'h', s2 != 0, mod % 3, fec & 7, mhz * 1000, ksym };
}

int db_save_tps(void)
{
	FILE *f = db_save_begin("transponders");
	int i;

	if (!f)
		return -1;
	for (i = 0; i < nsats; i++)
		fprintf(f, "sat|%s|%u|%d\n", sats[i].name, sats[i].enabled, sats[i].port);
	for (i = 0; i < ntps; i++)
		fprintf(f, "%u|%u|%c|%u|%u|%u|%u\n", tps[i].sat, tps[i].khz / 1000, tps[i].pol_h ? 'h' : 'v', tps[i].ksym,
			tps[i].s2, tps[i].mod, tps[i].fec);
	return db_save_end(f, "transponders");
}

/* "sat|name|enabled|port" or a transponder */
static void parse_line(const char *line)
{
	char name[32];
	int en, port;

	if (sscanf(line, "sat|%31[^|]|%d|%d", name, &en, &port) == 3 && nsats < SATS) {
		snprintf(sats[nsats].name, sizeof(sats[0].name), "%s", name);
		sats[nsats].enabled = en;
		sats[nsats++].port = port;
	} else {
		parse_tp(line);
	}
}

static void load_tps(const char *res_dir)
{
	FILE *f = conf_open("transponders", "r");
	char line[128], path[256];

	if (f) {
		while (fgets(line, sizeof(line), f))
			parse_line(line);
		fclose(f);
		if (nsats)
			return;
	}
	nsats = 0;
	ntps = 0;
	snprintf(path, sizeof(path), "%s/transponders.txt", res_dir);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f))
		parse_line(line);
	if (f)
		fclose(f);
}

/* ---- channels ------------------------------------------------------------------------------------------------ */
static void save_tracks(FILE *f, const struct si_track *t, int n)
{
	int i;

	fputc('\t', f);
	for (i = 0; i < n; i++)
		fprintf(f, "%u:%u:%u:%u:%s;", t[i].pid, t[i].type, t[i].kind, t[i].page, t[i].lang[0] ? t[i].lang : "-");
}

static int load_tracks(const char *s, struct si_track *t, int max)
{
	unsigned int pid, type, kind, page;
	char lang[4];
	int n = 0;

	while (n < max && sscanf(s, "%u:%u:%u:%u:%3[^;]", &pid, &type, &kind, &page, lang) == 5) {
		t[n] = (struct si_track){ .pid = pid, .type = type, .kind = kind, .page = page };
		if (strcmp(lang, "-"))
			snprintf(t[n].lang, sizeof(t[n].lang), "%s", lang);
		n++;
		s = strchr(s, ';');
		if (!s)
			break;
		s++;
	}
	return n;
}

/* a name may not hold what separates the fields */
static const char *clean(const char *s, char *out, size_t n)
{
	size_t i;

	for (i = 0; s[i] && i + 1 < n; i++)
		out[i] = (unsigned char)s[i] < 32 ? ' ' : s[i];
	out[i] = 0;
	db_utf8_cut(out);
	return out;
}

void db_save_channels(void)
{
	FILE *f = db_save_begin("channels");
	char a[64], b[24];
	int i;

	if (!f) {
		channels_dirty = restart_wait = 1;	/* tried again a while later, as the settings are */
		return;
	}
	channels_dirty = 0;
	for (i = 0; i < nchannels; i++) {
		const struct channel *c = order[i];

		fprintf(f, "%s\t%s\t%u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u", clean(c->name, a, sizeof(a)),
			clean(c->provider, b, sizeof(b)), c->tp.sat, c->tp.khz, c->tp.pol_h, c->tp.s2, c->tp.mod, c->tp.fec,
			c->tp.ksym, c->onid, c->tsid, c->sid, c->pmt, c->flags, c->audio, c->sub, c->es.pcr, c->es.vpid,
			c->es.vtype, c->es.txt_pid, c->lcn, c->fav);
		save_tracks(f, c->es.audio, c->es.naudio);
		save_tracks(f, c->es.subs, c->es.nsubs);
		fputc('\n', f);
	}
	if (db_save_end(f, "channels"))
		channels_dirty = restart_wait = 1;
}

int db_channels_unsaved(void)
{
	return channels_dirty;
}

static void load_channels(void)
{
	FILE *f = conf_open("channels", "r");
	char line[1024], *field[5], *p;
	int i;

	while (f && fgets(line, sizeof(line), f)) {
		struct channel c;
		unsigned int v[20] = { 0 };

		line[strcspn(line, "\n")] = 0;
		for (p = line, i = 0; i < 5; i++) {
			field[i] = p ? p : "";
			p = p ? strchr(p, '\t') : NULL;
			if (p)
				*p++ = 0;
		}
		if (sscanf(field[2], "%u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u", &v[0], &v[1], &v[2], &v[3],
			   &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16],
			   &v[17], &v[18], &v[19]) < 18)
			continue;
		memset(&c, 0, sizeof(c));
		snprintf(c.name, sizeof(c.name), "%.63s", field[0]);
		snprintf(c.provider, sizeof(c.provider), "%.23s", field[1]);
		db_utf8_cut(c.name);
		db_utf8_cut(c.provider);
		c.tp = (struct tp){ v[0], v[2], v[3], v[4], v[5], v[1], v[6] };
		c.onid = v[7], c.tsid = v[8], c.sid = v[9], c.pmt = v[10];
		c.flags = v[11], c.audio = v[12], c.sub = v[13];
		c.es.pcr = v[14], c.es.vpid = v[15], c.es.vtype = v[16], c.es.txt_pid = v[17];
		c.lcn = v[18];
		c.fav = v[19];
		c.es.scrambled = !!(c.flags & CH_SCRAMBLED);
		c.es.naudio = load_tracks(field[3], c.es.audio, SI_AUDIO);
		c.es.nsubs = load_tracks(field[4], c.es.subs, SI_SUBS);
		db_add(&c);
	}
	if (f)
		fclose(f);
}

FILE *db_open(const char *name)
{
	return conf_open(name, "r");
}

void db_load(const char *res_dir)
{
	if (!order)
		order = mem_keep(CHANNELS * sizeof(*order));
	if (!tps)
		tps = mem_keep(TPS * sizeof(*tps));
	if (!freed)
		freed = mem_keep(CHANNELS * sizeof(*freed));
	if (!order || !tps || !freed) {
		fprintf(stderr, "application: no memory for the channel list\n");
		exit(1);
	}
	load_settings();
	load_tps(res_dir);
	load_channels();
	dirty = restart_wait = 0;
}
