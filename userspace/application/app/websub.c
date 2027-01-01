/* websub.c: WebVTT subtitles beside an HLS stream.  Three requests one after the other (the master playlist, the
 * subtitles' own, the file), then the file is read along with the picture, one cue in memory. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ui.h"
#include "websub.h"
#include "../svc/net.h"
#include "../dvb/ttx.h"
#include "../../fetch/http.h"

#define SUB_FILE "/tmp/app-sub.vtt"

static struct fetch fetch = FETCH_INIT;
static int step;			/* 0: nothing; 1, 2, 3: the request on its way; 4: the file is there */
static char *url;			/* of the request; two more to work with */
static FILE *file;
static int from, to, last;		/* the cue in memory, ms; the place asked about before */
static char text[256];

void websub_stop(void)
{
	fetch_kill(&fetch);
	if (file)
		fclose(file);
	file = NULL;
	free(url);
	url = NULL;
	if (step)
		unlink(SUB_FILE);
	step = from = to = last = 0;
	text[0] = 0;
}

void websub_start(const char *master)
{
	websub_stop();
	url = malloc(3 * FETCH_URL_MAX);
	if (!url)
		return;
	snprintf(url, FETCH_URL_MAX, "%s", master);
	step = 1;
	fetch_get(&fetch, url, NULL, SUB_FILE);
}

/* the address in the playlist that has come in, whole, into url; 0: there is one */
static int next_url(int master)
{
	char *line = url + FETCH_URL_MAX, *rel = NULL, *e;
	FILE *f = fopen(SUB_FILE, "r");

	while (f && !rel && fgets(line, FETCH_URL_MAX, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!master) {
			if (line[0] && line[0] != '#')
				rel = line;
		} else if (!strncmp(line, "#EXT-X-MEDIA:", 13) && strstr(line, "TYPE=SUBTITLES") &&
			   strstr(line, "DEFAULT=YES") && (rel = strstr(line, "URI=\"")) && (e = strchr(rel += 5, '"'))) {
			*e = 0;
		}
	}
	if (f)
		fclose(f);
	if (!rel)
		return -1;
	url_resolve(line + FETCH_URL_MAX, FETCH_URL_MAX, url, rel);
	memcpy(url, line + FETCH_URL_MAX, FETCH_URL_MAX);
	return 0;
}

/* a letter with its accent apart (o, U+0301) is one character in our fonts; an accent they do not know goes */
void utf8_compose(char *s)
{
	static const uint8_t marks[] = {		/* U+0300 .. U+030C, as ISO 6937 numbers them */
		1, 2, 3, 4, 5, 0, 6, 7, 8, 0, 10, 13, 15,
	};
	char *out = s, *start = s;

	while (*s) {
		int c = (uint8_t)s[0] == 0xCC ? (uint8_t)s[1] - 0x80 : -1, mark;
		uint16_t u;

		if (c < 0 || c > 0x3F) {
			*out++ = *s++;
			continue;
		}
		s += 2;
		mark = c < (int)sizeof(marks) ? marks[c] : c == 0x27 ? 11 : c == 0x28 ? 14 : 0;
		u = mark && out > start ? ttx_compose(mark, out[-1]) : 0;
		if (u) {		/* two bytes for the letter's one and the accent's two */
			out[-1] = 0xC0 | u >> 6;
			*out++ = 0x80 | (u & 0x3F);
		}
	}
	*out = 0;
}

/* "01:02:03.456" or "02:03.456"; -1: not a time */
static int time_of(const char *s)
{
	int v = 0, part = 0, digits = 0;

	for (; *s && *s != ' ' && *s != '\t'; s++) {
		if (*s >= '0' && *s <= '9' && digits < 4) {
			part = part * 10 + *s - '0';
			digits++;
		} else if (*s == ':' && digits) {
			v = (v + part) * 60;
			part = digits = 0;
		} else if (*s == '.' && digits) {
			return v > 400000 ? -1 : (v + part) * 1000 + atoi(s + 1);
		} else {
			return -1;
		}
	}
	return -1;
}

/* a line of a cue without its tags and entities, after what text[] has */
static void add_line(const char *s)
{
	static const struct { const char *name, *is; } ent[] = {
		{ "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&nbsp;", " " }, { "&lrm;", "" }, { "&rlm;", "" },
	};
	size_t n = strlen(text), i;

	if (n && n + 1 < sizeof(text))
		text[n++] = '\n';
	while (*s && n + 1 < sizeof(text)) {
		if (*s == '<') {
			const char *e = strchr(s, '>');

			if (!e)
				break;
			s = e + 1;
			continue;
		}
		if (*s == '&') {
			for (i = 0; i < sizeof(ent) / sizeof(ent[0]); i++)
				if (!strncmp(s, ent[i].name, strlen(ent[i].name)))
					break;
			if (i < sizeof(ent) / sizeof(ent[0])) {
				s += strlen(ent[i].name);
				if (*ent[i].is)
					text[n++] = *ent[i].is;
				continue;
			}
		}
		text[n++] = *s++;
	}
	text[n] = 0;
	db_utf8_cut(text);
	utf8_compose(text);
}

/* 0: the file has ended */
static int next_cue(void)
{
	char line[512], *arrow;

	text[0] = 0;
	while (fgets(line, sizeof(line), file)) {
		arrow = strstr(line, " --> ");
		if (!arrow)
			continue;
		from = time_of(line);
		to = time_of(arrow + 5);
		while (fgets(line, sizeof(line), file)) {
			line[strcspn(line, "\r\n")] = 0;
			if (!line[0])
				break;
			add_line(line);
		}
		if (from >= 0 && to > from)
			return 1;
		text[0] = 0;
	}
	return 0;
}

const char *websub_text(int pos_ms)
{
	if (step >= 1 && step <= 3) {
		fetch_poll(&fetch);
		if (fetch.done != 1)
			return "";
		if (fetch.status || (step < 3 && next_url(step == 1))) {
			websub_stop();		/* none, or not to be had */
			return "";
		}
		fetch_kill(&fetch);
		if (++step < 4) {
			fetch_get(&fetch, url, NULL, SUB_FILE);
			return "";
		}
		free(url);
		url = NULL;
		file = fopen(SUB_FILE, "r");
		from = to = 0;
	}
	if (step != 4 || !file || pos_ms < 0)
		return "";
	if (pos_ms < last - 500) {		/* gone back: from the beginning of the file again */
		rewind(file);
		from = to = 0;
	}
	last = pos_ms;
	while (pos_ms >= to)
		if (!next_cue())
			from = to = INT_MAX;	/* no more (unless the viewer goes back) */
	return pos_ms >= from ? text : "";
}
