/*
 * zone.c: time zones.  res/zones.txt has one "Name RULE" line per zone, sorted by name; the rule is a POSIX TZ string,
 * which the library takes as it is (summer time included).  The choice is kept as a hash of the name: it stays the same
 * zone when a newer list has more of them.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "db.h"
#include "zone.h"

#define ZONES 480
#define REGIONS 16
#define DEFAULT "Europe/Warsaw"

static char *text;				/* the file, cut into strings */
static const char *names[ZONES], *rules[ZONES];
static char regions[REGIONS][12];
static int first[REGIONS + 1], nzones, nregions;

static int hash(const char *s)
{
	uint32_t h = 2166136261u;

	for (; *s; s++)
		h = (h ^ (unsigned char)*s) * 16777619u;
	return (int)(h | 1);			/* 0: none chosen */
}

static int find(int h)
{
	int i;

	for (i = 0; i < nzones; i++)
		if (hash(names[i]) == h)
			return i;
	return -1;
}

void zone_load(const char *res_dir)
{
	char path[256], *p, *e;
	long size;
	FILE *f;

	snprintf(path, sizeof(path), "%s/zones.txt", res_dir);
	f = fopen(path, "r");
	if (!f)
		return;
	if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && size < 32768 && (text = malloc(size + 1))) {
		rewind(f);
		text[fread(text, 1, size, f)] = 0;
		for (p = text; *p && nzones < ZONES; p = e) {
			char *rule, *slash;
			size_t n;

			e = p + strcspn(p, "\n");
			if (*e)
				*e++ = 0;
			rule = strchr(p, ' ');
			slash = strchr(p, '/');
			if (!rule || !slash || slash > rule)
				continue;
			*rule++ = 0;
			n = slash - p;
			if (n >= sizeof(regions[0]))
				continue;
			if (!nregions || strncmp(regions[nregions - 1], p, n) || regions[nregions - 1][n]) {
				if (nregions == REGIONS)
					break;
				memcpy(regions[nregions], p, n);
				first[nregions++] = nzones;
			}
			names[nzones] = p;
			rules[nzones++] = rule;
		}
		first[nregions] = nzones;
	}
	fclose(f);
}

const char *zone_name(int i)
{
	return i >= 0 && i < nzones ? names[i] : "";
}

int zone_current(void)
{
	static const char *const before[] = { DEFAULT, "Europe/London", "Europe/Kyiv", "Etc/UTC" };
	int h = db_get("tzone", 0), old = db_get("tz", 0), i;

	i = find(h ? h : hash(before[old >= 0 && old < 4 ? old : 0]));
	return i >= 0 ? i : find(hash(DEFAULT));
}

void zone_apply(void)
{
	int i = zone_current();

	setenv("TZ", i >= 0 ? rules[i] : "CET-1CEST,M3.5.0,M10.5.0/3", 1);
	tzset();
}

void zone_choose(int i)
{
	if (i >= 0 && i < nzones) {
		db_set("tzone", hash(names[i]));
		zone_apply();
	}
}

int zone_regions(void)
{
	return nregions;
}

const char *zone_region(int r)
{
	return r >= 0 && r < nregions ? regions[r] : "";
}

int zone_first(int r, int *count)
{
	if (r < 0 || r >= nregions) {
		*count = 0;
		return 0;
	}
	*count = first[r + 1] - first[r];
	return first[r];
}
