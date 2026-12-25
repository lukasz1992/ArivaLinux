/* mp4.c: MP4 / QuickTime MOV source (tsrc.h).  The file is read with pread and remuxed on the fly into TS packets
   (tsmux.h): H.264 as Annex B (the avcC parameter sets go in front of every sync sample), AAC as ADTS, MP3 / MP2 /
   AC-3 / E-AC-3 frames as they are.

   Memory: no index is built.  The sample tables of a track (stts, ctts, stss, stsc, stsz, stco) stay in the file and
   are read through a 2 KB window each (struct tbl).  A track has a cursor (struct cur) on its next sample, advanced
   one sample at a time while playing; a seek rebuilds it from the tables (cur_init: the stts / ctts / stsc entries
   up to the sample, then the sizes of one chunk).  The cost does not depend on the length of the file in memory.
   Heap: two tracks (about 13 KB each: six windows), the io buffer (4 KB), the avcC parameter sets (a few hundred
   bytes).  No allocation is bigger than 64 KB.

   Time: media time t (ms) is PTS origin + t * 90, origin = 90000.  Track ticks are converted to 90 kHz with integer
   arithmetic only.  Edit list (the first entry only): an empty edit delays the track; a non-empty edit with media_time
   m skips the samples whose presentation time is before m.

   Output: the next sample of each track is its cursor; the PES with the smaller DTS goes first.  A video sample is
   one unbounded PES.  An audio PES carries up to 32 frames, 4000 bytes and 60 ms of media (its size is known before
   its first byte, which the consumer needs).  PAT + PMT before the first PES, after a seek and every 500 ms.  A PCR
   packet goes in front of a PES whose DTS - 45000 is at least 40 ms after the last PCR.

   Not supported (tsrc_err): fragmented MP4 (moof, mvex), encrypted tracks (encv, enca), HEVC / VP9 / AV1 / MPEG-4 /
   MPEG-2 video when there is no other usable video track.  Other tracks are ignored with a message on stderr:
   audio codecs other than AAC (esds 0x40), MP3 / MP2 (0x6B / 0x69), AC-3, E-AC-3; other handlers are ignored silently.
   A file that is not MP4 / MOV at all (the first atom is not ftyp, moov, mdat, wide, free or skip) gives NULL with
   tsrc_err == NULL.  On an error the fd is left open for the caller. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pages.h"
#include "tsmux.h"
#include "tsrc.h"
#include "tsutil.h"

#define WIN		2048u		/* the window of one table */
#define IO_SZ		4096u		/* the sample data is read in pieces of at most this */
#define MAX_AVCC	8192u
#define MAX_ESDS	1024u
#define GROUP_BYTES	4000u		/* an audio PES: at most this many bytes (one frame may be bigger) */
#define GROUP_TICKS	5400		/* ... and this much media (60 ms, 90 kHz) */
#define GROUP_FRAMES	32u
#define PCR_MIN		3600		/* 40 ms */
#define PCR_AHEAD	45000		/* the decoder's buffer delay */
#define AUD_MAX		8184u		/* an audio frame: at most this (the ADTS frame_length has 13 bits; the PES length
					   field of a frame is then never truncated) */

#define T(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

enum { KIND_VIDEO, KIND_AUDIO };
enum { C_H264, C_AAC, C_MPA, C_AC3, C_EAC3 };
enum { ST_IDLE, ST_PES };
enum { PT_OK, PT_SKIP, PT_BAD, PT_UNSUP, PT_ENC };

/* a table in the file: bytes [base, base + size); the window buf holds table bytes [wpos, wpos + wlen) */
struct tbl {
	uint64_t base, size;
	uint32_t cnt;			/* entries */
	uint64_t wpos;
	uint32_t wlen;
	uint8_t buf[WIN];
};

/* the next sample of a track: index, file position, decode and composition times (track ticks), sync */
struct cur {
	uint32_t n;			/* the sample index; n == count: the end */
	uint64_t off;			/* its file offset */
	uint32_t size;
	int64_t dts, cts;		/* decode time; composition offset of sample n */
	int sync;
	uint32_t st_e, st_r, st_d;	/* stts entry, samples left in it (sample n included), its delta */
	uint32_t ct_e, ct_r;		/* ctts entry, samples left in it */
	int32_t ct_v;
	uint32_t sc_e, sc_next, sc_spc, sc_left, chunk;	/* stsc entry, first chunk of the next entry, samples per
							   chunk, samples left in this chunk, chunk (1-based) */
	uint32_t ss_j;			/* stss: the first entry for a sample number >= n + 1 */
};

struct trk {
	int kind, codec;
	uint32_t ts;			/* media timescale */
	uint32_t count;			/* samples */
	uint32_t fixed;			/* stsz: the size of all samples (0: the table) */
	uint32_t stz2;			/* stz2: bits per size (8, 16); 0: stsz */
	uint32_t stco_esz;		/* 4 (stco) or 8 (co64) */
	int has_ctts, has_stss;
	int64_t skip;			/* ticks: the media before it is not played (non-empty first edit) */
	int64_t empty90;		/* 90 kHz: an empty first edit */
	int64_t dur90;
	uint8_t adts[2];		/* AAC: the ADTS header bits from the AudioSpecificConfig */
	uint8_t *ps;			/* H.264: SPS and PPS as Annex B (4-byte start codes) */
	uint32_t ps_len;
	uint8_t lsz;			/* H.264: NAL length size */
	struct tbl stts, ctts, stss, stsc, stsz, stco;
	struct cur c;
	char why[80];			/* why the track is not used */
};

struct mp4 {
	struct tsrc pub;		/* first: the tsrc_ops cast */
	int fd;
	uint64_t fsize;
	struct trk *v, *a;
	int vtype, atype;
	struct tsmux mux;
	struct tspes pes;
	int st, pes_kind;
	struct tsclock clk;		/* the PSI / PCR cadence */
	/* video PES in progress */
	uint64_t v_off, v_end;		/* the sample bytes not read yet */
	uint32_t nal_left, ps_pos;
	int sc_pend;
	/* audio PES in progress */
	uint32_t a_frames, a_left, a_hdr_pos;
	int a_active;
	uint64_t a_off;
	uint8_t a_hdr[7];
	uint8_t io[IO_SZ];
};

struct box {
	uint32_t type;
	uint64_t start, payload, end;
};

static uint64_t be(const uint8_t *p, unsigned n)
{
	uint64_t v = 0;

	while (n--)
		v = v << 8 | *p++;
	return v;
}

static int rd_bytes(const struct mp4 *m, uint64_t off, size_t n, uint8_t *dst)
{
	if (off > m->fsize || n > m->fsize - off)
		return -1;
	return pread(m->fd, dst, n, (off_t)off) == (ssize_t)n ? 0 : -1;
}

/* n bytes at off of the box's payload */
static int rd_in(const struct mp4 *m, const struct box *b, uint64_t off, size_t n, uint8_t *dst)
{
	if (b->end - b->payload < off || n > b->end - b->payload - off)
		return -1;
	return rd_bytes(m, b->payload + off, n, dst);
}

