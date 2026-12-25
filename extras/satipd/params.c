/* params.c */
#define _GNU_SOURCE			/* strtok_r() */
/*
 * params.c - URL parameters of SAT>IP (query string of RTSP SETUP/DESCRIBE/PLAY and of the HTTP GET),
 * and the name tables used in the SDP / SES1 output.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "satipd.h"

static int parse_u(const char *s, unsigned long *v, unsigned long max)
{
	char *e;
	unsigned long x;

	if (!*s)
		return -1;
	x = strtoul(s, &e, 10);
	if (*e || x > max)
		return -1;
	*v = x;
	return 0;
}

/* "11494" or "11494.5" MHz -> kHz */
static int parse_mhz(const char *s, uint32_t *khz)
{
	char ip_s[16];
	unsigned long ip, frac = 0;
	const char *d = strchr(s, '.');
	size_t n = d ? (size_t)(d - s) : strlen(s);
	int nd = 0;

	if (n == 0 || n >= sizeof(ip_s))
		return -1;
	memcpy(ip_s, s, n);
	ip_s[n] = 0;
	if (parse_u(ip_s, &ip, 100000) < 0)
		return -1;
	if (d) {
		const char *f = d + 1;

		while (*f && nd < 3) {
			if (*f < '0' || *f > '9')
				return -1;
			frac = frac * 10 + (unsigned long)(*f - '0');
			f++;
			nd++;
		}
		if (*f)
			return -1;
		while (nd < 3) {
			frac *= 10;
			nd++;
		}
	}
	*khz = (uint32_t)(ip * 1000 + frac);
	return 0;
}

/* list "1,17,100-200" into the bitmap; returns -1 on a bad token */
static int parse_pidlist(const char *s, uint8_t *map)
{
	char tok[64];

	while (*s) {
		size_t n = strcspn(s, ",");
		unsigned long a, b;
		char *dash;

		if (n == 0 || n >= sizeof(tok))
			return -1;
		memcpy(tok, s, n);
		tok[n] = 0;
		dash = strchr(tok, '-');
		if (dash) {
			*dash = 0;
			if (parse_u(tok, &a, PID_ALL - 1) < 0 || parse_u(dash + 1, &b, PID_ALL - 1) < 0 || b < a)
				return -1;
		} else {
			if (parse_u(tok, &a, PID_ALL - 1) < 0)
				return -1;
			b = a;
		}
		for (; a <= b; a++)
			PM_SET(map, a);
		s += n;
		if (*s == ',')
			s++;
	}
	return 0;
}

static int parse_fec(const char *v, int *f)
{
	static const struct { const char *n; int f; } t[] = {
		{ "auto", FC_AUTO }, { "12", FC_12 }, { "23", FC_23 }, { "34", FC_34 }, { "56", FC_56 },
		{ "78", FC_78 }, { "35", FC_35 }, { "45", FC_45 }, { "89", FC_89 }, { "910", FC_910 },
		{ "none", FC_NONE }, { NULL, 0 } };
	int i;

	for (i = 0; t[i].n; i++)
		if (!strcmp(v, t[i].n)) {
			*f = t[i].f;
			return 0;
		}
	return -1;
}

static int parse_mtype(const char *v, int *m)
{
	if (!strcmp(v, "qpsk")) *m = MT_QPSK;
	else if (!strcmp(v, "8psk")) *m = MT_8PSK;
	else if (!strcmp(v, "16apsk")) *m = MT_16APSK;
	else if (!strcmp(v, "32apsk")) *m = MT_32APSK;
	else return -1;
	return 0;
}

static int parse_ro(const char *v, int *r)
{
	if (!strcmp(v, "35")) *r = RO_35;
	else if (!strcmp(v, "25")) *r = RO_25;
	else if (!strcmp(v, "20")) *r = RO_20;
	else if (!strcmp(v, "auto")) *r = RO_AUTO;
	else return -1;
	return 0;
}

static int parse_plts(const char *v, int *p)
{
	if (!strcmp(v, "off")) *p = PL_OFF;
	else if (!strcmp(v, "on")) *p = PL_ON;
	else if (!strcmp(v, "auto")) *p = PL_AUTO;
	else return -1;
	return 0;
}

