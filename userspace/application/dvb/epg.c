/*
 * epg.c: the guide, 12288 programmes: of the favourite channels for seven days, of the others for three.  In
 * memory is what every look needs (16 bytes each: 192 KiB); the texts are in files in the settings' flash, one for each six hours, and are read when they are shown.
 * Those that came since wait in memory (192 KiB) until it is full, the program goes to standby or is switched off.
 * A file is a list of records and is only added to: a programme, or word that one is no more.  It is written anew
 * (aside, renamed) when more than half of it is out of date.  A part that is over is a file removed.  A new
 * programme replaces what it overlaps with; when the index is full the others' last part goes and is not taken again
 * before six hours have passed (and the last part of all, when that does not help).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "epg.h"
#include "../app/mem.h"

#define SLOTS	12288
#define SVCS	1024
#define TEXT	244			/* title, 0, text, 0 */
#define HEAPS	3			/* blocks of new texts */
#define HEAP	65536u
#define IN_RAM	0x80000000u		/* ref: the block and the place in it; else IN_FILE(the part's slot, the place) */
#define PART_S	21600			/* a part of the guide, a file: six hours */
#define PARTS	32			/* slots for them: a power of two, more than BACK + AHEAD */
#define BACK	2			/* over, but a long programme may still run */
#define AHEAD	28			/* with the present one: seven days */
#define OTHERS	12			/* of those that are no favourites: three days */
#define FLOOR	4			/* parts (a day) that the others keep even when the index is full */
#define IN_FILE(slot, at) ((uint32_t)(slot) << 24 | (at))
#define FILE_MAX (1 << 20)
#define PART(t)	((int)((t) / PART_S))
#define SPARE	(256 * 1024)		/* of the flash is left for the settings */
#define AGAIN	600			/* s: after a write that failed */
#define GONE	128

struct ev {
	uint32_t start;			/* 0: free */
	uint32_t ref;
	uint32_t dur : 20, sum_hi : 12;	/* the sum tells a changed text without reading the old one */
	uint16_t svc, sum;
};
_Static_assert(sizeof(struct ev) == 16, "epg");

/* a record of a file, the two texts behind it; len 0: the programme of that service and time is no more */
struct rec {
	uint32_t check, start, dur;
	uint16_t tsid, sid, len, magic;
};
#define MAGIC 0x3345u		/* "E3" */

static struct ev *ev;
static uint16_t *owner;			/* ev[].svc once more: a search for one service reads 24 KiB, not 192 */
static time_t none_ended;		/* the index was looked through: nothing to reuse until then */
static int used;
static uint32_t svc[SVCS];		/* sid << 16 | tsid */
static int nsvc;
static uint32_t serial;

static char *heap[HEAPS];
static unsigned int fill[HEAPS], live[HEAPS];
static int cur;

static char path[128];			/* and .PART */
static struct { int part, fd, recs; uint32_t end; } file[PARTS];	/* part: 0 none */
static uint32_t dirty, todo;		/* a bit for a slot: something waits; is to be written now */
static struct { uint32_t start; uint16_t svc; } gone[GONE];	/* out of date in a file */
static int ngone;
static int present, last_part;		/* now; the last one that is taken */
static int others_last;			/* the same for the channels that are no favourites */
static char window[4096];		/* the piece of a file read last */
static uint32_t win_at;
static int win_n, win_slot;
static struct { int fd, n; uint32_t at; int failed; char b[4096]; } out;
static time_t failed_at;
static int cached;			/* a file was read or written: the kernel holds pages of it */
static time_t cached_at;

/* the end of a cut must not split a character */
static int cut(char *to, const char *from, int size)
{
	int n = strlen(from);

	if (n > size - 1)
		for (n = size - 1; n && (from[n] & 0xC0) == 0x80; n--)
			;
	memcpy(to, from, n);
	to[n] = 0;
	return n + 1;
}

void epg_reserve(void)
{
	int i;

	for (i = 0; !ev && i < PARTS; i++)
		file[i].fd = -1;

	if (!ev)
		ev = mem_keep(SLOTS * sizeof(*ev));
	if (!owner)
		owner = mem_keep(SLOTS * sizeof(*owner));
	for (i = 0; i < HEAPS; i++)
		if (!heap[i])
			heap[i] = mem_keep(HEAP);
}

