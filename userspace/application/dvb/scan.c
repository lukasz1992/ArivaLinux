/* scan.c: one transponder after the other: tune, PAT and SDT, then the PMT of every service.  Never blocks. */
#include <stdio.h>
#include <string.h>
#include "dvb.h"
#include "../app/mem.h"

#define SERVICES 96		/* of one transponder */
#define PMTS 6			/* PMT filters at once */
#define LOCK_MS 2500
#define TABLES_MS 4000
#define PMT_MS 3000
#define QUIET_MS 4000		/* the numbers: no new section for this long, and all have been seen */
#define NUMBERS_MS 14000

static const struct scan_rule *next_rule;

static struct scan_state {
	const struct tp *tps;
	int n, i;
	int (*port_of)(const struct tp *);
	void (*found)(const struct tp *, const struct scan_service *);
	enum { IDLE, TUNE, LOCK, TABLES, PMT, REPORT } state;
	uint32_t t0;
	struct dvb_filter *pat, *sdt, *pmt[PMTS];
	int pmt_of[PMTS];	/* index of the service */
	uint32_t pmt_t[PMTS];
	int next_pmt, have_pat, have_sdt, lock, tv, radio;
	uint32_t pat_got[8], sdt_got[8];	/* a bit per section read */
	uint16_t tsid, onid;
	int ns;
	struct scan_service s[SERVICES];
	uint8_t tried[SERVICES];
	uint8_t sec[DVB_SECTION_MAX];
	const struct scan_rule *rule;
	struct dvb_filter *num;
	uint32_t seen[256];	/* sections of the numbers' table already read: extension << 8 | number */
	int nseen, numbers;
	uint32_t news;		/* when the last new one came */
} *scp;
#define sc (*scp)

/* the state (some 32 KiB), taken once; -1: none */
int scan_reserve(void)
{
	if (!scp)
		scp = mem_keep(sizeof(*scp));
	return scp ? 0 : -1;
}

static uint32_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)((uint32_t)t.tv_sec * 1000u + t.tv_nsec / 1000000);
}

static struct scan_service *service(uint16_t sid)
{
	int i;

	for (i = 0; i < sc.ns; i++)
		if (sc.s[i].sid == sid)
			return &sc.s[i];
	if (sc.ns == SERVICES)
		return NULL;
	memset(&sc.s[sc.ns], 0, sizeof(sc.s[0]));
	sc.s[sc.ns].sid = sid;
	sc.tried[sc.ns] = 0;
	return &sc.s[sc.ns++];
}

static void pat_program(void *c, uint16_t sid, uint16_t pmt)
{
	struct scan_service *s = service(sid);

	(void)c;
	if (s)
		s->pmt = pmt;
}

static void sdt_service(void *c, uint16_t sid, int type, int scrambled, const char *name, const char *provider)
{
	struct scan_service *s = service(sid);

	(void)c;
	if (!s)
		return;
	s->type = type;
	s->scrambled |= scrambled;
	snprintf(s->name, sizeof(s->name), "%s", name);
	snprintf(s->provider, sizeof(s->provider), "%.31s", provider);
}

void scan_numbers(const struct scan_rule *rule)
{
	next_rule = rule;
}

