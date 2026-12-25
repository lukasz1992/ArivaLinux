/* tsrc_ts.c: transport streams: 188 byte packets (.ts), 192 byte (M2TS / BDAV: a 4 byte time code before each packet)
   and 204 byte (16 bytes Reed-Solomon parity after it).  The packets go on as they are (188 bytes); the file is
   read with pread() on an offset of its own (the status thread may look at the file size meanwhile).

   Time: the TS has no index, only the PCR of the programme.  duration = last PCR - first PCR; a seek is a search on the
   byte offset by the PCR found near it (interpolation, falling back to bisection). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsutil.h"
#include "pages.h"

#define RB_SIZE		(48u * 1024)	/* read buffer: whole records */
#define PROBE_SZ	4096u
#define SCAN_SZ		32768u		/* head / PCR scans */
#define PCR_SCAN	(256u * 1024)	/* looked at from an offset for a PCR */
#define HEAD_SCAN	(4u << 20)	/* first PCR / PTS: within this many bytes of the start */
#define TAIL_SCAN	(1u << 20)	/* last PCR: within this many bytes of the end */

struct ts {
	struct tsrc src;
	unsigned int stride, skip;	/* record size, bytes before the packet in it */
	off_t pos;			/* file offset of the next record to read */
	off_t first;			/* offset of the first record (leading garbage before it) */
	off_t size;
	uint8_t *rb;			/* the records in front of pos: rb[0..rb_n) is file[pos - rb_pos ..): see rb_fill */
	size_t rb_n, rb_i;
	uint16_t pcr_pid, vpid, apid;
	uint64_t pcr0;			/* the first PCR */
	int have_pcr;
	volatile off_t last_off;	/* where the last PCR was found */
	int rerr;			/* the last read failed (errno) */
};

static uint16_t pid_at(const uint8_t *p)
{
	return (uint16_t)((p[1] & 0x1f) << 8 | p[2]);
}

/* the PCR of packet p (188 bytes) of this PID: 1 and *pcr, or 0 */
static int pkt_pcr(const uint8_t *p, uint16_t pid, uint64_t *pcr)
{
	if (p[0] != 0x47 || pid_at(p) != pid || !(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10))
		return 0;
	*pcr = (uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 | (uint64_t)p[9] << 1 | p[10] >> 7;
	return 1;
}

/* a PES start with a PTS: 1 and *pts */
static int pkt_pts(const uint8_t *p, uint16_t pid, uint64_t *pts)
{
	unsigned int o = 4;

	if (p[0] != 0x47 || pid_at(p) != pid || !(p[1] & 0x40) || !(p[3] & 0x10))
		return 0;
	if (p[3] & 0x20)
		o += 1u + p[4];
	if (o + 14 > 188 || p[o] || p[o + 1] || p[o + 2] != 1 || !(p[o + 7] & 0x80))
		return 0;
	*pts = ts33_at(p + o + 9);
	return 1;
}

/* ---- finding the packet size ------------------------------------------------------------------------------ */

static int sync_run(const uint8_t *b, size_t n, size_t at, unsigned int stride, unsigned int skip, unsigned int need)
{
	for (unsigned int k = 0; k < need; k++) {
		size_t o = at + (size_t)k * stride + skip;

		if (o >= n || b[o] != 0x47)
			return 0;
	}
	return 1;
}


static const struct tsrc_ops ts_ops;

struct tsrc *tsrc_ts_open(int fd)
{
	static const unsigned int strides[3] = { 188, 192, 204 }, skips[3] = { 0, 4, 0 };
	uint8_t *b = pages_alloc(PROBE_SZ);
	struct ts *t = NULL;
	struct stat sb;
	ssize_t n;

	if (!b || fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode)) {
		pages_free(b, PROBE_SZ);
		return NULL;
	}
	n = pread(fd, b, 4096, 0);
	for (unsigned int k = 0; n > 0 && k < 3 && !t; k++) {
		/* a run of 8 packets of that size, within the first 1.5 KB (a bit of leading garbage is allowed) */
		for (size_t at = 0; at < 1536 && at + 8 * strides[k] <= (size_t)n; at++) {
			if (b[at + skips[k]] != 0x47 || !sync_run(b, (size_t)n, at, strides[k], skips[k], 8))
				continue;
			t = calloc(1, sizeof(*t));
			if (!t)
				break;
			t->stride = strides[k];
			t->skip = skips[k];
			t->first = (off_t)at;
			break;
		}
	}
	pages_free(b, PROBE_SZ);
	if (!t)
		return NULL;
	t->rb = pages_alloc(RB_SIZE);
	if (!t->rb) {
		free(t);
		return NULL;
	}
	t->src.ops = &ts_ops;
	t->src.fd = fd;
	t->src.name = "ts";
	t->src.duration_ms = -1;
	t->src.origin = 0;
	t->size = sb.st_size;
	t->pos = t->first;
	t->pcr_pid = 0x1fff;
	return &t->src;
}

