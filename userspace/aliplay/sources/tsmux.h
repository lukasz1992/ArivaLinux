/* tsmux.h: what a remuxing source (tsrc.h) needs to write TS: PAT / PMT, PES packets (streamed: a frame of any
   size goes out in pieces), PCR packets.  The PIDs are fixed. */
#ifndef ALIPLAY_SOURCES_TSMUX_H
#define ALIPLAY_SOURCES_TSMUX_H

#include <stddef.h>
#include <stdint.h>

#define TSMUX_PMT_PID	0x100
#define TSMUX_VIDEO_PID	0x101
#define TSMUX_AUDIO_PID	0x102
#define TSMUX_PCR_PID	0x103

struct tsmux {
	uint8_t cc[5];			/* continuity counters: PAT, PMT, video, audio, PCR (private) */
};

/* PAT + PMT (two packets, 376 bytes) into out.  vtype / atype: the stream types, 0 = no such stream.  The PCR PID is
   TSMUX_PCR_PID.  Returns 376. */
size_t tsmux_psi(struct tsmux *m, uint8_t *out, unsigned int vtype, unsigned int atype);
/* one packet (188 bytes) with a PCR (90 kHz, 33 bits; the 27 MHz extension is 0) on TSMUX_PCR_PID; returns 188 */
size_t tsmux_pcr(struct tsmux *m, uint8_t *out, uint64_t pcr);

/* One PES packet, written in pieces.  Set it up with tspes_begin, give the payload to tspes_put (any number of times,
   any sizes), end with tspes_end.  Output goes to the caller's buffer in whole TS packets. */
struct tspes {
	struct tsmux *m;
	uint8_t *cc;			/* the PID's counter */
	uint16_t pid;
	uint8_t hold[184];		/* the payload of the packet being filled */
	unsigned int held;
	int first;			/* the next packet starts the PES (PUSI) */
};
/* pid: TSMUX_VIDEO_PID or TSMUX_AUDIO_PID.  stream_id: 0xE0 video, 0xC0 audio (0xBD for AC-3 / PCM is not needed:
   the demux filters by PID).  pts / dts: 90 kHz, < 0: none (dts >= 0 needs a pts).  total: the payload size when it
   is known and < 65500 (a sized PES), else 0 (an unbounded PES: video only).  The header is written into hold: nothing
   goes out before tspes_put. */
void tspes_begin(struct tspes *p, struct tsmux *m, uint16_t pid, uint8_t stream_id, int64_t pts, int64_t dts,
		 uint32_t total);
/* the output for `len` payload bytes is at most TSPES_ROOM(len) bytes */
#define TSPES_ROOM(len) ((((size_t)(len) + 184 + 32) / 184 + 1) * 188)
size_t tspes_put(struct tspes *p, uint8_t *out, const uint8_t *data, size_t len);
/* the rest of the payload, padded with adaptation field stuffing; at most 188 bytes (0 when nothing is held) */
size_t tspes_end(struct tspes *p, uint8_t *out);

/* The PSI / PCR cadence of a remuxer, on its output clock (90 kHz): PAT + PMT about every 500 ms, a PCR when it is due
   (the PCR value is never less than the last one).  A new output (a seek) starts from zeros: both due. */
struct tsclock {
	int psi_sent, pcr_sent;
	int64_t psi_at, pcr_at;		/* the clock of the last PSI / PCR (the PCR's value) */
};
#define TSMUX_PSI_GAP	45000		/* 500 ms */
static inline int tsclock_psi_due(const struct tsclock *c, int64_t t)
{
	return !c->psi_sent || t - c->psi_at >= TSMUX_PSI_GAP;
}
static inline int tsclock_pcr_due(const struct tsclock *c, int64_t pcr, int64_t gap)
{
	return !c->pcr_sent || pcr - c->pcr_at >= gap;
}

#endif
