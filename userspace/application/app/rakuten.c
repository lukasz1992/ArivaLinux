/* rakuten.c: Rakuten TV's free live channels.  The channels are scanned from the service (no account; a channel rated
 * 18+ is left out) and kept in a file in /tmp.  The page reads its rows from that file, one
 * record at a time: nothing holds the whole list.  The programmes of the next three hours are fetched every half hour
 * while the page is in use, and kept in a small file, two per channel.  The address of a stream is asked for only
 * when a channel is chosen.  DRM and logins are not worked around: a stream that is protected fails in fetch, and the
 * player says so.  Replies are read as they arrive, one value at a time, and never held whole. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ui.h"
#include "db.h"
#include "rakuten.h"
#include "json.h"
#include "../svc/net.h"

#define LIST_TMP	"/tmp/app-rakuten.json"		/* a page of the scan, as the service sent it */
#define SCAN_TMP	"/tmp/app-rakuten-scan.txt"	/* the channels found by this scan, in the saved format */
#define GUIDE_TMP	"/tmp/app-rakuten-epg.json"	/* a page of the guide, as the service sent it */
#define GUIDE_NEW	"/tmp/app-rakuten-guide.new"	/* the guide being read, in its own format */
#define GUIDE_FILE	"/tmp/app-rakuten-guide.txt"	/* the guide of the last complete round */
#define BASE		"https://gizmo.rakuten.tv/v3/"
#define WHERE		"device_identifier=web&locale=pl&market_code=pl"
#define PER_PAGE	50		/* the service refuses more than about 70 */
#define GUIDE_SPAN	(3 * 3600)	/* the programmes asked for, from the half hour before now */
#define GUIDE_EVERY	1800		/* seconds between two rounds of the guide */
#define GUIDE_RETRY	600		/* after a failed round */
#define PROGS		2		/* programmes kept for each channel: the one on now, and the next */
#define ADULT		18
#define LINE_MAX	256
#define VAL_MAX		JSON_VAL

struct prog { time_t start, end; char title[64]; };

/* the index of the list file: where each channel's line starts, and nothing else (160 longs) */
static long offs[RAKUTEN_MAX];
static int nrak, loaded;
static struct fetch listing = FETCH_INIT;	/* a page of the scan */
static struct fetch guide = FETCH_INIT;		/* a page of the guide */
#define PAGES_MAX 100		/* of a reply in parts, whatever it says */
static int guide_page, guide_pages;
static time_t guide_due;
static int wanted;				/* the page has been opened, or a channel played: only then the guide */

enum { SCAN_IDLE, SCAN_RUN, SCAN_FAILED };
static int scan_state, scan_page, scan_pages, nraw;
static char scan_why[96];			/* what went wrong, in the menu's language */

