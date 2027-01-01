/*
 * rec.c: recording through pvrd and the timers.  The application decides what and when; pvrd writes the PIDs of the
 * channel to a file on the disk (scrambled channels arrive descrambled when a softcam is at work).  A recording with
 * an end is given it as a limit too, so it ends even if the application does not.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "rec.h"
#include "tv.h"
#include "ui.h"
#include "../svc/disk.h"
#include "../svc/softcam.h"
#include "../svc/sock.h"

#ifndef PVRD_SOCK
#define PVRD_SOCK "/run/pvrd.sock"
#endif
#define CLOCK_SET 1700000000	/* earlier: the clock has not been set from the satellite yet */

struct timer timers[TIMERS];
int ntimers;

static struct sock sk = SOCK_INIT;
static enum { IDLE, STARTING, ON, STOPPING } state;
static struct channel *chan;
static const char *news;
static int shifting;		/* what pvrd writes is the timeshift buffer */
static uint32_t shift_t0;
static char shift_file[128], rec_file[200];
static time_t over;		/* the programme being recorded ends then (the spare minutes follow); 0: not known */
static time_t looked;		/* at the timers, last */
#define PIDS_MS 10000		/* a recording waits so long for the PMT of a channel just tuned */
static int waiting;		/* STARTING, but pvrd has not been told yet */
static uint32_t waits_since;
static time_t until;

static const char *path(void)
{
#ifdef GFX_HOST
	const char *e = getenv("APP_PVR");

	return e ? e : "";
#else
	return PVRD_SOCK;
#endif
}

static void ended(const char *what)
{
	if (shifting) {		/* quietly */
		shifting = 0;
		state = IDLE;
		chan = NULL;
		softcam_record(0);
		return;
	}
	state = IDLE;
	chan = NULL;
	over = 0;
	waiting = 0;
	looked = 0;		/* a timer that waited for this has its turn now, before the tuner is given up */
	rec_file[0] = 0;
	softcam_record(0);
	db_set("recording", -1);
	db_set("rec_over", 0);
	db_remember("rec", NULL);
	db_save_settings();
	news = what;
}

static void line(const char *s)
{
	static char err[200];
	const char *p;

	if (!strncmp(s, "ok record", 9)) {
		state = ON;
		if (shifting)
			shift_t0 = gfx_now();
		else
			news = "rec.started";
	} else if (!strncmp(s, "err stop", 8)) {
		/* nothing was being written */
	} else if (state == STARTING && !strncmp(s, "err ", 4)) {
		snprintf(err, sizeof(err), "%s", s + 4);
		ended(err);
	} else if (!strncmp(s, "event record_stopped", 20) && state != STARTING) {	/* STARTING: of the one before */
		size_t n = strlen(rec_file);

		/* a late one of the file before (the timeshift's) does not end this one */
		if (!shifting && n && (strlen(s) <= 21 + n || strncmp(s + 21, rec_file, n) || s[21 + n] != ' '))
			return;
		p = strstr(s, "reason=");
		ended(p && !strcmp(p + 7, "error") ? "rec.failed" : "rec.done");
	} else if (!strncmp(s, "event disk_slow", 15)) {
		news = "rec.disk_slow";
	} else if (!strncmp(s, "+ file=", 7)) {
		if (state != IDLE && !shifting && strcmp(s + 7, "none"))
			snprintf(rec_file, sizeof(rec_file), "%s", s + 7);
	} else if (!strncmp(s, "+ state=", 8)) {	/* asked at the start: is one still running? */
		if (!strcmp(s + 8, "idle") || !strcmp(s + 8, "error"))
			ended(NULL);
		else
			state = ON;
	}
}

static int connected(void)
{
	if (sk.fd >= 0)
		return 1;
	return sock_connect(&sk, path()) && sock_say(&sk, "events");
}

/* a name any file system takes (UTF-8), cut between characters to at most max - 1 bytes */
static void plain(const char *s, char *out, int max)
{
	int n = 0;

	while (*s) {
		unsigned char c = *s;
		int len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;

		if (n + len > max - 1 || (len > 1 && (int)strnlen(s, len) < len))
			break;
		if (len == 1)
			out[n++] = c < ' ' || c == 0x7F || strchr("/\\:*?\"<>|", c) ? '-' : c;
		else
			memcpy(out + n, s, len), n += len;
		s += len;
	}
	while (n && (out[n - 1] == ' ' || out[n - 1] == '.'))	/* not at the end of a name */
		n--;
	out[n] = 0;
}

