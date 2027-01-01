/* ps.c: MPEG-1 / MPEG-2 program stream (.mpg, .vob, .vro) as a remuxing source (tsrc.h).  One video and one audio
   elementary stream are picked (the first ones seen) and written as TS packets (tsmux.h).  Everything is streamed
   through a 32 KiB window: no allocation bigger than that, no big stack arrays, 64-bit file offsets. */
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsmux.h"
#include "pages.h"
#include "tsutil.h"

#define PS_WIN		(32u * 1024)	/* the read window (also the probe block) */
#define PS_CHUNK	1024		/* payload bytes per step */
#define PS_STEP_ROOM	2048		/* read() keeps this much room for one step (a step writes <= 1504 bytes) */
#define PS_SCAN_BYTES	(4u << 20)	/* the open-time scan: streams and video type */
#define PS_PROBE_BYTES	(2u << 20)	/* the video payloads looked at for the video type */
#define PS_PCR_GAP	3600		/* a PCR when it advanced by 40 ms */
#define PS_NONE		(~(uint64_t)0)

/* scan_flags() bits */
#define F_SEQ	1	/* 000001B3: MPEG sequence header */
#define F_EXT	2	/* 000001B5: MPEG sequence extension (MPEG-2) */
#define F_NAL	4	/* H.264 SPS / AUD (nal type 7 / 9) */
#define F_IDR	8	/* H.264 IDR slice (nal type 5) */

enum { PK_PACK = 1, PK_PES };

struct pk {			/* one packet found by walk() */
	int kind;
	unsigned id;		/* stream_id (PES) */
	unsigned sub;		/* private stream 1: the first payload byte (the substream id) */
	uint64_t start;		/* the start code */
	uint64_t pay, end;	/* payload (after the AC-3 substream header), end = PS_NONE: up to the end of the file */
	int has_pts, has_dts;
	int64_t pts, dts;	/* 33-bit time, unwrapped (see u_of) */
};

struct ps {
	struct tsrc base;	/* first: the struct tsrc * is this */
	struct tsmux mux;
	struct tspes pes;	/* the PES being streamed */
	struct {
		int active, begun;
		uint64_t off, end;
		uint16_t pid;
		uint8_t sid;
		uint32_t total;
		int64_t pts, dts;	/* output time, -1: none */
	} cur;

	uint64_t fsize;
	uint64_t wbase;		/* the window: file offset of win[0] */
	size_t wlen;
	int err;		/* errno of a read that failed (0: none): the end then is not the file's */

	uint64_t first_pos;	/* the first pack (after zero padding) */
	uint64_t pos;		/* the walk: where the next packet is looked for */
	uint64_t scr_first;	/* the SCR of the first pack, 33 bit */
	int64_t t0;		/* u of media time 0 */
	int64_t shift;		/* added to the output time (discontinuities) */
	int have_scr;
	int64_t scr_u;		/* the SCR of the last pack, unwrapped */
	int64_t lag;		/* the PTS of the first video PES minus the SCR before it (the PTS leads the SCR) */
	int lag_set;

	unsigned vid_id;	/* the video stream: 0xE0..0xEF, 0 = none */
	int aud_kind;		/* 0 none, 1 MPEG audio (aud_id), 2 AC-3 (private stream 1, aud_sub) */
	unsigned aud_id, aud_sub;
	int vtype, atype;	/* the PMT stream types, 0 = none */

	int done;		/* the end of the file has been reached */
	int pend_psi, pend_pcr;
	struct tsclock clk;	/* the PSI / PCR cadence (clk.pcr_at: the last PCR value) */
	int64_t pend_pcr_val;
	int64_t last_ts;	/* the last PTS / DTS (output time) of a chosen PES, -1: none */
	uint64_t skip;		/* bytes of the next video PES to drop: a seek starts at a key picture inside a PES */
	int aud_wait;		/* after a seek: the audio starts at its first frame (sync word) */

	uint8_t *win;		/* PS_WIN bytes of its own pages: inside the struct it would cross 32 KiB */
};

/* the output time (90 kHz, >= 0) of an unwrapped time u */
static int64_t out_of(const struct ps *s, int64_t u)
{
	int64_t v = TSRC_ORIGIN + (u - s->t0) + s->shift;

	return v < 0 ? 0 : v;
}

