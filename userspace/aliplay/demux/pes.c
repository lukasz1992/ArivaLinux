/* pes.c: audio PES packets of a demux0 tap, the payload into es_buf[] (the PES loop of tsplay.c's
   audio_main, moved as is). */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "pes.h"

uint64_t pes_ts(const uint8_t *p)
{
	return (uint64_t)((p[0] >> 1) & 7) << 30 | (uint64_t)p[1] << 22 | (uint64_t)(p[2] >> 1) << 15 |
	       (uint64_t)p[3] << 7 | p[4] >> 1;
}

/* the start of an audio PES packet with a time stamp (14 bytes are there) */
static int pes_stamped(const uint8_t *p)
{
	return !p[0] && !p[1] && p[2] == 1 && (p[3] == 0xBD || (p[3] & 0xE0) == 0xC0) && (p[6] & 0xC0) == 0x80 &&
	       (p[7] & 0x80) && p[8] >= 5;
}

int pes_first(const uint8_t *in, size_t n, uint64_t *pts)
{
	for (size_t at = 0; at + 14 <= n; at++)
		if (pes_stamped(in + at)) {
			*pts = pes_ts(in + at + 9);
			return 1;
		}
	return 0;
}

int pes_newest(const uint8_t *in, size_t n, uint64_t *pts)
{
	for (size_t at = n < 14 ? 0 : n - 13; at-- > 0;)
		if (pes_stamped(in + at)) {
			*pts = pes_ts(in + at + 9);
			return 1;
		}
	return 0;
}

size_t pes_scan(const uint8_t *in, size_t in_len, uint8_t *es_buf, size_t *es_n, size_t es_sz,
		     uint64_t *pts, size_t *pts_at, unsigned long *bad_pes, int *full)
{
	size_t at = 0;

	*full = 0;
	while (at + 9 <= in_len) {
		size_t plen, hl, total;

		/* a PES start: start code, audio stream_id (MPEG audio 0xC0..0xDF, private_stream_1 for AC-3 /
		   E-AC-3), the MPEG-2 header marker '10' */
		if (in[at] || in[at + 1] || in[at + 2] != 1 ||
		    (in[at + 3] != 0xBD && (in[at + 3] & 0xE0) != 0xC0) || (in[at + 6] & 0xC0) != 0x80) {
			at++;
			continue;
		}
		plen = (size_t)in[at + 4] << 8 | in[at + 5];
		hl = in[at + 8];
		total = 6 + plen;
		/* unbounded audio PES does not happen in DVB; one larger than es_buf is a false start code in a
		   damaged stream (lost packets): resync, it would never fit */
		if (!plen || plen < 3 + hl || total - 9 - hl > es_sz) {
			at += 3;
			(*bad_pes)++;
			continue;
		}
		if (at + total > in_len)
			break;
		if ((*es_n) + total - 9 - hl > es_sz) {
			*full = 1;		/* es_buf full: the frames make room first (the payload alone always fits) */
			break;
		}
		if ((in[at + 7] & 0x80) && hl >= 5) {
			(*pts) = pes_ts(in + at + 9);
			(*pts_at) = (*es_n);		/* the next frame starting at or after this byte gets it */
		}
		memcpy(es_buf + (*es_n), in + at + 9 + hl, total - 9 - hl);
		(*es_n) += total - 9 - hl;
		at += total;
	}

	return at;
}