static void add_pid(uint16_t *pids, int *n, uint16_t pid)
{
	int i;

	for (i = 0; i < *n; i++)
		if (pids[i] == pid)
			return;
	if (pid && *n < 12)
		pids[(*n)++] = pid;
}

static int pid_list(const struct channel *c, char *list, int size)
{
	uint16_t pids[12];
	int i, n = 0, len = 0;

	add_pid(pids, &n, c->es.vpid);
	for (i = 0; i < c->es.naudio; i++)
		add_pid(pids, &n, c->es.audio[i].pid);
	add_pid(pids, &n, c->es.txt_pid);
	for (i = 0; i < c->es.nsubs; i++)
		add_pid(pids, &n, c->es.subs[i].pid);
	for (i = 0; i < n; i++)
		len += snprintf(list + len, size - len, "%s%u", i ? "," : "", pids[i]);
	return n;
}

/* a name for a new recording of channel: in the recordings' directory; NULL, or why not */
const char *rec_new_file(char *file, size_t size, const char *channel, const char *title)
{
	char dir[96], name[64], what[96];
	struct stat sb;
	struct tm tm;
	time_t now = ui_time();
	const char *err;
	int i, room;

	err = disk_recordings(dir, sizeof(dir), 1);
	if (err)
		return err;
	localtime_r(&now, &tm);
	/* what is left of the 199 bytes pvrd takes, after the directory, date, " - ", a number and ".ts" */
	room = 199 - (int)strlen(dir) - 28;
	if (room < 16)
		return "rec.failed";
	plain(channel, name, room < (int)sizeof(name) ? room : (int)sizeof(name));
	room -= strlen(name);
	plain(title && strcmp(title, channel) ? title : "", what,
	      room < (int)sizeof(what) ? (room > 0 ? room : 1) : (int)sizeof(what));
	for (i = 1; i < 50; i++) {		/* a new file: pvrd does not overwrite */
		snprintf(file, size, "%s/%04d-%02d-%02d %02d.%02d %s%s%s", dir, tm.tm_year + 1900,
			 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, name, what[0] ? " - " : "", what);
		if (i > 1)
			snprintf(file + strlen(file), size - strlen(file), " %d", i);
		strncat(file, ".ts", size - 1 - strlen(file));
		if (stat(file, &sb))
			break;
	}
	return NULL;
}

/* pvrd is told, with the PIDs known by now */
static void begin(void)
{
	char list[96], limit[32] = "";
	time_t now = ui_time();

	waiting = 0;
	if (until && until <= now) {
		ended("rec.failed");
		return;
	}
	if (until)
		snprintf(limit, sizeof(limit), " limit=%lds", (long)(until - now));
	if (!pid_list(chan, list, sizeof(list)) ||
	    !sock_say(&sk, "record \"%s\" %s pmt=%u%s", rec_file, list, chan->pmt, limit))
		ended("rec.failed");
}

const char *rec_start(struct channel *c, time_t end, int spare, const char *title)
{
	char file[200];
	const char *err;

	if (shifting) {			/* the buffer gives way */
		shift_delete();
		shifting = 0;
		state = IDLE;
	}
	if (state != IDLE)
		return "rec.busy";
	if (!connected())
		return "rec.no_daemon";
	err = rec_new_file(file, sizeof(file), c->name, title);
	if (err)
		return err;
	state = STARTING;
	waiting = 1;
	waits_since = gfx_now();
	until = end;
	chan = c;
	over = end ? end - spare : 0;
	snprintf(rec_file, sizeof(rec_file), "%s", file);
	softcam_record(c->sid);
	db_set("recording", 1);
	db_set("rec_over", (int)over);
	db_remember("rec", c);
	db_save_settings();
	if (tv_ready(c))
		begin();
	return NULL;
}

void rec_stop(void)
{
	if (shifting)
		return;
	if (state != IDLE && !waiting && sock_say(&sk, "stop"))
		state = STOPPING;
	else
		ended(NULL);
}

int rec_active(void)
{
	return state != IDLE && !shifting;
}

struct channel *rec_channel(void)
{
	return chan;
}

const char *rec_file_path(void)
{
	return rec_active() ? rec_file : "";
}

