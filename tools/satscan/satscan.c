/* satscan: the application's own scanner and database on the PC, over the captures of capture.py (APP_TS), for
 * several operator lists at once.  APP_CONF: where "channels" is written.
 *   satscan RESDIR LIST...      LIST: an operator of operators.txt, or NAME=MHz:pol:ksym:s2:mod[,...]
 * The numbers of the first list are the operator's own; each further list begins at the next round thousand.
 * Built with the application's app/db.c, app/mem.c, dvb/{scan,psi,epg,text,fe_file}.c (-DGFX_HOST -lpthread). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../userspace/application/app/db.h"

#define OP_TPS 48
#define NUMBERS 3000

static struct number { uint16_t onid, tsid, sid, lcn; } numbers[NUMBERS];
static int nnumbers, offset, found_now;

static void number(uint16_t onid, uint16_t tsid, uint16_t sid, uint16_t lcn)
{
	int i;

	for (i = 0; i < nnumbers; i++)
		if (numbers[i].sid == sid && numbers[i].tsid == tsid && numbers[i].onid == onid) {
			if (lcn < numbers[i].lcn)
				numbers[i].lcn = lcn;
			return;
		}
	if (nnumbers < NUMBERS)
		numbers[nnumbers++] = (struct number){ onid, tsid, sid, lcn };
}

static void found(const struct tp *tp, const struct scan_service *s)
{
	struct channel c;
	int i;

	memset(&c, 0, sizeof(c));
	if (s->name[0])
		snprintf(c.name, sizeof(c.name), "%s", s->name);
	else
		snprintf(c.name, sizeof(c.name), "%u MHz · %u", tp->khz / 1000, s->sid);
	snprintf(c.provider, sizeof(c.provider), "%.23s", s->provider);
	c.tp = *tp;
	c.onid = s->onid, c.tsid = s->tsid, c.sid = s->sid, c.pmt = s->pmt;
	c.es = s->es;
	c.flags = (s->es.vpid ? 0 : CH_RADIO) | (s->scrambled ? CH_SCRAMBLED : 0);
	for (i = 0; i < c.es.naudio; i++)
		if (!strcmp(c.es.audio[i].lang, "pol")) {
			c.audio = i;
			break;
		}
	if (!db_find(&c) && db_add(&c))
		found_now++;
}

static int parse(const char *t, struct tp *tp, char sep)
{
	unsigned mhz, ksym, s2, mod, fec = 0;
	char pol, f[64];

	snprintf(f, sizeof(f), "%%u%c%%c%c%%u%c%%u%c%%u%c%%u", sep, sep, sep, sep, sep);
	if (sscanf(t, f, &mhz, &pol, &ksym, &s2, &mod, &fec) < 5)
		return 0;
	*tp = (struct tp){ .sat = 0, .pol_h = pol == 'h', .s2 = s2, .mod = mod, .fec = fec, .khz = mhz * 1000, .ksym = ksym };
	return 1;
}

/* an operator's section of operators.txt: the rule of its numbers and its transponders */
static int operator(const char *res, const char *name, struct tp *tps, struct scan_rule *rule)
{
	char path[512], line[200], op[32], where[8], ids[80], tag[8], *p, *end;
	int n = 0, in = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/operators.txt", res);
	f = fopen(path, "r");
	while (f && fgets(line, sizeof(line), f)) {
		if (line[0] == 'O') {
			ids[0] = tag[0] = 0;
			if (in)
				break;
			if (sscanf(line, "O|%31[^|]|%*[^|]|%7[^|]|%79[^|]|%7s", op, where, ids, tag) == 4 && !strcmp(op, name)) {
				in = 1;
				rule->table = strtoul(where, NULL, 16);
				rule->pid = rule->table == 0x40 ? 0x10 : rule->table == 0x4a ? 0x11 : 0x3b6;
				rule->tag = strtoul(tag, NULL, 16);
				rule->number = number;
				for (p = ids; *p && rule->nids < 8; p = *end ? end + 1 : end)
					rule->ids[rule->nids++] = strtoul(p, &end, 16);
			}
		} else if (in && line[0] == 'T' && n < OP_TPS) {
			n += parse(line + 2, &tps[n], '|');
		}
	}
	if (f)
		fclose(f);
	return n;
}

static int own(const struct channel *c)
{
	return c->lcn;
}

int main(int argc, char **argv)
{
	static struct tp tps[OP_TPS];
	int l, i;

	if (argc < 3)
		return 2;
	db_load(argv[1]);
	for (l = 2; l < argc; l++) {
		struct scan_rule rule = { 0 };
		struct scan_status st;
		char *eq = strchr(argv[l], '=');
		int n = 0, before = db_count(LIST_ALL), seq = 0, numbered = 0, top = 0;

		if (eq) {
			char *t = strtok(eq + 1, ",");

			*eq = 0;
			for (; t && n < OP_TPS; t = strtok(NULL, ","))
				n += parse(t, &tps[n], ':');
		} else {
			n = operator(argv[1], argv[l], tps, &rule);
		}
		if (!n) {
			fprintf(stderr, "%s: no transponders\n", argv[l]);
			return 1;
		}
		nnumbers = 0;
		found_now = 0;
		scan_numbers(rule.number ? &rule : NULL);
		scan_start(tps, n, db_port_of, &db_lnb, found);
		while (scan_step(&st))
			;
		/* numbers: the operator's, else the order of finding; lists after the first are moved up */
		for (i = 0; i < db_count(LIST_ALL); i++) {
			struct channel *c = db_nth(LIST_ALL, i);
			int k;

			if (i < before)
				continue;
			c->lcn = 0;
			for (k = 0; k < nnumbers; k++)
				if (numbers[k].sid == c->sid && numbers[k].tsid == c->tsid && numbers[k].onid == c->onid) {
					c->lcn = numbers[k].lcn + offset;
					numbered++;
				}
			if (c->lcn > top)
				top = c->lcn;
		}
		for (i = before; i < db_count(LIST_ALL); i++) {
			struct channel *c = db_nth(LIST_ALL, i);

			if (!c->lcn) {
				c->lcn = (top ? top : offset) + ++seq;
			}
		}
		printf("%s: %d new channels on %d transponders, %d with the operator's number, numbers from %d to %d\n",
		       argv[l], found_now, n, numbered, offset + 1, (top ? top : offset) + seq);
		offset = ((top ? top : offset) + seq) / 1000 * 1000 + 1000;
	}
	db_renumber(own);
	db_save_channels();
	return 0;
}
