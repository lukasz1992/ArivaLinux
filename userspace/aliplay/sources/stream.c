/* stream.c: a source that is read once, from a pipe or socket (the network: userspace/fetch).  TS packets pass through,
   fragmented MP4 is handed to mp4.c;
   MPEG audio (layer II, III) and AAC (ADTS) become TS as mp3_src.c makes it, the PTS counting the samples.  No seek,
   no duration.  seek(0) gives again what was read before it (the player reads ahead to find the programme).  A read
   waits for data and gives up (end of stream) when the player is stopped. */
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "state.h"
#include "tsrc.h"
#include "tsmux.h"
#include "tsutil.h"
#include "pages.h"

#define RB_SIZE		16384
#define HOLD_SIZE	(64u << 10)
#define PES_CAP		3072		/* a PES: whole frames up to here */

enum kind { K_UNKNOWN, K_TS, K_MPA, K_AAC };

struct netsrc {
	struct tsrc base;
	struct tsmux mux;
	struct tsclock clk;
	int lost;		/* read on further than the hold reaches */
	enum kind kind;
	uint8_t *rb;
	size_t len, pos;		/* valid bytes of rb, the parse position */
	int eof;
	uint64_t pts, frac;		/* of the next audio frame; the remainder of the division */
	uint8_t *hold;			/* what read() has given, until seek(0) */
	size_t held, replay;		/* bytes held; bytes of them given again */
};

/* more bytes into rb: 1, 0 at the end of the stream (or a stop), -1 on an error */
static int more(struct netsrc *s)
{
	if (s->pos) {
		memmove(s->rb, s->rb + s->pos, s->len - s->pos);
		s->len -= s->pos;
		s->pos = 0;
	}
	while (!s->eof && !stop_req) {
		struct pollfd p = { .fd = s->base.fd, .events = POLLIN };
		ssize_t r;

		if (poll(&p, 1, 100) <= 0)
			continue;
		r = read(s->base.fd, s->rb + s->len, RB_SIZE - s->len);
		if (r > 0) {
			s->len += (size_t)r;
			return 1;
		}
		if (r < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (r < 0)
			return -1;
		s->eof = 1;
	}
	return 0;
}

/* an audio frame header at p (7 bytes): its length, its samples and their rate; 0: not one */
static unsigned frame(enum kind k, const uint8_t *p, unsigned *samples, unsigned *rate)
{
	static const uint32_t aac_rate[16] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
					       16000, 12000, 11025, 8000, 7350 };
	static const uint16_t br[5][15] = {
		{ 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 },	/* MPEG-1 layer II */
		{ 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 },	/* MPEG-1 layer III */
		{ 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },	/* MPEG-2 */
	};
	static const uint16_t sr[3] = { 44100, 48000, 32000 };
	unsigned v, layer, bi, si, len, kbps;

	if (p[0] != 0xff)
		return 0;
	if (k == K_AAC) {
		if ((p[1] & 0xf6) != 0xf0)
			return 0;
		len = (p[3] & 3u) << 11 | p[4] << 3 | p[5] >> 5;
		*rate = aac_rate[(p[2] >> 2) & 15];
		*samples = 1024 * ((p[6] & 3u) + 1);
		return len > 7 && *rate ? len : 0;
	}
	v = (p[1] >> 3) & 3;		/* 3 MPEG-1, 2 MPEG-2, 0 MPEG-2.5 */
	layer = (p[1] >> 1) & 3;	/* 2 layer II, 1 layer III */
	bi = p[2] >> 4;
	si = (p[2] >> 2) & 3;
	if ((p[1] & 0xe0) != 0xe0 || v == 1 || layer == 0 || layer == 3 || bi == 0 || bi == 15 || si == 3)
		return 0;
	kbps = br[v != 3 ? 2 : layer == 2 ? 0 : 1][bi];
	*rate = sr[si] >> (v == 3 ? 0 : v == 2 ? 1 : 2);
	*samples = layer == 1 && v != 3 ? 576 : 1152;
	len = *samples / 8 * kbps * 1000 / *rate + ((p[2] >> 1) & 1);
	return len;
}

/* what the stream is: TS by its sync bytes, audio by two frame headers in a row */
static enum kind sniff(const uint8_t *p, size_t n, size_t *at)
{
	for (size_t i = 0; i + 2 * 188 < n && i < 188; i++)
		if (p[i] == 0x47 && p[i + 188] == 0x47 && p[i + 376] == 0x47) {
			*at = i;
			return K_TS;
		}
	for (size_t i = 0; i + 7 <= n; i++)
		for (enum kind k = K_MPA; k <= K_AAC; k++) {
			unsigned smp, rate, l = frame(k, p + i, &smp, &rate), l2;

			if (l && i + l + 7 <= n && (l2 = frame(k, p + i + l, &smp, &rate))) {
				(void)l2;
				*at = i;
				return k;
			}
		}
	return K_UNKNOWN;
}

static ssize_t ts_packets(struct netsrc *s, uint8_t *buf, size_t max)
{
	size_t used = 0;

	for (;;) {
		while (s->len - s->pos >= 188 && used + 188 <= max) {
			/* lost the packet boundary; where the next packet is here already, it has to start right too */
			if (s->rb[s->pos] != 0x47 || (s->len - s->pos > 188 && s->rb[s->pos + 188] != 0x47)) {
				s->pos++;
				continue;
			}
			memcpy(buf + used, s->rb + s->pos, 188);
			used += 188;
			s->pos += 188;
		}
		if (used)
			return (ssize_t)used;
		switch (more(s)) {
		case 0:
			return 0;
		case -1:
			return -1;
		}
	}
}

