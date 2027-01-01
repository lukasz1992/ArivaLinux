/* psi.c: PAT, PMT, SDT, EIT present/following and TDT, one whole section at a time. */
#include <stdio.h>
#include <string.h>
#include "dvb.h"

const char *const dvb_fec_name[8] = { "auto", "1/2", "2/3", "3/4", "5/6", "7/8", "8/9", "9/10" };
const char *const dvb_mod_name[3] = { "QPSK", "8PSK", "16APSK" };

#define BE16(p) ((uint16_t)((p)[0] << 8 | (p)[1]))
#define LEN12(p) ((((p)[0] & 0x0F) << 8) | (p)[1])
#define PID13(p) ((uint16_t)((((p)[0] & 0x1F) << 8) | (p)[1]))

/* the end of the loop data (before the CRC), or 0 */
static int body(const uint8_t *s, int len, int header)
{
	int n;

	if (len < header + 4)
		return 0;
	n = 3 + LEN12(s + 1);
	if (n > len || n < header + 4 || !(s[5] & 1))	/* current_next_indicator */
		return 0;
	return n - 4;
}

int si_pat(const uint8_t *s, int len, uint16_t *tsid, void (*program)(void *, uint16_t, uint16_t), void *c)
{
	int end = body(s, len, 8), i;

	if (!end || s[0] != 0x00)
		return 0;
	*tsid = BE16(s + 3);
	for (i = 8; i + 4 <= end; i += 4)
		if (BE16(s + i) && PID13(s + i + 2))
			program(c, BE16(s + i), PID13(s + i + 2));
	return 1;
}

static void add_track(struct si_track *t, uint8_t *n, int max, uint16_t pid, int type, int kind, const uint8_t *lang,
		      int page)
{
	struct si_track *x;

	if (*n >= max)
		return;
	x = &t[(*n)++];
	x->pid = pid;
	x->type = type;
	x->kind = kind;
	x->page = page;
	if (lang) {
		iso_lang(x->lang, lang);
	} else {
		x->lang[0] = 0;
	}
}

int si_pmt(const uint8_t *s, int len, uint16_t *sid, struct si_streams *out)
{
	int end = body(s, len, 12), i, j, pil;

	if (!end || s[0] != 0x02)
		return 0;
	memset(out, 0, sizeof(*out));
	*sid = BE16(s + 3);
	out->pcr = PID13(s + 8);
	pil = LEN12(s + 10);
	for (j = 12; j + 2 <= 12 + pil && j + 2 <= end; j += 2 + s[j + 1])
		if (s[j] == 0x09)
			out->scrambled = 1;
	for (i = 12 + pil; i + 5 <= end;) {
		int type = s[i], n = LEN12(s + i + 3), e = i + 5 + n, audio = -1;
		uint16_t pid = PID13(s + i + 1);
		const uint8_t *lang = NULL, *sub = NULL, *ttx = NULL;

		if (e > end)
			break;
		for (j = i + 5; j + 2 <= e && j + 2 + s[j + 1] <= e; j += 2 + s[j + 1]) {
			int tag = s[j], l = s[j + 1];

			if (tag == 0x09)
				out->scrambled = 1;
			else if (tag == 0x0A && l >= 3)
				lang = s + j + 2;
			else if (tag == 0x6A)
				audio = 2;
			else if (tag == 0x7A)
				audio = 3;
			else if (tag == 0x7B)
				audio = 4;
			else if (tag == 0x56 && l >= 5)
				ttx = s + j;
			else if (tag == 0x59 && l >= 8)
				sub = s + j;
		}
		if (type == 0x01 || type == 0x02 || type == 0x1B || type == 0x24) {
			if (!out->vpid)
				out->vpid = pid, out->vtype = type;
		} else if (type == 0x03 || type == 0x04) {
			audio = 0;
		} else if (type == 0x0F || type == 0x11) {
			audio = 1;
		} else if (type == 0x81) {
			audio = 2;
		} else if (type == 0x87) {
			audio = 3;
		}
		if (audio >= 0)
			add_track(out->audio, &out->naudio, SI_AUDIO, pid, type, audio, lang, 0);
		if (type == 0x06 && sub)
			for (j = 2; j + 8 <= 2 + sub[1]; j += 8)
				add_track(out->subs, &out->nsubs, SI_SUBS, pid, type, 0, sub + j, BE16(sub + j + 4));
		if (type == 0x06 && ttx) {
			if (!out->txt_pid)
				out->txt_pid = pid;
			for (j = 2; j + 5 <= 2 + ttx[1]; j += 5) {
				int kind = ttx[j + 3] >> 3, mag = ttx[j + 3] & 7, p = ttx[j + 4];

				if (kind == 2 || kind == 5)	/* subtitle pages */
					add_track(out->subs, &out->nsubs, SI_SUBS, pid, type, 1, ttx + j,
						  (mag ? mag : 8) * 100 + (p >> 4) * 10 + (p & 15));
			}
		}
		i = e;
	}
	return 1;
}

