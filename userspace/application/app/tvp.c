/* tvp.c: TVP VOD's free content, as anyone's browser sees it without an account: the live channels, the films and
 * programmes by category, the series with their seasons and episodes, a search.  What has to be paid for is left out,
 * and so is what is protected (DRM).  Only a title's own address tells that, so it is asked for one title after the
 * other while the list is on the screen, and a title appears when its answer is in.  A list is kept in a file in /tmp, one line each; there are three, one
 * on top of the other: a category or a search, the seasons of a series, the episodes of a season. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ui.h"
#include "db.h"
#include "tvp.h"
#include "json.h"
#include "../svc/net.h"

#define API		"https://vod.tvp.pl/api/products/"
#define WHERE		"platform=BROWSER&lang=pl"
#define REPLY		"/tmp/app-tvp.json"
#define CHECK		"/tmp/app-tvp-one.json"
#define ADDRESS		API "%lu/videos/playlist?platform=BROWSER&videoType=%s"
#define EPISODES	"vods/serials/%lu/seasons/%lu/episodes"
#define PER_REQUEST	40		/* items asked for at once: their reply is some 120 KB */
#define ROWS		480		/* of a list at most */
#define LEVELS		3

struct item { char kind; unsigned long id; char title[96]; };	/* kind: L live, V film or episode, S series, E season */

struct tlist {
	int n, more, asked;		/* rows shown; the service has more after the `asked` ones */
	int all, next;			/* rows in the file; the first one not checked yet (n <= next <= all) */
	int failed;
	unsigned long series;		/* of the seasons and episodes */
	char what[200];			/* the request, without the place in it */
	long at[ROWS];			/* where each row's line begins: [0, n) shown, [next, all) to be checked */
};

static struct tlist lists[LEVELS];
static struct fetch fetch = FETCH_INIT;
static int filling = -1;		/* the list the request on its way is for */
static struct fetch check = FETCH_INIT;	/* the address of the row being checked, */
static int checking = -1;		/* of this list */
static unsigned int known[256], nknown;	/* the last answers: a title's id * 2, + 1: cannot be played */
static unsigned short play[ROWS];	/* the rows of the played list that can be played */
static int nplay, play_level;

static const struct page pg_list0, pg_list1, pg_list2;
static const struct page *const list_pages[LEVELS] = { &pg_list0, &pg_list1, &pg_list2 };

static const char *file_of(int level)
{
	static char path[32];

	snprintf(path, sizeof(path), "/tmp/app-tvp-%d.txt", level);
	return path;
}

static int line_get(int level, int i, struct item *it)
{
	char line[160], *p;
	FILE *f;
	int ok;

	if (i < 0 || i >= lists[level].all || !(f = fopen(file_of(level), "r")))
		return 0;
	ok = !fseek(f, lists[level].at[i], SEEK_SET) && fgets(line, sizeof(line), f);
	fclose(f);
	if (!ok)
		return 0;
	line[strcspn(line, "\n")] = 0;
	it->kind = line[0];
	it->id = strtoul(line + 1, &p, 10);
	snprintf(it->title, sizeof(it->title), "%s", *p == '|' ? p + 1 : p);
	return 1;
}

static int row_get(int level, int i, struct item *it)
{
	return i < lists[level].n && line_get(level, i, it);
}

/* ---- the replies ------------------------------------------------------------------------------------------------ */
struct reader {
	FILE *out;
	struct tlist *l;
	struct item it;
	int payable, total, got;
};