/* the box at off, not beyond limit: 1 (b is set), 0 at the limit, -1 corrupt or cut */
static int box_at(const struct mp4 *m, uint64_t off, uint64_t limit, struct box *b)
{
	uint8_t h[16];
	uint64_t size;
	unsigned hl = 8;

	if (off >= limit)
		return 0;
	if (limit - off < 8 || rd_bytes(m, off, 8, h))
		return -1;
	size = be(h, 4);
	b->type = (uint32_t)be(h + 4, 4);
	if (size == 1) {
		if (limit - off < 16 || rd_bytes(m, off + 8, 8, h + 8))
			return -1;
		size = be(h + 8, 8);
		hl = 16;
	} else if (size == 0) {
		size = limit - off;
	}
	if (size < hl || size > limit - off)
		return -1;
	b->start = off;
	b->payload = off + hl;
	b->end = off + size;
	return 1;
}

/* the first child of type in [off, end) */
static int find_box(const struct mp4 *m, uint64_t off, uint64_t end, uint32_t type, struct box *b)
{
	int r;

	while ((r = box_at(m, off, end, b)) > 0) {
		if (b->type == type)
			return 1;
		off = b->end;
	}
	return r;
}

/* a table of a box: bytes of the entries after hdr bytes of the header */
static int tbl_set(const struct box *b, uint64_t hdr, uint64_t bytes, struct tbl *t)
{
	if (b->end - b->payload < hdr || bytes > b->end - b->payload - hdr)
		return -1;
	t->base = b->payload + hdr;
	t->size = bytes;
	t->wpos = 0;
	t->wlen = 0;
	return 0;
}

/* n (1..8) big-endian bytes at off of a table */
static int rd(const struct mp4 *m, struct tbl *t, uint64_t off, unsigned n, uint64_t *v)
{
	if (off > t->size || n > t->size - off)
		return -1;
	if (off < t->wpos || off + n > t->wpos + t->wlen) {
		uint64_t left = t->size - off;
		ssize_t r = pread(m->fd, t->buf, left < WIN ? (size_t)left : WIN, (off_t)(t->base + off));

		if (r < (ssize_t)n)
			return -1;
		t->wpos = off;
		t->wlen = (uint32_t)r;
	}
	*v = be(t->buf + (off - t->wpos), n);
	return 0;
}

static int get_stts(const struct mp4 *m, struct trk *t, uint32_t e, uint32_t *cnt, uint32_t *d)
{
	uint64_t a, b;

	if (rd(m, &t->stts, (uint64_t)e * 8, 4, &a) || rd(m, &t->stts, (uint64_t)e * 8 + 4, 4, &b))
		return -1;
	*cnt = (uint32_t)a;
	*d = (uint32_t)b;
	return 0;
}

static int get_ctts(const struct mp4 *m, struct trk *t, uint32_t e, uint32_t *cnt, int32_t *ov)
{
	uint64_t a, b;

	if (rd(m, &t->ctts, (uint64_t)e * 8, 4, &a) || rd(m, &t->ctts, (uint64_t)e * 8 + 4, 4, &b))
		return -1;
	*cnt = (uint32_t)a;
	*ov = (int32_t)(uint32_t)b;
	return 0;
}

static int get_stsc(const struct mp4 *m, struct trk *t, uint32_t e, uint32_t *first, uint32_t *spc)
{
	uint64_t a, b;

	if (rd(m, &t->stsc, (uint64_t)e * 12, 4, &a) || rd(m, &t->stsc, (uint64_t)e * 12 + 4, 4, &b))
		return -1;
	*first = (uint32_t)a;
	*spc = (uint32_t)b;
	return 0;
}

static int stss_get(const struct mp4 *m, struct trk *t, uint32_t j, uint64_t *v)
{
	return rd(m, &t->stss, (uint64_t)j * 4, 4, v);
}

/* the number of stss entries below x */
static int stss_lb(const struct mp4 *m, struct trk *t, uint64_t x, uint32_t *j)
{
	uint32_t lo = 0, hi = t->stss.cnt;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		uint64_t v;

		if (stss_get(m, t, mid, &v))
			return -1;
		if (v < x)
			lo = mid + 1;
		else
			hi = mid;
	}
	*j = lo;
	return 0;
}

static int chunk_off(const struct mp4 *m, struct trk *t, uint32_t i, uint64_t *off)
{
	return rd(m, &t->stco, (uint64_t)i * t->stco_esz, t->stco_esz, off);
}

static int samp_size(const struct mp4 *m, struct trk *t, uint32_t n, uint32_t *sz)
{
	uint64_t v;
	unsigned w;

	if (t->fixed) {
		*sz = t->fixed;
		return 0;
	}
	w = t->stz2 ? t->stz2 / 8 : 4;
	if (rd(m, &t->stsz, (uint64_t)n * w, w, &v))
		return -1;
	*sz = (uint32_t)v;
	return 0;
}

/* the cursor on sample n (n < count) from the tables; the decode time, the composition offset, the chunk, the sync
   flag and the size */
static int cur_init(const struct mp4 *m, struct trk *t, uint32_t n, struct cur *c)
{
	struct cur x;
	uint32_t e, cnt = 0, d = 0, first = 0, spc = 0, next = UINT32_MAX, chunk, j;
	uint64_t acc = 0, region, start, coff = 0, sum = 0, v;
	int64_t dts = 0;
	int32_t ov = 0;
	int found = 0;
	uint32_t k;

	if (n >= t->count)
		return -1;
	memset(&x, 0, sizeof x);
	x.n = n;

	/* decode time */
	x.st_d = 0;
	for (e = 0; e < t->stts.cnt; e++) {
		if (get_stts(m, t, e, &cnt, &d))
			return -1;
		if (n < acc + cnt) {
			found = 1;
			break;
		}
		acc += cnt;
		dts += (int64_t)cnt * d;
		x.st_d = d;
	}
	if (found) {
		x.st_e = e;
		x.st_r = (uint32_t)(acc + cnt - n);
		x.st_d = d;
		dts += (int64_t)(n - acc) * d;
	} else {
		x.st_e = t->stts.cnt;
		x.st_r = UINT32_MAX;
		dts += (int64_t)(n - acc) * x.st_d;
	}
	x.dts = dts;

	/* composition offset */
	x.ct_r = UINT32_MAX;
	if (t->has_ctts) {
		acc = 0;
		found = 0;
		for (e = 0; e < t->ctts.cnt; e++) {
			if (get_ctts(m, t, e, &cnt, &ov))
				return -1;
			if (n < acc + cnt) {
				found = 1;
				break;
			}
			acc += cnt;
		}
		if (found) {
			x.ct_e = e;
			x.ct_r = (uint32_t)(acc + cnt - n);
			x.ct_v = ov;
		} else {
			x.ct_e = t->ctts.cnt;
		}
	}
	x.cts = x.ct_v;

	/* chunk: the entry of stsc that holds sample n */
	if (!t->stsc.cnt)
		return -1;
	acc = 0;
	found = 0;
	for (e = 0; e < t->stsc.cnt; e++) {
		if (get_stsc(m, t, e, &first, &spc) || !first || !spc)
			return -1;
		next = UINT32_MAX;
		if (e + 1 < t->stsc.cnt) {
			uint32_t f2, s2;

			if (get_stsc(m, t, e + 1, &f2, &s2))
				return -1;
			next = f2;
		}
		if (next == UINT32_MAX)
			region = (uint64_t)1 << 40;
		else
			region = next > first ? (uint64_t)(next - first) * spc : 0;
		if (n < acc + region) {
			found = 1;
			break;
		}
		acc += region;
	}
	if (!found)
		return -1;
	chunk = first + (uint32_t)((n - acc) / spc);
	start = acc + (uint64_t)(chunk - first) * spc;
	x.sc_e = e;
	x.sc_next = next;
	x.sc_spc = spc;
	x.chunk = chunk;
	x.sc_left = (uint32_t)(start + spc - n);
	if (chunk_off(m, t, chunk - 1, &coff))
		return -1;
	if (t->fixed) {
		sum = (uint64_t)(n - start) * t->fixed;
	} else {
		for (k = (uint32_t)start; k < n; k++) {
			uint32_t sz;

			if (samp_size(m, t, k, &sz))
				return -1;
			sum += sz;
		}
	}
	x.off = coff + sum;

	/* sync: the stss entries are the sample numbers (1-based) of the sync samples */
	x.sync = 1;
	if (t->has_stss) {
		if (stss_lb(m, t, (uint64_t)n + 1, &j))
			return -1;
		x.ss_j = j;
		x.sync = 0;
		if (j < t->stss.cnt) {
			if (stss_get(m, t, j, &v))
				return -1;
			x.sync = v == (uint64_t)n + 1;
		}
	}
	if (samp_size(m, t, n, &x.size))
		return -1;
	*c = x;
	return 0;
}

