/* arte.c: ARTE's programmes, free and without an account, in the language chosen here: a category's shelves, what is on
 * a shelf, the episodes of a series, a search.  A list is kept in a file in /tmp, one line each: "Z|title" a shelf, "V"
 * a programme and "C" a series ("Vid|length|title"), and after a shelf's lines "N|address" of its next part.  The
 * lists are one on top of the other: shelves (or what a search found), a shelf, a series. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ui.h"
#include "db.h"
#include "arte.h"
#include "json.h"
#include "websub.h"
#include "../svc/net.h"

#define CATALOGUE	"https://api.arte.tv/api/emac/v4/"
#define ADDRESS		"https://api.arte.tv/api/player/v2/config/"
#define REPLY		"/tmp/app-arte.json"
#define ROWS		240		/* of a list at most */
#define LEVELS		3
#define LINE		400

static const char *const codes[] = { "pl", "de", "fr", "en", "es", "it" };
static const char *const names[] = { "polski", "Deutsch", "français", "English", "español", "italiano" };
#define NLANG ((int)(sizeof(codes) / sizeof(codes[0])))

struct item { char kind; char id[24], length[24], title[128]; };

struct alist {
	int n, failed, flat;		/* flat: the first shelf with more than one thing on it is the list */
	char next[LINE];		/* the address of the next part; "": none */
	long at[ROWS];
};

static struct alist lists[LEVELS];
static struct fetch fetch = FETCH_INIT;
static int filling = -1;		/* the list the request on its way is for */
static unsigned char play[ROWS];	/* the rows of the played list that can be played */
static int nplay, play_level;

static const struct page pg_arte0, pg_arte1, pg_arte2;
static const struct page *const list_pages[LEVELS] = { &pg_arte0, &pg_arte1, &pg_arte2 };

static const char *language(void)
{
	int i = db_get("arte_lang", 0);

	return codes[i >= 0 && i < NLANG ? i : 0];
}

static const char *file_of(int level)
{
	static char path[32];

	snprintf(path, sizeof(path), "/tmp/app-arte-%d.txt", level);
	return path;
}

/* a field of a line, up to the next bar */
static char *field(char **p)
{
	char *s = *p, *e = strchr(s, '|');

	if (e) {
		*e = 0;
		*p = e + 1;
	} else {
		*p = s + strlen(s);
	}
	return s;
}

static int row_get(int level, int i, struct item *it)
{
	char line[LINE], *p = line;
	FILE *f;
	int ok;

	if (i < 0 || i >= lists[level].n || !(f = fopen(file_of(level), "r")))
		return 0;
	ok = !fseek(f, lists[level].at[i], SEEK_SET) && fgets(line, sizeof(line), f);
	fclose(f);
	if (!ok)
		return 0;
	line[strcspn(line, "\n")] = 0;
	memset(it, 0, sizeof(*it));
	it->kind = *p;
	snprintf(it->id, sizeof(it->id), "%s", field(&p) + 1);
	if (it->kind != 'Z')
		snprintf(it->length, sizeof(it->length), "%s", field(&p));
	snprintf(it->title, sizeof(it->title), "%s", p);
	db_utf8_cut(it->title);
	return 1;
}

/* ---- the replies ------------------------------------------------------------------------------------------------ */
struct reader {
	FILE *out;
	struct alist *l;
	int shelves;			/* a page: the rows are its shelves */
	int part;			/* a further part: added to the rows there are */
	int found, full;		/* things on the shelf being read; a flat list has its shelf */
	int n0;				/* the list before the shelf */
	long pos0;
	char shelf[128], next[LINE];
	struct item it;
	char subtitle[96];
	int series, streams;
};

static void words(char *out, size_t n, const char *val)
{
	snprintf(out, n, "%s", val);
	db_utf8_cut(out);
	utf8_compose(out);
	for (; *out; out++)		/* a line in the file, its fields apart */
		if ((unsigned char)*out < ' ' || *out == '|')
			*out = ' ';
}

static void shelf_begin(struct reader *r)
{
	r->found = 0;
	r->shelf[0] = r->next[0] = 0;
	r->n0 = r->l->n;
	r->pos0 = ftell(r->out);
}

