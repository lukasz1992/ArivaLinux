/* bitread.h: the MSB-first bit reader of the video header parsers (avc.c: SPS / PPS / slice header / SEI, m2vplay.c:
   the MPEG-1/2 sequence, extension and picture headers).  Bits past the end read as zeros and set err (the parsers
   check err, or a range check of the value that came out of the zeros). */
#ifndef ALIPLAY_SINKS_VIDEO_BITREAD_H
#define ALIPLAY_SINKS_VIDEO_BITREAD_H

#include <stddef.h>
#include <stdint.h>

struct bitrd {
	const uint8_t *p;
	size_t len;			/* bytes */
	size_t bit;			/* the position, in bits from p */
	int err;			/* a read went past len */
	int bad;			/* an invalid Exp-Golomb code was read (avc.c ue()): the header is broken */
};

/* n bits (0..32) */
static inline unsigned int bitrd_get(struct bitrd *b, int n)
{
	unsigned int v = 0;

	while (n > 0) {
		size_t byte = b->bit >> 3;
		int have = 8 - (int)(b->bit & 7), take = n < have ? n : have;

		if (byte < b->len)
			v = v << take | ((b->p[byte] >> (have - take)) & ((1u << take) - 1));
		else {
			v <<= take;
			b->err = 1;
		}
		b->bit += (size_t)take;
		n -= take;
	}
	return v;
}

#endif