/* the cursor on the next sample; at the end (or on a broken table) c->n == count */
static void cur_adv(const struct mp4 *m, struct trk *t, struct cur *c)
{
	uint64_t off = c->off + c->size;
	uint32_t n1 = c->n + 1, cnt, d, first, spc, f2, sz;
	int32_t ov;
	uint64_t v;

	if (n1 >= t->count) {
		c->n = t->count;
		return;
	}
	c->dts += c->st_d;
	if (--c->st_r == 0) {
		for (;;) {
			if (++c->st_e >= t->stts.cnt) {
				c->st_r = UINT32_MAX;
				break;
			}
			if (get_stts(m, t, c->st_e, &cnt, &d))
				goto dead;
			if (cnt) {
				c->st_r = cnt;
				c->st_d = d;
				break;
			}
		}
	}
	if (t->has_ctts && --c->ct_r == 0) {
		for (;;) {
			if (++c->ct_e >= t->ctts.cnt) {
				c->ct_r = UINT32_MAX;
				c->ct_v = 0;
				break;
			}
			if (get_ctts(m, t, c->ct_e, &cnt, &ov))
				goto dead;
			if (cnt) {
				c->ct_r = cnt;
				c->ct_v = ov;
				break;
			}
		}
	}
	c->cts = c->ct_v;

	if (--c->sc_left == 0) {
		c->chunk++;
		while (c->sc_next != UINT32_MAX && c->chunk >= c->sc_next) {
			c->sc_e++;
			if (get_stsc(m, t, c->sc_e, &first, &spc) || !spc)
				goto dead;
			c->sc_spc = spc;
			c->sc_next = UINT32_MAX;
			if (c->sc_e + 1 < t->stsc.cnt) {
				if (get_stsc(m, t, c->sc_e + 1, &f2, &spc))
					goto dead;
				c->sc_next = f2;
			}
		}
		c->sc_left = c->sc_spc;
		if (chunk_off(m, t, c->chunk - 1, &off))
			goto dead;
	}

	c->n = n1;
	c->off = off;
	if (t->has_stss) {
		if (c->sync)
			c->ss_j++;
		while (c->ss_j < t->stss.cnt) {
			if (stss_get(m, t, c->ss_j, &v))
				goto dead;
			if (v >= (uint64_t)n1 + 1)
				break;
			c->ss_j++;
		}
		c->sync = 0;
		if (c->ss_j < t->stss.cnt) {
			if (stss_get(m, t, c->ss_j, &v))
				goto dead;
			c->sync = v == (uint64_t)n1 + 1;
		}
	} else {
		c->sync = 1;
	}
	if (samp_size(m, t, n1, &sz))
		goto dead;
	c->size = sz;
	return;
dead:
	c->n = t->count;
}

static int frame_ok(const struct mp4 *m, const struct trk *t, const struct cur *c)
{
	return c->size && (t->kind == KIND_VIDEO || c->size <= AUD_MAX) && c->off <= m->fsize &&
	       c->size <= m->fsize - c->off;
}

/* skips the samples that are not played (edit list, empty, too big for an ADTS frame) and ends the track at a sample
   that is not in the file */
static void trk_norm(const struct mp4 *m, struct trk *t)
{
	struct cur *c = &t->c;

	while (c->n < t->count) {
		if (c->dts + c->cts < t->skip || c->size == 0 || (t->kind == KIND_AUDIO && c->size > AUD_MAX)) {
			cur_adv(m, t, c);
			continue;
		}
		if (!frame_ok(m, t, c))
			c->n = t->count;
		return;
	}
}

static int64_t to90(int64_t ticks, uint32_t ts)
{
	return ticks * 90000 / (int64_t)ts;
}

/* the presentation times of a cursor, 90 kHz from the start of the presentation (origin not added) */
static int64_t dts_rel(const struct trk *t, const struct cur *c)
{
	int64_t r = to90(c->dts - t->skip, t->ts) + t->empty90;

	return r < 0 ? 0 : r;
}

static int64_t pts_rel(const struct trk *t, const struct cur *c)
{
	int64_t r = to90(c->dts + c->cts - t->skip, t->ts) + t->empty90;
	int64_t d = dts_rel(t, c);

	return r < d ? d : r;
}

/* track ticks of a presentation time (90 kHz from the start) */
static int64_t tt_of_rel(const struct trk *t, int64_t rel)
{
	int64_t x = rel - t->empty90;

	if (x < 0)
		return t->skip;
	return (x / 90000) * (int64_t)t->ts + (x % 90000) * (int64_t)t->ts / 90000 + t->skip;
}

/* the last sample whose decode time is <= tt (the last one at all when tt is past the end) */
static int stts_floor(const struct mp4 *m, struct trk *t, int64_t tt, uint32_t *n)
{
	uint64_t acc = 0;
	int64_t t0 = 0;
	uint32_t e, cnt, d;

	for (e = 0; e < t->stts.cnt; e++) {
		if (get_stts(m, t, e, &cnt, &d))
			return -1;
		if (cnt && d && tt < t0 + (int64_t)cnt * d) {
			*n = (uint32_t)(acc + (uint64_t)((tt - t0) / d));
			return 0;
		}
		acc += cnt;
		t0 += (int64_t)cnt * d;
	}
	*n = acc ? (uint32_t)(acc - 1) : 0;
	return 0;
}

