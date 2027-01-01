/* tskey.h: a recording of a transport stream begins with a key frame.  PAT and PMT go into the file at once; the
 * picture from its first key frame; everything else (sound, subtitles, teletext) from that frame's time on.  Radio,
 * a scrambled picture and a stream in which no key frame shows within TSKEY_WAIT seconds are not held back.
 * PAT and PMT are read only when the section lies in one packet (the usual case). */
#ifndef COMMON_TSKEY_H
#define COMMON_TSKEY_H

#include <stdint.h>
#include <string.h>
#include <time.h>

#define TSKEY_ES	24		/* streams of one programme */
#define TSKEY_WAIT	10		/* seconds */

struct tskey {
	uint16_t pmt, video;		/* PIDs, 0: not known (yet) */
	uint8_t vtype, tables, keyed, all, timed;
	uint8_t nes, open[TSKEY_ES];
	uint16_t es[TSKEY_ES];
	uint64_t pts;			/* of the key frame */
	time_t since;
};

static inline time_t tskey_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

/* pmt: the PID of the programme's table, 0: the first programme of the PAT */
static inline void tskey_init(struct tskey *k, unsigned pmt)
{
	memset(k, 0, sizeof(*k));
	k->pmt = pmt;
	k->since = tskey_now();
}

/* the section that starts in this packet, NULL if it is not whole */
static inline const uint8_t *tskey_section(const uint8_t *p, unsigned at, unsigned table, unsigned *len)
{
	unsigned n;

	if (at >= 188 || at + 1 + p[at] + 3 > 188)
		return 0;
	at += 1 + p[at];
	n = ((p[at + 1] & 0x0F) << 8 | p[at + 2]) + 3;
	if (p[at] != table || n < 12 || at + n > 188)
		return 0;
	*len = n - 4;			/* without the CRC */
	return p + at;
}

static inline void tskey_tables(struct tskey *k, const uint8_t *p, unsigned pid, unsigned at)
{
	const uint8_t *s;
	unsigned len, i;

	if (!pid && !k->pmt && (s = tskey_section(p, at, 0x00, &len))) {
		for (i = 8; i + 4 <= len; i += 4)
			if (s[i] | s[i + 1]) {
				k->pmt = (s[i + 2] & 0x1F) << 8 | s[i + 3];
				break;
			}
	} else if (pid == k->pmt && !k->tables && (s = tskey_section(p, at, 0x02, &len))) {
		for (i = 12 + ((s[10] & 0x0F) << 8 | s[11]); i + 5 <= len; i += 5 + ((s[i + 3] & 0x0F) << 8 | s[i + 4])) {
			unsigned type = s[i], es = (s[i + 1] & 0x1F) << 8 | s[i + 2];

			if (!k->video && (type == 0x01 || type == 0x02 || type == 0x1B || type == 0x24))
				k->video = es, k->vtype = type;
			else if (k->nes < TSKEY_ES)
				k->es[k->nes++] = es;
		}
		k->tables = 1;
		if (!k->video)		/* radio */
			k->all = 1;
	}
}

/* the PTS of the PES packet that starts at p+at, ~0: none */
static inline uint64_t tskey_pts(const uint8_t *p, unsigned at)
{
	if (at + 14 > 188 || p[at] || p[at + 1] || p[at + 2] != 1 || !(p[at + 7] & 0x80))
		return ~0ull;
	p += at + 9;
	return (uint64_t)(p[0] >> 1 & 7) << 30 | p[1] << 22 | (p[2] >> 1) << 15 | p[3] << 7 | p[4] >> 1;
}

static inline int tskey_is_key(const struct tskey *k, const uint8_t *p, unsigned at)
{
	unsigned i, t;

	if ((p[3] & 0x20) && p[4] && (p[5] & 0x40))		/* random_access_indicator */
		return 1;
	if (at + 9 > 188 || p[at] || p[at + 1] || p[at + 2] != 1)
		return 0;
	for (i = at + 9 + p[at + 8]; i + 4 <= 188; i++) {
		if (p[i] || p[i + 1] || p[i + 2] != 1)
			continue;
		t = p[i + 3];
		if (k->vtype == 0x1B) {				/* H.264: SPS or IDR; another slice: no */
			if ((t & 0x1F) == 7 || (t & 0x1F) == 5)
				return 1;
			if ((t & 0x1F) == 1)
				return 0;
		} else if (k->vtype == 0x24) {			/* HEVC: VPS, SPS or IRAP */
			t = t >> 1 & 0x3F;
			if (t == 32 || t == 33 || (t >= 16 && t <= 21))
				return 1;
			if (t < 10)
				return 0;
		} else if (t == 0xB3 || t == 0xB8) {		/* MPEG-2: sequence or group header */
			return 1;
		} else if (t == 0x00) {
			return 0;
		}
	}
	return 0;
}

/* 1: the packet goes into the file */
static inline int tskey_pass(struct tskey *k, const uint8_t *p)
{
	unsigned pid = (p[1] & 0x1F) << 8 | p[2], at = 4, i;
	int start = p[1] & 0x40;

	if (k->all || p[0] != 0x47)
		return 1;
	if (p[3] & 0x20)
		at += 1 + p[4];
	if (!(p[3] & 0x10) || at >= 188)
		at = 188;			/* no payload */
	if (!pid || pid == k->pmt) {
		if (start)
			tskey_tables(k, p, pid, at);
		return 1;
	}
	if (!k->keyed) {
		if (k->video && pid == k->video && ((p[3] & 0xC0) || (start && tskey_is_key(k, p, at)))) {
			if (p[3] & 0xC0) {
				k->all = 1;
			} else {
				uint64_t pts = tskey_pts(p, at);

				k->keyed = 1;
				k->timed = pts != ~0ull;
				k->pts = pts;
			}
			return 1;
		}
		if (tskey_now() - k->since < TSKEY_WAIT)
			return 0;
		k->all = 1;
		return 1;
	}
	if (pid == k->video)
		return 1;
	for (i = 0; i < k->nes && k->es[i] != pid; i++)
		;
	if (i == k->nes || k->open[i])		/* (a PID of its own for the clock, or added later) */
		return 1;
	if (start) {
		uint64_t pts = tskey_pts(p, at);

		/* 33 bits, round: not before the key frame */
		if (pts == ~0ull || !k->timed || !((pts - k->pts) & 1ull << 32))
			k->open[i] = 1;
	}
	if (!k->open[i] && tskey_now() - k->since >= TSKEY_WAIT)
		k->open[i] = 1;
	return k->open[i];
}

#endif