int si_sdt(const uint8_t *s, int len, uint16_t *onid,
	   void (*service)(void *, uint16_t, int, int, const char *, const char *), void *c)
{
	int end = body(s, len, 11), i, j;

	if (!end || s[0] != 0x42)
		return 0;
	*onid = BE16(s + 8);
	for (i = 11; i + 5 <= end;) {
		int n = LEN12(s + i + 3), e = i + 5 + n, type = 1;
		char name[64] = "", provider[64] = "";

		if (e > end)
			break;
		for (j = i + 5; j + 2 <= e && j + 2 + s[j + 1] <= e; j += 2 + s[j + 1])
			if (s[j] == 0x48 && s[j + 1] >= 3) {
				const uint8_t *d = s + j + 2, *de = d + s[j + 1];
				int pl, nl;

				type = *d++;
				pl = *d++;
				if (d + pl >= de)
					continue;
				dvb_text_lang(d, pl, NULL, provider, sizeof(provider));
				d += pl;
				nl = *d++;
				if (d + nl <= de)
					dvb_text_lang(d, nl, NULL, name, sizeof(name));
			}
		service(c, BE16(s + i), type, s[i + 3] >> 4 & 1, name, provider);
		i = e;
	}
	return 1;
}

static int bcd(uint8_t b)
{
	return (b >> 4) * 10 + (b & 15);
}

/* MJD and BCD time of day, UTC */
static time_t utc_time(const uint8_t *p)
{
	int mjd = BE16(p);

	/* 0xFF..: no time given; anything that is not BCD is not to set a clock by */
	for (int i = 2; i < 5; i++)
		if ((p[i] >> 4) > 9 || (p[i] & 15) > 9)
			return 0;
	if (mjd < 40587 || mjd > 40587 + 130 * 365 || bcd(p[2]) > 23 || bcd(p[3]) > 59 || bcd(p[4]) > 60)
		return 0;
	return (time_t)(mjd - 40587) * 86400 + bcd(p[2]) * 3600 + bcd(p[3]) * 60 + bcd(p[4]);
}

/* the event at `at` with its texts in full, as far as they fit; the place of the next one, or 0 */
static int event(const uint8_t *s, int len, int at, struct si_event *ev, char *text, size_t size)
{
	int end = body(s, len, 14), i = at ? at : 14, j, e;

	if (!end || s[0] < 0x4E || s[0] > 0x6F || i + 12 > end)
		return 0;
	memset(ev, 0, sizeof(*ev));
	text[0] = 0;
	ev->start = utc_time(s + i + 2);
	ev->dur = bcd(s[i + 7]) * 3600 + bcd(s[i + 8]) * 60 + bcd(s[i + 9]);
	e = i + 12 + LEN12(s + i + 10);
	if (e > end)
		e = end;
	for (j = i + 12; j + 2 <= e && j + 2 + s[j + 1] <= e; j += 2 + s[j + 1]) {
		const uint8_t *d = s + j + 2;
		int l = s[j + 1];

		if (s[j] == 0x4D && l >= 5 && 4 + d[3] < l) {		/* short event */
			int nl = d[3], tl = d[4 + nl];

			dvb_text_lang(d + 4, nl, d, ev->title, sizeof(ev->title));
			if (5 + nl + tl <= l && !text[0])
				dvb_text_lang(d + 5 + nl, tl, d, text, size);
		} else if (s[j] == 0x4E && l >= 6 && 5 + d[4] < l) {	/* extended event: more of the text */
			int il = d[4], tl = d[5 + il];
			char part[800];	/* 249 bytes at most, each up to three in UTF-8 */
			size_t have = strlen(text);

			if (6 + il + tl <= l) {
				if (!(d[0] >> 4) && have && have + 2 < size) {	/* below the short text */
					text[have++] = '\n';
					text[have] = 0;
				}
				dvb_text_lang(d + 6 + il, tl, d + 1, part, sizeof(part));
				snprintf(text + have, size - have, "%s", part);
			}
		}
	}
	return e;
}

int si_eit_next(const uint8_t *s, int len, int at, struct si_event *ev)
{
	return event(s, len, at, ev, ev->text, sizeof(ev->text));
}

int si_eit_text(const uint8_t *s, int len, time_t start, char *text, size_t size)
{
	struct si_event ev;
	int at = 0;

	while ((at = event(s, len, at, &ev, text, size)))
		if (ev.start == start)
			return 1;
	return 0;
}