/* the sync sample to start at for tt: the last sync sample with a presentation time <= tt, decoded from */
static int sync_for(const struct mp4 *m, struct trk *t, int64_t tt, struct cur *c)
{
	uint32_t n0, j;
	unsigned tries = 0;
	uint64_t v;

	if (stts_floor(m, t, tt, &n0))
		return -1;
	if (n0 >= t->count)
		n0 = t->count - 1;
	if (!t->has_stss)
		return cur_init(m, t, n0, c);
	if (stss_lb(m, t, (uint64_t)n0 + 2, &j))		/* the entries <= n0 + 1 are below j */
		return -1;
	while (j > 0 && tries++ < 32) {
		j--;
		if (stss_get(m, t, j, &v))
			return -1;
		if (v == 0 || v > t->count)
			continue;
		if (!cur_init(m, t, (uint32_t)(v - 1), c) && c->dts + c->cts <= tt)
			return 0;
	}
	if (!t->stss.cnt)
		return cur_init(m, t, 0, c);
	if (stss_get(m, t, 0, &v))
		return -1;
	return cur_init(m, t, v ? (uint32_t)(v - 1) : 0, c);
}

/* the first sample at or after tt (ceil), or the last one before it (!ceil) */
static int find_at(const struct mp4 *m, struct trk *t, int64_t tt, int ceil, struct cur *c)
{
	uint32_t n;

	if (stts_floor(m, t, tt, &n))
		return -1;
	if (n >= t->count) {
		*c = t->c;
		c->n = t->count;
		return 0;
	}
	if (cur_init(m, t, n, c))
		return -1;
	if (ceil && c->dts < tt) {
		if (n + 1 >= t->count) {
			c->n = t->count;
			return 0;
		}
		return cur_init(m, t, n + 1, c);
	}
	return 0;
}

static void aac_hdr(uint8_t *h, const uint8_t *adts, unsigned flen)
{
	h[0] = 0xff;
	h[1] = 0xf1;				/* MPEG-4, layer 0, no CRC */
	h[2] = adts[0];
	h[3] = (uint8_t)(adts[1] | (flen >> 11 & 3));
	h[4] = (uint8_t)(flen >> 3);
	h[5] = (uint8_t)((flen & 7) << 5 | 0x1f);
	h[6] = 0xfc;				/* buffer fullness (0x7ff: VBR), one raw block */
}

/* the most payload bytes that fit into room (TSPES_ROOM) */
static size_t fit(size_t room)
{
	size_t np = room / 188, n;

	if (np < 2)
		return 0;
	n = np * 184 - 217;
	return n > IO_SZ ? IO_SZ : n;
}

/* one audio PES: the frames from the cursor (at most GROUP_FRAMES, GROUP_BYTES, GROUP_TICKS) */
static int aud_group(const struct mp4 *m, struct trk *t, uint32_t *cnt, uint64_t *total)
{
	struct cur c = t->c;
	int64_t first = c.dts;
	uint64_t tot = 0;
	uint32_t k = 0;

	while (k < GROUP_FRAMES && c.n < t->count && frame_ok(m, t, &c)) {
		uint64_t fl = c.size + (t->codec == C_AAC ? 7 : 0);

		if (k && (tot + fl > GROUP_BYTES || to90(c.dts - first, t->ts) >= GROUP_TICKS))
			break;
		tot += fl;
		k++;
		cur_adv(m, t, &c);
	}
	*cnt = k;
	*total = tot;
	return k ? 0 : -1;
}

/* the payload of the PES in progress into out (room bytes): the bytes written; *done when the payload is all out.
   Pieces: the parameter sets, the start codes, the NAL data of a video sample; the ADTS headers and the frames of an
   audio PES.  Each piece is at most fit(room). */
static ssize_t pes_step(struct mp4 *m, uint8_t *out, size_t room, int *done)
{
	static const uint8_t sc[4] = {0, 0, 0, 1};
	size_t used = 0;

	*done = 0;
	for (;;) {
		size_t cap = fit(room - used);

		if (m->pes_kind == KIND_VIDEO) {
			struct trk *t = m->v;

			if (m->ps_pos < t->ps_len) {
				size_t n = t->ps_len - m->ps_pos;

				if (n > cap)
					n = cap;
				if (!n)
					break;
				used += tspes_put(&m->pes, out + used, t->ps + m->ps_pos, n);
				m->ps_pos += (uint32_t)n;
				continue;
			}
			if (m->sc_pend) {
				if (cap < 4)
					break;
				used += tspes_put(&m->pes, out + used, sc, 4);
				m->sc_pend = 0;
				continue;
			}
			if (m->nal_left) {
				size_t n = m->nal_left;

				if (n > cap)
					n = cap;
				if (!n)
					break;
				if (rd_bytes(m, m->v_off, n, m->io))
					return -1;
				used += tspes_put(&m->pes, out + used, m->io, n);
				m->v_off += n;
				m->nal_left -= (uint32_t)n;
				continue;
			}
			if (m->v_off < m->v_end) {
				uint8_t lb[4];
				uint64_t nl = 0;
				unsigned i;

				if (m->v_end - m->v_off < t->lsz)
					m->v_off = m->v_end;
				else {
					if (rd_bytes(m, m->v_off, t->lsz, lb))
						return -1;
					for (i = 0; i < t->lsz; i++)
						nl = nl << 8 | lb[i];
					m->v_off += t->lsz;
					if (nl > m->v_end - m->v_off)
						m->v_off = m->v_end;	/* a NAL that does not fit: the rest of the sample is lost */
					else if (nl) {
						m->nal_left = (uint32_t)nl;
						m->sc_pend = 1;
					}
				}
				continue;
			}
			*done = 1;
			break;
		} else {
			struct trk *t = m->a;

			if (m->a_active) {
				if (m->a_hdr_pos < 7) {
					size_t n = 7 - m->a_hdr_pos;

					if (n > cap)
						break;
					used += tspes_put(&m->pes, out + used, m->a_hdr + m->a_hdr_pos, n);
					m->a_hdr_pos = 7;
					continue;
				}
				if (m->a_left) {
					size_t n = m->a_left;

					if (n > cap)
						n = cap;
					if (!n)
						break;
					if (rd_bytes(m, m->a_off, n, m->io))
						return -1;
					used += tspes_put(&m->pes, out + used, m->io, n);
					m->a_off += n;
					m->a_left -= (uint32_t)n;
					continue;
				}
				m->a_active = 0;
				cur_adv(m, t, &t->c);
			}
			if (m->a_frames) {
				m->a_frames--;
				m->a_active = 1;
				m->a_off = t->c.off;
				m->a_left = t->c.size;
				if (t->codec == C_AAC) {
					aac_hdr(m->a_hdr, t->adts, t->c.size + 7);
					m->a_hdr_pos = 0;
				} else {
					m->a_hdr_pos = 7;
				}
				continue;
			}
			*done = 1;
			break;
		}
	}
	return (ssize_t)used;
}