/* the unwrapped time of a 33-bit raw time, near the last pack's SCR */
static int64_t u_of(const struct ps *s, uint64_t raw)
{
	if (!s->have_scr)
		return (int64_t)raw;
	return s->scr_u + diff33(raw, (uint64_t)s->scr_u);
}

/* the window: file bytes from off, at least need of them if the file has them.  *av: the bytes from off on in it */
static const uint8_t *win_get(struct ps *s, uint64_t off, size_t need, size_t *av)
{
	size_t have = 0;

	if (off >= s->wbase && off - s->wbase < s->wlen)
		have = s->wlen - (size_t)(off - s->wbase);
	if (have < need) {
		ssize_t r;

		do
			r = pread(s->base.fd, s->win, PS_WIN, (off_t)off);
		while (r < 0 && errno == EINTR);
		if (r < 0)
			s->err = errno;
		s->wbase = off;
		s->wlen = r > 0 ? (size_t)r : 0;
		have = s->wlen;
	}
	if (!have) {
		*av = 0;
		return NULL;
	}
	*av = have;
	return s->win + (off - s->wbase);
}

/* copies up to n bytes at off into dst; the count */
static size_t peek(struct ps *s, uint64_t off, uint8_t *dst, size_t n)
{
	size_t av;
	const uint8_t *w = win_get(s, off, n, &av);

	if (!w)
		return 0;
	if (av > n)
		av = n;
	memcpy(dst, w, av);
	return av;
}

/* the next start code 00 00 01 xx at or after off with minid <= xx <= maxid: its offset (xx in *idp), PS_NONE at the
   end.  Packs: 0xBA..0xBA; the walk: 0xBA..0xFF */
static uint64_t find_start(struct ps *s, uint64_t off, int minid, int maxid, int *idp)
{
	while (off < (1ULL << 62)) {
		size_t av, i;
		const uint8_t *w = win_get(s, off, 4, &av);

		if (!w || av < 4)
			return PS_NONE;
		for (i = 0; i + 3 < av; i++)
			if (w[i] == 0 && w[i + 1] == 0 && w[i + 2] == 1 && w[i + 3] >= minid && w[i + 3] <= maxid) {
				*idp = w[i + 3];
				return off + i;
			}
		off += av - 3;
	}
	return PS_NONE;
}

/* a pack header at h (n bytes): its SCR in *raw, its length; 0 if it is not one (marker bits checked) */
static size_t pack_scr(const uint8_t *h, size_t n, uint64_t *raw)
{
	if (n >= 12 && (h[4] & 0xF0) == 0x20) {			/* MPEG-1 */
		if (!(h[4] & 1) || !(h[6] & 1) || !(h[8] & 1) || !(h[9] & 0x80) || !(h[11] & 1))
			return 0;
		*raw = (uint64_t)((h[4] >> 1) & 7) << 30 | (uint64_t)h[5] << 22 | (uint64_t)((h[6] >> 1) & 0x7f) << 15 |
		       (uint64_t)h[7] << 7 | ((h[8] >> 1) & 0x7f);
		return 12;
	}
	if (n >= 14 && (h[4] & 0xC0) == 0x40) {			/* MPEG-2 */
		if (!(h[4] & 4) || !(h[6] & 4) || !(h[8] & 4) || !(h[9] & 1) || (h[12] & 3) != 3)
			return 0;
		*raw = ((uint64_t)((h[4] >> 3) & 7) << 2 | (h[4] & 3)) << 28 | (uint64_t)h[5] << 20 |
		       (uint64_t)((h[6] >> 3) & 0x1f) << 15 | (uint64_t)(h[6] & 3) << 13 | (uint64_t)h[7] << 5 |
		       ((h[8] >> 3) & 0x1f);
		return 14 + (h[13] & 7);
	}
	return 0;
}

/* stream ids with a PES packet header (the others are skipped by their length) */
static int has_pes_header(unsigned id)
{
	return id == 0xBD || (id >= 0xC0 && id <= 0xEF) || (id >= 0xF3 && id <= 0xF7) || (id >= 0xF9 && id <= 0xFE);
}