static void shelf_end(struct reader *r)
{
	if (r->full)
		return;
	if (r->shelves || r->l->flat) {
		if (r->shelves ? r->found < 2 : !r->found) {	/* a teaser, or nothing: not a shelf */
			r->l->n = r->n0;
			fseek(r->out, r->pos0, SEEK_SET);
			return;
		}
		if (r->shelves) {
			fprintf(r->out, "N|%s\n", r->next);
			return;
		}
		if (r->found > 1 || !r->series)	/* (a series' page begins with the series itself) */
			r->full = 1;
	}
	snprintf(r->l->next, sizeof(r->l->next), "%s", r->next);
}

static void item_end(struct reader *r)
{
	char title[sizeof(r->it.title) + sizeof(r->subtitle) + 8];

	if (r->full || !r->it.id[0] || !r->it.title[0] || (!r->series && !r->streams) || r->l->n >= ROWS)
		return;
	if (r->l->flat && !r->shelves && !r->part && r->found == 0) {	/* (the single thing of the shelf before gives way) */
		r->l->n = 0;
		fseek(r->out, 0, SEEK_SET);
	}
	if (r->shelves && !r->found) {
		r->l->at[r->l->n++] = ftell(r->out);
		fprintf(r->out, "Z|%s\n", r->shelf[0] ? r->shelf : "ARTE");
	}
	r->found++;
	if (!r->shelves)
		r->l->at[r->l->n++] = ftell(r->out);
	snprintf(title, sizeof(title), "%s%s%s", r->it.title, r->subtitle[0] ? " – " : "", r->subtitle);
	fprintf(r->out, "%c%s|%s|%s\n", r->series ? 'C' : 'V', r->it.id, r->it.length, title);
}

