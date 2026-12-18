#include <string.h>
#include "tsmux.h"

static uint32_t crc32_mpeg(const uint8_t *p, size_t n)
{
	uint32_t crc = 0xffffffffu;

	while (n--) {
		crc ^= (uint32_t)*p++ << 24;
		for (int i = 0; i < 8; i++)
			crc = crc & 0x80000000u ? crc << 1 ^ 0x04c11db7u : crc << 1;
	}
	return crc;
}

/* header (4 bytes) + payload of len <= 184 bytes, the rest stuffed through an adaptation field */
static void put_packet(uint8_t *out, uint16_t pid, int pusi, uint8_t *cc, const uint8_t *data, size_t len)
{
	size_t room = 184;

	out[0] = 0x47;
	out[1] = (uint8_t)((pusi ? 0x40 : 0) | pid >> 8);
	out[2] = (uint8_t)pid;
	if (len == 184) {
		out[3] = (uint8_t)(0x10 | (*cc & 15));
		memcpy(out + 4, data, 184);
	} else {
		size_t af = room - len - 1;	/* adaptation_field_length: all but the length byte itself */

		out[3] = (uint8_t)(0x30 | (*cc & 15));
		out[4] = (uint8_t)af;
		if (af) {
			out[5] = 0;		/* no flags */
			memset(out + 6, 0xff, af - 1);
		}
		memcpy(out + 5 + af, data, len);
	}
	(*cc)++;
}

static size_t put_section(struct tsmux *m, uint8_t *out, int idx, uint16_t pid, const uint8_t *sec, size_t len)
{
	uint8_t pl[184];
	uint32_t crc = crc32_mpeg(sec, len);

	memset(pl, 0xff, sizeof(pl));
	pl[0] = 0;			/* pointer_field */
	memcpy(pl + 1, sec, len);
	pl[1 + len] = (uint8_t)(crc >> 24);
	pl[2 + len] = (uint8_t)(crc >> 16);
	pl[3 + len] = (uint8_t)(crc >> 8);
	pl[4 + len] = (uint8_t)crc;
	put_packet(out, pid, 1, &m->cc[idx], pl, 184);
	return 188;
}

size_t tsmux_psi(struct tsmux *m, uint8_t *out, unsigned int vtype, unsigned int atype)
{
	uint8_t s[64];
	size_t n;

	/* PAT: program 1 -> PMT PID */
	s[0] = 0x00; s[1] = 0xb0; s[2] = 13; s[3] = 0; s[4] = 1; s[5] = 0xc1; s[6] = 0; s[7] = 0;
	s[8] = 0; s[9] = 1; s[10] = 0xe0 | TSMUX_PMT_PID >> 8; s[11] = TSMUX_PMT_PID & 0xff;
	put_section(m, out, 0, 0, s, 12);
	/* PMT */
	n = 12;
	s[0] = 0x02; s[3] = 0; s[4] = 1; s[5] = 0xc1; s[6] = 0; s[7] = 0;
	s[8] = 0xe0 | TSMUX_PCR_PID >> 8; s[9] = TSMUX_PCR_PID & 0xff;
	s[10] = 0xf0; s[11] = 0;
	if (vtype) {
		s[n++] = (uint8_t)vtype; s[n++] = 0xe0 | TSMUX_VIDEO_PID >> 8; s[n++] = TSMUX_VIDEO_PID & 0xff;
		s[n++] = 0xf0; s[n++] = 0;
	}
	if (atype) {
		s[n++] = (uint8_t)atype; s[n++] = 0xe0 | TSMUX_AUDIO_PID >> 8; s[n++] = TSMUX_AUDIO_PID & 0xff;
		s[n++] = 0xf0; s[n++] = 0;
	}
	s[1] = 0xb0 | (uint8_t)((n + 4 - 3) >> 8);
	s[2] = (uint8_t)(n + 4 - 3);
	put_section(m, out + 188, 1, TSMUX_PMT_PID, s, n);
	return 376;
}