/* the PES header at h (n bytes, after the length field): the payload offset in *hlen, the 33-bit times */
static int pes_header(const uint8_t *h, size_t n, size_t *hlen, int *hp, uint64_t *rp, int *hd, uint64_t *rd)
{
	size_t q = 0;

	*hp = *hd = 0;
	if (n < 3)
		return -1;
	if ((h[0] & 0xC0) == 0x80) {				/* MPEG-2 */
		unsigned fl = h[1], hdl = h[2];

		if (3 + (size_t)hdl > n)
			return -1;
		if (fl & 0x80) {
			if (hdl < 5)
				return -1;
			*hp = 1;
			*rp = ts33_at(h + 3);
		}
		if ((fl & 0xC0) == 0xC0) {
			if (hdl < 10)
				return -1;
			*hd = 1;
			*rd = ts33_at(h + 8);
		}
		q = 3 + hdl;
	} else {						/* MPEG-1 */
		while (q < 16 && q < n && h[q] == 0xFF)
			q++;
		if (q < n && (h[q] & 0xC0) == 0x40)
			q += 2;
		if (q < n && (h[q] & 0xF0) == 0x20) {
			if (q + 5 > n)
				return -1;
			*hp = 1;
			*rp = ts33_at(h + q);
			q += 5;
		} else if (q < n && (h[q] & 0xF0) == 0x30) {
			if (q + 10 > n)
				return -1;
			*hp = *hd = 1;
			*rp = ts33_at(h + q);
			*rd = ts33_at(h + q + 5);
			q += 10;
		} else if (q < n && h[q] == 0x0F) {
			q++;
		} else if (q >= n) {
			return -1;
		}
	}
	if (q > n)
		return -1;
	*hlen = q;
	return 0;
}

static void pack_update(struct ps *s, uint64_t raw)
{
	int64_t u;

	if (!s->have_scr) {
		s->have_scr = 1;
		s->scr_u = (int64_t)raw;
		return;
	}
	u = s->scr_u + diff33(raw, (uint64_t)s->scr_u);
	if (u - s->scr_u > 180000 || s->scr_u - u > 180000) {
		/* a discontinuity (a splice): the output goes on from where it was, 40 ms after the last PTS / DTS (the new
		   SCR is the PTS less the lead) */
		int64_t next = s->last_ts >= 0 ? s->last_ts + 3600 - s->lag : out_of(s, s->scr_u) + 3600;

		s->shift += next - out_of(s, u);
	}
	s->scr_u = u;
}

/* the next packet: a pack header (PK_PACK, the SCR is taken) or a PES packet (PK_PES, payload and times in *k).
   Other packets are skipped.  0 at the end of the file */
static int walk(struct ps *s, struct pk *k)
{
	for (;;) {
		uint8_t h[300];
		uint64_t p, pay, end;
		size_t n, hl, len;
		int id, hp, hd;
		uint64_t rp = 0, rd = 0;

		p = find_start(s, s->pos, 0xBA, 0xFF, &id);
		if (p == PS_NONE)
			return 0;
		s->pos = p + 4;
		n = peek(s, p, h, sizeof h);
		if (n < 6)
			continue;
		if (id == 0xBA) {
			uint64_t raw;
			size_t m = pack_scr(h, n, &raw);

			if (!m)
				continue;
			s->pos = p + m;
			pack_update(s, raw);
			k->kind = PK_PACK;
			k->start = p;
			return 1;
		}
		len = rd16be(h + 4);
		if (!has_pes_header((unsigned)id)) {		/* system and program stream maps, padding, private 2, ... */
			s->pos = p + 6 + len;
			continue;
		}
		if (pes_header(h + 6, n - 6, &hl, &hp, &rp, &hd, &rd) < 0) {
			continue;
		}
		pay = p + 6 + hl;
		if (len == 0) {
			/* unbounded (video): up to the next pack / PES start code */
			int next;

			end = find_start(s, pay, 0xBA, 0xFF, &next);
		} else {
			end = p + 6 + len;
			if (end < pay)
				end = pay;
		}
		k->sub = 0;
		if (id == 0xBD && pay < end) {
			uint8_t sb;

			if (peek(s, pay, &sb, 1) == 1) {
				k->sub = sb;
				if (sb >= 0x80 && sb <= 0x87) {		/* AC-3: the 4-byte substream header goes */
					pay = end - pay >= 4 ? pay + 4 : end;
				}
			}
		}
		s->pos = end;
		k->kind = PK_PES;
		k->id = (unsigned)id;
		k->start = p;
		k->pay = pay;
		k->end = end;
		k->has_pts = hp;
		k->has_dts = hd;
		k->pts = hp ? u_of(s, rp) : 0;
		k->dts = hd ? u_of(s, rd) : 0;
		return 1;
	}
}

