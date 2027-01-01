/* json.c: see json.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "json.h"

#define PATH_MAX_	192

struct walk {
	FILE *f;
	int c;				/* the character read ahead; EOF at the end */
	char path[PATH_MAX_];
	char val[JSON_VAL];
	json_fn on;
	void *ctx;
};
static struct walk w;			/* one reply at a time: all are read from the main loop */

static void put(char *out, size_t *o, size_t n, unsigned int c)
{
	if (*o + 1 < n)
		out[(*o)++] = c;
}

/* a \u escape as UTF-8; half of a surrogate pair is not a character here */
static void put_utf8(char *out, size_t *o, size_t n, unsigned int c)
{
	if (c >= 0xD800 && c < 0xE000)
		c = '?';
	if (c < 0x80) {
		put(out, o, n, c);
	} else if (c < 0x800) {
		put(out, o, n, 0xC0 | c >> 6);
		put(out, o, n, 0x80 | (c & 63));
	} else {
		put(out, o, n, 0xE0 | c >> 12);
		put(out, o, n, 0x80 | (c >> 6 & 63));
		put(out, o, n, 0x80 | (c & 63));
	}
}

/* the string at w.c == '"', unescaped into out; leaves the character after its closing quote in w.c */
static int text(char *out, size_t n)
{
	size_t o = 0;
	int c, ok = 0;

	while ((c = getc(w.f)) != EOF) {
		if (c == '"') {
			ok = 1;
			break;
		}
		if (c == '\\') {
			c = getc(w.f);
			if (c == EOF)
				break;
			if (c == 'u') {
				char hex[5];
				int k;

				for (k = 0; k < 4; k++)
					hex[k] = getc(w.f);
				hex[4] = 0;
				put_utf8(out, &o, n, strtoul(hex, NULL, 16));
				continue;
			}
			if (c == 'n' || c == 't' || c == 'r')
				c = ' ';
		}
		put(out, &o, n, c);
	}
	out[o] = 0;
	w.c = ok ? getc(w.f) : EOF;
	return ok;
}

/* a string, or a number, true, false, null: its characters, up to the end of the token */
static int scalar(void)
{
	size_t o = 0;

	if (w.c == '"')
		return text(w.val, sizeof(w.val));
	while (w.c != EOF && !strchr(",}] \t\r\n", w.c)) {
		put(w.val, &o, sizeof(w.val), w.c);
		w.c = getc(w.f);
	}
	w.val[o] = 0;
	return o > 0;
}

static void skip_space(void)
{
	while (w.c == ' ' || w.c == '\t' || w.c == '\r' || w.c == '\n')
		w.c = getc(w.f);
}

/* the value at w.c, whose path is in w.path; 0: the reply is not what it should be */
static int value(void)
{
	size_t at = strlen(w.path);
	int close;

	skip_space();
	if (w.c != '{' && w.c != '[') {
		if (!scalar())
			return 0;
		w.on(w.ctx, EV_VALUE, w.path, w.val);
		return 1;
	}
	close = w.c == '{' ? '}' : ']';
	w.on(w.ctx, EV_BEGIN, w.path, "");
	w.c = getc(w.f);
	skip_space();
	while (w.c != close) {
		char key[64];

		w.path[at] = 0;
		if (close == '}') {
			if (w.c != '"' || !text(key, sizeof(key)))
				return 0;
			skip_space();
			if (w.c != ':')
				return 0;
			w.c = getc(w.f);
		} else {
			snprintf(key, sizeof(key), "[]");
		}
		if (snprintf(w.path + at, sizeof(w.path) - at, "/%s", key) >= (int)(sizeof(w.path) - at))
			return 0;
		if (!value())
			return 0;
		skip_space();
		if (w.c == ',') {
			w.c = getc(w.f);
			skip_space();
		} else if (w.c != close) {
			return 0;
		}
	}
	w.path[at] = 0;
	w.on(w.ctx, EV_END, w.path, "");
	w.c = getc(w.f);
	return 1;
}

int json_walk(const char *file, json_fn on, void *ctx)
{
	int ok;

	w.f = fopen(file, "r");
	if (!w.f)
		return 0;
	w.on = on;
	w.ctx = ctx;
	w.path[0] = 0;
	w.c = getc(w.f);
	ok = value();
	fclose(w.f);
	return ok;
}