static void number_section(const uint8_t *s, int len, uint32_t now)
{
	const struct scan_rule *r = sc.rule;
	uint32_t id;
	int i, p, end, ext;

	if (len < 16)
		return;
	ext = s[3] << 8 | s[4];
	for (i = 0; i < r->nids && r->ids[i] != ext; i++)
		;
	if (r->nids && i == r->nids)
		return;
	id = (uint32_t)ext << 8 | s[6];
	for (i = 0; i < sc.nseen; i++)
		if (sc.seen[i] == id)
			return;
	if (sc.nseen < 256)
		sc.seen[sc.nseen++] = id;
	sc.news = now;
	len -= 4;			/* the CRC */
	p = 10 + ((s[8] & 15) << 8 | s[9]);
	if (p + 2 > len)
		return;
	end = p + 2 + ((s[p] & 15) << 8 | s[p + 1]);
	if (end > len)
		end = len;
	for (p += 2; p + 6 <= end;) {
		uint16_t tsid = s[p] << 8 | s[p + 1], onid = s[p + 2] << 8 | s[p + 3];
		int q = p + 6, qe = q + ((s[p + 4] & 15) << 8 | s[p + 5]);

		if (qe > end)
			qe = end;
		for (; q + 2 <= qe && q + 2 + s[q + 1] <= qe; q += 2 + s[q + 1]) {
			int k;

			if (s[q] != r->tag)
				continue;
			for (k = q + 2; k + 4 <= q + 2 + s[q + 1]; k += 4) {
				uint16_t v = s[k + 2] << 8 | s[k + 3];
				/* the number has 10 bits after "visible" and five ones, or 14 */
				uint16_t lcn = (v & 0x7C00) == 0x7C00 ? v & 0x3FF : v & 0x3FFF;

				if (r->table == 0x40 && lcn >= 2000)
					lcn %= 2000;
				if (lcn) {
					r->number(onid, tsid, s[k] << 8 | s[k + 1], lcn);
					sc.numbers++;
				}
			}
		}
		p = qe;
	}
}

static void close_all(void)
{
	int i;

	dvb_filter_close(sc.pat);
	dvb_filter_close(sc.sdt);
	dvb_filter_close(sc.num);
	sc.pat = sc.sdt = sc.num = NULL;
	for (i = 0; i < PMTS; i++) {
		dvb_filter_close(sc.pmt[i]);
		sc.pmt[i] = NULL;
	}
}

void scan_start(const struct tp *tps, int n, int (*port_of)(const struct tp *),
		void (*found)(const struct tp *, const struct scan_service *))
{
	if (scan_reserve())
		return;
	close_all();
	memset(&sc, 0, sizeof(sc));
	sc.tps = tps;
	sc.n = n;
	sc.port_of = port_of;
	sc.found = found;
	sc.rule = next_rule;
	next_rule = NULL;
	sc.state = TUNE;
}

void scan_stop(void)
{
	if (!scp)
		return;
	close_all();
	sc.state = IDLE;
}

/* note the section s (its number in [6], the last one in [7]); 1: every section of the table has been seen */
static int all_sections(uint32_t got[8], const uint8_t *s)
{
	int i;

	got[s[6] / 32] |= 1u << s[6] % 32;
	for (i = 0; i <= s[7]; i++)
		if (!(got[i / 32] & 1u << i % 32))
			return 0;
	return 1;
}

static void pmt_step(uint32_t now)
{
	int i, j, len, busy = 0;

	for (i = 0; i < PMTS; i++) {
		if (sc.pmt[i]) {
			struct scan_service *s = &sc.s[sc.pmt_of[i]];
			struct si_streams es;
			uint16_t sid;
			int got = 0;

			while (!got && (len = dvb_filter_read(sc.pmt[i], sc.sec)) > 0)
				got = si_pmt(sc.sec, len, &sid, &es) && sid == s->sid;	/* a PID may carry several */
			if (got) {
				s->es = es;
				s->has_pmt = 1;
				s->scrambled |= es.scrambled;
			}
			if (got || now - sc.pmt_t[i] > PMT_MS) {
				dvb_filter_close(sc.pmt[i]);
				sc.pmt[i] = NULL;
			}
		}
		for (j = sc.next_pmt; !sc.pmt[i] && j < sc.ns; j++, sc.next_pmt = j)
			if (sc.s[j].pmt && !sc.tried[j]) {
				sc.tried[j] = 1;
				sc.pmt[i] = dvb_filter_open(sc.s[j].pmt, 0x02, 0xFF);
				sc.pmt_of[i] = j;
				sc.pmt_t[i] = now;
			}
		busy |= sc.pmt[i] != NULL;
	}
	if (!busy)
		sc.state = REPORT;
}

