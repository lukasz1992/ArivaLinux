/* ts.c: transport stream PSI: the PAT and PMT of the programme, its PIDs (tsplay.c). */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "state.h"
#include "ts.h"

uint16_t pid_of(const uint8_t *p) { return ((p[1] & 0x1f) << 8) | p[2]; }

int pusi(const uint8_t *p) { return !!(p[1] & 0x40); }

/* the payload of a packet, *len its bytes; NULL when there is none (adaptation field only, or a length past the
   packet) */
const uint8_t *body(const uint8_t *p, unsigned int *len)
{
	int afc = (p[3] >> 4) & 3;	/* 2 or 3 = adaptation field present, 1 or 3 = payload */
	unsigned int off = 4;

	if (!(afc & 1))
		return NULL;
	if (afc == 3) {
		if (p[4] > TS - 4 - 2)	/* (182: one byte of payload is left) */
			return NULL;
		off += 1u + p[4];
	}
	*len = TS - off;
	return p + off;
}

/* one PSI packet into the section being collected: 1 when s->buf holds a whole section (s->len bytes, its
   section_length checked), 0 while it is not complete or the packet is not usable.  A section spread over several
   packets is put together; a lost packet (continuity counter) drops it until the next section start. */
int psi_feed(struct psi *s, const uint8_t *p)
{
	unsigned int n, cc = p[3] & 15, take;
	const uint8_t *b = body(p, &n);

	if (!b)
		return 0;
	if (s->on && !pusi(p) && cc != ((s->cc + 1) & 15))
		s->on = 0;		/* a packet of the section is missing */
	s->cc = cc;
	if (pusi(p)) {
		unsigned int ptr = b[0];

		if (ptr > n - 1) {
			s->on = 0;
			return 0;
		}
		if (s->on && s->len < s->need) {	/* the bytes before the pointer end the previous section */
			take = ptr < s->need - s->len ? ptr : s->need - s->len;
			memcpy(s->buf + s->len, b + 1, take);
			s->len += take;
			if (s->len == s->need) {
				s->on = 0;
				return 1;	/* (the section starting here is lost: it repeats) */
			}
		}
		b += 1 + ptr;
		n -= 1 + ptr;
		if (!n || b[0] == 0xFF) {	/* stuffing */
			s->on = 0;
			return 0;
		}
		s->on = 1;
		s->len = 0;
		s->need = 0;
	} else if (!s->on) {
		return 0;
	}
	take = n < sizeof(s->buf) - s->len ? n : (unsigned int)sizeof(s->buf) - s->len;
	memcpy(s->buf + s->len, b, take);
	s->len += take;
	if (!s->need && s->len >= 3) {
		s->need = 3 + (((s->buf[1] & 0x0f) << 8) | s->buf[2]);
		if (s->need > sizeof(s->buf) || s->need < 3 + 9) {	/* section_length <= 1021; PAT/PMT headers */
			s->on = 0;
			return 0;
		}
	}
	if (!s->need || s->len < s->need)
		return 0;
	s->len = s->need;
	s->on = 0;
	return 1;
}

/* a whole PAT section (s[len], len = 3 + section_length) */
void parse_pat(const uint8_t *s, unsigned int sec_len)
{
	int len, i;

	if (sec_len < 3 + 9 || s[0] != 0 || pmt_pid != 0xffff) return;
	len = ((s[1] & 0x0f) << 8) | s[2];
	if ((unsigned int)len + 3 > sec_len) return;
	s += 8;		/* table id, length, TS id, version, section numbers */
	for (i = 0; i + 4 <= len - 9; i += 4)
		if (s[i] || s[i + 1]) {
			pmt_pid = ((s[i + 2] & 0x1f) << 8) | s[i + 3];
			printf("tsplay: program %u -> PMT PID 0x%04x\n", (s[i] << 8) | s[i + 1], pmt_pid);
			return;
		}
}

/* the PMT PIDs of a whole PAT section, added to those known */
static void pat_pids(struct psi_find *f)
{
	const uint8_t *s = f->pat.buf + 8, *end = f->pat.buf + f->pat.len - 4;	/* (the CRC) */
	int k;

	if (f->pat.len < 3 + 9 || f->pat.buf[0] != 0)
		return;
	for (; s + 4 <= end; s += 4) {
		uint16_t pid = ((s[2] & 0x1f) << 8) | s[3];

		if (!s[0] && !s[1])
			continue;			/* the NIT */
		for (k = 0; k < f->n && f->pid[k] != pid; k++)
			;
		if (k == f->n && k < (int)(sizeof(f->pid) / sizeof(f->pid[0])))
			f->pid[f->n++] = pid;
	}
}