static int is_video(const struct ps *s, const struct pk *k)
{
	return s->vid_id && k->id == s->vid_id;
}

static int is_audio(const struct ps *s, const struct pk *k)
{
	return s->aud_kind == 1 ? k->id == s->aud_id : s->aud_kind == 2 && k->id == 0xBD && k->sub == s->aud_sub;
}

/* the start code flags of a payload (F_*) */
static unsigned scan_flags(struct ps *s, uint64_t off, uint64_t end)
{
	unsigned f = 0;
	uint32_t acc = 0;

	while (off < end) {
		size_t av, i;
		const uint8_t *w = win_get(s, off, 1, &av);

		if (!w)
			break;
		if (av > end - off)
			av = (size_t)(end - off);
		for (i = 0; i < av; i++) {
			acc = acc << 8 | w[i];
			if ((acc >> 8) == 1) {
				uint8_t c = (uint8_t)acc;

				if (c == 0xB3)
					f |= F_SEQ;
				else if (c == 0xB5)
					f |= F_EXT;
				else if (!(c & 0x80)) {
					if ((c & 0x1f) == 7 || (c & 0x1f) == 9)
						f |= F_NAL;
					else if ((c & 0x1f) == 5)
						f |= F_IDR;
				}
			}
		}
		off += av;
	}
	return f;
}

/* the start of the first key picture in a video payload: an MPEG sequence header (it is not always at the start of
   the PES: ffmpeg puts the tail of the previous picture first); for H.264 the last AUD / SPS before an IDR slice */
static int key_pos(struct ps *s, uint64_t pay, uint64_t end, uint64_t *out)
{
	uint32_t acc = 0;
	uint64_t off = pay, hdr = PS_NONE;

	while (off < end) {
		size_t av, i;
		const uint8_t *w = win_get(s, off, 1, &av);

		if (!w)
			break;
		if (av > end - off)
			av = (size_t)(end - off);
		for (i = 0; i < av; i++) {
			uint8_t c;

			acc = acc << 8 | w[i];
			if ((acc >> 8) != 1)
				continue;
			c = (uint8_t)acc;
			if (s->vtype == 0x1b) {
				if (c & 0x80)
					continue;
				if ((c & 0x1f) == 7 || (c & 0x1f) == 9)
					hdr = off + i - 3;
				else if ((c & 0x1f) == 5) {
					*out = hdr != PS_NONE ? hdr : off + i - 3;
					return 1;
				}
			} else if (c == 0xB3) {
				*out = off + i - 3;
				return 1;
			}
		}
		off += av;
	}
	return 0;
}

/* the offset of the first audio frame sync word (MPEG audio, AC-3) in a payload */
static int audio_sync(struct ps *s, uint64_t pay, uint64_t end, uint64_t *out)
{
	uint64_t off;

	for (off = pay; off + 1 < end; off++) {
		uint8_t b[4];
		size_t n = peek(s, off, b, sizeof b);
		int ok;

		if (n < 2)
			return 0;
		if (s->aud_kind == 1) {		/* sync, layer, bitrate index (not free / bad), sampling index (not reserved) */
			static const uint16_t br[16] = { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 };
			static const uint32_t sr[4] = { 44100, 48000, 32000, 0 };
			uint32_t flen;
			uint8_t nx[2];

			ok = n == 4 && b[0] == 0xFF && (b[1] & 0xE0) == 0xE0 && (b[1] & 0x06) && br[b[2] >> 4] &&
			     ((b[2] >> 2) & 3) != 3;
			/* MPEG-1 layer II: the next frame starts one frame later, when that is still in this payload */
			if (ok && (b[1] & 0x08) && ((b[1] >> 1) & 3) == 2) {
				flen = 144000 * br[b[2] >> 4] / sr[(b[2] >> 2) & 3] + ((b[2] >> 1) & 1);
				if (off + flen + 2 <= end && peek(s, off + flen, nx, 2) == 2)
					ok = nx[0] == 0xFF && (nx[1] & 0xE0) == 0xE0;
			}
		} else {
			ok = b[0] == 0x0B && b[1] == 0x77;
		}
		if (ok) {
			*out = off;
			return 1;
		}
	}
	return 0;
}