int rec_blocks(const struct channel *c)
{
	return !shifting && (state == STARTING || state == ON) && chan && !tp_equal(&c->tp, &chan->tp);
}

/* ---- timeshift ----------------------------------------------------------------------------------------------- */
const char *shift_start(struct channel *c)
{
	char dir[96], list[96];
	const char *err;

	if (rec_active())
		return "rec.busy";
	if (!connected())
		return "rec.no_daemon";
	err = disk_recordings(dir, sizeof(dir), 1);
	if (err)
		return err;
	shift_delete();
	snprintf(shift_file, sizeof(shift_file), "%s/.timeshift.ts", dir);
	unlink(shift_file);		/* left by the last run: pvrd does not overwrite */
	/* "stop" first: pvrd may still write one the last run started; its answer is not an error */
	if (!pid_list(c, list, sizeof(list)) || !sock_say(&sk, "stop") ||
	    !sock_say(&sk, "record \"%s\" %s pmt=%u limit=%dG", shift_file, list, c->pmt, ui_ts_gb()))
		return "rec.failed";
	shifting = 1;
	state = STARTING;
	chan = c;
	shift_t0 = gfx_now();
	softcam_record(c->sid);
	return NULL;
}

int shift_running(void)
{
	return shifting;
}

uint32_t shift_length(void)
{
	return gfx_now() - shift_t0;
}

void shift_stop(void)
{
	if (!shifting || state == STOPPING)
		return;
	if (sock_say(&sk, "stop"))
		state = STOPPING;
	else
		ended(NULL);
}

void shift_abort(void)
{
	if (shifting) {
		shift_stop();
		unlink(shift_file);	/* pvrd writes on into the removed file, then it is gone */
		shift_file[0] = 0;
	}
}

void shift_delete(void)
{
	shift_abort();
	if (shift_file[0])
		unlink(shift_file);
	shift_file[0] = 0;
}

const char *shift_path(void)
{
	return shift_file;
}

/* ---- timers -------------------------------------------------------------------------------------------------- */
struct channel *timer_channel(const struct timer *t)
{
	struct channel like;

	memset(&like, 0, sizeof(like));
	like.tp.sat = t->sat;
	like.onid = t->onid, like.tsid = t->tsid, like.sid = t->sid;
	return db_find(&like);
}

static void take(int i)
{
	memmove(&timers[i], &timers[i + 1], (--ntimers - i) * sizeof(timers[0]));
}

static int save(void)		/* -1: not written */
{
	FILE *f = db_save_begin("timers");
	int i;

	if (!f)
		return -1;
	for (i = 0; i < ntimers; i++) {
		const struct timer *t = &timers[i];

		fprintf(f, "%u %u %u %u %ld %ld %u %u %u %u\t%s\n", t->sat, t->onid, t->tsid, t->sid, (long)t->start,
			(long)t->end, t->repeat, t->action, t->before, t->after, t->title);
	}
	return db_save_end(f, "timers");
}

static void insert(const struct timer *t)
{
	int i = ntimers++;

	char *p;

	while (i && timers[i - 1].start > t->start)
		timers[i] = timers[i - 1], i--;
	timers[i] = *t;
	/* a title from the guide may hold anything: a new line would make a second timer in the file */
	for (p = timers[i].title; *p; p++)
		if ((unsigned char)*p < 32)
			*p = ' ';
	db_utf8_cut(timers[i].title);
	timers[i].told = timers[i].warned = 0;
}

/* the timer that is this one in all but its title; -1: none */
int timer_find(const struct timer *t)
{
	int i;

	for (i = 0; i < ntimers; i++)
		if (timers[i].start == t->start && timers[i].end == t->end && timers[i].sat == t->sat &&
		    timers[i].onid == t->onid && timers[i].tsid == t->tsid && timers[i].sid == t->sid &&
		    timers[i].repeat == t->repeat && timers[i].action == t->action)
			return i;
	return -1;
}

/* the channels of these timers are not in the list (any more) */
int timers_lost(void)
{
	int i, n = 0;

	for (i = 0; i < ntimers; i++)
		n += !timer_channel(&timers[i]);
	return n;
}

void timers_drop_lost(void)
{
	int i, n = ntimers;

	for (i = ntimers - 1; i >= 0; i--)
		if (!timer_channel(&timers[i]))
			take(i);
	if (n != ntimers)
		save();
}

