/* ts.h: MPEG-TS helpers for pvrd: packet fields, the continuity counter check, PAT and PMT parsers.
 * PAT and PMT are parsed only when the whole section lies in one packet (the usual case for both). */
#ifndef PVRD_TS_H
#define PVRD_TS_H

#include <stdint.h>

#define TS_PKT		188
#define TS_PIDS		8192
#define TS_PAT_PID	0x0000
#define TS_NULL_PID	0x1FFF

static inline unsigned ts_pid(const uint8_t *p)
{
	return ((p[1] & 0x1F) << 8) | p[2];
}

static inline int ts_pusi(const uint8_t *p)
{
	return (p[1] & 0x40) != 0;
}

/* offset of the payload in the packet, -1 when there is none (adaptation field only, or bad length) */
int ts_payload(const uint8_t *p);

/* cc[]: the last continuity counter per PID, 0xFF = none seen yet.  Returns the number of packets the counter says
 * are missing (0 when the packet follows on, repeats, or starts after a discontinuity indicator). */
unsigned ts_cc_check(uint8_t *cc, const uint8_t *p);

/* PAT: the PMT PIDs (program_number != 0) into pmt[], at most max.  Returns their number, -1 when p is no PAT. */
int ts_pat(const uint8_t *p, uint16_t *pmt, int max);

/* PMT: returns 1 when p holds a PMT section and sets *pcr to its PCR PID (0x1FFF: none), 0 otherwise. */
int ts_pmt(const uint8_t *p, uint16_t *pcr);

#endif
