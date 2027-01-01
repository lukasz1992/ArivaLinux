/* fastscan.c: the channels of one operator: its transponders are searched and the list is put in the operator's
 * order, taken from its NIT, BAT or FastScan table.  The operators are in res/operators.txt (tools/mkoperators.py). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui.h"
#include "../dvb/dvb.h"
#include "mem.h"
#include "logo.h"

#define OPERATORS	8
#define OP_TPS		32
#define NUMBERS		2000

struct operator { char name[24], sat[24]; long at; };
struct number { uint16_t onid, tsid, sid, lcn; };

static struct operator op[OPERATORS];
static int nops;
static struct tp op_tp[OP_TPS];
static struct scan_job job;
static struct scan_rule rule;
static struct number *numbers;
static int nnumbers;

static const char *file(char *path, size_t n)
{
	snprintf(path, n, "%s/operators.txt", ui_res_dir());
	return path;
}

static int count(const struct page *p)
{
	char path[256], line[160];
	FILE *f;
	long at;

	(void)p;
	if (nops || !(f = fopen(file(path, sizeof(path)), "r")))
		return nops;
	for (at = 0; nops < OPERATORS && fgets(line, sizeof(line), f); at = ftell(f))
		if (sscanf(line, "O|%23[^|]|%23[^|]", op[nops].name, op[nops].sat) == 2)
			op[nops++].at = at;
	fclose(f);
	return nops;
}

static void row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i < nops) {
		snprintf(r->label, sizeof(r->label), "%s", op[i].name);
		snprintf(r->value, sizeof(r->value), "%s", op[i].sat);
	}
}

static void number(uint16_t onid, uint16_t tsid, uint16_t sid, uint16_t lcn)
{
	int i;

	for (i = 0; i < nnumbers; i++)
		if (numbers[i].sid == sid && numbers[i].tsid == tsid && numbers[i].onid == onid) {
			if (lcn < numbers[i].lcn)	/* in several bouquets: the first place */
				numbers[i].lcn = lcn;
			return;
		}
	if (nnumbers < NUMBERS)
		numbers[nnumbers++] = (struct number){ onid, tsid, sid, lcn };
}

static int number_of(const struct channel *c)
{
	int i;

	for (i = 0; i < nnumbers; i++)
		if (numbers[i].sid == c->sid && numbers[i].tsid == c->tsid && numbers[i].onid == c->onid)
			return numbers[i].lcn;
	return 0;
}

/* the scan is being saved: the operator's order */
static const char *finish(void)
{
	static char text[64];

	if (nnumbers) {
		db_renumber(number_of);
		snprintf(text, sizeof(text), T("fast.numbered"), nnumbers);
	} else {
		snprintf(text, sizeof(text), "%s", T("fast.no_numbers"));
	}
	logo_wanted();
	return text;
}

/* the operator's section of the file: where the numbers are and the transponders */
static int load(const struct operator *o)
{
	char path[256], line[160], where[4], ids[80], *p, *end;
	FILE *f = fopen(file(path, sizeof(path)), "r");
	unsigned int tag = 0, mhz, ksym, s2, mod, fec;
	int n = 0, si = -1, i;
	char pol;

	if (!f || fseek(f, o->at, SEEK_SET) || !fgets(line, sizeof(line), f)) {
		if (f)
			fclose(f);
		return 0;
	}
	for (i = 0; i < nsats; i++)
		if (!strcmp(sats[i].name, o->sat))
			si = i;
	if (si < 0)		/* renamed in the editor: the two built-in ones by their places */
		si = strstr(o->sat, "13") ? 0 : 1;
	memset(&rule, 0, sizeof(rule));
	p = line + 2;
	for (i = 0; i < 2 && p; i++)		/* past the name and the satellite */
		p = strchr(p, '|') ? strchr(p, '|') + 1 : NULL;
	if (!p) {
		fclose(f);
		return 0;
	}
	snprintf(where, sizeof(where), "%.*s", (int)strcspn(p, "|"), p);
	p += strcspn(p, "|");
	p += *p == '|';
	snprintf(ids, sizeof(ids), "%.*s", (int)strcspn(p, "|"), p);
	p += strcspn(p, "|");
	p += *p == '|';
	tag = strtoul(p, NULL, 16);
	rule.table = strtoul(where, NULL, 16);
	rule.pid = rule.table == 0x40 ? 0x10 : rule.table == 0x4a ? 0x11 : 0x3b6;
	rule.tag = tag;
	rule.number = number;
	for (p = ids; *p && rule.nids < 8; p = *end ? end + 1 : end)
		rule.ids[rule.nids++] = strtoul(p, &end, 16);
	while (n < OP_TPS && fgets(line, sizeof(line), f) && line[0] == 'T')
		if (sscanf(line, "T|%u|%c|%u|%u|%u|%u", &mhz, &pol, &ksym, &s2, &mod, &fec) == 6)
			op_tp[n++] = (struct tp){ .sat = si, .pol_h = pol == 'h', .s2 = s2, .mod = mod, .fec = fec,
						  .khz = mhz * 1000, .ksym = ksym };
	fclose(f);
	return n;
}

static void key(struct view *v, const struct page *p, int k, int cur)
{
	int n;

	(void)v, (void)p;
	if (k != K_OK || cur >= nops || ui_busy())
		return;
	if (!numbers)
		numbers = mem_keep(NUMBERS * sizeof(*numbers));
	n = load(&op[cur]);
	if (!numbers || !n)
		return;
	nnumbers = 0;
	job = (struct scan_job){ op_tp, n, &rule, finish };
	ui_open(&scan_view, &job);
}

const struct page pg_fastscan = { "scan.fast", FULL, { 0 }, count, row, key, 0, 0 };

void ui_fastscan_reserve(void)
{
	numbers = mem_keep(NUMBERS * sizeof(*numbers));
}