/* a service sent twice was removed: its timers are for the one that stays */
void timers_follow(const struct channel *gone, const struct channel *to)
{
	int i, n = 0;

	for (i = ntimers - 1; i >= 0; i--) {
		struct timer t = timers[i];

		if (t.sat != gone->tp.sat || t.onid != gone->onid || t.tsid != gone->tsid || t.sid != gone->sid)
			continue;
		t.sat = to->tp.sat, t.onid = to->onid, t.tsid = to->tsid, t.sid = to->sid;
		if (timer_find(&t) >= 0)
			take(i);
		else
			timers[i] = t;
		n++;
	}
	if (n)
		save();
}

static int weekend(time_t t)
{
	struct tm tm;

	localtime_r(&t, &tm);
	return tm.tm_wday == 0 || tm.tm_wday == 6;
}

/* a repeating timer goes to its next day that is still to come */
static void next_turn(struct timer *t)
{
	long len = t->end - t->start;

	do
		t->start = timer_shift_days(t->start, t->repeat == TM_WEEKLY ? 7 : 1);
	while (t->start <= ui_time() || (t->repeat == TM_WORKDAYS && weekend(t->start)));
	t->end = t->start + len;
}

/* the next turn of a repeating timer, whatever the time is now; 0: it has none */
static int turn(struct timer *t)
{
	long len = t->end - t->start;

	if (t->repeat == TM_ONCE)
		return 0;
	do
		t->start = timer_shift_days(t->start, t->repeat == TM_WEEKLY ? 7 : 1);
	while (t->repeat == TM_WORKDAYS && weekend(t->start));
	t->end = t->start + len;
	return 1;
}

/* these two turns cannot both be had: their programmes overlap (the spare minutes may), or one switches to another
 * transponder in the middle of the other's recording */
static int clash(const struct timer *a, const struct timer *b)
{
	time_t as = a->start + 60 * a->before, ae = a->end - 60 * a->after;
	time_t bs = b->start + 60 * b->before, be = b->end - 60 * b->after;
	const struct channel *c, *d;

	if (a->action == TM_RECORD && b->action == TM_RECORD)
		return as < be && bs < ae;
	if (a->action == b->action)
		return 0;
	c = timer_channel(a), d = timer_channel(b);
	if (!c || !d || tp_equal(&c->tp, &d->tp))
		return 0;
	return a->action == TM_SWITCH ? as >= bs && as < be : bs >= as && bs < ae;
}

static int overlaps(const struct timer *x, const struct timer *y)
{
	/* a week from the later one on holds every pair of turns there is */
	time_t from = (x->start > y->start ? x->start : y->start) - 2 * 86400;
	struct timer a = *x, b, first = *y;
	int i, j;

	while (a.start < from && turn(&a))
		;
	while (first.start < from && turn(&first))
		;
	for (i = 0; i < 11; i++) {
		b = first;
		for (j = 0; j < 11; j++) {
			if (clash(&a, &b))
				return 1;
			if (!turn(&b))
				break;
		}
		if (!turn(&a))
			break;
	}
	return 0;
}

const char *timer_add(const struct timer *timer)
{
	struct timer t = *timer;
	int i;

	if (t.repeat != TM_ONCE && t.end > t.start &&
	    (t.end <= ui_time() || (t.repeat == TM_WORKDAYS && weekend(t.start))))
		next_turn(&t);		/* today's turn is over, or a Saturday was given for working days */
	if (t.end <= t.start || t.end <= ui_time())
		return "timer.past";
	if (timer_find(&t) >= 0)
		return "timer.exists";
	if (ntimers == TIMERS)
		return "timer.full";
	for (i = 0; i < ntimers; i++)
		if (overlaps(&t, &timers[i]))
			return "timer.overlaps";
	insert(&t);
	if (save()) {			/* not there after the next start: not here either */
		take(timer_find(&t));
		return "save.failed";
	}
	return NULL;
}

/* timers[old] becomes t; as it was, when t cannot be.  old -1: it has had its turn */
const char *timer_change(int old, const struct timer *t)
{
	struct timer was;
	const char *err;

	if (old < 0)
		return timer_add(t);
	was = timers[old];
	take(old);
	err = timer_add(t);
	if (err)
		insert(&was);
	return err;
}

int timer_drop(int i)
{
	struct timer was;

	if (i < 0 || i >= ntimers)
		return 0;
	was = timers[i];
	take(i);
	if (!save())
		return 0;
	insert(&was);
	return -1;
}