static ssize_t audio_packets(struct netsrc *s, uint8_t *buf, size_t max)
{
	unsigned type = s->kind == K_AAC ? 0x0f : 0x03;

	for (;;) {
		size_t sum = 0, used = 0;
		uint64_t pts = s->pts, smp_total = 0;
		unsigned smp, rate = 0, r;
		struct tspes p;

		/* the whole frames that are here, up to PES_CAP (one bigger frame goes alone) */
		while (s->len - s->pos >= sum + 7) {
			unsigned l = frame(s->kind, s->rb + s->pos + sum, &smp, &r);

			if (!l) {
				if (sum)
					break;
				s->pos++;	/* not at a frame: search on */
				continue;
			}
			if (s->len - s->pos < sum + l || (sum && (sum + l > PES_CAP || r != rate)))
				break;
			sum += l;
			smp_total += smp;
			rate = r;
		}
		if (!sum) {
			switch (more(s)) {
			case 0:
				return 0;
			case -1:
				return -1;
			}
			continue;
		}
		if (TSPES_ROOM(sum) + 3 * 188 > max) {	/* PSI and PCR come in front */
			errno = EINVAL;
			return -1;
		}
		if (tsclock_psi_due(&s->clk, (int64_t)pts)) {
			used += tsmux_psi(&s->mux, buf + used, 0, type);
			s->clk.psi_sent = 1;
			s->clk.psi_at = (int64_t)pts;
		}
		if (tsclock_pcr_due(&s->clk, (int64_t)pts, 9000)) {
			used += tsmux_pcr(&s->mux, buf + used, pts - 45000);
			s->clk.pcr_sent = 1;
			s->clk.pcr_at = (int64_t)pts;
		}
		if (used + TSPES_ROOM(sum) > max) {
			errno = EINVAL;
			return -1;
		}
		tspes_begin(&p, &s->mux, TSMUX_AUDIO_PID, 0xc0, (int64_t)pts, (int64_t)pts, (uint32_t)sum);
		used += tspes_put(&p, buf + used, s->rb + s->pos, sum);
		used += tspes_end(&p, buf + used);
		s->pos += sum;
		s->frac += smp_total * 90000u;
		s->pts += s->frac / rate;
		s->frac %= rate;
		return (ssize_t)used;
	}
}

static ssize_t stream_read(struct tsrc *t, uint8_t *buf, size_t max)
{
	struct netsrc *s = (struct netsrc *)t;
	ssize_t n;

	if (s->replay < s->held) {
		size_t k = s->held - s->replay;

		if (k > max / 188 * 188)
			k = max / 188 * 188;
		memcpy(buf, s->hold + s->replay, k);
		s->replay += k;
		if (s->replay == s->held) {
			pages_free(s->hold, HOLD_SIZE);
			s->hold = NULL;
			s->held = s->replay = 0;
		}
		return (ssize_t)k;
	}
	n = s->kind == K_TS ? ts_packets(s, buf, max) : audio_packets(s, buf, max);
	if (n > 0 && s->hold) {		/* (replay == held == 0 here: still probing) */
		if (s->held + (size_t)n <= HOLD_SIZE) {
			memcpy(s->hold + s->held, buf, (size_t)n);
			s->held += (size_t)n;
			s->replay = s->held;
		} else {
			pages_free(s->hold, HOLD_SIZE);
			s->hold = NULL;
			s->held = s->replay = 0;
			s->lost = 1;	/* the start cannot be given again */
		}
	}
	return n;
}

static int64_t stream_seek(struct tsrc *t, int64_t ms)
{
	struct netsrc *s = (struct netsrc *)t;

	if (ms || s->lost)
		return -1;
	s->replay = 0;
	return 0;
}

static void stream_close(struct tsrc *t)
{
	struct netsrc *s = (struct netsrc *)t;

	close(s->base.fd);
	pages_free(s->hold, HOLD_SIZE);
	free(s->rb);
	free(s);
}

static const struct tsrc_ops stream_ops = { .read = stream_read, .seek = stream_seek, .close = stream_close };

struct tsrc *tsrc_stream_open(int fd)
{
	struct netsrc *s = calloc(1, sizeof(*s));
	size_t at = 0;

	tsrc_err = NULL;
	if (!s || !(s->rb = malloc(RB_SIZE)) || !(s->hold = pages_alloc(HOLD_SIZE))) {
		tsrc_err = "out of memory";
		goto fail;
	}
	s->base.ops = &stream_ops;
	s->base.fd = fd;
	s->base.duration_ms = -1;
	s->base.origin = TSRC_ORIGIN;
	s->base.name = "stream";
	s->pts = TSRC_ORIGIN;
	while (s->len < 4096 && more(s) > 0)
		;
	/* fragmented MP4 (an init segment first): mp4.c reads it, the bytes taken go with it */
	if (s->len >= 8 && (!memcmp(s->rb + 4, "ftyp", 4) || !memcmp(s->rb + 4, "styp", 4) ||
			    !memcmp(s->rb + 4, "moov", 4))) {
		struct tsrc *f = tsrc_fmp4_open(fd, -1, s->rb, s->len);

		if (f) {
			pages_free(s->hold, HOLD_SIZE);
			free(s->rb);
			free(s);
			return f;
		}
		goto fail;
	}
	s->kind = sniff(s->rb, s->len, &at);
	if (s->kind == K_UNKNOWN) {
		tsrc_err = "unknown stream format";
		goto fail;
	}
	s->pos = at;
	return &s->base;
fail:
	if (s) {
		pages_free(s->hold, HOLD_SIZE);
		free(s->rb);
		free(s);
	}
	return NULL;
}