static ssize_t mp4_read(struct tsrc *s, uint8_t *buf, size_t max)
{
	struct mp4 *m = (struct mp4 *)s;
	size_t used = 0;

	for (;;) {
		size_t room = max - used;

		if (m->st == ST_PES) {
			int done = 0;
			ssize_t n = pes_step(m, buf + used, room, &done);

			if (n < 0)
				return used ? (ssize_t)used : -1;
			used += (size_t)n;
			if (!done)
				break;
			if (m->pes.held) {
				if (max - used < 188)
					break;
				used += tspes_end(&m->pes, buf + used);
			}
			if (m->pes_kind == KIND_VIDEO)
				cur_adv(m, m->v, &m->v->c);
			m->st = ST_IDLE;
			continue;
		}

		/* the next item: the one of the two tracks with the smaller decode time (audio: its first frame's PTS) */
		{
			int kind = -1;
			int64_t d = 0, cand;

			if (m->v)
				trk_norm(m, m->v);
			if (m->a)
				trk_norm(m, m->a);
			if (m->v && m->v->c.n < m->v->count) {
				kind = KIND_VIDEO;
				d = TSRC_ORIGIN + dts_rel(m->v, &m->v->c);
			}
			if (m->a && m->a->c.n < m->a->count) {
				int64_t ad = TSRC_ORIGIN + pts_rel(m->a, &m->a->c);

				if (kind < 0 || ad < d) {
					kind = KIND_AUDIO;
					d = ad;
				}
			}
			if (kind < 0)
				break;

			if (tsclock_psi_due(&m->clk, d)) {
				if (room < 376)
					break;
				used += tsmux_psi(&m->mux, buf + used, m->vtype, m->atype);
				m->clk.psi_sent = 1;
				m->clk.psi_at = d;
				continue;
			}
			cand = d - PCR_AHEAD;
			if (cand < m->clk.pcr_at)
				cand = m->clk.pcr_at;
			if (tsclock_pcr_due(&m->clk, cand, PCR_MIN)) {
				if (room < 188)
					break;
				used += tsmux_pcr(&m->mux, buf + used, (uint64_t)cand);
				m->clk.pcr_sent = 1;
				m->clk.pcr_at = cand;
				continue;
			}

			if (kind == KIND_VIDEO) {
				struct trk *t = m->v;
				int64_t pts = TSRC_ORIGIN + pts_rel(t, &t->c), dts = TSRC_ORIGIN + dts_rel(t, &t->c);

				tspes_begin(&m->pes, &m->mux, TSMUX_VIDEO_PID, 0xe0, pts, pts != dts ? dts : -1, 0);
				m->pes_kind = KIND_VIDEO;
				m->v_off = t->c.off;
				m->v_end = t->c.off + t->c.size;
				m->nal_left = 0;
				m->sc_pend = 0;
				m->ps_pos = t->c.sync ? 0 : t->ps_len;
			} else {
				struct trk *t = m->a;
				uint32_t cnt = 0;
				uint64_t total = 0;

				if (aud_group(m, t, &cnt, &total)) {
					t->c.n = t->count;
					continue;
				}
				tspes_begin(&m->pes, &m->mux, TSMUX_AUDIO_PID, 0xc0, TSRC_ORIGIN + pts_rel(t, &t->c), -1,
					    (uint32_t)total);
				m->pes_kind = KIND_AUDIO;
				m->a_frames = cnt;
				m->a_active = 0;
			}
			m->st = ST_PES;
		}
	}
	return (ssize_t)used;
}

static int64_t mp4_seek(struct tsrc *s, int64_t ms)
{
	struct mp4 *m = (struct mp4 *)s;
	struct cur cv, ca;
	int64_t want, ret = 0, rel_v = 0;

	if (ms < 0)
		ms = 0;
	if (s->duration_ms >= 0 && ms > s->duration_ms)
		ms = s->duration_ms;
	want = ms * 90;
	if (m->v) {
		if (sync_for(m, m->v, tt_of_rel(m->v, want), &cv))
			return -1;
		rel_v = dts_rel(m->v, &cv);
		ret = pts_rel(m->v, &cv);
	}
	if (m->a) {
		if (find_at(m, m->a, tt_of_rel(m->a, m->v ? rel_v : want), m->v != NULL, &ca))
			return -1;
		if (!m->v)
			ret = pts_rel(m->a, &ca);
	}
	/* committed only now: a failure above leaves the source where it was */
	if (m->v)
		m->v->c = cv;
	if (m->a)
		m->a->c = ca;
	if (m->v)
		trk_norm(m, m->v);
	if (m->a)
		trk_norm(m, m->a);

	m->st = ST_IDLE;
	memset(&m->clk, 0, sizeof m->clk);	/* the PCR / PSI state starts again at the new position */
	m->a_active = 0;
	m->a_frames = 0;
	m->sc_pend = 0;
	m->nal_left = 0;
	memset(&m->pes, 0, sizeof m->pes);
	return ret / 90;
}

static void free_trk(struct trk *t)
{
	if (!t)
		return;
	free(t->ps);
	free(t);
}

static void mp4_close(struct tsrc *s)
{
	struct mp4 *m = (struct mp4 *)s;

	close(m->fd);
	free_trk(m->v);
	free_trk(m->a);
	pages_free(m, sizeof *m);
}

/* programme and update stay NULL (optional: the remuxer knows everything at open) */
static const struct tsrc_ops mp4_ops = {.read = mp4_read, .seek = mp4_seek, .close = mp4_close};

/* ---- the header parsing ---- */

static int read_time(const struct mp4 *m, const struct box *b, uint32_t *ts, uint64_t *dur)
{
	uint8_t h[32];
	size_t n = b->end - b->payload;

	if (n > sizeof h)
		n = sizeof h;
	if (n < 20 || rd_in(m, b, 0, n, h))
		return -1;
	if (h[0] == 1) {
		if (n < 32)
			return -1;
		*ts = (uint32_t)be(h + 20, 4);
		*dur = be(h + 24, 8);
	} else {
		*ts = (uint32_t)be(h + 12, 4);
		*dur = be(h + 16, 4);
	}
	return 0;
}

/* the first edit: edit 0 none, 1 empty (seg: movie ticks), 2 media (media_time in track ticks) */
static int read_elst(const struct mp4 *m, const struct box *b, int *edit, uint64_t *seg, int64_t *media)
{
	uint8_t h[28];
	size_t n = b->end - b->payload;
	uint64_t cnt;

	if (n > sizeof h)
		n = sizeof h;
	if (n < 8 || rd_in(m, b, 0, n, h))
		return -1;
	cnt = be(h + 4, 4);
	if (!cnt) {
		*edit = 0;
		return 0;
	}
	if (h[0] == 1) {
		if (n < 24)
			return -1;
		*seg = be(h + 8, 8);
		*media = (int64_t)be(h + 16, 8);
	} else {
		if (n < 16)
			return -1;
		*seg = be(h + 8, 4);
		*media = (int32_t)(uint32_t)be(h + 12, 4);
	}
	*edit = *media == -1 ? 1 : 2;
	return 0;
}

/* the AudioSpecificConfig into the ADTS bits: profile and sample rate index, channel configuration */
static int asc_bits(const uint8_t *a, size_t n, uint32_t *pos, unsigned k, uint32_t *v)
{
	*v = 0;
	while (k--) {
		if ((*pos >> 3) >= n)
			return -1;
		*v = *v << 1 | (a[*pos >> 3] >> (7 - (*pos & 7)) & 1);
		(*pos)++;
	}
	return 0;
}

