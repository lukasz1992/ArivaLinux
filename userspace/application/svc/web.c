/* web.c: see web.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "web.h"

/* ---- stations: "name|address" lines ------------------------------------------------------------------------- */

static int station(struct station *s, char *line)
{
	char *bar = strchr(line, '|');

	if (!bar)
		return 0;
	*bar++ = 0;
	bar[strcspn(bar, "\r\n")] = 0;
	snprintf(s->name, sizeof(s->name), "%.63s", line);
	snprintf(s->url, sizeof(s->url), "%.255s", bar);
	return s->url[0] != 0;
}

int stations_load(const char *file, const char *preset, struct station *s, int max)
{
	FILE *f = fopen(file, "r");
	char line[384];
	int n = 0;

	if (!f)
		f = fopen(preset, "r");
	if (f) {
		while (n < max && fgets(line, sizeof(line), f))
			n += station(&s[n], line);
		fclose(f);
	}
	return n;
}

int stations_save(const char *file, const struct station *s, int n)
{
	char tmp[300];
	FILE *f;
	int i;

	snprintf(tmp, sizeof(tmp), "%s.new", file);	/* whole or not at all */
	f = fopen(tmp, "w");
	if (!f)
		return -1;
	for (i = 0; i < n; i++) {
		fputs(s[i].name, f);
		fputc('|', f);
		fputs(s[i].url, f);
		fputc('\n', f);
	}
	i = ferror(f);
	return fclose(f) || i || rename(tmp, file) ? -1 : 0;
}

/* ---- M3U: "#EXTINF:-1 tvg-x="..",Name" and the address on the next line -------------------------------------- */
int m3u_load(const char *file, struct m3u_entry *e, int max)
{
	FILE *f = fopen(file, "r");
	char line[1024], name[64] = "";
	long at;
	int n = 0;

	if (!f)
		return 0;
	for (at = ftell(f); n < max && fgets(line, sizeof(line), f); at = ftell(f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!strncmp(line, "#EXTINF", 7)) {
			const char *p = line;
			int quoted = 0;

			for (; *p && (quoted || *p != ','); p++)	/* a comma in tvg-name="a,b" is not it */
				quoted ^= *p == '"';
			snprintf(name, sizeof(name), "%.63s", *p ? p + 1 : "");
		} else if (!strncasecmp(line, "http://", 7) || !strncasecmp(line, "https://", 8)) {
			snprintf(e[n].name, sizeof(e[n].name), "%.63s", name[0] ? name : line);
			e[n++].at = at;
			name[0] = 0;
		}
	}
	fclose(f);
	return n;
}

int m3u_url(const char *file, long at, char *url, size_t n)
{
	FILE *f = fopen(file, "r");
	int ok = f && !fseek(f, at, SEEK_SET) && fgets(url, n, f);

	if (f)
		fclose(f);
	if (ok)
		url[strcspn(url, "\r\n")] = 0;
	return ok ? 0 : -1;
}