/* the next day of a repeating timer, at the same time of the clock (also across a change to summer time) */
time_t timer_shift_days(time_t t, int days)
{
	struct tm tm;

	localtime_r(&t, &tm);
	tm.tm_mday += days;
	tm.tm_isdst = -1;
	return mktime(&tm);
}

/* the timer has had its turn */
static void passed(int i)
{
	struct timer t = timers[i];

	take(i);
	if (t.repeat != TM_ONCE) {
		next_turn(&t);
		insert(&t);
	}
	save();
}

/* its next turn is left out */
void timer_skip(const struct timer *t)
{
	int i = timer_find(t);

	if (i >= 0)
		passed(i);
}

/* a timer due within that many seconds nobody was told about: it is marked as told; NULL: none */
struct timer *timer_soon(int seconds)
{
	time_t now = ui_time();
	int i;

	for (i = 0; now > CLOCK_SET && i < ntimers && timers[i].start <= now + seconds; i++)
		if (timers[i].start > now && !timers[i].warned && timer_channel(&timers[i]))
			return &timers[i];
	return NULL;
}

const char *rec_tick(void (*zap)(struct channel *, int))
{
	const char *r;
	time_t now = ui_time();

	if (sk.fd >= 0 && !sock_read(&sk, line) && state != IDLE)
		ended("rec.failed");
	if (waiting && (tv_ready(chan) || gfx_now() - waits_since > PIDS_MS))
		begin();
	if (now != looked && now > CLOCK_SET) {
		int k;

		looked = now;
		/* the first due timer that can have its turn; one that waits for the recording to end stays */
		for (k = 0; k < ntimers && timers[k].start <= now; k++) {
			struct timer t = timers[k];
			struct channel *c = timer_channel(&t);

			if (c && now < t.end && t.action == TM_RECORD && rec_active()) {
				if (over && now >= over) {	/* that programme is over: its spare minutes are given up */
					if (state == ON)
						rec_stop();
				} else if (!timers[k].told && (!over || over > t.start + 60 * t.before)) {
					timers[k].told = 1;	/* the beginning will be missing */
					news = "rec.waits";
				}
				continue;
			}
			if (c && now < t.end && t.action == TM_SWITCH && rec_blocks(c)) {
				if (!timers[k].told) {
					timers[k].told = 1;
					news = "rec.waits";
				}
				continue;
			}
			passed(k);
			if (c && now < t.end && t.action == TM_SWITCH) {
				zap(c, 0);
			} else if (c && now < t.end) {
				zap(c, 1);
				r = rec_start(c, t.end, 60 * t.after, t.title);
				if (r)
					news = r;
			}
			break;
		}
	}
	r = news;
	news = NULL;
	return r;
}

void rec_load(void)
{
	FILE *f = db_open("timers");
	char text[200];

	while (f && ntimers < TIMERS && fgets(text, sizeof(text), f)) {
		struct timer t = { 0 };
		unsigned int sat, onid, tsid, sid, repeat, action, before, after;
		long start, end;
		char *title = strchr(text, '\t');
		int n;

		if (!title)
			continue;
		*title++ = 0;
		n = sscanf(text, "%u %u %u %u %ld %ld %u %u %u %u", &sat, &onid, &tsid, &sid, &start, &end, &repeat,
			   &action, &before, &after);
		if (n < 8)
			continue;
		if (n < 10)		/* of an older version: one with a title is from the guide */
			before = *title && *title != '\n' ? ui_margin(0) : 0, after = *title && *title != '\n' ? ui_margin(1) : 0;
		title[strcspn(title, "\n")] = 0;
		t = (struct timer){ .sat = sat, .repeat = repeat, .action = action, .onid = onid, .tsid = tsid,
				    .sid = sid, .start = start, .end = end, .before = before, .after = after };
		snprintf(t.title, sizeof(t.title), "%.63s", title);
		insert(&t);
	}
	if (f)
		fclose(f);
	if (db_get("recording", -1) > 0 && (chan = db_recall("rec")) && connected() && sock_say(&sk, "status")) {
		state = ON;		/* until pvrd says otherwise */
		over = db_get("rec_over", 0);
		softcam_record(chan->sid);
	} else {
		chan = NULL;
		db_set("recording", -1);
	}
}