/* a page: {"zones":[{"title", "content":{"data":[...], "pagination"}}]}; a shelf's part: {"data":[...], "pagination"} */
static void on_reply(void *ctx, int ev, const char *path, const char *val)
{
	struct reader *r = ctx;

	if (!strcmp(path, "/zones/[]")) {
		if (ev == EV_BEGIN)
			shelf_begin(r);
		else if (ev == EV_END)
			shelf_end(r);
		return;
	}
	if (!strcmp(path, "/zones/[]/title")) {
		if (ev == EV_VALUE)
			words(r->shelf, sizeof(r->shelf), val);
		return;
	}
	if (!strncmp(path, "/zones/[]/content/", 18))
		path += 17;
	if (!strcmp(path, "/pagination/links/next")) {
		if (ev == EV_VALUE && !strncmp(val, "http", 4) && strlen(val) < sizeof(r->next))
			snprintf(r->next, sizeof(r->next), "%s", val);
		return;
	}
	if (strncmp(path, "/data/[]", 8))
		return;
	path += 8;
	if (!*path) {
		if (ev == EV_BEGIN) {
			memset(&r->it, 0, sizeof(r->it));
			r->subtitle[0] = 0;
			r->series = r->streams = 0;
		} else if (ev == EV_END) {
			item_end(r);
		}
	} else if (ev != EV_VALUE || !strcmp(val, "null")) {
	} else if (!strcmp(path, "/programId")) {
		if (strspn(val, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-") == strlen(val))
			snprintf(r->it.id, sizeof(r->it.id), "%s", val);
	} else if (!strcmp(path, "/title")) {
		words(r->it.title, sizeof(r->it.title), val);
	} else if (!strcmp(path, "/subtitle")) {
		words(r->subtitle, sizeof(r->subtitle), val);
	} else if (!strcmp(path, "/durationLabel")) {
		words(r->it.length, sizeof(r->it.length), val);
	} else if (!strcmp(path, "/kind/isCollection")) {
		r->series = val[0] == 't';
	} else if (!strcmp(path, "/availability/hasVideoStreams")) {
		r->streams = val[0] == 't';
	}
}

/* ---- the requests ------------------------------------------------------------------------------------------------ */
static void ask(int level)
{
	filling = level;
	lists[level].failed = 0;
	fetch_get(&fetch, lists[level].next, NULL, REPLY);
}

static void begin_list(int level, const char *what, int flat)
{
	struct alist *l = &lists[level];

	memset(l, 0, sizeof(*l));
	l->flat = flat;
	snprintf(l->next, sizeof(l->next), CATALOGUE "%s/web/%s", language(), what);
	unlink(file_of(level));
	ask(level);
}

/* shelf i of the list below: its lines are the first part of the new one */
static int open_shelf(int level, int i)
{
	struct alist *l = &lists[level + 1];
	char line[LINE];
	FILE *in = fopen(file_of(level), "r"), *out;

	if (filling == level + 1) {
		fetch_kill(&fetch);
		filling = -1;
	}
	memset(l, 0, sizeof(*l));
	out = in ? fopen(file_of(level + 1), "w") : NULL;
	if (out && !fseek(in, lists[level].at[i], SEEK_SET) && fgets(line, sizeof(line), in))
		while (fgets(line, sizeof(line), in) && line[0] != 'Z') {
			if (line[0] == 'N') {
				line[strcspn(line, "\n")] = 0;
				snprintf(l->next, sizeof(l->next), "%s", line + 2);
				break;
			}
			if (l->n < ROWS) {
				l->at[l->n++] = ftell(out);
				fputs(line, out);
			}
		}
	if (in)
		fclose(in);
	if (out)
		fclose(out);
	return l->n > 0;
}

void arte_tick(void)
{
	struct view *top;
	struct reader *r;
	struct alist *l;
	int ok = 0, before;
	char asked[LINE];
	long end;

	if (filling < 0)
		return;
	fetch_poll(&fetch);
	if (fetch.done != 1)
		return;
	l = &lists[filling];
	before = l->n;			/* more than 0: a further part of a shelf */
	snprintf(asked, sizeof(asked), "%s", l->next);
	r = calloc(1, sizeof(*r));
	if (!fetch.status && r && (r->out = fopen(file_of(filling), before ? "r+" : "w+"))) {
		r->l = l;
		r->shelves = !l->flat && !before;
		r->part = before > 0;
		fseek(r->out, 0, SEEK_END);
		ok = json_walk(REPLY, on_reply, r);
		if (before)
			snprintf(l->next, sizeof(l->next), "%s", r->next);
		else if (r->shelves || !l->n)
			l->next[0] = 0;
		end = ftell(r->out);
		if (fflush(r->out) || ftruncate(fileno(r->out), end))
			ok = 0;
		if (fclose(r->out))
			ok = 0;
		if (!ok) {
			l->n = before;
			snprintf(l->next, sizeof(l->next), "%s", asked);
		}
	}
	free(r);
	unlink(REPLY);
	l->failed = !ok;
	fetch_kill(&fetch);
	filling = -1;
	top = page_shown();
	if (top)
		page_refresh(top);
}

/* ---- the lists ------------------------------------------------------------------------------------------------------ */
static int level_of(const void *page)
{
	return page == &pg_arte2 ? 2 : page == &pg_arte1 ? 1 : 0;
}

static char titles[LEVELS][96];	/* what each list is of */

static void title_set(int level, const char *text)
{
	snprintf(titles[level], sizeof(titles[0]), "%s", text);
	db_utf8_cut(titles[level]);
}

static const char *al_name(const struct page *p)
{
	const char *t = titles[level_of(p)];

	return t[0] ? t : NULL;
}

static int al_count(const struct page *p)
{
	int level = level_of(p);

	return lists[level].n + (lists[level].next[0] || filling == level || lists[level].failed || !lists[level].n);
}

static void al_row(const void *page, int i, struct row *r)
{
	int level = level_of(page);
	struct alist *l = &lists[level];
	struct item it;

	if (i >= l->n) {
		snprintf(r->label, sizeof(r->label), "%s",
			 T(filling == level ? "web.loading" : l->failed ? "web.network" : l->next[0] ? "tvp.more" : "tvp.empty"));
	} else if (row_get(level, i, &it)) {
		snprintf(r->label, sizeof(r->label), "%s", it.title);
		db_utf8_cut(r->label);
		snprintf(r->value, sizeof(r->value), "%s", it.kind == 'V' ? it.length : "›");
	}
}

static void al_key(struct view *v, const struct page *p, int key, int cur)
{
	int level = level_of(p), i, chosen = 0;
	struct alist *l = &lists[level];
	struct item it, x;
	char what[64];

	(void)v;
	if (key != K_OK && key != K_PLAY)
		return;
	if (cur >= l->n) {
		if (l->next[0] && filling < 0) {
			ask(level);
			page_refresh(ui_top());
		}
		return;
	}
	if (!row_get(level, cur, &it))
		return;
	if (it.kind == 'Z') {
		title_set(level + 1, it.title);
		if (open_shelf(level, cur))
			ui_open(&page_view, list_pages[level + 1]);
		return;
	}
	if (it.kind == 'C') {
		int to = level + 1 < LEVELS ? level + 1 : level;

		snprintf(what, sizeof(what), "collections/%s", it.id);
		title_set(to, it.title);
		begin_list(to, what, 1);
		if (to != level)
			ui_open(&page_view, list_pages[to]);
		else
			page_goto(ui_top(), 0);
		return;
	}
	play_level = level;
	for (nplay = 0, i = 0; i < l->n; i++)
		if (row_get(level, i, &x) && x.kind == 'V') {
			if (i == cur)
				chosen = nplay;
			play[nplay++] = i;
		}
	ui_play_arte(chosen);
}

#define LIST(page_id) static const struct page page_id = { "arte.title", FULL, { 0 }, al_count, al_row, al_key, 0, 0, .name = al_name }
LIST(pg_arte0);
LIST(pg_arte1);
LIST(pg_arte2);

/* ---- what is played ------------------------------------------------------------------------------------------------- */
int arte_entries(void)
{
	return nplay;
}

int arte_row(int i)
{
	return i >= 0 && i < nplay ? play[i] : 0;
}

const char *arte_name(int i)
{
	static struct item it;

	return i >= 0 && i < nplay && row_get(play_level, play[i], &it) ? it.title : "";
}

void arte_request(int i, char *url, size_t n)
{
	struct item it = { 0 };

	if (i >= 0 && i < nplay)
		row_get(play_level, play[i], &it);
	snprintf(url, n, ADDRESS "%s/%s", language(), it.id);
}

/* the first stream is the one for the language asked in: its sound, or the original with its subtitles */
static void on_stream(void *ctx, int ev, const char *path, const char *val)
{
	char *url = ctx;

	if (ev == EV_VALUE && !url[0] && !strcmp(path, "/data/attributes/streams/[]/url") && strstr(val, ".m3u8"))
		snprintf(url, JSON_VAL, "%s", val);
}

int arte_stream(const char *file, char *url, size_t n)
{
	static char got[JSON_VAL];

	got[0] = 0;
	json_walk(file, on_stream, got);
	snprintf(url, n, "%s", got);
	return url[0] ? 0 : -1;
}

/* ---- the first page ------------------------------------------------------------------------------------------------ */
static const struct { const char *name, *what; } rows[] = {
	{ "arte.popular", "pages/MOST_VIEWED" }, { "arte.docs", "pages/DOR" }, { "arte.cinema", "pages/CIN" },
	{ "arte.series", "pages/SER" }, { "arte.concert", "pages/ARTE_CONCERT" }, { "arte.culture", "pages/CPO" },
	{ "arte.history", "pages/HIS" }, { "arte.science", "pages/SCI" }, { "arte.discovery", "pages/DEC" },
	{ "arte.society", "pages/ACT" }, { "tvp.search", NULL }, { "arte.lang", NULL },
};
#define NROWS ((int)(sizeof(rows) / sizeof(rows[0])))

static void search_done(const char *text)
{
	char what[200] = "pages/SEARCH?page=1&query=";
	size_t n = strlen(what);

	if (!*text)
		return;
	title_set(0, text);
	for (; *text && n + 4 < sizeof(what); text++) {
		unsigned char c = *text;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
			what[n++] = c, what[n] = 0;
		else
			n += snprintf(what + n, sizeof(what) - n, "%%%02X", c);
	}
	begin_list(0, what, 1);
	ui_open(&page_view, &pg_arte0);
}

static int menu_count(const struct page *p)
{
	(void)p;
	return NROWS;
}

static void menu_row(const void *page, int i, struct row *r)
{
	int lang = db_get("arte_lang", 0);

	(void)page;
	snprintf(r->label, sizeof(r->label), "%s", T(rows[i].name));
	snprintf(r->value, sizeof(r->value), "%s", i == NROWS - 1 ? names[lang >= 0 && lang < NLANG ? lang : 0] : "›");
	r->arrows = i == NROWS - 1;
}

static void menu_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)p;
	if (cur == NROWS - 1) {
		if (key == K_OK || key == K_RIGHT || key == K_LEFT) {
			db_set("arte_lang", (db_get("arte_lang", 0) + (key == K_LEFT ? NLANG - 1 : 1)) % NLANG);
			page_refresh(v);
		}
		return;
	}
	if ((key != K_OK && key != K_RIGHT) || cur >= NROWS)
		return;
	if (!rows[cur].what) {
		ui_keyboard("tvp.search", "", 0, search_done);
		return;
	}
	title_set(0, T(rows[cur].name));
	begin_list(0, rows[cur].what, !strcmp(rows[cur].what, "pages/MOST_VIEWED"));
	ui_open(&page_view, &pg_arte0);
}

const struct page pg_arte = { "arte.title", FULL, { 0 }, menu_count, menu_row, menu_key, 0, 0 };
