/* epg_test.c: the guide store against a plain model: random programmes, writes in steps and at once, restarts, damaged
 * files, a full index.  cc -g -fsanitize=address,undefined -I. dvb/test/epg_test.c && ./a.out FILE [SEED] */
#include <stdio.h>
#include <assert.h>
#include <unistd.h>
static int rewrites; static long bytes;
static int counted(const char *a, const char *b) { rewrites++; return rename(a, b); }
static ssize_t counted_w(int fd, const void *p, size_t n, off_t at) { bytes += n; return pwrite(fd, p, n, at); }
#define rename counted
#define pwrite counted_w
#include "../epg.c"

int epg_favourite(uint16_t tsid, uint16_t sid) { (void)tsid; return sid < 3; }

static struct m { uint32_t start, dur; int s; char title[96], text[260]; } m[60000];
static int nm;
static const time_t T0 = 1800000000;

static void restart(const char *f, time_t now)
{
	for (int i = 0; i < PARTS; i++) { if (file[i].fd >= 0) close(file[i].fd); file[i].fd = -1; file[i].part = 0; }
	dirty = todo = ngone = 0;
	used = nsvc = cur = win_n = present = 0; none_ended = 0; path[0] = 0; failed_at = 0;
	memset(fill, 0, sizeof(fill)); memset(live, 0, sizeof(live)); memset(ev, 0, SLOTS * sizeof(*ev));
	epg_file(f, now);
}

static int model_at(int s, time_t at, int before)
{
	int i, b = -1;
	for (i = 0; i < nm; i++)
		if (m[i].start && m[i].s == s && (before ? (time_t)m[i].start < at && (b < 0 || m[i].start > m[b].start)
				: (time_t)(m[i].start + m[i].dur) > at && (b < 0 || m[i].start < m[b].start)))
			b = i;
	return b;
}

static void model_put(int s, struct si_event *e)
{
	int i, to = -1;
	for (i = 0; i < nm; i++) {
		if (!m[i].start) { if (to < 0) to = i; continue; }
		if (m[i].s != s || m[i].start >= e->start + e->dur || m[i].start + m[i].dur <= e->start) continue;
		if ((time_t)m[i].start == e->start && !e->text[0] && !strcmp(m[i].title, e->title) && m[i].text[0])
			snprintf(e->text, sizeof(e->text), "%s", m[i].text);
		m[i].start = 0;
	}
	if (to < 0) to = nm++;
	m[to] = (struct m){ e->start, e->dur, s, "", "" };
	snprintf(m[to].title, 96, "%s", e->title); snprintf(m[to].text, 260, "%s", e->text);
}

static int changed(void)
{
	return dirty != 0;
}