static int asc_adts(const uint8_t *a, size_t n, uint8_t adts[2])
{
	uint32_t pos = 0, aot, sfi, chan;

	if (asc_bits(a, n, &pos, 5, &aot))
		return -1;
	if (aot == 31) {				/* escape: 6 more bits */
		if (asc_bits(a, n, &pos, 6, &aot))
			return -1;
		aot += 32;
	}
	if (asc_bits(a, n, &pos, 4, &sfi))
		return -1;
	if (sfi == 15)					/* an explicit rate: ADTS cannot say it */
		return -1;
	if (asc_bits(a, n, &pos, 4, &chan))
		return -1;
	if (aot == 5 || aot == 29)			/* SBR / PS: the base AAC-LC, the decoder finds the extension */
		aot = 2;
	if (aot < 1 || aot > 4 || sfi > 12 || chan < 1 || chan > 7)
		return -1;
	adts[0] = (uint8_t)((aot - 1) << 6 | sfi << 2 | chan >> 2);
	adts[1] = (uint8_t)((chan & 3) << 6);
	return 0;
}

/* the descriptors of an esds box: the object type (oti, nonzero when found) and the DecoderSpecificInfo (asc: NULL
   when there is none) */
static int parse_esds(const uint8_t *e, size_t n, uint8_t *oti, const uint8_t **asc, size_t *asc_n)
{
	size_t p = 4;

	*asc = NULL;
	*asc_n = 0;

	while (p < n) {
		uint8_t tag = e[p++], flags;
		size_t len = 0;
		unsigned i;

		for (i = 0; i < 4 && p < n; i++) {
			len = len << 7 | (e[p] & 0x7f);
			if (!(e[p++] & 0x80))
				break;
		}
		if (p > n)
			return -1;
		if (tag == 3) {				/* ES_Descriptor */
			if (n - p < 3)
				return -1;
			flags = e[p + 2];
			p += 3;
			if (flags & 0x80)
				p += 2;
			if (flags & 0x40) {
				if (p >= n)
					return -1;
				p += 1 + e[p];
			}
			if (flags & 0x20)
				p += 2;
		} else if (tag == 4) {			/* DecoderConfigDescriptor */
			if (n - p < 13)
				return -1;
			*oti = e[p];
			p += 13;
		} else if (tag == 5) {			/* DecoderSpecificInfo (MP3 has none) */
			if (len > n - p)
				return -1;
			*asc = e + p;
			*asc_n = len;
			return *oti ? 0 : -1;
		} else {
			if (len > n - p)
				return -1;
			p += len;
		}
		if (p > n)
			return -1;
	}
	return *oti ? 0 : -1;
}

/* the avcC: SPS and PPS as Annex B into t->ps, the NAL length size into t->lsz */
static int build_ps(struct trk *t, const uint8_t *c, size_t n)
{
	static const uint8_t sc[4] = {0, 0, 0, 1};
	size_t pass, total = 0;

	if (n < 7 || c[0] != 1)
		return -1;
	t->lsz = (c[4] & 3) + 1;
	for (pass = 0; pass < 2; pass++) {
		size_t p = 5, w = 0;
		unsigned list;

		for (list = 0; list < 2; list++) {	/* the SPS list, then the PPS list */
			unsigned cnt, i;

			if (p >= n)
				return -1;
			cnt = list ? c[p] : c[p] & 31;
			p++;
			for (i = 0; i < cnt; i++) {
				size_t l;

				if (p + 2 > n)
					return -1;
				l = (size_t)be(c + p, 2);
				p += 2;
				if (l > n - p)
					return -1;
				if (pass) {
					memcpy(t->ps + w, sc, 4);
					memcpy(t->ps + w + 4, c + p, l);
				}
				w += 4 + l;
				p += l;
			}
		}
		if (!pass) {
			total = w;
			t->ps = malloc(total ? total : 1);
			if (!t->ps)
				return -1;
		}
		t->ps_len = (uint32_t)total;
	}
	return 0;
}

static uint8_t *load_blob(const struct mp4 *m, const struct box *b, size_t max, size_t *n)
{
	size_t len = b->end - b->payload;
	uint8_t *p;

	if (!len || len > max)
		return NULL;
	p = malloc(len);
	if (!p)
		return NULL;
	if (rd_bytes(m, b->payload, len, p)) {
		free(p);
		return NULL;
	}
	*n = len;
	return p;
}

static void fourcc_name(uint32_t type, char out[5])
{
	out[0] = (char)(type >> 24);
	out[1] = (char)(type >> 16);
	out[2] = (char)(type >> 8);
	out[3] = (char)type;
	out[4] = 0;
}

/* the sample entry (the first of stsd): the codec */
static int parse_entry(const struct mp4 *m, const struct box *stsd, struct trk *t)
{
	uint8_t h[8];
	struct box e, c, b;
	uint8_t *blob;
	size_t n = 0;
	uint8_t oti = 0;
	const uint8_t *asc = NULL;
	size_t asc_n = 0, cstart;
	uint32_t type;
	int ver;

	if (rd_in(m, stsd, 4, 4, h) || !be(h, 4))
		return PT_BAD;
	if (box_at(m, stsd->payload + 8, stsd->end, &e) != 1)
		return PT_BAD;
	type = e.type;
	if (t->kind == KIND_VIDEO) {
		switch (type) {
		case T('a', 'v', 'c', '1'):
		case T('a', 'v', 'c', '3'):
			if (e.end - e.start < 86)
				return PT_BAD;
			if (find_box(m, e.start + 86, e.end, T('a', 'v', 'c', 'C'), &c) != 1)
				return PT_BAD;
			blob = load_blob(m, &c, MAX_AVCC, &n);
			if (!blob)
				return PT_BAD;
			if (build_ps(t, blob, n)) {
				free(blob);
				return PT_BAD;
			}
			free(blob);
			t->codec = C_H264;
			return PT_OK;
		case T('e', 'n', 'c', 'v'):
			return PT_ENC;
		case T('h', 'v', 'c', '1'):
		case T('h', 'e', 'v', '1'):
			snprintf(t->why, sizeof t->why, "HEVC video is not supported");
			return PT_UNSUP;
		case T('v', 'p', '0', '9'):
			snprintf(t->why, sizeof t->why, "VP9 video is not supported");
			return PT_UNSUP;
		case T('a', 'v', '0', '1'):
			snprintf(t->why, sizeof t->why, "AV1 video is not supported");
			return PT_UNSUP;
		case T('m', 'p', '4', 'v'):
			snprintf(t->why, sizeof t->why, "MPEG-4 / MPEG-2 video is not supported");
			return PT_UNSUP;
		default:
			fourcc_name(type, (char *)h);
			snprintf(t->why, sizeof t->why, "video codec '%s' is not supported", (char *)h);
			return PT_UNSUP;
		}
	}
	switch (type) {
	case T('m', 'p', '4', 'a'):
		if (e.end - e.start < 18 || rd_bytes(m, e.start + 16, 2, h))
			return PT_BAD;
		ver = (int)be(h, 2);
		if (ver == 0)
			cstart = 36;
		else if (ver == 1)
			cstart = 52;
		else
			cstart = 0;
		if (!cstart) {
			snprintf(t->why, sizeof t->why, "audio entry version %d is not supported", ver);
			return PT_UNSUP;
		}
		if (e.end - e.start < cstart)
			return PT_BAD;
		if (find_box(m, e.start + cstart, e.end, T('e', 's', 'd', 's'), &c) != 1) {
			/* QuickTime: the esds is inside a wave atom (with frma, mp4a, the terminator) */
			if (find_box(m, e.start + cstart, e.end, T('w', 'a', 'v', 'e'), &b) != 1 ||
			    find_box(m, b.payload, b.end, T('e', 's', 'd', 's'), &c) != 1)
				return PT_BAD;
		}
		blob = load_blob(m, &c, MAX_ESDS, &n);
		if (!blob)
			return PT_BAD;
		if (parse_esds(blob, n, &oti, &asc, &asc_n)) {
			free(blob);
			return PT_BAD;
		}
		if (oti == 0x40) {
			if (!asc || asc_adts(asc, asc_n, t->adts)) {
				free(blob);
				snprintf(t->why, sizeof t->why, "AAC config is not supported");
				return PT_UNSUP;
			}
			t->codec = C_AAC;
		} else if (oti == 0x6b || oti == 0x69) {
			t->codec = C_MPA;
		} else {
			snprintf(t->why, sizeof t->why, "audio type 0x%02x is not supported", oti);
			free(blob);
			return PT_UNSUP;
		}
		free(blob);
		return PT_OK;
	case T('a', 'c', '-', '3'):
		t->codec = C_AC3;
		return PT_OK;
	case T('e', 'c', '-', '3'):
		t->codec = C_EAC3;
		return PT_OK;
	case T('e', 'n', 'c', 'a'):
		return PT_ENC;
	default:
		fourcc_name(type, (char *)h);
		snprintf(t->why, sizeof t->why, "audio codec '%s' is not supported", (char *)h);
		return PT_UNSUP;
	}
}

