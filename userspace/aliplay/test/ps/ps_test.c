/* ps_test.c: host test of sources/ps.c (run.sh builds it and drives it).
     ps_test remux IN OUT.ts [bufsize]   remux the whole file; checks the TS against an independent count of the
                                         source's elementary bytes; prints key=value lines
     ps_test seek IN MS OUT.ts           open, seek to MS, write the rest to OUT.ts; reports whether the first video PES
                                         after the seek starts with a sequence header
     ps_test fuzz IN N SEED DIR          N randomly damaged / truncated copies of IN, opened, read and seeked; must not
                                         crash or loop */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsmux.h"

const char *tsrc_err;		/* the constructors set it; the host test has no other source */

static int fail(const char *msg)
{
	fprintf(stderr, "ps_test: %s\n", msg);
	return 1;
}

static uint8_t *load(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	uint8_t *b;
	long sz;

	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	b = malloc(sz > 0 ? (size_t)sz : 1);
	if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
		free(b);
		b = NULL;
	}
	fclose(f);
	*n = (size_t)(sz > 0 ? sz : 0);
	return b;
}

/* ---- the independent count of the source: first video PES, first audio PES (MPEG or AC-3) ---- */
struct srccount {
	unsigned vid_id;		/* the first video stream id seen, 0 = none */
	int aud_ac3;
	unsigned aud_id, aud_sub;	/* the first audio: MPEG audio id, or AC-3 substream */
	long vpes, apes;
	uint64_t vbytes, abytes;
};

static unsigned be16(const uint8_t *p)
{
	return p[0] << 8 | p[1];
}

static void count_source(const uint8_t *b, size_t n, struct srccount *c)
{
	size_t i = 0;

	memset(c, 0, sizeof *c);
	while (i + 9 <= n) {
		unsigned id;
		size_t len, pay, end, q;

		if (!(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)) {
			i++;
			continue;
		}
		id = b[i + 3];
		if (id == 0xBA) {
			i += (b[i + 4] & 0xC0) == 0x40 ? 14 + (b[i + 13] & 7) : 12;
			continue;
		}
		if (id == 0xBB || id == 0xBC || id == 0xBE || id == 0xBF || id == 0xF0 || id == 0xF1 || id == 0xF2 ||
		    id == 0xF8 || id == 0xFF) {
			i += 6 + be16(b + i + 4);
			continue;
		}
		len = be16(b + i + 4);
		q = i + 6;
		if ((b[q] & 0xC0) == 0x80) {
			pay = q + 3 + b[q + 2];
		} else {
			while (b[q] == 0xFF)
				q++;
			if ((b[q] & 0xC0) == 0x40)
				q += 2;
			if ((b[q] & 0xF0) == 0x20)
				q += 5;
			else if ((b[q] & 0xF0) == 0x30)
				q += 10;
			else
				q += 1;
			pay = q;
		}
		if (len) {
			end = i + 6 + len;
		} else {					/* unbounded: up to the next pack / PES */
			size_t j = pay;

			end = n;
			for (; j + 4 <= n; j++)
				if (b[j] == 0 && b[j + 1] == 0 && b[j + 2] == 1 && b[j + 3] >= 0xBA) {
					end = j;
					break;
				}
		}
		if (end > n)
			end = n;
		if (pay > end)
			pay = end;
		if (id >= 0xE0 && id <= 0xEF && !c->vid_id)
			c->vid_id = id;
		if (!c->aud_ac3 && !c->aud_id) {
			if (id >= 0xC0 && id <= 0xDF)
				c->aud_id = id;
			else if (id == 0xBD && pay < end && b[pay] >= 0x80 && b[pay] <= 0x87) {
				c->aud_ac3 = 1;
				c->aud_sub = b[pay];
			}
		}
		if (c->vid_id && id == c->vid_id) {
			c->vpes++;
			c->vbytes += end - pay;
		}
		if (c->aud_id && id == c->aud_id && end > pay) {
			c->apes++;
			c->abytes += end - pay;
		}
		if (c->aud_ac3 && id == 0xBD && pay < end && b[pay] == c->aud_sub && end - pay > 4) {
			c->apes++;
			c->abytes += end - pay - 4;
		}
		i = end > i ? end : i + 4;
	}
}

/* ---- the TS output: counts per PID, PCR monotone ---- */
struct tsstat {
	long packets, pat, pmt, pcr, pcr_back;
	long vpes, apes;
	uint64_t vbytes, abytes, pcr_max_gap;
	int first_v_pts, first_a_pts, bad_sync;
	uint64_t last_pcr;
	int have_pcr;
};