int main(int argc, char **argv)
{
	const char *f = argv[1];
	int far = 0, k, checks = 0, starts = 0, saves = 0, hits = 0;
	time_t now = T0;
	struct si_event e, g;
	char dmg[200];

	setvbuf(stdout, NULL, _IOLBF, 0);
	srand(argc > 2 ? atoi(argv[2]) : 1);
	epg_forget(f);
	epg_reserve();
	epg_file(f, now);
	for (k = 0; k < 60000; k++) {
		int s = rand() % 14, r = rand() % 1000, i, a;
		memset(&e, 0, sizeof(e));
		e.start = now + (rand() % 640 - 4) * 900; e.dur = (1 + rand() % 4) * 900;
		snprintf(e.title, sizeof(e.title), "Tytuł %d %.*s", rand() % 50, rand() % 40, "abcdefghijabcdefghijabcdefghijabcdefghijabcdefghij");
		if (rand() % 4) for (i = rand() % 120, a = 0; a < i; a++) e.text[a] = 'a' + rand() % 26;
		if ((time_t)(e.start + e.dur) > now) {
			epg_put(7, s, &e, now);
			if (s < 3 || PART(e.start) <= PART(now) + OTHERS - 1) model_put(s, &e); else far++;
		}
		epg_step(now, 1);
		if (r < 2) { epg_save(now); saves++; }
		if (r == 3) { while (changed()) epg_save(now); restart(f, now); starts++; }
		if (r > 990) now += 600;
		if (r < 300) {
			time_t at = now + rand() % 600000; int b = r & 1, x = model_at(s, at, b), y;
			memset(&g, 0, sizeof(g));
			if (b && x >= 0 && (time_t)(m[x].start + m[x].dur) <= now) continue;	/* ended: may be gone */
			y = b ? epg_before(7, s, at, &g) : epg_at(7, s, at, &g);
			if (y != (x >= 0) || (y && (g.start != (time_t)m[x].start || g.dur != m[x].dur || strcmp(g.title, m[x].title) || strcmp(g.text, m[x].text)))) {
				printf("DIFFERS step %d svc %d before %d: %d/%d %ld/%u '%s'/'%s'\n", k, s, b, y, x >= 0, (long)g.start, x >= 0 ? m[x].start : 0, g.title, x >= 0 ? m[x].title : "");
				return 1;
			}
			checks++;
		}
		if (r == 500) {
			struct epg_hit h[50]; int n = epg_search("TYTUŁ 7 ab", now, h, 50), w = 0;
			for (i = 0; i < nm; i++) w += m[i].start && (time_t)(m[i].start + m[i].dur) > now && ui_has_words(m[i].title, "tytuł 7 ab");
			if (n != (w < 50 ? w : 50)) { printf("SEARCH %d, expected %d\n", n, w); return 1; }
			hits += n;
		}
	}
	printf("ok: %d beyond three days refused; ", far);
	printf("%d programmes in the index, %d looks, %d saves, %d restarts, %d hits\n", used, checks, saves, starts, hits);
	/* damaged files: never more than refused */
	while (changed()) epg_save(now);
	{
		static char b[4 << 20]; int bad = 0, p = present + 3; char name[200]; FILE *q; size_t n;
		part_name(name, sizeof(name), p); q = fopen(name, "r"); assert(q); n = fread(b, 1, sizeof(b), q); fclose(q);
		snprintf(dmg, sizeof(dmg), "%s", name); int was = dup(2); if (!freopen("/dev/null", "w", stderr)) return 1;
		for (k = 0; k < 400; k++) {
			size_t at = k % 3 ? n - 1 - rand() % (n < 2000 ? n : 2000) : (size_t)rand() % n, len = k % 5 ? n : (size_t)rand() % n; char was = b[at];
			b[at] ^= 1 << rand() % 8; q = fopen(dmg, "w"); fwrite(b, 1, len, q); fclose(q); b[at] = was;
			restart(f, now); bad += file[p % PARTS].fd < 0;
			for (int s = 0; s < 40; s++) epg_at(7, s, now + s * 9000, &g);
		}
		fflush(stderr); dup2(was, 2); close(was);
		printf("ok: 400 damaged files, %d refused\n", bad);
	}
	/* one programme changed: one record added */
	restart(f, now); while (changed()) epg_save(now);
	bytes = rewrites = 0;
	memset(&e, 0, sizeof(e)); e.start = now + 86400 * 2 + 13; e.dur = 900; strcpy(e.title, "nowy"); epg_put(7, 1, &e, now); epg_save(now);
	printf("ok: one programme changed: %ld bytes written, %d files anew\n", bytes, rewrites); assert(bytes < 2000);
	bytes = 0; for (k = 0; k < 1000; k++) { epg_step(now, 1); } epg_save(now); assert(!bytes);
	/* more than fits: 80 channels, 600 programmes each over 6 days; the first 3 are favourites */
	for (int round = 0; round < 2; round++) {
		int n = 0, fav = 0, others = 0;
		bytes = rewrites = 0; epg_forget(f); restart(round ? f : "/nonexist/x", now);
		for (k = 0; k < 48000; k++) {
			e.start = now + (k % 600 + 1) * 900; e.dur = 900; snprintf(e.title, sizeof(e.title), "%d", k); memset(e.text, 'x', 200); e.text[200] = 0;
			epg_put(1, k / 600, &e, now); epg_step(now, 1);
		}
		if (round) { while (changed()) epg_save(now); restart(f, now); }
		for (int q = 0; q < used; q++) if (ev[q].start) { n++; if ((svc[ev[q].svc] >> 16) < 3) fav++; else others++; }
		printf("ok: overfull %s: %d in the index, favourites %d of 1800, others %d up to %.1f days; %ld bytes, %d files anew\n",
		       round ? "with files, after a restart" : "without a file", n, fav, others, (others_last - present + 1) / 4.0, bytes, rewrites);
		assert(!round || fav == 1800);
		assert(n <= SLOTS);
		if (round) epg_forget(f);
	}
	epg_forget(f);
	return 0;
}