/* the lists come as {"items":[...]} or as a bare array */
static void on_item(void *ctx, int ev, const char *path, const char *val)
{
	struct reader *r = ctx;

	if (!strncmp(path, "/items", 6))
		path += 6;
	if (!strcmp(path, "/[]")) {
		if (ev == EV_BEGIN) {
			memset(&r->it, 0, sizeof(r->it));
			r->payable = 0;
		} else if (ev == EV_END) {
			r->got++;
			if (r->it.id && r->it.kind && !r->payable && r->l->all < ROWS) {
				r->l->at[r->l->all++] = ftell(r->out);
				fprintf(r->out, "%c%lu|%s\n", r->it.kind, r->it.id, r->it.title);
			}
		}
	} else if (ev != EV_VALUE) {
	} else if (!strcmp(path, "/meta/totalCount")) {
		r->total = atoi(val);
	} else if (!strcmp(path, "/[]/id")) {
		r->it.id = strtoul(val, NULL, 10);
	} else if (!strcmp(path, "/[]/payable")) {
		r->payable = val[0] == 't';
	} else if (!strcmp(path, "/[]/type")) {
		r->it.kind = !strcmp(val, "SERIAL") ? 'S' : !strcmp(val, "SEASON") ? 'E' : !strcmp(val, "LIVE") ? 'L' : 'V';
	} else if (!strcmp(path, "/[]/title")) {
		while (*val == ' ')
			val++;
		snprintf(r->it.title, sizeof(r->it.title), "%s", val);
		db_utf8_cut(r->it.title);
		for (char *c = r->it.title; *c; c++)	/* one line a row in the file */
			if ((unsigned char)*c < ' ')
				*c = ' ';
	}
}

/* ---- the requests ------------------------------------------------------------------------------------------------ */
static void ask(int level)
{
	struct tlist *l = &lists[level];
	char url[300];

	snprintf(url, sizeof(url), API "%s%sfirstResult=%d&maxResults=%d&" WHERE, l->what,
		 strchr(l->what, '?') ? "&" : "?", l->asked, PER_REQUEST);
	if (filling >= 0 && filling != level)	/* that request ends here: its list is asked for again when it shows */
		lists[filling].more = 1;
	filling = level;
	l->failed = l->more = 0;
	fetch_get(&fetch, url, NULL, REPLY);
}

static void begin_list(int level, const char *what, unsigned long series)
{
	struct tlist *l = &lists[level];

	if (checking >= level) {
		fetch_kill(&check);
		checking = -1;
	}
	memset(l, 0, sizeof(*l));
	snprintf(l->what, sizeof(l->what), "%s", what);
	l->series = series;
	unlink(file_of(level));
	ask(level);
}

static int level_of(const void *page);

/* the titles of the list on the screen, one after the other: 1: the list has changed */
static int check_rows(int level)
{
	struct tlist *l;
	struct item it;
	char url[160], addr[8];
	int changed = 0, bad;
	unsigned int i;

	if (checking >= 0) {
		fetch_poll(&check);
		if (check.done != 1)
			return 0;
		l = &lists[checking];
		/* (no answer at all: the title is shown, playing it will tell) */
		bad = check.status ? !strcmp(check.err, "refused by the server") : tvp_stream(CHECK, addr, sizeof(addr)) != 0;
		if ((bad || !check.status) && line_get(checking, l->next, &it))
			known[nknown++ % (sizeof(known) / sizeof(known[0]))] = (unsigned int)it.id * 2 + bad;
		if (!bad)
			l->at[l->n++] = l->at[l->next];
		l->next++;
		fetch_kill(&check);
		unlink(CHECK);
		checking = -1;
		changed = 1;
	}
	if (level < 0)
		return changed;
	for (l = &lists[level]; l->next < l->all; l->next++, changed = 1) {
		if (!line_get(level, l->next, &it))
			continue;
		bad = it.kind == 'V' ? -1 : 0;
		for (i = 0; bad < 0 && i < sizeof(known) / sizeof(known[0]); i++)
			if (known[i] / 2 == it.id)
				bad = known[i] & 1;
		if (bad < 0) {
			snprintf(url, sizeof(url), ADDRESS, it.id, "MOVIE");
			checking = level;
			fetch_get(&check, url, NULL, CHECK);
			break;
		}
		if (!bad)
			l->at[l->n++] = l->at[l->next];
	}
	return changed;
}