/* the sample tables of stbl (the bounds of each are checked against their boxes) */
static int parse_tables(const struct mp4 *m, const struct box *stbl, struct trk *t)
{
	struct box b;
	uint8_t h[16];
	uint64_t cnt;

	if (find_box(m, stbl->payload, stbl->end, T('s', 't', 't', 's'), &b) != 1 || rd_in(m, &b, 4, 4, h) ||
	    tbl_set(&b, 8, (cnt = be(h, 4)) * 8, &t->stts))
		return -1;
	t->stts.cnt = (uint32_t)cnt;

	if (find_box(m, stbl->payload, stbl->end, T('c', 't', 't', 's'), &b) == 1) {
		if (rd_in(m, &b, 4, 4, h) || tbl_set(&b, 8, (cnt = be(h, 4)) * 8, &t->ctts))
			return -1;
		t->ctts.cnt = (uint32_t)cnt;
		t->has_ctts = 1;
	}
	if (find_box(m, stbl->payload, stbl->end, T('s', 't', 's', 's'), &b) == 1) {
		if (rd_in(m, &b, 4, 4, h) || tbl_set(&b, 8, (cnt = be(h, 4)) * 4, &t->stss))
			return -1;
		t->stss.cnt = (uint32_t)cnt;
		t->has_stss = 1;
	}
	if (find_box(m, stbl->payload, stbl->end, T('s', 't', 's', 'c'), &b) != 1 || rd_in(m, &b, 4, 4, h) ||
	    tbl_set(&b, 8, (cnt = be(h, 4)) * 12, &t->stsc))
		return -1;
	t->stsc.cnt = (uint32_t)cnt;
	if (!t->stsc.cnt)
		return -1;

	if (find_box(m, stbl->payload, stbl->end, T('s', 't', 's', 'z'), &b) == 1) {
		uint64_t fixed, count;

		if (rd_in(m, &b, 4, 8, h))
			return -1;
		fixed = be(h, 4);
		count = be(h + 4, 4);
		if (count > 0xffffffffu)
			return -1;
		t->count = (uint32_t)count;
		if (fixed) {
			t->fixed = (uint32_t)fixed;
		} else if (tbl_set(&b, 12, count * 4, &t->stsz)) {
			return -1;
		}
	} else if (find_box(m, stbl->payload, stbl->end, T('s', 't', 'z', '2'), &b) == 1) {
		uint64_t count, bytes;

		if (rd_in(m, &b, 7, 1, h) || rd_in(m, &b, 8, 4, h + 1))
			return -1;
		t->stz2 = h[0];
		count = be(h + 1, 4);
		if (t->stz2 != 8 && t->stz2 != 16)		/* (4 bits: not supported, the track is ignored) */
			return -1;
		if (count > 0xffffffffu)
			return -1;
		t->count = (uint32_t)count;
		bytes = count * (t->stz2 / 8);
		if (tbl_set(&b, 12, bytes, &t->stsz))
			return -1;
	} else {
		return -1;
	}

	if (find_box(m, stbl->payload, stbl->end, T('s', 't', 'c', 'o'), &b) == 1) {
		t->stco_esz = 4;
	} else if (find_box(m, stbl->payload, stbl->end, T('c', 'o', '6', '4'), &b) == 1) {
		t->stco_esz = 8;
	} else {
		return -1;
	}
	if (rd_in(m, &b, 4, 4, h) || tbl_set(&b, 8, (cnt = be(h, 4)) * t->stco_esz, &t->stco))
		return -1;
	t->stco.cnt = (uint32_t)cnt;
	return 0;
}

/* the total decode time of the track in ticks; -1 when it is not sane (more than 2^40: the 64-bit times below
   could overflow) */
#define MAX_TICKS (((uint64_t)1) << 40)

static int64_t stts_total(const struct mp4 *m, struct trk *t)
{
	uint32_t e, cnt, d;
	uint64_t tot = 0, p;

	for (e = 0; e < t->stts.cnt; e++) {
		if (get_stts(m, t, e, &cnt, &d))
			return -1;
		p = (uint64_t)cnt * d;
		if (p > MAX_TICKS || tot + p > MAX_TICKS)
			return -1;
		tot += p;
	}
	return (int64_t)tot;
}

