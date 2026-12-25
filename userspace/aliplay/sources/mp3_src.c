/* mp3_src.c: an MP3 file (MPEG-1 / 2 / 2.5 Layer III, audio only) as TS (tsrc.h).  The frames are copied as they are,
   packed into PES packets of whole frames; the PTS counts frames (no drift).  ID3v2, ID3v1 and APE tags are skipped.
   The first frame may be a Xing / Info / VBRI tag frame: its seek table is used and the frame itself is not sent.
   Integer only; the buffer is on the heap (8 KiB). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsmux.h"
#include "tsutil.h"
#include "pages.h"

#define RB_SIZE		8192
#define PES_CAP		3072		/* payload of a PES: whole frames, at most this many bytes (and ~100 ms) */
#define MAX_FRAME	1441		/* MPEG-1 Layer III, 320 kbit/s at 32 kHz, padded */
#define SEARCH_MAX	(2u << 20)	/* the first frame is looked for this far from the start of the audio */
#define VBRI_MAX	4096

struct mphdr {
	unsigned ver;			/* 0 MPEG-1, 1 MPEG-2, 2 MPEG-2.5 */
	unsigned rate, kbps, len, spf, side;
	unsigned crc, mono;
};

struct mp3src {
	struct tsrc base;
	struct tsmux mux;
	uint8_t *rb;
	uint64_t rfile;			/* file offset of rb[0] */
	size_t rlen, rpos;		/* valid bytes of rb; the parse position (file offset rfile + rpos) */
	uint64_t audio_start;		/* the first frame (a tag frame included: the TOC counts from here) */
	uint64_t audio_end;		/* after the last frame (tags excluded) */
	uint64_t data_start;		/* the first frame sent (after a tag frame) */
	uint64_t search_end;		/* sync() gives up here */
	int fmt_set;
	struct mphdr fh;		/* the stream's format */
	struct mphdr cur;		/* the frame sync() found */
	int tagframe;			/* the first frame is a Xing / Info / VBRI frame */
	int has_toc;
	uint8_t toc[100];		/* Xing TOC */
	uint32_t xing_bytes;
	uint32_t tag_frames;
	uint32_t *vbri;			/* VBRI table: byte offsets of the entries, from audio_start */
	uint32_t vbri_n, vbri_fpe;	/* entries, frames per entry */
	uint64_t n;			/* the frame counter: PTS of frame n = TSRC_ORIGIN + n * spf * 90000 / rate */
	struct tsclock clk;		/* the PSI / PCR cadence */
};