int scan_step(struct scan_status *st)
{
	uint32_t now = now_ms();
	const struct tp *tp;
	struct dvb_signal fs;
	int len, i;

	if (!scp) {
		memset(st, 0, sizeof(*st));
		return 0;
	}
	tp = sc.i < sc.n ? &sc.tps[sc.i] : NULL;
	switch (sc.state) {
	case IDLE:
		break;
	case TUNE:
		if (!tp) {
			sc.state = IDLE;
			break;
		}
		sc.ns = sc.next_pmt = sc.have_pat = sc.have_sdt = sc.lock = 0;
		memset(sc.pat_got, 0, sizeof(sc.pat_got));
		memset(sc.sdt_got, 0, sizeof(sc.sdt_got));
		sc.onid = sc.tsid = 0;
		sc.t0 = now;
		net_tuner_pids(NULL, 0);
		if (dvb_tune(tp, sc.port_of(tp)))
			sc.state = REPORT;
		else
			sc.state = LOCK;
		break;
	case LOCK:
		if (!dvb_status(&fs) && fs.lock) {
			sc.lock = 1;
			sc.pat = dvb_filter_open(0x00, 0x00, 0xFF);
			sc.sdt = dvb_filter_open(0x11, 0x42, 0xFF);
			if (sc.rule && !sc.numbers && sc.i < 3) {
				sc.num = dvb_filter_open(sc.rule->pid, sc.rule->table,
							 sc.rule->table == 0x40 && sc.rule->nids ? 0xFE : 0xFF);
				if (sc.num)
					dvb_filter_buffer(sc.num, 64 * 1024);
				sc.nseen = 0;
				sc.news = now;
			}
			sc.t0 = now;
			sc.state = TABLES;
		} else if (now - sc.t0 > LOCK_MS) {
			sc.state = REPORT;
		}
		break;
	case TABLES:
		while ((len = dvb_filter_read(sc.pat, sc.sec)) > 0)
			if (si_pat(sc.sec, len, &sc.tsid, pat_program, NULL))
				sc.have_pat |= all_sections(sc.pat_got, sc.sec);
		/* both may have several sections, and come in any order */
		for (i = 0; i < 8 && (len = dvb_filter_read(sc.sdt, sc.sec)) > 0; i++)
			if (si_sdt(sc.sec, len, &sc.onid, sdt_service, NULL))
				sc.have_sdt |= all_sections(sc.sdt_got, sc.sec);
		while (sc.num && (len = dvb_filter_read(sc.num, sc.sec)) > 0)
			number_section(sc.sec, len, now);
		if (sc.num ? (sc.have_pat && sc.have_sdt && now - sc.news > QUIET_MS) || now - sc.t0 > NUMBERS_MS :
		    (sc.have_pat && sc.have_sdt) || now - sc.t0 > TABLES_MS) {
			uint16_t pid[SERVICES];

			close_all();
			for (i = 0; i < sc.ns; i++)
				pid[i] = sc.s[i].pmt;
			net_tuner_pids(pid, sc.ns);
			sc.state = PMT;
		}
		break;
	case PMT:
		pmt_step(now);
		break;
	case REPORT:
		close_all();
		for (i = 0; i < sc.ns; i++) {
			struct scan_service *s = &sc.s[i];

			/* what has a picture or a sound: data services are not channels */
			if (!s->has_pmt || (!s->es.vpid && !s->es.naudio) || (!s->es.vpid && !s->name[0]))
				continue;
			s->onid = sc.onid;
			s->tsid = sc.tsid;
			if (s->es.vpid)
				sc.tv++;
			else
				sc.radio++;
			sc.found(tp, s);
		}
		sc.i++;
		sc.state = TUNE;
		break;
	}
	st->done = sc.i;
	st->total = sc.n;
	st->lock = sc.lock;
	st->tp = sc.i < sc.n ? &sc.tps[sc.i] : NULL;
	st->tv = sc.tv;
	st->radio = sc.radio;
	return sc.state != IDLE;
}