static uint32_t sum_of(const char *s, int n)
{
	uint32_t h = 2166136261u;

	while (n--)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h ^ h >> 15;
}

static int svc_of(uint16_t tsid, uint16_t sid, int add)
{
	uint32_t key = (uint32_t)sid << 16 | tsid;
	int i;

	for (i = 0; i < nsvc; i++)
		if (svc[i] == key)
			return i;
	if (!add || nsvc == SVCS)
		return -1;
	svc[nsvc] = key;
	return nsvc++;
}

/* the two texts of a programme into t[TEXT] */
static void text_of(uint32_t ref, char *t)
{
	int n = 0;

	if (ref & IN_RAM) {
		uint32_t at = ref & (HEAP - 1);

		n = HEAP - at < TEXT ? HEAP - at : TEXT;
		memcpy(t, heap[(ref & ~IN_RAM) / HEAP] + at, n);
	} else {
		int slot = ref >> 24;
		uint32_t at = ref & 0xFFFFFF;

		if (slot < PARTS && file[slot].fd >= 0 && at < file[slot].end) {
			if (slot != win_slot || at < win_at || at + TEXT > win_at + win_n) {
				win_slot = slot;
				win_at = at & ~511u;
				win_n = pread(file[slot].fd, window, sizeof(window), win_at);
				cached = 1;
				if (win_n < 0)
					win_n = 0;
			}
			n = win_at + win_n > at ? (int)(win_at + win_n - at) : 0;
			n = n < TEXT ? n : TEXT;
			memcpy(t, window + (at - win_at), n);
		}
	}
	memset(t + n, 0, TEXT - n);
	t[TEXT - 2] = t[TEXT - 1] = 0;
}

static void let_go(int i)
{
	if (ev[i].ref & IN_RAM)
		live[(ev[i].ref & ~IN_RAM) / HEAP]--;
	ev[i].ref = 0;
}

/* what a file may hold of it is out of date */
static void forget(uint32_t start, int s)
{
	int slot = PART(start) % PARTS;

	if (file[slot].fd < 0 || file[slot].part != PART(start) || ngone == GONE)
		return;
	gone[ngone].start = start;
	gone[ngone++].svc = s;
	dirty |= 1u << slot;
}

static void drop(int i)
{
	forget(ev[i].start, ev[i].svc);
	let_go(i);
	ev[i].start = 0;
	none_ended = 0;
	serial++;
}

/* The kernel keeps what was read of the files (2 MB of them) in single pages all over the memory, and then there is no
 * block left for a program to start in: they are given back */
static void uncache(void)
{
	int i;

	for (i = 0; i < PARTS; i++)
		if (file[i].fd >= 0)
			posix_fadvise(file[i].fd, 0, 0, POSIX_FADV_DONTNEED);
	cached = 0;
}

/* ---- the parts ------------------------------------------------------------------------------------------------ */
static void part_name(char *to, size_t n, int part)
{
	snprintf(to, n, "%s.%d", path, part);
}

/* a part with its programmes and its file */
static void part_gone(int slot)
{
	char name[140];
	int i, n, part = file[slot].part;

	if (!part)
		return;
	for (i = 0; i < used; i++)
		if (ev[i].start && PART(ev[i].start) == part) {
			let_go(i);
			ev[i].start = 0;
			none_ended = 0;
		}
	for (i = n = 0; i < ngone; i++)
		if (PART(gone[i].start) != part)
			gone[n++] = gone[i];
	ngone = n;
	if (file[slot].fd >= 0) {
		close(file[slot].fd);
		part_name(name, sizeof(name), part);
		unlink(name);
	}
	if (win_slot == slot)
		win_n = 0;
	file[slot].part = file[slot].recs = 0;
	file[slot].end = 0;
	file[slot].fd = -1;
	dirty &= ~(1u << slot);
	serial++;
}