/* ---- reading ---------------------------------------------------------------------------------------------- */

/* refill the buffer so that it holds at least `want` bytes after rb_i (or all there is); returns the bytes held */
static size_t rb_fill(struct ts *t, size_t want)
{
	if (t->rb_n - t->rb_i >= want)
		return t->rb_n - t->rb_i;
	t->rerr = 0;			/* (the error of this fill only: a later end of the file is not an error) */
	memmove(t->rb, t->rb + t->rb_i, t->rb_n - t->rb_i);
	t->rb_n -= t->rb_i;
	t->rb_i = 0;
	while (t->rb_n < want) {
		ssize_t r = pread(t->src.fd, t->rb + t->rb_n, RB_SIZE - t->rb_n, t->pos);

		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			t->rerr = errno;
		if (r <= 0)
			break;
		t->rb_n += (size_t)r;
		t->pos += r;
	}
	return t->rb_n;
}

static ssize_t ts_read(struct tsrc *s, uint8_t *buf, size_t max)
{
	struct ts *t = (struct ts *)s;
	size_t o = 0;
	unsigned int guard = 0;

	while (o + 188 <= max) {
		size_t have = rb_fill(t, (size_t)t->stride * 2);

		if (have < t->stride) {		/* the end (a partial record is dropped) */
			if (!o && t->rerr) {
				errno = t->rerr;
				return -1;
			}
			break;
		}
		if (t->rb[t->rb_i + t->skip] == 0x47 &&
		    (have < 2 * (size_t)t->stride || t->rb[t->rb_i + t->stride + t->skip] == 0x47)) {
			memcpy(buf + o, t->rb + t->rb_i + t->skip, 188);
			o += 188;
			t->rb_i += t->stride;
			guard = 0;
			continue;
		}
		/* lost sync: the next place where two records in a row start with 0x47 */
		t->rb_i++;
		if (++guard > 4u << 20)		/* (4 MB of garbage: give up) */
			break;
	}
	return (ssize_t)o;
}

/* ---- time ------------------------------------------------------------------------------------------------- */

/* the first PCR on the PID in [off, off + len), 1 and *pcr and the offset of its record in *at; reads in pieces */
static int find_pcr(struct ts *t, off_t off, size_t len, uint64_t *pcr, off_t *at)
{
	uint8_t *b = pages_alloc(SCAN_SZ);
	int found = 0;

	if (!b)
		return 0;
	/* a record start: from first, in whole records */
	if (off < t->first)
		off = t->first;
	off = t->first + (off - t->first) / t->stride * t->stride;
	while (len && !found) {
		size_t want = len < SCAN_SZ - 204 ? len : SCAN_SZ - 204;	/* + one record of any stride */
		ssize_t r = pread(t->src.fd, b, want + t->stride, off);
		size_t n;

		if (r < (ssize_t)t->stride)
			break;
		n = (size_t)r / t->stride;
		for (size_t i = 0; i < n; i++) {
			if (i * t->stride >= want)
				break;
			if (pkt_pcr(b + i * t->stride + t->skip, t->pcr_pid, pcr)) {
				*at = off + (off_t)(i * t->stride);
				found = 1;
				break;
			}
		}
		off += (off_t)(want / t->stride * t->stride);
		len = len > want ? len - want : 0;
		if (!want)
			break;
	}
	pages_free(b, SCAN_SZ);
	return found;
}

/* the last PCR in the final `tail` bytes: scan forward in pieces and keep the last one found */
static int last_pcr(struct ts *t, size_t tail, uint64_t *pcr, off_t *at)
{
	off_t from = t->size > (off_t)tail ? t->size - (off_t)tail : 0;
	uint64_t p;
	off_t o;
	int have = 0;

	while (find_pcr(t, from, (size_t)(t->size - from), &p, &o)) {
		*pcr = p;
		*at = o;
		have = 1;
		from = o + t->stride;
		if (from >= t->size)
			break;
	}
	return have;
}

static void measure(struct ts *t)
{
	uint64_t p;
	off_t at;

	if (!t->have_pcr)
		return;
	if (last_pcr(t, TAIL_SCAN, &p, &at) || last_pcr(t, 4 * TAIL_SCAN, &p, &at)) {
		int64_t d = diff33(p, t->pcr0);

		t->last_off = at;
		t->src.duration_ms = d > 0 ? d / 90 : -1;
	}
}