/* the Layer III frame header at p (4 bytes): 1 and its format in h, 0 if p is not one */
static int mp_parse(const uint8_t *p, struct mphdr *h)
{
	static const uint16_t br1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
	static const uint16_t br2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
	static const uint32_t srt[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
	unsigned v, bi, si, pad;

	if (p[0] != 0xff || (p[1] & 0xe0) != 0xe0)
		return 0;
	v = (p[1] >> 3) & 3;
	if (v == 1 || ((p[1] >> 1) & 3) != 1)		/* reserved version, or not Layer III */
		return 0;
	bi = p[2] >> 4;
	si = (p[2] >> 2) & 3;
	if (bi == 0 || bi == 15 || si == 3)		/* free format, bad bitrate, reserved rate */
		return 0;
	h->ver = v == 3 ? 0 : v == 2 ? 1 : 2;
	h->kbps = h->ver == 0 ? br1[bi] : br2[bi];
	h->rate = srt[h->ver][si];
	h->crc = !(p[1] & 1);
	h->mono = (p[3] >> 6) == 3;
	pad = (p[2] >> 1) & 1;
	if (h->ver == 0) {
		h->len = 144000u * h->kbps / h->rate + pad;
		h->spf = 1152;
		h->side = h->mono ? 17 : 32;
	} else {
		h->len = 72000u * h->kbps / h->rate + pad;
		h->spf = 576;
		h->side = h->mono ? 9 : 17;
	}
	return 1;
}

static uint64_t pts_of(const struct mp3src *m, uint64_t n)
{
	return TSRC_ORIGIN + n * m->fh.spf * 90000u / m->fh.rate;
}

static uint64_t ms_of(const struct mp3src *m, uint64_t n)
{
	return n * m->fh.spf * 1000u / m->fh.rate;
}

/* rb[rpos..] holds at least `need` bytes (or the audio ends): the data is moved to the front of rb first, so rpos
   becomes 0 and stays the same position */
static int fill(struct mp3src *m, size_t need)
{
	if (m->rlen - m->rpos >= need)
		return 0;
	if (m->rpos) {
		memmove(m->rb, m->rb + m->rpos, m->rlen - m->rpos);
		m->rlen -= m->rpos;
		m->rfile += m->rpos;
		m->rpos = 0;
	}
	while (m->rlen < need && m->rfile + m->rlen < m->audio_end) {
		uint64_t left = m->audio_end - (m->rfile + m->rlen);
		size_t want = RB_SIZE - m->rlen;
		ssize_t r;

		if (want > left)
			want = (size_t)left;
		r = pread(m->base.fd, m->rb + m->rlen, want, (off_t)(m->rfile + m->rlen));
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {			/* the file is shorter than its tags say */
			m->audio_end = m->rfile + m->rlen;
			break;
		}
		m->rlen += (size_t)r;
	}
	return 0;
}

/* the frame at rpos + off (its header parsed into h) is a frame of the stream, and the one after it (or the audio
   end) follows it: the buffer must hold the frame and the next header */
static int frame_at(struct mp3src *m, size_t off, struct mphdr *h)
{
	size_t avail = m->rlen - m->rpos;
	const uint8_t *p;
	struct mphdr nx;

	if (off + 4 > avail)
		return 0;
	p = m->rb + m->rpos + off;
	if (!mp_parse(p, h))
		return 0;
	if (m->fmt_set && (h->ver != m->fh.ver || h->rate != m->fh.rate))
		return 0;
	if (off + h->len > avail)
		return 0;
	if (off + h->len + 4 > avail)			/* the last frame: it ends the audio */
		return m->rfile + m->rlen >= m->audio_end && off + h->len == avail;
	p += h->len;
	return p[0] == 0xff && mp_parse(p, &nx) && nx.ver == h->ver && nx.rate == h->rate;
}

/* the next confirmed frame at or after rpos: it becomes m->cur and rpos.  0, -1 at the end of the audio (or the
   search limit), -2 on a read error */
static int mp_sync(struct mp3src *m)
{
	for (;;) {
		if (fill(m, MAX_FRAME + 4) < 0)
			return -2;
		if (m->rlen - m->rpos < 4 || m->rfile + m->rpos >= m->search_end)
			return -1;
		if (frame_at(m, 0, &m->cur))
			return 0;
		m->rpos++;
	}
}

/* the frames of the PES at rpos (the buffer is filled ahead by the caller): their bytes in *sum, their count in *nf */
static void collect(struct mp3src *m, size_t *sum, unsigned *nf)
{
	size_t q = 0;
	unsigned k = 0;
	struct mphdr h = m->cur;

	for (;;) {
		if (k && !frame_at(m, q, &h))
			break;
		if (k && q + h.len > PES_CAP)
			break;
		q += h.len;
		k++;
		if ((uint64_t)k * m->fh.spf * 90000u / m->fh.rate >= 9000)	/* ~100 ms per PES */
			break;
	}
	*sum = q;
	*nf = k;
}

static void rewind_to(struct mp3src *m, uint64_t pos, uint64_t n)
{
	m->rfile = pos;
	m->rlen = 0;
	m->rpos = 0;
	m->n = n;
	m->clk.psi_sent = 0;
	m->clk.pcr_sent = 0;
}

/* the Xing / Info / VBRI tag of the first frame f (L bytes) */
static int parse_tag(struct mp3src *m, const uint8_t *f, unsigned L)
{
	unsigned x = 4 + (m->fh.crc ? 2 : 0) + m->fh.side, p;
	uint32_t flags;

	if (x + 8 <= L && (!memcmp(f + x, "Xing", 4) || !memcmp(f + x, "Info", 4))) {
		m->tagframe = 1;
		flags = rd32be(f + x + 4);
		p = x + 8;
		if ((flags & 1) && p + 4 <= L) {
			m->tag_frames = rd32be(f + p);
			p += 4;
		}
		if ((flags & 2) && p + 4 <= L) {
			m->xing_bytes = rd32be(f + p);
			p += 4;
		}
		if ((flags & 4) && p + 100 <= L) {
			memcpy(m->toc, f + p, 100);
			m->has_toc = 1;
		}
		return 0;
	}
	if (L >= 62 && !memcmp(f + 36, "VBRI", 4)) {
		unsigned n = rd16be(f + 54), scale = rd16be(f + 56), bpe = rd16be(f + 58), fpe = rd16be(f + 60), i, j;
		uint64_t acc = 0;

		m->tagframe = 1;
		m->tag_frames = rd32be(f + 50);
		if (n == 0 || n > VBRI_MAX || bpe < 1 || bpe > 4 || fpe == 0 || scale == 0 || 62 + n * bpe > L)
			return 0;
		m->vbri = malloc((n + 1) * sizeof(uint32_t));
		if (!m->vbri)
			return -1;
		m->vbri[0] = 0;
		for (i = 0; i < n; i++) {
			uint32_t v = 0;

			for (j = 0; j < bpe; j++)
				v = v << 8 | f[62 + i * bpe + j];
			acc += (uint64_t)v * scale;
			m->vbri[i + 1] = acc > 0xffffffffu ? 0xffffffffu : (uint32_t)acc;
		}
		m->vbri_n = n;
		m->vbri_fpe = fpe;
	}
	return 0;
}

/* the byte offset (file) of media time ms; by_toc: the time-to-byte map is a table (its time is then exact) */
static uint64_t seek_point(const struct mp3src *m, int64_t ms, int *by_toc)
{
	uint64_t bytes = m->audio_end - m->audio_start;
	uint64_t tbytes = m->xing_bytes ? m->xing_bytes : bytes;
	uint64_t dur = (uint64_t)m->base.duration_ms;
	uint64_t e;

	if (!dur)			/* (an empty or one-frame file: nothing to scale by) */
		return m->audio_start;
	if (m->has_toc) {		/* entry i: the position at i percent of the time, in 1/256 of the size */
		uint64_t p = (uint64_t)ms * 10000u / dur;	/* 1/100 percent */
		uint64_t a, f;
		int64_t fa, fb, units;

		*by_toc = 1;
		if (p >= 10000)
			return m->audio_start + tbytes;
		a = p / 100;
		f = p % 100;
		fa = m->toc[a];
		fb = a < 99 ? m->toc[a + 1] : 256;
		units = fa * 100 + (fb - fa) * (int64_t)f;
		if (units < 0)
			units = 0;
		return m->audio_start + tbytes * (uint64_t)units / 25600u;
	}
	if (m->vbri) {
		e = (uint64_t)ms * m->fh.rate / (m->fh.spf * 1000u) / (m->vbri_fpe ? m->vbri_fpe : 1);
		if (e > m->vbri_n)
			e = m->vbri_n;
		*by_toc = 1;
		return m->audio_start + m->vbri[e];
	}
	*by_toc = 0;				/* CBR: the position is proportional to the time */
	return m->audio_start + bytes * (uint64_t)ms / dur;
}

static ssize_t mp3_read(struct tsrc *s, uint8_t *buf, size_t max)
{
	struct mp3src *m = (struct mp3src *)s;
	size_t used = 0;

	if (max < 4096) {
		errno = EINVAL;
		return -1;
	}
	for (;;) {
		size_t sum;
		unsigned nf;
		uint64_t pts;
		int psi, pcr, r;
		struct tspes p;

		r = mp_sync(m);
		if (r == -2)
			return used ? (ssize_t)used : -1;
		if (r == -1)
			break;
		if (fill(m, PES_CAP + 2 * MAX_FRAME + 8) < 0)
			return used ? (ssize_t)used : -1;
		collect(m, &sum, &nf);
		pts = pts_of(m, m->n);
		psi = tsclock_psi_due(&m->clk, (int64_t)pts);		/* every ~500 ms */
		pcr = tsclock_pcr_due(&m->clk, (int64_t)pts, 9000);	/* every ~100 ms */
		if (used + (psi ? 376 : 0) + (pcr ? 188 : 0) + TSPES_ROOM(sum) > max)
			break;
		if (psi) {
			used += tsmux_psi(&m->mux, buf + used, 0, 0x03);
			m->clk.psi_sent = 1;
			m->clk.psi_at = (int64_t)pts;
		}
		if (pcr) {
			used += tsmux_pcr(&m->mux, buf + used, pts - 45000);
			m->clk.pcr_sent = 1;
			m->clk.pcr_at = (int64_t)pts;
		}
		tspes_begin(&p, &m->mux, TSMUX_AUDIO_PID, 0xc0, (int64_t)pts, (int64_t)pts, (uint32_t)sum);
		used += tspes_put(&p, buf + used, m->rb + m->rpos, sum);
		used += tspes_end(&p, buf + used);
		m->rpos += sum;
		m->n += nf;
	}
	return (ssize_t)used;
}

static int64_t mp3_seek(struct tsrc *s, int64_t ms)
{
	struct mp3src *m = (struct mp3src *)s;
	uint64_t off, first = 0, h1 = 0, h2 = 0, tm, n, start;
	int by_toc = 0, cnt = 0, k, r;

	if (ms < 0 || s->duration_ms <= 0)
		return ms == 0 ? 0 : -1;
	if (ms > s->duration_ms)
		ms = s->duration_ms;
	if (ms == 0) {
		rewind_to(m, m->data_start, 0);
		return 0;
	}
	off = seek_point(m, ms, &by_toc);
	if (off < m->data_start)
		off = m->data_start;
	if (off >= m->audio_end) {
		rewind_to(m, m->audio_end, 0);
		return ms;
	}
	/* walk from a bit before the target: the first frame at or after it is the target; the two frames before it
	   are the bit reservoir (decoded silent), so the stream starts there */
	rewind_to(m, off > m->data_start + 4096 ? off - 4096 : m->data_start, 0);
	for (;;) {
		r = mp_sync(m);
		if (r == -2)
			return -1;
		if (r == -1) {
			rewind_to(m, m->audio_end, 0);
			return ms;
		}
		first = m->rfile + m->rpos;
		if (first >= off)
			break;
		h2 = h1;
		h1 = first;
		if (cnt < 2)
			cnt++;
		m->rpos += m->cur.len;
	}
	if (cnt >= 2) {
		start = h2;
		k = 2;
	} else if (cnt == 1) {
		start = h1;
		k = 1;
	} else {
		start = first;
		k = 0;
	}
	/* media time of the target: from the table, else from the position */
	if (by_toc)
		tm = (uint64_t)ms;
	else if (m->audio_end <= m->audio_start)
		return -1;			/* (the file shrank while it was read) */
	else
		tm = (first - m->audio_start) * (uint64_t)s->duration_ms / (m->audio_end - m->audio_start);
	n = tm * m->fh.rate / (m->fh.spf * 1000u);
	n = n >= (uint64_t)k ? n - k : 0;
	rewind_to(m, start, n);
	return (int64_t)ms_of(m, n);
}

static void mp3_close(struct tsrc *s)
{
	struct mp3src *m = (struct mp3src *)s;

	free(m->vbri);
	pages_free(m->rb, RB_SIZE);
	close(s->fd);
	free(m);
}

static const struct tsrc_ops mp3_ops = { .read = mp3_read, .seek = mp3_seek, .close = mp3_close };

struct tsrc *tsrc_mp3_open(int fd)
{
	struct stat st;
	struct mp3src *m;
	uint8_t b[32];
	uint64_t start = 0, end, size, dur;
	int r;

	tsrc_err = NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return NULL;
	size = (uint64_t)st.st_size;
	for (;;) {				/* ID3v2 tags at the start */
		uint64_t sz;

		if (start + 10 > size || pread(fd, b, 10, (off_t)start) != 10 || memcmp(b, "ID3", 3) ||
		    (b[6] | b[7] | b[8] | b[9]) & 0x80)
			break;
		sz = (uint64_t)(b[6] & 0x7f) << 21 | (uint64_t)(b[7] & 0x7f) << 14 | (b[8] & 0x7f) << 7 | (b[9] & 0x7f);
		start += 10 + sz + ((b[5] & 0x10) ? 10 : 0);
	}
	if (start >= size)
		return NULL;
	end = size;
	if (end >= start + 128 && pread(fd, b, 3, (off_t)(end - 128)) == 3 && !memcmp(b, "TAG", 3))
		end -= 128;				/* ID3v1 */
	if (end >= start + 32 && pread(fd, b, 32, (off_t)(end - 32)) == 32 && !memcmp(b, "APETAGEX", 8)) {
		uint32_t tsz = rd32le(b + 12), flags = rd32le(b + 20);

		if (tsz >= 32 && tsz <= end - start) {
			uint64_t ap = end - tsz;

			if ((flags & 0x80000000u) && ap >= start + 32)	/* a header in front of the items */
				ap -= 32;
			end = ap;
		}
	}
	if (end <= start)
		return NULL;

	m = calloc(1, sizeof(*m));
	if (!m)
		goto oom;
	m->rb = pages_alloc(RB_SIZE);
	if (!m->rb) {
		free(m);
		goto oom;
	}
	m->base.fd = fd;
	m->audio_end = end;
	m->rfile = start;
	m->search_end = start + SEARCH_MAX < end ? start + SEARCH_MAX : end;
	r = mp_sync(m);
	if (r == -2) {
		tsrc_err = "MP3: read error";
		goto fail;
	}
	if (r != 0)
		goto fail;				/* no Layer III frame: not an MP3 (no error text) */
	m->fh = m->cur;
	m->fmt_set = 1;
	m->audio_start = m->rfile + m->rpos;
	if (parse_tag(m, m->rb + m->rpos, m->cur.len) < 0)
		goto oom_free;
	m->data_start = m->audio_start + (m->tagframe ? m->cur.len : 0);
	if (m->tag_frames)
		dur = (uint64_t)m->tag_frames * m->fh.spf * 1000u / m->fh.rate;
	else
		dur = (end - m->audio_start) * 8 / m->fh.kbps;	/* CBR: bytes * 8 / bitrate */
	m->search_end = end;
	rewind_to(m, m->data_start, 0);

	m->base.ops = &mp3_ops;
	m->base.duration_ms = (int64_t)dur;
	m->base.origin = TSRC_ORIGIN;
	m->base.name = "mp3";
	return &m->base;

oom_free:
	free(m->vbri);
	pages_free(m->rb, RB_SIZE);
	free(m);
oom:
	if (!tsrc_err)
		tsrc_err = "MP3: out of memory";
	return NULL;
fail:
	pages_free(m->rb, RB_SIZE);
	free(m);
	return NULL;
}