int si_eit_pf(const uint8_t *s, int len, uint16_t *sid, int *following, struct si_event *ev)
{
	if (!body(s, len, 14) || s[0] != 0x4E || s[6] > 1)
		return 0;
	*sid = BE16(s + 3);
	*following = s[6];
	if (!si_eit_next(s, len, 0, ev))
		memset(ev, 0, sizeof(*ev));	/* nothing in this slot */
	return 1;
}

int si_tdt(const uint8_t *s, int len, time_t *utc)
{
	if (len < 8 || (s[0] != 0x70 && s[0] != 0x73))
		return 0;
	*utc = utc_time(s + 3);
	return *utc != 0;
}

/* the CA descriptors of a descriptor loop, behind "ok_descrambling"; the bytes written (0: none) */
static int ca_loop(const uint8_t *d, int len, uint8_t *out, int max)
{
	int i, n = 0;

	for (i = 0; i + 2 <= len && i + 2 + d[i + 1] <= len; i += 2 + d[i + 1]) {
		int l = 2 + d[i + 1];

		if (d[i] != 0x09 || n + l + 1 > max)
			continue;
		if (!n)
			out[n++] = 0x01;
		memcpy(out + n, d + i, l);
		n += l;
	}
	return n;
}

static int ca_pids(const uint8_t *d, int len, uint16_t *pid, int n, int max)
{
	int i, k;

	for (i = 0; i + 2 <= len && i + 2 + d[i + 1] <= len; i += 2 + d[i + 1]) {
		if (d[i] != 0x09 || d[i + 1] < 4)
			continue;
		for (k = 0; k < n && pid[k] != PID13(d + i + 4); k++)
			;
		if (k == n && n < max)
			pid[n++] = PID13(d + i + 4);
	}
	return n;
}

int si_ca_pids(const uint8_t *s, int len, uint16_t *pid, int max)
{
	int end = body(s, len, 12), i, n, pil;

	if (!end || s[0] != 0x02 || 12 + (pil = LEN12(s + 10)) > end)
		return 0;
	n = ca_pids(s + 12, pil, pid, 0, max);
	for (i = 12 + pil; i + 5 <= end && i + 5 + LEN12(s + i + 3) <= end; i += 5 + LEN12(s + i + 3))
		n = ca_pids(s + i + 5, LEN12(s + i + 3), pid, n, max);
	return n;
}

int si_ca_pmt(const uint8_t *s, int len, uint8_t *out, int max)
{
	int end = body(s, len, 12), i, pil, n, l, ca = 0;
	uint8_t b[1024];

	if (!end || s[0] != 0x02)
		return 0;
	pil = LEN12(s + 10);
	if (12 + pil > end)
		return 0;
	b[0] = 0x03;			/* the only programme */
	b[1] = s[3], b[2] = s[4];
	b[3] = s[5];
	l = ca_loop(s + 12, pil, b + 6, sizeof(b) - 6);
	b[4] = 0xF0 | l >> 8, b[5] = l;
	n = 6 + l;
	ca += l;
	for (i = 12 + pil; i + 5 <= end;) {
		int es = LEN12(s + i + 3);

		if (i + 5 + es > end || n + 5 > (int)sizeof(b))
			break;
		memcpy(b + n, s + i, 3);
		l = ca_loop(s + i + 5, es, b + n + 5, sizeof(b) - n - 5);
		b[n + 3] = 0xF0 | l >> 8, b[n + 4] = l;
		n += 5 + l;
		ca += l;
		i += 5 + es;
	}
	if (!ca || n + 6 > max)
		return 0;
	out[0] = 0x9F, out[1] = 0x80, out[2] = 0x32, out[3] = 0x82, out[4] = n >> 8, out[5] = n;
	memcpy(out + 6, b, n);
	return n + 6;
}

/* ---- PES ---------------------------------------------------------------------------------------------------- */
static void pes_drop(struct pes_cut *c)
{
	if (c->done) {
		c->len -= c->done;
		memmove(c->buf, c->buf + c->done, c->len);
		c->done = 0;
	}
}

int pes_room(const struct pes_cut *c)
{
	return PES_MAX - (c->len - c->done);
}

void pes_put(struct pes_cut *c, const uint8_t *data, int n)
{
	pes_drop(c);
	if (n > 0 && c->len + n <= PES_MAX) {
		memcpy(c->buf + c->len, data, n);
		c->len += n;
	}
}

int pes_next(struct pes_cut *c, const uint8_t **pes)
{
	int i, n;

	pes_drop(c);
	for (i = 0; i + 6 <= c->len; i++) {
		if (c->buf[i] || c->buf[i + 1] || c->buf[i + 2] != 1 || c->buf[i + 3] < 0xBC)
			continue;
		n = 6 + BE16(c->buf + i + 4);
		if (n == 6)
			continue;
		if (i + n > c->len)
			break;
		*pes = c->buf + i;
		c->done = i + n;
		return n;
	}
	c->done = i;		/* what cannot begin a packet */
	pes_drop(c);
	return 0;
}