static void ts_programme(struct tsrc *s, uint16_t pcr_pid, uint16_t vpid, uint16_t apid)
{
	struct ts *t = (struct ts *)s;
	uint8_t *b = pages_alloc(SCAN_SZ);
	off_t off = t->first;
	uint64_t pts = 0;
	int have_pts = 0;

	t->pcr_pid = pcr_pid;
	t->vpid = vpid;
	t->apid = apid;
	if (b) {
		/* the first PCR and the first PES start with a PTS (video, else audio) of the programme */
		for (size_t done = 0; done < HEAD_SCAN && !(t->have_pcr && have_pts); done += 32768) {
			ssize_t r = pread(s->fd, b, 32768, off);
			size_t n;

			if (r < (ssize_t)t->stride)
				break;
			n = (size_t)r / t->stride;
			for (size_t i = 0; i < n; i++) {
				const uint8_t *p = b + i * t->stride + t->skip;
				uint64_t v;

				if (!t->have_pcr && pkt_pcr(p, pcr_pid, &v)) {
					t->pcr0 = v;
					t->have_pcr = 1;
				}
				if (!have_pts && pkt_pts(p, vpid ? vpid : apid, &v)) {
					pts = v;
					have_pts = 1;
				}
			}
			off += (off_t)(n * t->stride);
		}
		pages_free(b, SCAN_SZ);
	}
	s->origin = have_pts ? pts : t->have_pcr ? t->pcr0 : 0;
	measure(t);
}

static void ts_update(struct tsrc *s)
{
	struct ts *t = (struct ts *)s;
	struct stat sb;

	if (!t->have_pcr || fstat(s->fd, &sb) < 0 || sb.st_size == t->size)
		return;
	t->size = sb.st_size;		/* (the reading side takes it as it goes: it only stops at the real end) */
	measure(t);
}

static int64_t ts_seek(struct tsrc *s, int64_t ms)
{
	struct ts *t = (struct ts *)s;
	uint64_t target, p, plo = 0, phi = 0;
	off_t lo = t->first, hi, off, at = t->first, best = t->first;
	int64_t landed = 0;
	off_t prev_at = -1;
	int have_lo = 0, have_hi = 0;

	t->rb_n = t->rb_i = 0;
	if (!t->have_pcr || ms <= 0 || t->src.duration_ms <= 0) {
		t->pos = t->first;
		return 0;
	}
	if (ms > t->src.duration_ms)
		ms = t->src.duration_ms;
	target = (t->pcr0 + (uint64_t)ms * 90) & TS33_MASK;
	hi = t->size;
	{	/* the first guess: the average bit rate (no overflow: (size % dur) * ms < 1e16) */
		uint64_t sz = (uint64_t)(t->size - t->first), du = (uint64_t)t->src.duration_ms;

		off = t->first + (off_t)(sz / du * (uint64_t)ms + sz % du * (uint64_t)ms / du);
	}
	for (int it = 0; it < 24; it++) {
		int64_t e;

		if (off < lo)
			off = lo;
		if (off >= hi)
			off = hi > lo + (off_t)t->stride ? hi - (off_t)t->stride : lo;
		if (!find_pcr(t, off, PCR_SCAN, &p, &at)) {
			if (off <= lo)
				break;
			hi = off;		/* nothing after here: look earlier */
			off = lo + (hi - lo) / 2;
			continue;
		}
		e = diff33(target, p);		/* > 0: the target is later than what is at `at` */
		if (e >= 0) {
			best = at;
			landed = diff33(p, t->pcr0);
			lo = at;
			plo = p;
			have_lo = 1;
		} else {
			hi = at;
			phi = p;
			have_hi = 1;
		}
		if (e > -27000 && e < 27000) {		/* within 0.3 s (either side: after the target is fine) */
			best = at;
			landed = diff33(p, t->pcr0);
			break;
		}
		if ((hi - lo) < (off_t)t->stride * 64 || at == prev_at)	/* no room left, or no progress */
			break;
		prev_at = at;
		if (have_lo && have_hi && diff33(phi, plo) > 0) {	/* interpolate between the two ends, in 1/1024 */
			int64_t r = diff33(target, plo) * 1024 / diff33(phi, plo);

			off = lo + (off_t)((uint64_t)(hi - lo) / 1024 * (uint64_t)(r < 0 ? 0 : r > 1024 ? 1024 : r));
		} else
			off = lo + (hi - lo) / 2;
		if (off <= lo)
			off = lo + (hi - lo) / 2;
		if (off >= hi)
			off = hi - (hi - lo) / 2;
	}
	t->pos = best;
	return landed > 0 ? landed / 90 : 0;
}

static void ts_close(struct tsrc *s)
{
	struct ts *t = (struct ts *)s;

	close(s->fd);
	pages_free(t->rb, RB_SIZE);
	free(t);
}

static const struct tsrc_ops ts_ops = { ts_read, ts_seek, ts_close, ts_programme, ts_update };