/* ---- times: "2026-12-26T23:00:00.000+01:00" as seconds since 1970 -------------------------------------------------- */
static long days(long y, long m, long d)	/* days since 1970-01-01 of a civil date */
{
	long era, yoe, doy, doe;

	y -= m <= 2;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = y - era * 400;
	doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static int digits(const char **p, int n)
{
	int v = 0;

	while (n-- > 0 && **p >= '0' && **p <= '9')
		v = v * 10 + *(*p)++ - '0';
	return v;
}

static time_t iso(const char *s)
{
	const char *p = s;
	int y, mo, d, h, mi, se, zone = 0;

	y = digits(&p, 4);
	if (*p++ != '-')
		return 0;
	mo = digits(&p, 2);
	if (*p++ != '-')
		return 0;
	d = digits(&p, 2);
	if (*p++ != 'T')
		return 0;
	h = digits(&p, 2);
	if (*p++ != ':')
		return 0;
	mi = digits(&p, 2);
	if (*p++ != ':')
		return 0;
	se = digits(&p, 2);
	if (y < 1970)
		return 0;
	if (*p == '.')
		for (p++; *p >= '0' && *p <= '9'; p++)
			;
	if (*p == '+' || *p == '-') {			/* the offset from UTC, as +HH:MM */
		int sign = *p++ == '-' ? -1 : 1, zh = digits(&p, 2), zm = 0;

		if (*p == ':') {
			p++;
			zm = digits(&p, 2);
		}
		zone = sign * (zh * 3600 + zm * 60);
	}
	return (time_t)days(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - zone;
}

/* the time as a query takes it: UTC, the colons written as %3A */
static void stamp(time_t t, char *out, size_t n)
{
	struct tm *g = gmtime(&t);

	snprintf(out, n, "%04d-%02d-%02dT%02d%%3A%02d%%3A%02d.000Z", g->tm_year + 1900, g->tm_mon + 1, g->tm_mday,
		 g->tm_hour, g->tm_min, g->tm_sec);
}

/* ---- the files: the channel list ("id|cls|lang|name" a line) and the guide ("id|start|end|title" a line) ---------- */
static const char *list_path(void)
{
	return "/tmp/app-rakuten.txt";	/* fetched when the page is opened, gone with a restart */
}

/* a line's field n, copied; the last field is the rest of the line */
static void field(const char *line, int n, char *out, size_t size)
{
	const char *p = line;
	size_t len;
	int k;

	out[0] = 0;
	for (k = 0; k < n && p; k++) {
		p = strchr(p, '|');
		if (p)
			p++;
	}
	if (!p)
		return;
	len = n == 3 ? strlen(p) : strcspn(p, "|");
	if (len >= size)
		len = size - 1;
	memcpy(out, p, len);
	out[len] = 0;
}

/* a '|' or a control character would break the line: a space in its place */
static void clean(char *s)
{
	for (; *s; s++)
		if (*s == '|' || (unsigned char)*s < ' ')
			*s = ' ';
}

static void rec_put(FILE *f, const struct rakuten *c)
{
	char id[64], cls[8], lang[4], name[48];

	snprintf(id, sizeof(id), "%s", c->id);
	snprintf(cls, sizeof(cls), "%s", c->cls);
	snprintf(lang, sizeof(lang), "%s", c->lang);
	snprintf(name, sizeof(name), "%s", c->name);
	clean(id);
	clean(cls);
	clean(lang);
	clean(name);
	fprintf(f, "%s|%s|%s|%s\n", id, cls, lang, name);
	fflush(f);
}

/* the channel at line i of the list, read from the file */
static int rec_get(int i, struct rakuten *c)
{
	char line[LINE_MAX];
	FILE *f;
	int ok = 0;

	if (i < 0 || i >= nrak)
		return 0;
	f = fopen(list_path(), "r");
	if (!f)
		return 0;
	if (!fseek(f, offs[i], SEEK_SET) && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		field(line, 0, c->id, sizeof(c->id));
		field(line, 1, c->cls, sizeof(c->cls));
		field(line, 2, c->lang, sizeof(c->lang));
		field(line, 3, c->name, sizeof(c->name));
		ok = c->id[0] != 0;
	}
	fclose(f);
	return ok;
}

/* where each line of the list starts */
static void index_load(void)
{
	FILE *f = fopen(list_path(), "r");
	char line[LINE_MAX];

	nrak = 0;
	if (!f)
		return;
	while (nrak < RAKUTEN_MAX) {
		long at = ftell(f);

		if (!fgets(line, sizeof(line), f))
			break;
		offs[nrak++] = at;
	}
	fclose(f);
}

/* the lines of the scan, the ones of one language first, into the list; once, then renamed over the old one */
static int pass(FILE *out, int pol)
{
	FILE *in = fopen(SCAN_TMP, "r");
	char line[LINE_MAX], lang[8];

	if (!in)
		return 0;
	while (fgets(line, sizeof(line), in)) {
		field(line, 2, lang, sizeof(lang));
		if ((!strcmp(lang, "POL")) == pol)
			fputs(line, out);
	}
	fclose(in);
	return 1;
}

static int list_save(void)
{
	const char *path = list_path();
	char tmp[200];
	FILE *f;
	int ok;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	f = fopen(tmp, "w");
	if (!f)
		return 0;
	ok = pass(f, 1) && pass(f, 0);
	if (fclose(f))
		ok = 0;
	if (!ok || rename(tmp, path)) {
		unlink(tmp);
		ok = 0;
	}
	return ok;
}

/* does the file have a line for this id (the scan's own file: the channels already found) */
static int in_file(const char *file, const char *id)
{
	FILE *f = fopen(file, "r");
	char line[LINE_MAX];
	size_t n = strlen(id);
	int hit = 0;

	if (!f)
		return 0;
	while (!hit && fgets(line, sizeof(line), f))
		hit = !strncmp(line, id, n) && line[n] == '|';
	fclose(f);
	return hit;
}

/* the programmes of one channel from the guide file, in order; at most max of them */
static int guide_for(const char *id, struct prog *p, int max)
{
	FILE *f = fopen(GUIDE_FILE, "r");
	char line[LINE_MAX], *a, *b, *c;
	size_t n = strlen(id);
	int k = 0;

	if (!f)
		return 0;
	while (k < max && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (strncmp(line, id, n) || line[n] != '|')
			continue;
		a = line + n + 1;
		b = strchr(a, '|');
		if (!b)
			continue;
		*b++ = 0;
		c = strchr(b, '|');
		if (!c)
			continue;
		*c++ = 0;
		p[k].start = strtol(a, NULL, 10);
		p[k].end = strtol(b, NULL, 10);
		snprintf(p[k].title, sizeof(p[k].title), "%s", c);
		k++;
	}
	fclose(f);
	return k;
}

/* ---- what the readers take from a reply --------------------------------------------------------------------------- */
enum { MODE_SCAN, MODE_GUIDE };

struct reader {
	int mode, adult, age, pages, nprog;	/* adult, age: of the channel being read; pages: the total of the reply */
	time_t now;
	FILE *out;			/* the scan's file, or the guide's */
	char rating[16];		/* the name of its classification: "BO", "12", "18" ... */
	struct rakuten cur;		/* the channel being read */
	struct prog p;			/* the programme being read */
};

/* a channel of the scan: on the list unless it is 18+ or already there */
static void finish_channel(struct reader *r)
{
	if (!r->cur.name[0] || !r->cur.id[0] || r->adult || r->age >= ADULT || !strcmp(r->rating, "18") ||
	    !strcmp(r->rating, "18+") || nraw >= RAKUTEN_MAX || in_file(SCAN_TMP, r->cur.id))
		return;
	db_utf8_cut(r->cur.name);
	rec_put(r->out, &r->cur);
	nraw++;
}

/* a programme that is not over and starts within the span: the first PROGS of each channel go to the guide */
static void add_programme(struct reader *r)
{
	char title[64];

	if (!r->cur.id[0] || r->nprog >= PROGS || !r->p.start || r->p.end <= r->now ||
	    r->p.start >= r->now + GUIDE_SPAN)
		return;
	snprintf(title, sizeof(title), "%s", r->p.title);
	clean(title);
	db_utf8_cut(title);
	fprintf(r->out, "%s|%ld|%ld|%s\n", r->cur.id, (long)r->p.start, (long)r->p.end, title);
	r->nprog++;
}

static void on_value(struct reader *r, const char *path, const char *val)
{
	struct rakuten *c = &r->cur;

	if (!strcmp(path, "/meta/pagination/total_pages"))
		r->pages = atoi(val);
	else if (!strcmp(path, "/data/[]/id"))
		snprintf(c->id, sizeof(c->id), "%s", val);
	else if (!strcmp(path, "/data/[]/title"))
		snprintf(c->name, sizeof(c->name), "%s", val);
	else if (!strcmp(path, "/data/[]/classification/id"))
		snprintf(c->cls, sizeof(c->cls), "%s", val);
	else if (!strcmp(path, "/data/[]/classification/adult"))
		r->adult = !strcmp(val, "true");
	else if (!strcmp(path, "/data/[]/classification/age"))
		r->age = atoi(val);
	else if (!strcmp(path, "/data/[]/classification/name"))
		snprintf(r->rating, sizeof(r->rating), "%s", val);
	else if (!strcmp(path, "/data/[]/labels/languages/[]/id")) {	/* Polish sound where there is some, else the first */
		if (!c->lang[0] || !strcmp(val, "POL"))
			snprintf(c->lang, sizeof(c->lang), "%s", val);
	} else if (!strcmp(path, "/data/[]/live_programs/[]/title")) {
		snprintf(r->p.title, sizeof(r->p.title), "%s", val);
	} else if (!strcmp(path, "/data/[]/live_programs/[]/starts_at")) {
		r->p.start = iso(val);
	} else if (!strcmp(path, "/data/[]/live_programs/[]/ends_at")) {
		r->p.end = iso(val);
	}
}

static void on_reply(void *ctx, int ev, const char *path, const char *val)
{
	struct reader *r = ctx;

	if (ev == EV_VALUE) {
		on_value(r, path, val);
	} else if (ev == EV_BEGIN && !strcmp(path, "/data/[]")) {
		memset(&r->cur, 0, sizeof(r->cur));
		r->adult = r->age = r->nprog = 0;
		r->rating[0] = 0;
	} else if (ev == EV_END && !strcmp(path, "/data/[]")) {
		if (r->mode == MODE_SCAN)
			finish_channel(r);
	} else if (ev == EV_BEGIN && !strcmp(path, "/data/[]/live_programs/[]")) {
		memset(&r->p, 0, sizeof(r->p));
	} else if (ev == EV_END && !strcmp(path, "/data/[]/live_programs/[]")) {
		if (r->mode == MODE_GUIDE)
			add_programme(r);
	}
}

static void on_stream(void *ctx, int ev, const char *path, const char *val)
{
	char *url = ctx;

	if (ev == EV_VALUE && !strcmp(path, "/data/stream_infos/[]/url") && !url[0])
		snprintf(url, VAL_MAX, "%s", val);
}

int rakuten_stream(const char *file, char *url, size_t n)
{
	char got[VAL_MAX];

	got[0] = 0;
	json_walk(file, on_stream, got);
	snprintf(url, n, "%s", got);
	return url[0] ? 0 : -1;
}

/* ---- the requests ----------------------------------------------------------------------------------------------------- */
static void get_list(int page)
{
	char url[256];

	snprintf(url, sizeof(url), BASE "live_channels?classification_id=277&" WHERE "&per_page=%d&page=%d", PER_PAGE,
		 page);
	fetch_get(&listing, url, NULL, LIST_TMP);
}

static void get_guide(int page, time_t now)
{
	char url[400], from[32], to[32];
	time_t start = now / 1800 * 1800;

	guide_page = page;
	stamp(start, from, sizeof(from));
	stamp(start + GUIDE_SPAN, to, sizeof(to));
	snprintf(url, sizeof(url), BASE "live_channels?classification_id=277&" WHERE
		 "&per_page=%d&page=%d&epg_starts_at=%s&epg_ends_at=%s", PER_PAGE, page, from, to);
	fetch_get(&guide, url, NULL, GUIDE_TMP);
}

int rakuten_entries(void)
{
	return nrak;
}

const char *rakuten_name(int i)
{
	static struct rakuten c;

	return rec_get(i, &c) ? c.name : "";
}

/* the title of the programme on now, if the guide has one */
const char *rakuten_now(int i)
{
	static char title[64];
	struct rakuten c;
	struct prog pr[PROGS];
	time_t now = ui_time();
	int k, np;

	if (!rec_get(i, &c))
		return NULL;
	np = guide_for(c.id, pr, PROGS);
	for (k = 0; k < np; k++)
		if (pr[k].start <= now && pr[k].end > now) {
			snprintf(title, sizeof(title), "%s", pr[k].title);
			return title[0] ? title : NULL;
		}
	return NULL;
}

void rakuten_request(int i, char *url, size_t un, char *body, size_t bn)
{
	struct rakuten c;

	wanted = 1;
	if (!rec_get(i, &c))
		memset(&c, 0, sizeof(c));
	snprintf(url, un, BASE "avod/streamings?" WHERE "&device_stream_video_quality=FHD");
	snprintf(body, bn, "{\"audio_language\":\"%s\",\"audio_quality\":\"2.0\",\"classification_id\":\"%s\","
		 "\"content_id\":\"%s\",\"content_type\":\"live_channels\",\"device_serial\":\"not implemented\","
		 "\"player\":\"web:HLS-NONE:NONE\",\"strict_video_quality\":false,\"subtitle_language\":\"MIS\","
		 "\"video_type\":\"stream\"}", c.lang, c.cls, c.id);
}

/* ---- the scan --------------------------------------------------------------------------------------------------------- */
static void rak_scan_start(void)
{
	if (scan_state == SCAN_RUN)
		return;
	unlink(SCAN_TMP);
	unlink(LIST_TMP);
	nraw = 0;
	scan_page = scan_pages = 1;
	scan_state = SCAN_RUN;
	scan_why[0] = 0;
	get_list(1);
}

static void refresh(void)
{
	struct view *top = page_shown();

	if (top && top->arg == &pg_rakuten)
		page_refresh(top);
}

/* a page of the scan has come: its channels go to the scan's file; the last one writes the list */
static void scan_page_done(time_t now)
{
	struct reader r;
	int ok = 0;

	if (!listing.status) {
		memset(&r, 0, sizeof(r));
		r.mode = MODE_SCAN;
		r.now = now;
		r.out = fopen(SCAN_TMP, "a");
		if (r.out) {
			ok = json_walk(LIST_TMP, on_reply, &r);
			if (fclose(r.out))
				ok = 0;
		}
		if (ok)
			scan_pages = r.pages < PAGES_MAX ? r.pages : PAGES_MAX;
	}
	unlink(LIST_TMP);
	if (ok && scan_page < scan_pages && nraw < RAKUTEN_MAX) {
		scan_page++;
		get_list(scan_page);
		refresh();
		return;
	}
	if (!ok)				/* no reply, or one that is not a list: the network */
		snprintf(scan_why, sizeof(scan_why), "%s",
			 listing.status && listing.err[0] ? ui_web_why(listing.err) : T("web.network"));
	fetch_kill(&listing);
	if (ok && nraw > 0 && list_save()) {
		index_load();
		scan_state = SCAN_IDLE;
		guide_due = 0;			/* the programmes at once, for the new list */
	} else {
		if (ok)
			snprintf(scan_why, sizeof(scan_why), "%s", nraw ? T("disk.ro") : T("rakuten.none"));
		scan_state = SCAN_FAILED;
	}
	unlink(SCAN_TMP);
	refresh();
}

/* ---- the guide ----------------------------------------------------------------------------------------------------- */
static void guide_page_done(time_t now)
{
	struct reader r;
	int ok = 0;

	if (!guide.status) {
		memset(&r, 0, sizeof(r));
		r.mode = MODE_GUIDE;
		r.now = now;
		r.out = fopen(GUIDE_NEW, guide_page == 1 ? "w" : "a");
		if (r.out) {
			ok = json_walk(GUIDE_TMP, on_reply, &r);
			if (fclose(r.out))
				ok = 0;
		}
		if (ok)
			guide_pages = r.pages < PAGES_MAX ? r.pages : PAGES_MAX;
	}
	unlink(GUIDE_TMP);
	if (ok && guide_page < guide_pages) {
		get_guide(guide_page + 1, now);
		return;
	}
	fetch_kill(&guide);
	if (ok && rename(GUIDE_NEW, GUIDE_FILE) == 0) {
		guide_due = now + GUIDE_EVERY;
	} else {
		unlink(GUIDE_NEW);
		guide_due = now + GUIDE_RETRY;
	}
	refresh();
}

/* ---- the page ---------------------------------------------------------------------------------------------------------- */
static int page_count(const struct page *p)
{
	static uint32_t asked;

	(void)p;
	wanted = 1;
	if (!loaded) {
		loaded = 1;
		index_load();
	}
	/* the first time, and again when what is there is half an hour old (a failed try: after half a minute) */
	if (scan_state != SCAN_RUN && (!asked || gfx_now() - asked > (nrak ? 30 * 60000u : 30000u))) {
		asked = gfx_now() | 1;
		rak_scan_start();
	}
	return nrak ? nrak : 1;		/* an empty list shows its status in the one row (the help is not drawn without rows) */
}

/* the scan's progress, or why it failed, or that there is no list yet */
static const char *status(char *buf, size_t n)
{
	if (scan_state == SCAN_RUN) {
		snprintf(buf, n, "%s %d/%d", T("rakuten.scanning"), scan_page, scan_pages);
		return buf;
	}
	if (scan_state == SCAN_FAILED && scan_why[0])
		return scan_why;
	return T("rakuten.empty");
}

static void page_row(const void *page, int i, struct row *r)
{
	struct rakuten c;
	char text[96];

	(void)page;
	if (!nrak) {
		if (i == 0)
			snprintf(r->label, sizeof(r->label), "%s", status(text, sizeof(text)));
		return;
	}
	if (rec_get(i, &c)) {
		snprintf(r->num, sizeof(r->num), "%d", i + 1);
		snprintf(r->label, sizeof(r->label), "%s", c.name);
		snprintf(r->value, sizeof(r->value), "%s", c.lang);
	}
}

/* the scan's progress; else the programmes of the channel under the cursor: on now and the next one */
static const char *page_help(const struct page *p, int i)
{
	static char text[256];
	struct rakuten c;
	struct prog pr[PROGS];
	time_t now = ui_time();
	size_t n = 0;
	int k, np;

	(void)p;
	if (scan_state == SCAN_RUN || !nrak)
		return status(text, sizeof(text));
	if (!rec_get(i, &c))
		return NULL;
	np = guide_for(c.id, pr, PROGS);
	if (!np)
		return T("rakuten.noepg");
	text[0] = 0;
	for (k = 0; k < np && n < sizeof(text) - 1; k++)
		n += snprintf(text + n, sizeof(text) - n, "%s%s: %s", k ? "   " : "",
			      pr[k].start <= now ? T("rakuten.now") : T("rakuten.next"), pr[k].title);
	return text;
}

static void page_keys(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (key == K_RED) {
		rak_scan_start();
		page_refresh(v);
	} else if (cur < nrak && (key == K_OK || key == K_PLAY)) {
		ui_play_rakuten(cur);
	}
}

const struct page pg_rakuten = { "tv.rakuten", FULL, { "hint.refresh" }, page_count, page_row, page_keys,
				 page_help, 0 };

/* ---- the fetches, from the tick of the main loop ----------------------------------------------------------------------- */
void rakuten_tick(void)
{
	time_t now = ui_time();

	fetch_poll(&listing);
	fetch_poll(&guide);
	if (listing.done == 1)
		scan_page_done(now);		/* these refresh the page themselves */
	if (guide.done == 1)
		guide_page_done(now);
	if (nrak && scan_state == SCAN_IDLE && wanted && !guide.job && !listing.job && now >= guide_due)
		get_guide(1, now), wanted = 0;	/* the next one when it is used again */
}