static void parts_to(time_t now)
{
	int d = PART(now), i;

	if (d == present)
		return;
	/* one further with each that passes; after a jump of the clock all of them again */
	last_part = present && d == present + 1 && last_part < d + AHEAD - 1 ? last_part + 1 : d + AHEAD - 1;
	others_last = present && d == present + 1 && others_last < d + OTHERS - 1 ? others_last + 1 : d + OTHERS - 1;
	present = d;
	for (i = 0; i < PARTS; i++)
		if (file[i].part && (file[i].part < d - BACK || file[i].part > last_part))
			part_gone(i);
}

/* room is needed: the last part goes, if there is one after "after" */
static int last_part_gone(int after)
{
	int i, last = -1;

	for (i = 0; i < PARTS; i++)
		if (file[i].part > after && (last < 0 || file[i].part > file[last].part))
			last = i;
	if (last < 0)
		return -1;
	last_part = file[last].part - 1;
	if (others_last > last_part)
		others_last = last_part;
	part_gone(last);
	return 0;
}

/* ---- the files ------------------------------------------------------------------------------------------------ */
static uint32_t check_of(const struct rec *r, const char *t)
{
	struct rec h = *r;

	h.check = 0;
	return sum_of((const char *)&h, sizeof(h)) * 31u + sum_of(t, r->len);
}

static void out_flush(void)
{
	if (out.n && !out.failed && pwrite(out.fd, out.b, out.n, out.at) != out.n)
		out.failed = 1;
	out.at += out.n;
	out.n = 0;
}

static void out_rec(uint32_t start, uint32_t dur, int s, const char *t, int len)
{
	struct rec r = { 0, start, dur, svc[s] & 0xFFFF, svc[s] >> 16, len, MAGIC };

	r.check = check_of(&r, t);
	if (out.n + sizeof(r) + len > sizeof(out.b))
		out_flush();
	memcpy(out.b + out.n, &r, sizeof(r));
	memcpy(out.b + out.n + sizeof(r), t, len);
	out.n += sizeof(r) + len;
}

static int text_len(const char *t)
{
	int n = strlen(t) + 1;

	return n + strlen(t + n) + 1;
}

/* the records of a slot to fd from "at" on: what waits, or (all) every programme of the part; then, when they are
 * there (assign), the index points at them */
static int records(int slot, int fd, uint32_t at, int all, time_t now, int assign)
{
	char t[TEXT];
	int i, n = 0, part = file[slot].part;

	out.fd = fd;
	out.at = at;
	out.n = out.failed = 0;
	for (i = 0; !all && i < ngone; i++)
		if (PART(gone[i].start) == part) {
			if (!assign)
				out_rec(gone[i].start, 0, gone[i].svc, "", 0);
			else
				out.at += sizeof(struct rec);
			n++;
		}
	for (i = 0; i < used; i++) {
		int len;

		if (!ev[i].start || PART(ev[i].start) != part || (!all && !(ev[i].ref & IN_RAM)) ||
		    (all && (time_t)(ev[i].start + ev[i].dur) <= now))
			continue;
		text_of(ev[i].ref, t);
		len = text_len(t);
		n++;
		if (!assign) {
			out_rec(ev[i].start, ev[i].dur, ev[i].svc, t, len);
			continue;
		}
		let_go(i);
		ev[i].ref = IN_FILE(slot, out.at + sizeof(struct rec));
		out.at += sizeof(struct rec) + len;
	}
	if (!assign)
		out_flush();
	return out.failed ? -1 : n;
}

static void save_failed(time_t now)
{
	perror(path);
	failed_at = now;
}

/* the file anew with what is current only; the texts in it are read while the new one grows, so the index is turned
 * to it afterwards */
static int rewrite(int slot, time_t now)
{
	char tmp[140], name[140];
	int fd, n, i;
	uint32_t end;

	snprintf(tmp, sizeof(tmp), "%s.new", path);
	part_name(name, sizeof(name), file[slot].part);
	fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	cached = 1;
	n = records(slot, fd, 0, 1, now, 0);
	end = out.at;
	if (n < 0 || rename(tmp, name)) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	/* what has ended was left out */
	for (i = 0; i < used; i++)
		if (ev[i].start && PART(ev[i].start) == file[slot].part && (time_t)(ev[i].start + ev[i].dur) <= now) {
			let_go(i);
			ev[i].start = 0;
			none_ended = 0;
		}
	records(slot, fd, 0, 1, now, 1);
	close(file[slot].fd);
	file[slot].fd = fd;
	file[slot].end = end;
	file[slot].recs = n;
	if (win_slot == slot)
		win_n = 0;
	return 0;
}