void tvp_tick(void)
{
	struct view *top = page_shown();
	const void *page = top ? top->arg : NULL;
	struct reader r = { 0 };
	struct item it;
	char what[200];
	int ok = 0, level;

	if (check_rows(page == &pg_list0 || page == &pg_list1 || page == &pg_list2 ? level_of(page) : -1))
		page_refresh(top);
	if (filling < 0 && page && checking < 0) {
		struct tlist *l;

		level = level_of(page);
		l = &lists[level];

		/* much of a part can be paid for or protected: the next ones at once until the screen is full */
		if (page == list_pages[level] && l->more && l->n < 11 && l->next == l->all && l->asked < 8 * PER_REQUEST) {
			ask(level);
			page_refresh(top);
		}
	}
	if (filling < 0)
		return;
	fetch_poll(&fetch);
	if (fetch.done != 1)
		return;
	r.l = &lists[filling];
	if (!fetch.status && (r.out = fopen(file_of(filling), "a"))) {
		int before = r.l->all;

		/* musl: ftell() of a stream opened to append says 0 until it has written */
		fseek(r.out, 0, SEEK_END);
		ok = json_walk(REPLY, on_item, &r);
		if (fclose(r.out))
			ok = 0;
		if (!ok)
			r.l->all = before;
	}
	unlink(REPLY);
	r.l->failed = !ok;
	if (ok)			/* else these are asked for again */
		r.l->asked += PER_REQUEST;
	r.l->more = ok && r.l->asked < r.total && r.l->all < ROWS;
	fetch_kill(&fetch);
	level = filling;
	filling = -1;
	/* a series of one part ("Odcinki"): nothing to choose, its episodes take the list's place */
	if (ok && r.l->all == 1 && !r.l->more && line_get(level, 0, &it) && it.kind == 'E') {
		snprintf(what, sizeof(what), EPISODES, r.l->series, it.id);
		begin_list(level, what, r.l->series);
	}
	if (page)
		page_refresh(top);
}

/* ---- the pages ----------------------------------------------------------------------------------------------------- */
static int level_of(const void *page)
{
	return page == &pg_list2 ? 2 : page == &pg_list1 ? 1 : 0;
}

static char titles[LEVELS][96];	/* what each list is of */

static void title_set(int level, const char *text)
{
	snprintf(titles[level], sizeof(titles[0]), "%s", text);
	db_utf8_cut(titles[level]);
}

static const char *tl_name(const struct page *p)
{
	const char *t = titles[level_of(p)];

	return t[0] ? t : NULL;
}

static int tl_count(const struct page *p)
{
	int level = level_of(p);

	/* the rows, and one more: "more", or what is going on */
	return lists[level].n + (lists[level].more || lists[level].next < lists[level].all || filling == level || lists[level].failed || !lists[level].n);
}

static void tl_row(const void *page, int i, struct row *r)
{
	int level = level_of(page);
	struct tlist *l = &lists[level];
	struct item it;

	if (i >= l->n) {
		snprintf(r->label, sizeof(r->label), "%s",
			 T(filling == level || l->next < l->all ? "web.loading" : l->failed ? "web.network" : l->more ? "tvp.more" : "tvp.empty"));
	} else if (row_get(level, i, &it)) {
		snprintf(r->label, sizeof(r->label), "%s", it.title);
		if (it.kind == 'S' || it.kind == 'E')
			snprintf(r->value, sizeof(r->value), "›");
	}
}

static void tl_key(struct view *v, const struct page *p, int key, int cur)
{
	int level = level_of(p), i;
	struct tlist *l = &lists[level];
	struct item it, x;
	char what[200];

	(void)v;
	if (key != K_OK && key != K_PLAY)
		return;
	if (cur >= l->n) {
		if ((l->more || l->failed) && l->next == l->all && filling != level) {
			ask(level);
			page_refresh(ui_top());
		}
		return;
	}
	if (!row_get(level, cur, &it))
		return;
	if ((it.kind == 'S' || it.kind == 'E') && level + 1 < LEVELS) {
		if (it.kind == 'S')
			snprintf(what, sizeof(what), "vods/serials/%lu/seasons", it.id);
		else
			snprintf(what, sizeof(what), EPISODES, l->series, it.id);
		title_set(level + 1, it.title);
		begin_list(level + 1, what, it.kind == 'S' ? it.id : l->series);
		ui_open(&page_view, list_pages[level + 1]);
		return;
	}
	if (it.kind == 'V' || it.kind == 'L') {
		int chosen = 0;

		play_level = level;
		for (nplay = 0, i = 0; i < l->n; i++)
			if (row_get(level, i, &x) && (x.kind == 'V' || x.kind == 'L')) {
				if (i == cur)
					chosen = nplay;
				play[nplay++] = i;
			}
		ui_play_tvp(chosen);
	}
}