int params_parse(const char *query, struct qparams *q)
{
	char buf[1024];
	char *p, *save = NULL;

	memset(q, 0, sizeof(*q));
	q->tr.mtype = MT_QPSK;
	q->tr.fec = FC_AUTO;
	q->tr.ro = RO_AUTO;
	q->tr.plts = PL_AUTO;
	q->tr.sys = SY_DVBS;
	if (!query || !*query)
		return 0;
	if (strlen(query) >= sizeof(buf))
		return -1;
	strcpy(buf, query);
	for (p = strtok_r(buf, "&", &save); p; p = strtok_r(NULL, "&", &save)) {
		char *val = strchr(p, '=');
		unsigned long v;

		if (!val)
			return -1;
		*val++ = 0;
		if (!strcmp(p, "src")) {
			if (parse_u(val, &v, SRC_MAX) < 0 || v < 1) return -1;
			q->tr.src = (int)v;
			q->have_src = 1;
		} else if (!strcmp(p, "freq")) {
			if (parse_mhz(val, &q->tr.rf_khz) < 0) return -1;
			q->have_tune = 1;
		} else if (!strcmp(p, "pol")) {
			if (!val[0] || !strchr("hvlr", val[0]) || val[1]) return -1;
			q->tr.pol_ch = val[0];
			q->tr.pol_h = (val[0] == 'h' || val[0] == 'r');
			q->have_pol = 1;
		} else if (!strcmp(p, "msys")) {
			if (!strcmp(val, "dvbs")) q->tr.sys = SY_DVBS;
			else if (!strcmp(val, "dvbs2")) q->tr.sys = SY_DVBS2;
			else return -1;
			q->have_msys = 1;
		} else if (!strcmp(p, "sr")) {
			if (parse_u(val, &v, 100000) < 0 || v == 0) return -1;
			q->tr.sr_ksps = (uint32_t)v;
			q->have_sr = 1;
		} else if (!strcmp(p, "mtype")) {
			if (parse_mtype(val, &q->tr.mtype) < 0) return -1;
			q->have_mtype = 1;
		} else if (!strcmp(p, "fec")) {
			if (parse_fec(val, &q->tr.fec) < 0) return -1;
			q->have_fec = 1;
		} else if (!strcmp(p, "ro")) {
			if (parse_ro(val, &q->tr.ro) < 0) return -1;
			q->have_ro = 1;
		} else if (!strcmp(p, "plts")) {
			if (parse_plts(val, &q->tr.plts) < 0) return -1;
			q->have_plts = 1;
		} else if (!strcmp(p, "pids")) {
			if (!strcmp(val, "all")) q->pids_all = 1;
			else if (!strcmp(val, "none")) q->pids_none = 1;
			else if (parse_pidlist(val, q->pids_list) < 0) return -1;
			else q->pids_set = 1;
		} else if (!strcmp(p, "addpids")) {
			if (parse_pidlist(val, q->addpids) < 0) return -1;
			q->have_addpids = 1;
		} else if (!strcmp(p, "delpids")) {
			if (parse_pidlist(val, q->delpids) < 0) return -1;
			q->have_delpids = 1;
		}
		/* unknown keys (ts-, ..) are ignored, like the other SAT>IP servers */
	}
	if (q->have_tune && !q->have_pol)
		return -1;				/* the polarization decides the LNB voltage */
	return 0;
}

void params_defaults(struct tune_req *r)
{
	memset(r, 0, sizeof(*r));
	r->src = 1;
	r->pol_ch = 'v';
	r->sys = SY_DVBS;
	r->mtype = MT_QPSK;
	r->fec = FC_AUTO;
	r->ro = RO_AUTO;
	r->plts = PL_AUTO;
}

const char *pol_name(char c)
{
	static char pb[2];

	pb[0] = c ? c : 'v';
	pb[1] = 0;
	return pb;
}

const char *sys_name(int s)
{
	return s == SY_DVBS2 ? "dvbs2" : "dvbs";
}

const char *mtype_name(int m)
{
	static const char *t[] = { "qpsk", "8psk", "16apsk", "32apsk" };
	return t[(unsigned)m < 4 ? m : 0];
}

const char *ro_name(int r)
{
	static const char *t[] = { "35", "25", "20", "auto" };
	return t[(unsigned)r < 4 ? r : 3];
}

const char *plts_name(int p)
{
	static const char *t[] = { "auto", "off", "on" };
	return t[(unsigned)p < 3 ? p : 0];
}

const char *fec_name(int f)
{
	static const char *t[] = { "auto", "12", "23", "34", "56", "78", "35", "45", "89", "910", "none" };
	return t[(unsigned)f < 11 ? f : 0];
}

/* the "ver=1.0;src=...;tuner=...;pids=..." string: the SDP fmtp and the RTCP APP "SES1" payload */
int ses1_format(char *buf, size_t len, const struct tune_req *tr, const struct be_stats *st, int tuned, const char *pidstr)
{
	int n;

	if (!tuned || !tr)
		n = snprintf(buf, len, "ver=1.0;src=1;tuner=1,0,0,0,0,,,,,,,;pids=%s", pidstr);
	else
		n = snprintf(buf, len, "ver=1.0;src=%d;tuner=1,%d,%d,%d,%u,%s,%s,%s,%s,%s,%u,%s;pids=%s",
			     tr->src, st ? st->level : 0, st ? st->lock : 0, st ? st->quality : 0,
			     tr->rf_khz / 1000, pol_name(tr->pol_ch), sys_name(tr->sys), mtype_name(tr->mtype),
			     plts_name(tr->plts), ro_name(tr->ro), tr->sr_ksps, fec_name(tr->fec), pidstr);
	return n;
}

/*
 * -A, the virtual satellites, in minisatip's format: SRC[-END]:ADAPTER:POSITION[,...]  SRC and END are the src of a
 * request minus 1 (0..63), POSITION the port of the DiSEqC 1.0 switch (0..3).  Entries of another adapter than ours
 * are ignored.  Without an entry src 1..4 are ports 0..3 and higher ones have no port.
 */
int parse_src_map(const char *s, int adapter, uint8_t map[SRC_MAX])
{
	while (*s) {
		unsigned long first, last, ad, pos;
		char *e;

		if (!isdigit((unsigned char)*s))
			return -1;
		first = last = strtoul(s, &e, 10);
		if (*e == '-' && isdigit((unsigned char)e[1]))
			last = strtoul(e + 1, &e, 10);
		if (*e != ':' || !isdigit((unsigned char)e[1]))
			return -1;
		ad = strtoul(e + 1, &e, 10);
		if (*e != ':' || !isdigit((unsigned char)e[1]))
			return -1;
		pos = strtoul(e + 1, &e, 10);
		if (first > last || last >= SRC_MAX || pos > 3 || (*e && (*e != ',' || !e[1])))
			return -1;
		if (ad == (unsigned long)adapter)
			for (; first <= last; first++)
				map[first] = (uint8_t)pos;
		s = *e ? e + 1 : e;
	}
	return 0;
}
