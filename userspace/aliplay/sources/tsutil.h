/* tsutil.h: small helpers shared by the sources (private to sources/, not part of the interface in tsrc.h).  Static
   inline on purpose: the sources are built PIC (-fPIE), where a call to a function in another object costs more than
   the expression it replaces. */
#ifndef ALIPLAY_SOURCES_TSUTIL_H
#define ALIPLAY_SOURCES_TSUTIL_H

#include <stdint.h>

#define TSRC_ORIGIN	90000		/* the 90 kHz time of media time 0 of the remuxing sources (tsrc.h) */
#define TS33_MASK	0x1ffffffffULL	/* the 33-bit clock of PTS, DTS and PCR */

/* 2 / 4 bytes big endian and little endian at p */
static inline uint32_t rd16be(const uint8_t *p)
{
	return (uint32_t)p[0] << 8 | p[1];
}

static inline uint32_t rd32be(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline uint32_t rd16le(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t rd32le(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* the 33-bit time of a 5-byte PTS / DTS / SCR field (its marker bits are not checked) */
static inline uint64_t ts33_at(const uint8_t *p)
{
	return (uint64_t)((p[0] >> 1) & 7) << 30 | (uint64_t)p[1] << 22 | (uint64_t)((p[2] >> 1) & 0x7f) << 15 |
	       (uint64_t)p[3] << 7 | ((p[4] >> 1) & 0x7f);
}

/* a - b on the 33-bit clock, signed: in [-2^32, 2^32) ticks (about 13 hours either way) */
static inline int64_t diff33(uint64_t a, uint64_t b)
{
	return (int64_t)(((a - b) & TS33_MASK) << 31) >> 31;
}

#endif