/* the chosen PES packet: its PAT / PMT, PCR and the packet itself are queued (step() writes them in order) */
static void stage(struct ps *s, const struct pk *k)
{
	int video = is_video(s, k), audio = is_audio(s, k);
	int64_t pts = -1, dts = -1, cand, d;

	if (!video && !audio)
		return;
	if (audio && (k->end == PS_NONE || k->end <= k->pay))
		return;
	if (k->has_pts)
		pts = out_of(s, k->pts);
	if (k->has_dts)
		dts = out_of(s, k->dts);
	cand = out_of(s, s->scr_u);
	if (tsclock_psi_due(&s->clk, cand))
		s->pend_psi = 1;
	/* PCR: the SCR, kept within [DTS - 0.5 s, DTS] of the data it precedes (the SCR of some files lags the DTS
	   by more than that at the start: the PCR then follows the DTS, as tsrc.h says); never back */
	d = dts >= 0 ? dts : pts;
	if (d >= 0)
		s->last_ts = d;
	else
		d = s->last_ts;
	if (d >= 0) {
		if (cand > d)
			cand = d;
		if (cand < d - 45000)
			cand = d - 45000;
	}
	if (cand < s->clk.pcr_at)
		cand = s->clk.pcr_at;
	if (tsclock_pcr_due(&s->clk, cand, PS_PCR_GAP)) {
		s->pend_pcr = 1;
		s->pend_pcr_val = cand;
	}
	s->cur.active = 1;
	s->cur.begun = 0;
	s->cur.off = k->pay;
	s->cur.end = k->end;
	s->cur.pid = video ? TSMUX_VIDEO_PID : TSMUX_AUDIO_PID;
	s->cur.sid = video ? 0xE0 : 0xC0;
	s->cur.total = video || k->end - k->pay > 65500 ? 0 : (uint32_t)(k->end - k->pay);
	s->cur.pts = pts;
	s->cur.dts = dts;
}

/* up to PS_CHUNK payload bytes of the current PES (its end: the PES packet is closed) */
static size_t stream_chunk(struct ps *s, uint8_t *out)
{
	size_t av;

	if (s->cur.off < s->cur.end) {
		const uint8_t *w = win_get(s, s->cur.off, 1, &av);

		if (w) {
			size_t chunk = av < PS_CHUNK ? av : PS_CHUNK;

			if (s->cur.end - s->cur.off < chunk)
				chunk = (size_t)(s->cur.end - s->cur.off);
			s->cur.off += chunk;
			return tspes_put(&s->pes, out, w, chunk);
		}
	}
	s->cur.active = 0;
	return tspes_end(&s->pes, out);
}

/* one step of read(): writes at most PS_STEP_ROOM - 1 bytes (PAT + PMT, PCR, a PES chunk), or only walks */
static size_t step(struct ps *s, uint8_t *out)
{
	struct pk k;

	if (s->pend_psi) {
		s->pend_psi = 0;
		s->clk.psi_sent = 1;
		s->clk.psi_at = out_of(s, s->scr_u);
		return tsmux_psi(&s->mux, out, (unsigned)s->vtype, (unsigned)s->atype);
	}
	if (s->pend_pcr) {
		s->pend_pcr = 0;
		s->clk.pcr_sent = 1;
		s->clk.pcr_at = s->pend_pcr_val;
		return tsmux_pcr(&s->mux, out, (uint64_t)s->pend_pcr_val);
	}
	if (s->cur.active) {
		if (!s->cur.begun) {
			tspes_begin(&s->pes, &s->mux, s->cur.pid, s->cur.sid, s->cur.pts, s->cur.dts, s->cur.total);
			s->cur.begun = 1;
		}
		return stream_chunk(s, out);
	}
	if (!walk(s, &k)) {
		s->done = 1;
		return 0;
	}
	if (k.kind == PK_PES) {
		if (s->skip && is_video(s, &k)) {
			k.pay += s->skip;
			s->skip = 0;
		}
		if (s->aud_wait && is_audio(s, &k)) {
			uint64_t o;

			if (!audio_sync(s, k.pay, k.end, &o))
				return 0;		/* no frame start in it: the next one */
			if (o != k.pay)			/* its PTS is the one of the frame before: none */
				k.has_pts = k.has_dts = 0;
			k.pay = o;
			s->aud_wait = 0;
		}
		stage(s, &k);
	}
	return 0;
}