#define LIST(page_id) static const struct page page_id = { "tvp.title", FULL, { 0 }, tl_count, tl_row, tl_key, 0, 0, .name = tl_name }
LIST(pg_list0);
LIST(pg_list1);
LIST(pg_list2);

/* ---- what is played ------------------------------------------------------------------------------------------------- */
int tvp_entries(void)
{
	return nplay;
}

int tvp_row(int i)
{
	return i >= 0 && i < nplay ? play[i] : 0;
}

const char *tvp_name(int i)
{
	static struct item it;

	return i >= 0 && i < nplay && row_get(play_level, play[i], &it) ? it.title : "";
}

int tvp_request(int i, char *url, size_t n)
{
	struct item it = { 0 };

	if (i >= 0 && i < nplay)
		row_get(play_level, play[i], &it);
	snprintf(url, n, ADDRESS, it.id,
		 it.kind == 'L' ? "LIVE" : "MOVIE");
	return it.kind == 'L';
}

struct address { char url[JSON_VAL]; int drm; };

static void on_stream(void *ctx, int ev, const char *path, const char *val)
{
	struct address *a = ctx;

	if (!strncmp(path, "/drm/", 5))
		a->drm = 1;
	else if (ev == EV_VALUE && !strcmp(path, "/sources/HLS/[]/src") && !a->url[0])
		snprintf(a->url, sizeof(a->url), "%s", val);
}

int tvp_stream(const char *file, char *url, size_t n)
{
	static struct address a;

	memset(&a, 0, sizeof(a));
	if (!json_walk(file, on_stream, &a) || a.drm || !a.url[0])
		return -1;
	snprintf(url, n, "%s%s", strncmp(a.url, "//", 2) ? "" : "https:", a.url);
	return 0;
}

/* ---- the first page ------------------------------------------------------------------------------------------------ */
static const struct { const char *name; int category; } rows[] = {	/* 0: live, -1: search */
	{ "tvp.live", 0 }, { "tvp.films", 136 }, { "tvp.series", 18 }, { "tvp.docs", 163 }, { "tvp.kids", 24 },
	{ "tvp.theatre", 202 }, { "tvp.shows", 88 }, { "tvp.search", -1 },
};
#define NROWS ((int)(sizeof(rows) / sizeof(rows[0])))

static void search_done(const char *words)
{
	char what[200] = "vods/search/VOD?keyword=";
	size_t n = strlen(what);

	if (!*words)
		return;
	title_set(0, words);
	for (; *words && n + 4 < sizeof(what); words++) {
		unsigned char c = *words;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
			what[n++] = c, what[n] = 0;
		else
			n += snprintf(what + n, sizeof(what) - n, "%%%02X", c);
	}
	begin_list(0, what, 0);
	ui_open(&page_view, &pg_list0);
}

static int menu_count(const struct page *p)
{
	(void)p;
	return NROWS;
}

static void menu_row(const void *page, int i, struct row *r)
{
	(void)page;
	snprintf(r->label, sizeof(r->label), "%s", T(rows[i].name));
	snprintf(r->value, sizeof(r->value), "›");
}

static void menu_key(struct view *v, const struct page *p, int key, int cur)
{
	char what[64];

	(void)v, (void)p;
	if ((key != K_OK && key != K_RIGHT) || cur >= NROWS)
		return;
	if (rows[cur].category < 0) {
		ui_keyboard("tvp.search", "", 0, search_done);
		return;
	}
	if (!rows[cur].category)
		snprintf(what, sizeof(what), "lives");
	else
		snprintf(what, sizeof(what), "vods?mainCategoryId[]=%d&sort=createdAt&order=desc", rows[cur].category);
	title_set(0, T(rows[cur].name));
	begin_list(0, what, 0);
	ui_open(&page_view, &pg_list0);
}

const struct page pg_tvp = { "tvp.title", FULL, { 0 }, menu_count, menu_row, menu_key, 0, 0 };