size_t tsmux_pcr(struct tsmux *m, uint8_t *out, uint64_t pcr)
{
	pcr &= 0x1ffffffffULL;
	out[0] = 0x47;
	out[1] = TSMUX_PCR_PID >> 8;
	out[2] = TSMUX_PCR_PID & 0xff;
	out[3] = (uint8_t)(0x20 | (m->cc[4] & 15));	/* adaptation field only: the counter does not count */
	out[4] = 183;
	out[5] = 0x10;			/* PCR flag */
	out[6] = (uint8_t)(pcr >> 25);
	out[7] = (uint8_t)(pcr >> 17);
	out[8] = (uint8_t)(pcr >> 9);
	out[9] = (uint8_t)(pcr >> 1);
	out[10] = (uint8_t)(pcr << 7 | 0x7e);
	out[11] = 0;
	memset(out + 12, 0xff, 176);
	return 188;
}

static void put_ts(uint8_t *p, int marker, uint64_t v)
{
	p[0] = (uint8_t)(marker << 4 | (v >> 29 & 0x0e) | 1);
	p[1] = (uint8_t)(v >> 22);
	p[2] = (uint8_t)(v >> 14 | 1);
	p[3] = (uint8_t)(v >> 7);
	p[4] = (uint8_t)(v << 1 | 1);
}

void tspes_begin(struct tspes *p, struct tsmux *m, uint16_t pid, uint8_t stream_id, int64_t pts, int64_t dts,
		 uint32_t total)
{
	uint8_t *h = p->hold;
	unsigned int hl = 0, ext = pts < 0 ? 0 : dts >= 0 ? 10 : 5;

	memset(p, 0, sizeof(*p));
	p->m = m;
	p->pid = pid;
	p->cc = &m->cc[pid == TSMUX_VIDEO_PID ? 2 : 3];
	p->first = 1;
	h = p->hold;
	h[0] = 0; h[1] = 0; h[2] = 1; h[3] = stream_id;
	{
		uint32_t len = total ? 3 + ext + total : 0;

		h[4] = (uint8_t)(len >> 8);
		h[5] = (uint8_t)len;
	}
	h[6] = 0x80;			/* marker, not scrambled, no priority, data alignment 0 */
	h[7] = pts < 0 ? 0x00 : dts >= 0 ? 0xc0 : 0x80;
	h[8] = (uint8_t)ext;
	hl = 9;
	if (pts >= 0) {
		put_ts(h + hl, dts >= 0 ? 3 : 2, (uint64_t)pts & 0x1ffffffffULL);
		hl += 5;
	}
	if (dts >= 0) {
		put_ts(h + hl, 1, (uint64_t)dts & 0x1ffffffffULL);
		hl += 5;
	}
	p->held = hl;
}

size_t tspes_put(struct tspes *p, uint8_t *out, const uint8_t *data, size_t len)
{
	size_t o = 0;

	while (len) {
		size_t n = 184 - p->held;

		if (!p->held && len >= 184) {	/* a whole payload: straight from the caller's buffer */
			put_packet(out + o, p->pid, p->first, p->cc, data, 184);
			p->first = 0;
			o += 188;
			data += 184;
			len -= 184;
			continue;
		}
		if (n > len)
			n = len;
		memcpy(p->hold + p->held, data, n);
		p->held += (unsigned int)n;
		data += n;
		len -= n;
		if (p->held == 184) {
			put_packet(out + o, p->pid, p->first, p->cc, p->hold, 184);
			p->first = 0;
			p->held = 0;
			o += 188;
		}
	}
	return o;
}

size_t tspes_end(struct tspes *p, uint8_t *out)
{
	if (!p->held)
		return 0;
	put_packet(out, p->pid, p->first, p->cc, p->hold, p->held);
	p->first = 0;
	p->held = 0;
	return 188;
}