/* the programmes of one part that are of no favourite go; their number */
static int thin(int part, time_t now)
{
	uint8_t fav[SVCS / 8] = { 0 };
	int i, n, slot = part % PARTS;

	if (file[slot].part != part)
		return 0;
	for (i = 0; i < nsvc; i++)
		if (epg_favourite(svc[i] & 0xFFFF, svc[i] >> 16))
			fav[i / 8] |= 1 << i % 8;
	for (i = n = 0; i < used; i++)
		if (ev[i].start && PART(ev[i].start) == part && !(fav[ev[i].svc / 8] >> ev[i].svc % 8 & 1)) {
			let_go(i);
			ev[i].start = 0;
			none_ended = 0;
			n++;
		}
	if (!n)
		return 0;
	serial++;
	if (file[slot].fd < 0)
		return n;
	if (rewrite(slot, now)) {	/* what stays of them in the file comes back at the next start */
		save_failed(now);
		return n;
	}
	for (i = 0; i < ngone;)
		if (PART(gone[i].start) == part)
			gone[i] = gone[--ngone];
		else
			i++;
	dirty &= ~(1u << slot);
	return n;
}

/* room is needed: the others' last part goes; -1: they are down to a day */
static int others_gone(time_t now)
{
	while (others_last >= present + FLOOR)
		if (thin(others_last--, now))
			return 0;
	return -1;
}

