/*
 * ts.c - MPEG-TS packet helpers of pvrd (see ts.h).  No state here: the caller keeps the counters.
 */
#include "ts.h"

int ts_payload(const uint8_t *p)
{
	unsigned afc = (p[3] >> 4) & 3, off = 4;

	if (!(afc & 1))
		return -1;
	if (afc & 2) {
		if (p[4] > TS_PKT - 5)
			return -1;
		off = 5u + p[4];
	}
	return off < TS_PKT ? (int)off : -1;
}

unsigned ts_cc_check(uint8_t *cc, const uint8_t *p)
{
	unsigned pid = ts_pid(p), now = p[3] & 15, last, exp;
	int discont;

	if (pid == TS_NULL_PID || ts_payload(p) < 0)	/* no payload: the counter does not move */
		return 0;
	last = cc[pid];
	discont = (p[3] & 0x20) && p[4] > 0 && (p[5] & 0x80);
	cc[pid] = (uint8_t)now;
	if (last == 0xFF || discont || now == last)
		return 0;
	exp = (last + 1) & 15;
	return now == exp ? 0 : (now - exp) & 15;
}

/* the section of a PUSI packet: returns its offset, or -1 when it does not fit or the table is not table_id */
static int section(const uint8_t *p, unsigned table_id, int *len)
{
	int off, sec, n;

	if (!ts_pusi(p) || (off = ts_payload(p)) < 0)
		return -1;
	sec = off + 1 + p[off];
	if (sec + 8 > TS_PKT || p[sec] != table_id)
		return -1;
	n = ((p[sec + 1] & 0x0F) << 8) | p[sec + 2];
	if (n < 9 || sec + 3 + n > TS_PKT)
		return -1;
	*len = n;
	return sec;
}

int ts_pat(const uint8_t *p, uint16_t *pmt, int max)
{
	int len, sec, q, end, n = 0;

	if ((sec = section(p, 0x00, &len)) < 0)
		return -1;
	end = sec + 3 + len - 4;			/* the CRC is the last 4 bytes */
	for (q = sec + 8; q + 4 <= end; q += 4) {
		unsigned prog = (p[q] << 8) | p[q + 1];

		if (prog && n < max)
			pmt[n++] = (uint16_t)(((p[q + 2] & 0x1F) << 8) | p[q + 3]);
	}
	return n;
}

int ts_pmt(const uint8_t *p, uint16_t *pcr)
{
	int len, sec;

	if ((sec = section(p, 0x02, &len)) < 0 || len < 13)
		return 0;
	*pcr = (uint16_t)(((p[sec + 8] & 0x1F) << 8) | p[sec + 9]);
	return 1;
}