static ssize_t ps_read(struct tsrc *base, uint8_t *buf, size_t max)
{
	struct ps *s = (struct ps *)base;
	size_t o = 0;

	if (max < PS_STEP_ROOM) {
		errno = EINVAL;
		return -1;
	}
	while (!s->done && max - o >= PS_STEP_ROOM)
		o += step(s, buf + o);
	if (!o && s->err) {		/* what was read before the error has been given out */
		errno = s->err;
		return -1;
	}
	return (ssize_t)o;
}

static void restart_output(struct ps *s)
{
	s->cur.active = 0;
	s->done = 0;
	s->err = 0;
	s->pend_psi = 1;
	s->pend_pcr = 0;		/* (a PCR still pending would be the old position: the first one after the seek is the new) */
	memset(&s->clk, 0, sizeof s->clk);
	s->last_ts = -1;
	s->skip = 0;
	s->aud_wait = 0;
}

/* the pack header at p: its SCR relative to the first pack (*rel), 0 if there is none */
static int pack_rel(struct ps *s, uint64_t p, int64_t *rel)
{
	uint8_t h[14] = { 0 };
	uint64_t raw;

	if (peek(s, p, h, sizeof h) < 12 || !pack_scr(h, sizeof h, &raw))
		return 0;
	*rel = diff33(raw, s->scr_first);
	return 1;
}

static int64_t ps_seek(struct tsrc *base, int64_t ms)
{
	struct ps *s = (struct ps *)base;
	struct pk k;
	uint64_t lo = 0, hi = s->fsize, lo_pack = PS_NONE, p, pos0 = s->pos, key = 0;
	int have0 = s->have_scr, found = 0, vid = 0;
	int64_t scr_u0 = s->scr_u, shift0 = s->shift, tgt, lo_rel = 0, ret;
	int iter;

	if (ms <= 0) {
		s->pos = s->first_pos;
		s->have_scr = 0;
		s->shift = 0;
		restart_output(s);
		return 0;
	}
	/* the pack whose SCR is the last one before the target (bisection on the byte offset) */
	tgt = (s->t0 - (int64_t)s->scr_first) + ms * 90 - s->shift - s->lag;
	for (iter = 0; iter < 48 && hi > lo && hi - lo > 2 * PS_WIN; iter++) {
		uint64_t mid = lo + (hi - lo) / 2;
		int64_t rel;
		int id;

		p = find_start(s, mid, 0xBA, 0xBA, &id);
		if (p == PS_NONE || p >= hi) {
			hi = mid;
			continue;
		}
		if (!pack_rel(s, p, &rel)) {
			lo = p + 4;
			continue;
		}
		if (rel < tgt) {
			lo = p + 4;
			lo_pack = p;
			lo_rel = rel;
		} else {
			hi = p;
		}
	}
	/* from there: the first video PES with a key frame (a sequence header / an IDR for H.264) */
	s->pos = lo_pack != PS_NONE ? lo_pack : s->first_pos;
	s->have_scr = 1;
	s->scr_u = (int64_t)s->scr_first + (lo_pack != PS_NONE ? lo_rel : 0);
	while (walk(s, &k)) {
		if (k.kind != PK_PES)
			continue;
		if (is_video(s, &k)) {
			if (key_pos(s, k.pay, k.end, &key)) {
				found = vid = 1;
				break;
			}
		} else if (!s->vid_id && is_audio(s, &k) && k.has_pts &&
			   out_of(s, k.pts) >= TSRC_ORIGIN + ms * 90) {
			found = 1;
			break;
		}
	}
	if (!found) {
		s->pos = pos0;
		s->have_scr = have0;
		s->scr_u = scr_u0;
		s->shift = shift0;
		return -1;
	}
	s->pos = k.start;
	restart_output(s);
	s->skip = vid ? key - k.pay : 0;
	s->aud_wait = 1;
	ret = (out_of(s, k.has_pts ? k.pts : k.has_dts ? k.dts : s->scr_u) - TSRC_ORIGIN) / 90;
	return ret < 0 ? 0 : ret;
}

static void ps_close(struct tsrc *base)
{
	struct ps *s = (struct ps *)base;

	close(s->base.fd);
	pages_free(s->win, PS_WIN);
	free(s);
}

static const struct tsrc_ops ps_ops = { .read = ps_read, .seek = ps_seek, .close = ps_close };	/* no programme / update */