/* a whole PMT section (s[len], len = 3 + section_length) */
void parse_pmt(const uint8_t *s, unsigned int sec_len)
{
	int len, pil, i;

	if (sec_len < 3 + 13 || s[0] != 2) return;
	len = ((s[1] & 0x0f) << 8) | s[2];
	if ((unsigned int)len + 3 > sec_len || len < 13) return;
	pcr_pid = ((s[8] & 0x1f) << 8) | s[9];
	pil = ((s[10] & 0x0f) << 8) | s[11];
	if (pil > len - 13) return;
	s += 12 + pil;
	len -= 13 + pil;	/* the ES loop: up to the CRC */
	for (i = 0; i + 5 <= len && nstreams < MAXP; i += 5 + (((s[i + 3] & 0x0f) << 8) | s[i + 4])) {
		if (i + 5 + (((s[i + 3] & 0x0f) << 8) | s[i + 4]) > len)
			break;		/* ES_info_length past the section */
		streams[nstreams].type = s[i];
		if (s[i] == 0x06) {	/* DVB (EN 300 468): AC-3 / E-AC-3 are private data with a descriptor saying so */
			int dl = ((s[i + 3] & 0x0f) << 8) | s[i + 4];

			for (int d = 0; d + 2 <= dl && i + 5 + d + 2 <= len; d += 2 + s[i + 5 + d + 1]) {
				if (s[i + 5 + d] == 0x6A)
					streams[nstreams].type = 0x81;
				else if (s[i + 5 + d] == 0x7A)
					streams[nstreams].type = 0x87;	/* as ATSC (0x86 there is SCTE 35) */
				else if (s[i + 5 + d] == 0x7B)
					streams[nstreams].type = 0x82;	/* DTS, as on Blu-ray / ATSC */
				else if (s[i + 5 + d] == 0x7C)
					streams[nstreams].type = 0x11;	/* AAC: the framing is found from the sync words */
				else if (s[i + 5 + d] == 0x7F && s[i + 5 + d + 1] >= 1 && d + 3 <= dl) {
					/* extension_descriptor (EN 300 468 6.4.x): the next byte says which one */
					if (s[i + 5 + d + 2] == 0x15)
						streams[nstreams].type = 0x83;	/* AC-4: recognised, not decoded or passed through */
					else if (s[i + 5 + d + 2] == 0x0E)
						streams[nstreams].type = 0x82;	/* DTS-HD: its core is a DTS stream */
				}
			}
		} else if (s[i] == 0x85 || s[i] == 0xA2) {
			streams[nstreams].type = 0x82;	/* DTS-HD (HRA, secondary audio) as on Blu-ray: the core is DTS */
		}
		streams[nstreams].pid = ((s[i + 1] & 0x1f) << 8) | s[i + 2];
		{
			const char *kind = s[i] == 0x1b ? "AVC" : s[i] == 0x02 || s[i] == 0x01 ? "MPEG video" :
				s[i] == 0x03 || s[i] == 0x04 ? "MPEG audio" : s[i] == 0x81 ? "AC-3" :
				s[i] == 0x87 ? "E-AC-3" : s[i] == 0x82 || s[i] == 0x85 || s[i] == 0xA2 ? "DTS" : s[i] == 0x0f ? "AAC (ADTS)" : s[i] == 0x11 ? "AAC (LATM)" :
				s[i] == 0x80 ? "PCM" : "other";
			if (streams[nstreams].type != s[i])
				kind = streams[nstreams].type == 0x81 ? "AC-3 (DVB)" : streams[nstreams].type == 0x87 ?
				       "E-AC-3 (DVB)" : streams[nstreams].type == 0x82 ? "DTS (DVB)" :
				       streams[nstreams].type == 0x83 ? "AC-4 (DVB, not played)" : "AAC (DVB)";
			printf("tsplay:   PID 0x%04x  type 0x%02x  %s\n", streams[nstreams].pid, s[i], kind);
		}
		nstreams++;
	}
}

/* The first programme of the PAT.  A recording has the PAT of the whole transponder but one programme only: when the
 * PMT of another one comes for the third time and the first one's never did, it is that one. */
int psi_find(struct psi_find *f, const uint8_t *p)
{
	uint16_t pid = pid_of(p);
	int k, first;

	if (pid == 0) {
		if (psi_feed(&f->pat, p)) {
			parse_pat(f->pat.buf, f->pat.len);
			pat_pids(f);
		}
		return 0;
	}
	if (pmt_pid == 0xffff)
		return 0;
	if (pid != pmt_pid && pusi(p)) {
		for (k = 0; k < f->n && f->pid[k] != pid; k++)
			;
		for (first = 0; first < f->n && f->pid[first] != pmt_pid; first++)
			;
		if (k < f->n && first < f->n && !f->seen[first] && ++f->seen[k] == 3) {
			pmt_pid = pid;
			memset(&f->pmt, 0, sizeof(f->pmt));
			printf("tsplay: that programme is not in the file: PMT PID 0x%04x\n", pmt_pid);
		}
	}
	if (pid != pmt_pid)
		return 0;
	for (k = 0; k < f->n; k++)
		if (f->pid[k] == pid)
			f->seen[k] = 3;
	if (!psi_feed(&f->pmt, p))
		return 0;
	parse_pmt(f->pmt.buf, f->pmt.len);
	return nstreams > 0;
}

int type_of(uint16_t pid)
{
	for (int i = 0; i < nstreams; i++)
		if (streams[i].pid == pid) return streams[i].type;
	return 0;
}

uint16_t pick(int audio)
{
	const uint8_t want_a[] = { 0x03, 0x04, 0x81, 0x87, 0x11, 0x0f, 0x80, 0x82 };
	const uint8_t want_v[] = { 0x1b, 0x02, 0x01 };
	const uint8_t *want = audio ? want_a : want_v;
	size_t n = audio ? sizeof(want_a) - (audio_raw ? 0 : 1) : sizeof(want_v);	/* DTS only when passed through */

	for (size_t j = 0; j < n; j++)
		for (int i = 0; i < nstreams; i++)
			if (streams[i].type == want[j]) return streams[i].pid;
	return 0;
}