static int parse_trak(struct mp4 *m, const struct box *trak, uint32_t mvts, struct trk *t)
{
	struct box mdia, mdhd, hdlr, minf, stbl, b, edts, elst;
	uint8_t h[12];
	uint64_t mdur = 0, seg = 0, seg90;
	int64_t media = 0, tot;
	int edit = 0;
	uint32_t htype;

	if (find_box(m, trak->payload, trak->end, T('m', 'd', 'i', 'a'), &mdia) != 1)
		return PT_BAD;
	if (find_box(m, mdia.payload, mdia.end, T('m', 'd', 'h', 'd'), &mdhd) != 1 ||
	    read_time(m, &mdhd, &t->ts, &mdur) || !t->ts)
		return PT_BAD;
	if (find_box(m, mdia.payload, mdia.end, T('h', 'd', 'l', 'r'), &hdlr) != 1 || rd_in(m, &hdlr, 8, 4, h))
		return PT_BAD;
	htype = (uint32_t)be(h, 4);
	if (htype == T('v', 'i', 'd', 'e'))
		t->kind = KIND_VIDEO;
	else if (htype == T('s', 'o', 'u', 'n'))
		t->kind = KIND_AUDIO;
	else
		return PT_SKIP;

	if (find_box(m, mdia.payload, mdia.end, T('m', 'i', 'n', 'f'), &minf) != 1 ||
	    find_box(m, minf.payload, minf.end, T('s', 't', 'b', 'l'), &stbl) != 1)
		return PT_BAD;
	if (find_box(m, stbl.payload, stbl.end, T('s', 't', 's', 'd'), &b) != 1)
		return PT_BAD;
	{
		int r = parse_entry(m, &b, t);

		if (r != PT_OK)
			return r;
	}
	if (parse_tables(m, &stbl, t))
		return PT_BAD;

	if (find_box(m, trak->payload, trak->end, T('e', 'd', 't', 's'), &edts) == 1 &&
	    find_box(m, edts.payload, edts.end, T('e', 'l', 's', 't'), &elst) == 1 &&
	    read_elst(m, &elst, &edit, &seg, &media))
		return PT_BAD;

	tot = stts_total(m, t);
	if (tot < 0)
		return PT_BAD;
	if (!mdur)
		mdur = (uint64_t)tot;
	if (mdur > MAX_TICKS || seg > MAX_TICKS || media > (int64_t)MAX_TICKS || media < -1)
		return PT_BAD;
	seg90 = seg * 90000 / mvts;
	if (edit == 1) {
		t->empty90 = (int64_t)seg90;
		t->dur90 = (int64_t)seg90 + to90((int64_t)mdur, t->ts);
	} else if (edit == 2) {
		int64_t d;

		t->skip = media;
		d = (int64_t)mdur > media ? to90((int64_t)mdur - media, t->ts) : 0;
		if (seg && (int64_t)seg90 < d)
			d = (int64_t)seg90;
		t->dur90 = d;
	} else {
		t->dur90 = to90((int64_t)mdur, t->ts);
	}
	return PT_OK;
}

/* the file: the tracks (first usable video and audio), the cursors on their first samples */
struct tsrc *tsrc_mp4_open(int fd)
{
	struct stat st;
	uint8_t h[8];
	uint32_t sz, ty;
	struct mp4 *m;
	struct box b, moov;
	uint64_t off, mvdur = 0;
	uint32_t mvts = 0;
	int have_moov = 0;
	static char vmsg[80];		/* tsrc_err points here after the return: static */
	int64_t dur = 0;

	tsrc_err = NULL;
	vmsg[0] = 0;
	if (fstat(fd, &st) || st.st_size < 8)
		return NULL;
	if (pread(fd, h, 8, 0) != 8)
		return NULL;
	sz = (uint32_t)be(h, 4);
	ty = (uint32_t)be(h + 4, 4);
	if (sz > 1 && sz < 8)
		return NULL;
	if (ty != T('f', 't', 'y', 'p') && ty != T('m', 'o', 'o', 'v') && ty != T('m', 'd', 'a', 't') &&
	    ty != T('w', 'i', 'd', 'e') && ty != T('f', 'r', 'e', 'e') && ty != T('s', 'k', 'i', 'p'))
		return NULL;

	m = pages_alloc(sizeof *m);
	if (!m) {
		tsrc_err = "out of memory";
		return NULL;
	}
	m->fd = fd;
	m->fsize = (uint64_t)st.st_size;

	for (off = 0; box_at(m, off, m->fsize, &b) == 1; off = b.end) {
		if (b.type == T('m', 'o', 'o', 'f')) {
			tsrc_err = "fragmented MP4 is not supported";
			goto fail;
		}
		if (b.type == T('m', 'o', 'o', 'v') && !have_moov) {
			moov = b;
			have_moov = 1;
		}
	}
	if (!have_moov) {
		tsrc_err = "MP4: no moov atom (incomplete file)";
		goto fail;
	}
	if (find_box(m, moov.payload, moov.end, T('m', 'v', 'e', 'x'), &b) == 1) {
		tsrc_err = "fragmented MP4 is not supported";
		goto fail;
	}
	if (find_box(m, moov.payload, moov.end, T('m', 'v', 'h', 'd'), &b) != 1 || read_time(m, &b, &mvts, &mvdur) ||
	    !mvts) {
		tsrc_err = "MP4: bad mvhd";
		goto fail;
	}

	for (off = moov.payload; box_at(m, off, moov.end, &b) == 1; off = b.end) {
		struct trk *t;
		int res;

		if (b.type != T('t', 'r', 'a', 'k'))
			continue;
		t = calloc(1, sizeof *t);
		if (!t) {
			tsrc_err = "out of memory";
			goto fail;
		}
		res = parse_trak(m, &b, mvts, t);
		if (res == PT_OK && t->kind == KIND_VIDEO && !m->v) {
			m->v = t;
			continue;
		}
		if (res == PT_OK && t->kind == KIND_AUDIO && !m->a) {
			m->a = t;
			continue;
		}
		if (res == PT_ENC) {
			free_trk(t);
			tsrc_err = "encrypted MP4 tracks are not supported";
			goto fail;
		}
		if (res == PT_UNSUP || res == PT_BAD) {
			if (res == PT_UNSUP && t->kind == KIND_VIDEO && !vmsg[0] && t->why[0])
				strcpy(vmsg, t->why);
			fprintf(stderr, "mp4: track ignored: %s\n", t->why[0] ? t->why : "bad sample tables");
		}
		free_trk(t);
	}

	if (!m->v && vmsg[0]) {
		tsrc_err = vmsg;
		goto fail;
	}
	if (!m->v && !m->a) {
		tsrc_err = "MP4: no supported track";
		goto fail;
	}

	m->vtype = m->v ? 0x1b : 0;
	if (m->a)
		m->atype = m->a->codec == C_AAC ? 0x0f : m->a->codec == C_MPA ? 0x03 :
			   m->a->codec == C_AC3 ? 0x81 : 0x87;
	if (m->v && cur_init(m, m->v, 0, &m->v->c))
		m->v->c.n = m->v->count;
	if (m->a && cur_init(m, m->a, 0, &m->a->c))
		m->a->c.n = m->a->count;
	if (m->v)
		trk_norm(m, m->v);
	if (m->a)
		trk_norm(m, m->a);

	if (m->v && m->v->dur90 > dur)
		dur = m->v->dur90;
	if (m->a && m->a->dur90 > dur)
		dur = m->a->dur90;
	m->pub.duration_ms = dur ? dur / 90 : (mvdur < ((uint64_t)1 << 40) ? (int64_t)(mvdur * 1000 / mvts) : -1);
	m->pub.ops = &mp4_ops;
	m->pub.fd = fd;
	m->pub.origin = TSRC_ORIGIN;
	m->pub.name = "mp4";
	m->st = ST_IDLE;
	return &m->pub;

fail:
	free_trk(m->v);
	free_trk(m->a);
	pages_free(m, sizeof *m);
	return NULL;
}