static void ts_account(struct tsstat *t, const uint8_t *p, int *seen_v, int *seen_a)
{
	unsigned pid = (p[1] & 0x1f) << 8 | p[2];
	int pusi = p[1] & 0x40, afc = (p[3] >> 4) & 3, off = 4;
	unsigned plen;

	t->packets++;
	if (p[0] != 0x47)
		t->bad_sync++;
	if (afc & 2) {
		if (p[4] > 0 && (p[5] & 0x10) && pid == TSMUX_PCR_PID) {
			uint64_t v = (uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 | (uint64_t)p[9] << 1 |
				     (uint64_t)p[10] >> 7;

			if (t->have_pcr) {
				if (v < t->last_pcr)
					t->pcr_back++;
				else if (v - t->last_pcr > t->pcr_max_gap)
					t->pcr_max_gap = v - t->last_pcr;
			}
			t->last_pcr = v;
			t->have_pcr = 1;
			t->pcr++;
		}
		off += 1 + p[4];
	}
	if (!(afc & 1) || off >= 188)
		return;
	plen = 188 - off;
	if (pid == 0)
		t->pat += pusi;
	else if (pid == TSMUX_PMT_PID)
		t->pmt += pusi;
	else if (pid == TSMUX_VIDEO_PID || pid == TSMUX_AUDIO_PID) {
		int is_v = pid == TSMUX_VIDEO_PID;
		uint64_t hdr = 0;

		if (pusi) {
			const uint8_t *h = p + off;

			if (!(h[0] == 0 && h[1] == 0 && h[2] == 1)) {
				t->bad_sync++;
				return;
			}
			hdr = 9 + h[8];
			if (is_v) {
				t->vpes++;
				if (!*seen_v && (h[7] & 0x80)) {
					t->first_v_pts = 1;
				}
				*seen_v = 1;
			} else {
				t->apes++;
				if (!*seen_a && (h[7] & 0x80))
					t->first_a_pts = 1;
				*seen_a = 1;
			}
		}
		if (hdr > plen)
			hdr = plen;
		if (is_v)
			t->vbytes += plen - hdr;
		else
			t->abytes += plen - hdr;
	}
}

static int remux(const char *in, const char *out, size_t bufsz)
{
	struct srccount c;
	struct tsstat t;
	struct tsrc *s;
	uint8_t *src, *buf;
	size_t n, tsn = 0;
	int fd, seen_v = 0, seen_a = 0;
	ssize_t r;
	FILE *f;

	memset(&t, 0, sizeof t);
	src = load(in, &n);
	if (!src)
		return fail("cannot read the input");
	count_source(src, n, &c);
	fd = open(in, O_RDONLY);
	if (fd < 0)
		return fail("cannot open the input");
	s = tsrc_ps_open(fd);
	if (!s) {
		printf("open=none err=%s\n", tsrc_err ? tsrc_err : "(not this format)");
		free(src);
		close(fd);
		return 2;
	}
	printf("name=%s origin=%llu duration_ms=%lld\n", s->name, (unsigned long long)s->origin,
	       (long long)s->duration_ms);
	buf = malloc(bufsz);
	f = fopen(out, "wb");
	if (!buf || !f)
		return fail("out of memory");
	for (;;) {
		r = s->ops->read(s, buf, bufsz);
		if (r < 0)
			return fail("read error");
		if (r == 0)
			break;
		if (r % 188)
			return fail("read returned a partial packet");
		for (ssize_t i = 0; i < r; i += 188)
			ts_account(&t, buf + i, &seen_v, &seen_a);
		tsn += (size_t)r;
		fwrite(buf, 1, (size_t)r, f);
	}
	fclose(f);
	printf("src_video_id=0x%02x src_video_pes=%ld src_video_bytes=%llu\n", c.vid_id, c.vpes,
	       (unsigned long long)c.vbytes);
	printf("src_audio=%s src_audio_pes=%ld src_audio_bytes=%llu\n",
	       c.aud_ac3 ? "ac3" : c.aud_id ? "mpeg" : "none", c.apes, (unsigned long long)c.abytes);
	printf("ts_bytes=%zu ts_packets=%ld ts_mod188=%zu bad_sync=%d pat=%ld pmt=%ld pcr=%ld pcr_back=%ld "
	       "pcr_max_gap_ms=%llu\n", tsn, t.packets, tsn % 188, t.bad_sync, t.pat, t.pmt, t.pcr, t.pcr_back,
	       (unsigned long long)(t.pcr_max_gap / 90));
	printf("out_video_pes=%ld out_video_bytes=%llu first_video_pts=%d\n", t.vpes, (unsigned long long)t.vbytes,
	       t.first_v_pts);
	printf("out_audio_pes=%ld out_audio_bytes=%llu first_audio_pts=%d\n", t.apes, (unsigned long long)t.abytes,
	       t.first_a_pts);
	printf("bytes_match=%d pes_match=%d\n", t.vbytes == c.vbytes && t.abytes == c.abytes,
	       t.vpes == c.vpes && t.apes == c.apes);
	s->ops->close(s);
	free(src);
	free(buf);
	return 0;
}

/* ---- seek: the first video PES after the seek must start with a sequence header ---- */
static int seek_test(const char *in, long long ms, const char *out)
{
	int fd = open(in, O_RDONLY);
	struct tsrc *s;
	uint8_t buf[16384];
	FILE *f;
	int64_t got;
	ssize_t r;
	int pes_started = 0;
	uint8_t head[8];
	int head_n = 0;

	if (fd < 0)
		return fail("cannot open");
	s = tsrc_ps_open(fd);
	if (!s)
		return fail("open failed");
	got = s->ops->seek(s, ms);
	printf("seek_target_ms=%lld seek_returned_ms=%lld\n", ms, (long long)got);
	if (got < 0)
		return 3;
	f = fopen(out, "wb");
	if (!f)
		return fail("cannot write");
	for (;;) {
		int i;

		r = s->ops->read(s, buf, sizeof buf);
		if (r <= 0)
			break;
		fwrite(buf, 1, (size_t)r, f);
		/* the first video PES payload: its first 4 bytes after the PES header */
		for (i = 0; i + 188 <= r && !pes_started; i += 188) {
			const uint8_t *p = buf + i;
			unsigned pid = (p[1] & 0x1f) << 8 | p[2];
			int afc = (p[3] >> 4) & 3, off = 4;

			if (pid != TSMUX_VIDEO_PID || !(afc & 1))
				continue;
			if (afc & 2)
				off += 1 + p[4];
			if (!(p[1] & 0x40))
				continue;
			if (off + 9 >= 188 || !(p[off] == 0 && p[off + 1] == 0 && p[off + 2] == 1))
				continue;
			off += 9 + p[off + 8];
			pes_started = 1;
			head_n = 0;
			while (off < 188 && head_n < 8)
				head[head_n++] = p[off++];
		}
	}
	fclose(f);
	printf("first_video_starts_with_seq=%d\n",
	       head_n >= 4 && head[0] == 0 && head[1] == 0 && head[2] == 1 && head[3] == 0xB3);
	s->ops->close(s);
	return 0;
}

/* ---- fuzz ---- */
static uint32_t rng;
static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

static int fuzz(const char *in, long n_iter, unsigned seed, const char *dir)
{
	size_t n, len;
	uint8_t *src = load(in, &n), *m;
	char path[1024];
	long it, opened = 0, reads = 0;

	if (!src || !n)
		return fail("cannot read the input");
	rng = seed ? seed : 1;
	m = malloc(n);
	if (!m)
		return fail("out of memory");
	snprintf(path, sizeof path, "%s/fuzz.bin", dir);
	for (it = 0; it < n_iter; it++) {
		int fd, k, mode = (int)(rnd() % 4);
		struct tsrc *s;
		FILE *f;
		ssize_t r;
		long limit;
		int j;

		memcpy(m, src, n);
		len = n;
		if (mode == 0)
			len = rnd() % n;					/* truncated */
		else if (mode == 1) {
			k = 1 + (int)(rnd() % 50);
			for (j = 0; j < k; j++)
				m[rnd() % n] = (uint8_t)rnd();		/* random bytes */
		} else if (mode == 2) {
			size_t at = rnd() % n, cnt = rnd() % (64 * 1024);

			if (at + cnt > n)
				cnt = n - at;
			memset(m + at, 0, cnt);				/* a zero run */
		} else {
			size_t at = rnd() % n;

			for (j = 0; j < 4096 && at + j < n; j++)
				m[at + j] = (rnd() & 1) ? 0x00 : (uint8_t)rnd();	/* start code soup */
		}
		f = fopen(path, "wb");
		if (!f)
			return fail("cannot write the fuzz file");
		fwrite(m, 1, len, f);
		fclose(f);
		fd = open(path, O_RDONLY);
		s = tsrc_ps_open(fd);
		if (!s) {
			close(fd);
			continue;
		}
		opened++;
		limit = (long)(len / 188) * 4 + 1000;
		for (k = 0; k < 4; k++) {
			static uint8_t buf[8192];
			long steps = 0;

			if (k > 0) {
				int64_t target = (int64_t)(rnd() % 60000);

				s->ops->seek(s, target);
			}
			for (;;) {
				r = s->ops->read(s, buf, sizeof buf);
				reads++;
				if (r <= 0)
					break;
				if (r % 188)
					return fail("partial packet");
				if (++steps > limit)
					return fail("read does not end");
			}
		}
		limit = 0;
		s->ops->close(s);
	}
	printf("fuzz iterations=%ld opened=%ld reads=%ld\n", n_iter, opened, reads);
	free(m);
	free(src);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 4 && !strcmp(argv[1], "remux"))
		return remux(argv[2], argv[3], argc > 4 ? (size_t)atol(argv[4]) : 16384);
	if (argc >= 5 && !strcmp(argv[1], "seek"))
		return seek_test(argv[2], atoll(argv[3]), argv[4]);
	if (argc >= 5 && !strcmp(argv[1], "fuzz"))
		return fuzz(argv[2], atol(argv[3]), (unsigned)atol(argv[4]), argc > 5 ? argv[5] : ".");
	fprintf(stderr, "usage: ps_test remux IN OUT.ts [bufsize] | seek IN MS OUT.ts | fuzz IN N SEED DIR\n");
	return 1;
}