/* the duration: the last pack's SCR of the last 2 MB minus the first one */
static void ps_duration(struct ps *s)
{
	uint64_t p = s->fsize > (2u << 20) ? s->fsize - (2u << 20) : 0, last = PS_NONE;
	int id;

	s->base.duration_ms = -1;
	for (;;) {
		uint8_t h[14] = { 0 };
		uint64_t raw;

		p = find_start(s, p, 0xBA, 0xBA, &id);
		if (p == PS_NONE)
			break;
		if (peek(s, p, h, sizeof h) >= 12 && pack_scr(h, sizeof h, &raw))
			last = raw;
		p += 4;
	}
	if (last != PS_NONE) {
		int64_t d = diff33(last, s->scr_first);

		if (d >= 0)
			s->base.duration_ms = d / 90;
	}
}

struct tsrc *tsrc_ps_open(int fd)
{
	struct ps *s;
	struct stat st;
	struct pk k;
	size_t n, p;
	unsigned vflags = 0;
	int have_first = 0;
	int64_t t0min = 0;

	tsrc_err = NULL;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
		return NULL;
	s = calloc(1, sizeof *s);
	if (s && !(s->win = pages_alloc(PS_WIN))) {
		free(s);
		s = NULL;
	}
	if (!s) {
		tsrc_err = "out of memory";
		return NULL;
	}
	/* the signature: the first 4 KB start with 00 00 01 BA (after zero padding) */
	{
		ssize_t r = pread(fd, s->win, 4096, 0);

		n = r > 0 ? (size_t)r : 0;
	}
	for (p = 0; p < n && s->win[p] == 0; p++)
		;
	if (p < 2 || p + 1 >= n || s->win[p] != 1 || s->win[p + 1] != 0xBA) {
		pages_free(s->win, PS_WIN);
		free(s);
		return NULL;
	}
	s->base.fd = fd;
	s->fsize = (uint64_t)st.st_size;
	s->wbase = 0;
	s->wlen = n;
	s->first_pos = s->pos = p - 2;

	/* the streams: the first video and the first audio in the first 4 MB */
	while (s->pos < PS_SCAN_BYTES && walk(s, &k)) {
		if (k.kind == PK_PACK) {
			if (!have_first) {
				s->scr_first = (uint64_t)s->scr_u;
				t0min = s->scr_u;
				have_first = 1;
			}
			continue;
		}
		if (k.id >= 0xE0 && k.id <= 0xEF && !s->vid_id)
			s->vid_id = k.id;
		if (!s->aud_kind) {
			if (k.id >= 0xC0 && k.id <= 0xDF) {
				s->aud_kind = 1;
				s->aud_id = k.id;
			} else if (k.id == 0xBD && k.sub >= 0x80 && k.sub <= 0x87) {
				s->aud_kind = 2;
				s->aud_sub = k.sub;
			}
		}
		if (is_video(s, &k) && k.pay < PS_PROBE_BYTES)
			vflags |= scan_flags(s, k.pay, k.end);
		if (is_video(s, &k) && k.has_pts && !s->lag_set) {
			s->lag = k.pts - s->scr_u;
			s->lag_set = 1;
		}
		if (is_video(s, &k) || is_audio(s, &k)) {
			if (k.has_pts && k.pts < t0min)
				t0min = k.pts;
			if (k.has_dts && k.dts < t0min)
				t0min = k.dts;
		}
	}
	if (!have_first || (!s->vid_id && !s->aud_kind)) {
		tsrc_err = "no MPEG video or audio in the stream";
		pages_free(s->win, PS_WIN);
		free(s);
		return NULL;
	}
	if (s->vid_id) {
		if (!(vflags & F_SEQ) && (vflags & F_NAL))
			s->vtype = 0x1b;
		else if (vflags & F_SEQ)
			s->vtype = vflags & F_EXT ? 0x02 : 0x01;
		else
			s->vtype = 0x02;
	}
	s->atype = s->aud_kind == 1 ? 0x03 : s->aud_kind == 2 ? 0x81 : 0;

	/* the time base, and the walk back to the start */
	s->t0 = t0min;
	s->have_scr = 0;
	s->shift = 0;
	s->pos = s->first_pos;
	restart_output(s);
	ps_duration(s);
	s->base.ops = &ps_ops;
	s->base.origin = TSRC_ORIGIN;
	s->base.name = "ps";
	return &s->base;
}