/* what waits of one part is added to its file */
static void write_part(int slot, time_t now)
{
	char name[140];
	struct statvfs st;
	int n, i, have = 0;

	if (file[slot].fd < 0) {
		part_name(name, sizeof(name), file[slot].part);
		file[slot].fd = open(name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		file[slot].end = file[slot].recs = 0;
		if (file[slot].fd < 0) {
			save_failed(now);
			return;
		}
	}
	while (fstatvfs(file[slot].fd, &st) || (long long)st.f_bavail * (long)st.f_frsize < SPARE) {
		if (others_gone(now) && last_part_gone(file[slot].part)) {
			errno = ENOSPC;
			save_failed(now);
			return;
		}
	}
	cached = 1;
	n = records(slot, file[slot].fd, file[slot].end, 0, now, 0);
	if (n < 0) {
		if (ftruncate(file[slot].fd, file[slot].end))
			perror(path);
		save_failed(now);
		return;
	}
	records(slot, file[slot].fd, file[slot].end, 0, now, 1);
	file[slot].end = out.at;
	file[slot].recs += n;
	for (i = n = 0; i < ngone; i++)
		if (PART(gone[i].start) != file[slot].part)
			gone[n++] = gone[i];
	ngone = n;
	dirty &= ~(1u << slot);
	if (win_slot == slot)
		win_n = 0;
	failed_at = 0;
	for (i = 0; i < used; i++)
		have += ev[i].start && PART(ev[i].start) == file[slot].part;
	if (file[slot].recs > 2 * have + 64 && rewrite(slot, now))
		save_failed(now);
}

static int heap_full(void)		/* no block is empty: time to write */
{
	int i, n = 0;

	for (i = 0; i < HEAPS; i++)
		n += heap[i] && !live[i];
	return !n;
}

/* 0: what waits fills the memory; sections are better left in the air until it has been written */
int epg_hungry(void)
{
	return !(heap_full() && fill[cur] > HEAP - 8192) && ngone <= GONE - 40;
}

static int may_write(time_t now)
{
	return ev && path[0] && !(failed_at && now - failed_at < AGAIN && now >= failed_at);
}

void epg_step(time_t now, int quiet)
{
	int i;

	parts_to(now);
	if (cached && (now < cached_at || now - cached_at >= 3)) {
		uncache();
		cached_at = now;
	}
	if (!may_write(now)) {
		todo = 0;
		return;
	}
	if (!quiet)			/* the flash takes up to half a second: not while somebody uses the menu */
		return;
	/* one pass over what waits now: what comes meanwhile waits for the next time */
	if (!(todo &= dirty) && ((heap_full() && fill[cur] > HEAP / 2) || ngone > GONE * 3 / 4))
		todo = dirty;
	for (i = 0; i < PARTS; i++)
		if (todo >> i & 1) {
			todo &= ~(1u << i);
			write_part(i, now);
			return;
		}
}

void epg_save(time_t now)
{
	int i;

	parts_to(now);
	for (i = 0; i < PARTS && may_write(now); i++)
		if (dirty >> i & 1)
			write_part(i, now);
}

/* ---- at the start --------------------------------------------------------------------------------------------- */
/* the files of the guide in its directory; part < 0: all of them go, else those out of the ones kept */
static void files_away(const char *name, int part)
{
	char dir[128], full[400];
	const char *base = strrchr(name, '/');
	struct dirent *e;
	size_t n;
	DIR *d;

	if (!base)
		return;
	snprintf(dir, sizeof(dir), "%.*s", (int)(base - name), name);
	n = strlen(++base);
	if (!(d = opendir(dir)))
		return;
	while ((e = readdir(d))) {
		int of;

		if (strncmp(e->d_name, base, n) || (e->d_name[n] && e->d_name[n] != '.'))
			continue;
		of = e->d_name[n] ? atoi(e->d_name + n + 1) : 0;
		if (part >= 0 && of >= part - BACK && of < part + AHEAD)
			continue;
		snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
		unlink(full);
	}
	closedir(d);
}

void epg_forget(const char *name)
{
	files_away(name, -1);
}

/* one file read from its beginning: a record replaces the one of its service and time.  had: programmes that came
 * before the files were opened, they are newer.  What does not add up ends the file (power lost while it grew) */
static void part_open(int part, int had, time_t now)
{
	int f, i, j, spare, first = used, slot = part % PARTS, got = 0;
	uint32_t at = 0, from = 0;
	char name[140];
	struct rec r;

	part_name(name, sizeof(name), part);
	if (file[slot].fd >= 0 || (f = open(name, O_RDWR | O_CLOEXEC)) < 0)
		return;
	file[slot].part = part;
	file[slot].fd = f;
	file[slot].recs = 0;
	for (;; at += sizeof(r) + r.len) {
		const char *t;

		if (at < from || at + sizeof(r) + TEXT > from + got) {
			from = at;
			got = pread(f, window, sizeof(window), from);
			if (got < 0)
				got = 0;
		}
		if (at + sizeof(r) > from + got)
			break;
		memcpy(&r, window + (at - from), sizeof(r));
		t = window + (at - from) + sizeof(r);
		if (r.magic != MAGIC || r.len > TEXT || at + sizeof(r) + r.len > from + got || PART(r.start) != part ||
		    check_of(&r, t) != r.check)
			break;
		file[slot].recs++;
		if ((i = svc_of(r.tsid, r.sid, 1)) < 0)
			continue;
		spare = -1;
		for (j = first; j < used; j++) {
			if (ev[j].start && owner[j] != i)
				continue;
			if (ev[j].start == r.start && ev[j].svc == i)
				ev[j].start = 0;
			if (!ev[j].start && spare < 0)
				spare = j;
		}
		if (!r.len || (time_t)(r.start + r.dur) <= now ||
		    (part > others_last && !epg_favourite(r.tsid, r.sid)))
			continue;
		for (j = 0; j < had; j++)
			if (ev[j].start && ev[j].svc == i && ev[j].start < r.start + r.dur && ev[j].start + ev[j].dur > r.start)
				break;
		if (j < had) {
			if (ev[j].start != r.start)
				forget(r.start, i);
			continue;
		}
		if (spare < 0 && used < SLOTS)
			spare = used++;
		if (spare >= 0) {
			owner[spare] = i;
			ev[spare] = (struct ev){ r.start, IN_FILE(slot, at + sizeof(r)), r.dur,
						 sum_of(t, r.len) >> 16 & 0xFFF, i, sum_of(t, r.len) & 0xFFFF };
		}
	}
	win_n = 0;
	file[slot].end = at;
	if (at < (uint32_t)lseek(f, 0, SEEK_END)) {
		fprintf(stderr, "%s: damaged from %u on, cut\n", name, at);
		if (ftruncate(f, at))
			perror(name);
	}
	serial++;
}

void epg_file(const char *name, time_t now)
{
	int d, had = used;

	if (!ev || path[0])
		return;
	parts_to(now);
	files_away(name, present);
	snprintf(path, sizeof(path), "%s", name);
	for (d = present - BACK; d <= last_part; d++)
		part_open(d, had, now);
	uncache();
}

static int heap_room(int n)
{
	int i;

	if (heap[cur] && fill[cur] + n <= HEAP)
		return 1;
	for (i = 0; i < HEAPS; i++)
		if (heap[i] && !live[i]) {
			cur = i;
			fill[i] = 0;
			return 1;
		}
	return 0;
}

/* ---- programmes ----------------------------------------------------------------------------------------------- */
static int new_slot(uint32_t start, int favourite, time_t now)
{
	int ended = -1, latest = -1, i;

	if (used < SLOTS)
		return used++;
	if (now >= none_ended || now < none_ended - 60) {
		for (i = 0; i < used && ended < 0; i++)
			if (!ev[i].start || (time_t)(ev[i].start + ev[i].dur) < now)
				ended = i;
		if (ended >= 0)
			return ended;
		none_ended = now + 60;
	}
	if (!others_gone(now))
		return PART(start) > others_last && !favourite ? -1 : new_slot(start, favourite, now);
	if (!last_part_gone(present + FLOOR > PART(start) ? present + FLOOR : PART(start)))
		return new_slot(start, favourite, now);
	/* the next day alone fills it: the furthest ahead gives way */
	for (i = 0; i < used; i++)
		if (ev[i].start && (latest < 0 || ev[i].start > ev[latest].start))
			latest = i;
	return latest >= 0 && ev[latest].start > start ? latest : -1;
}

/* a new text for a programme waits in memory (there is room) */
static void waits(int i, const char *t, int len)
{
	ev[i].ref = IN_RAM | (cur * HEAP + fill[cur]);
	memcpy(heap[cur] + fill[cur], t, len);
	fill[cur] += len;
	live[cur]++;
	file[PART(ev[i].start) % PARTS].part = PART(ev[i].start);
	dirty |= 1u << PART(ev[i].start) % PARTS;
}

static void new_length(int i, uint32_t dur)
{
	char t[TEXT];

	if (ev[i].dur == dur)
		return;
	ev[i].dur = dur;
	if (!(ev[i].ref & IN_RAM) && heap_room(TEXT)) {	/* its record again */
		text_of(ev[i].ref, t);
		waits(i, t, text_len(t));
	}
	serial++;
}

void epg_put(uint16_t tsid, uint16_t sid, const struct si_event *e, time_t now)
{
	uint32_t start = e->start, dur = e->dur < 0xFFFFF ? e->dur : 0xFFFFF, end = start + dur, sum;
	char t[TEXT], old[TEXT];
	int i, n, len, same = -1, s, part = PART(start), favourite = 0;

	parts_to(now);
	if (!ev || !e->start || !dur || (time_t)end <= now || part < present - BACK || part > last_part)
		return;
	if (part > others_last && !(favourite = epg_favourite(tsid, sid)))
		return;
	/* room first: writing the file moves the index about */
	if (!heap_room(TEXT) || ngone > GONE - 32) {
		epg_save(now);
		if (!heap_room(TEXT))
			return;
	}
	if ((s = svc_of(tsid, sid, 1)) < 0)
		return;
	n = cut(t, e->title, 96);
	len = n + cut(t + n, e->text, TEXT - n);
	sum = sum_of(t, len);
	for (i = 0; i < used; i++) {
		if (owner[i] != s || !ev[i].start || ev[i].start >= end || ev[i].start + ev[i].dur <= start)
			continue;
		if (ev[i].start == start && same < 0)
			same = i;
		else
			drop(i);		/* the schedule changed */
	}
	if (same >= 0) {
		if (((uint32_t)ev[same].sum_hi << 16 | ev[same].sum) == (sum & 0xFFFFFFF)) {
			new_length(same, dur);
			return;
		}
		/* a schedule section without the description must not take it away */
		if (!e->text[0]) {
			text_of(ev[same].ref, old);
			if (!strcmp(old, t) && old[n]) {
				new_length(same, dur);
				return;
			}
		}
		let_go(same);
		i = same;
	} else {
		if ((i = new_slot(start, favourite || epg_favourite(tsid, sid), now)) < 0)
			return;
		if (ev[i].start)
			drop(i);
	}
	owner[i] = s;
	ev[i] = (struct ev){ start, 0, dur, sum >> 16 & 0xFFF, s, sum & 0xFFFF };
	waits(i, t, len);
	serial++;
}

static int give(int i, struct si_event *to)
{
	char t[TEXT];

	if (i < 0)
		return 0;
	text_of(ev[i].ref, t);
	to->start = ev[i].start;
	to->dur = ev[i].dur;
	snprintf(to->title, sizeof(to->title), "%s", t);
	snprintf(to->text, sizeof(to->text), "%s", t + strlen(t) + 1);
	return 1;
}

int epg_at(uint16_t tsid, uint16_t sid, time_t at, struct si_event *to)
{
	int i, best = -1, s = svc_of(tsid, sid, 0);

	for (i = 0; s >= 0 && i < used; i++)
		if (owner[i] == s && ev[i].start && (time_t)(ev[i].start + ev[i].dur) > at &&
		    (best < 0 || ev[i].start < ev[best].start))
			best = i;
	return give(best, to);
}

int epg_before(uint16_t tsid, uint16_t sid, time_t start, struct si_event *to)
{
	int i, best = -1, s = svc_of(tsid, sid, 0);

	for (i = 0; s >= 0 && i < used; i++)
		if (owner[i] == s && ev[i].start && (time_t)ev[i].start < start &&
		    (best < 0 || ev[i].start > ev[best].start))
			best = i;
	return give(best, to);
}

/* the next character of UTF-8, lower case (Latin, Greek, Cyrillic) */
static uint32_t fold(const char **p)
{
	const unsigned char *s = (const unsigned char *)*p;
	uint32_t c = *s++;

	if (c >= 0xC0) {
		int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;

		for (c &= 0x3F >> more; more-- && (*s & 0xC0) == 0x80; s++)
			c = c << 6 | (*s & 0x3F);
	}
	*p = (const char *)s;
	if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x410 && c <= 0x42F) ||
	    (c >= 0x391 && c <= 0x3AB))
		return c + 32;
	if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177))
		return c | 1;
	if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E))
		return c + (c & 1);
	return c;
}

int ui_has_words(const char *s, const char *q)
{
	while (*s) {
		const char *a = s, *b = q;

		while (*b && *a && fold(&a) == fold(&b))
			if (!*b)
				return 1;
		fold(&s);
	}
	return 0;
}

int epg_search(const char *q, time_t now, struct epg_hit *hit, int max)
{
	char t[TEXT];
	int i, j, n = 0, part;

	if (!*q)
		return 0;
	for (part = present - BACK; part < present + AHEAD; part++)	/* one file after the other */
	for (i = 0; i < used; i++) {
		time_t start = ev[i].start;

		if (!start || PART(start) != part || start + (time_t)ev[i].dur <= now)
			continue;
		text_of(ev[i].ref, t);
		if (!ui_has_words(t, q) && !ui_has_words(t + strlen(t) + 1, q))
			continue;
		for (j = n; j && hit[j - 1].start > start; j--)
			if (j < max)
				hit[j] = hit[j - 1];
		if (j < max) {
			hit[j] = (struct epg_hit){ start, svc[ev[i].svc] & 0xFFFF, svc[ev[i].svc] >> 16 };
			n += n < max;
		}
	}
	return n;
}

uint32_t epg_serial(void)
{
	return serial;
}
