/*
 * shape.c: logical UTF-8 to the glyphs in the order they are drawn, left to right.  Arabic letters take their
 * contextual forms (presentation forms B, with the lam-alef ligatures); right-to-left runs (Arabic, Hebrew) are
 * reversed, keeping marks behind their letters and numbers readable.  A small subset of the Unicode bidirectional
 * algorithm, enough for one line of a programme name or description.
 */
#include <string.h>
#include "shape.h"


#include "../tables/arabic.h"

int gfx_is_mark(unsigned int c)
{
	return (c >= 0x0300 && c < 0x0370) || (c >= 0x0591 && c <= 0x05C7 && c != 0x05BE && c != 0x05C0 && c != 0x05C3 &&
		c != 0x05C6) || (c >= 0x064B && c <= 0x065F) || c == 0x0670 || c == 0x0E31 || (c >= 0x0E34 && c <= 0x0E3A) ||
		(c >= 0x0E47 && c <= 0x0E4E);
}

/* does the letter join the one after it (in logical order) / the one before it? */
static int joins_next(unsigned int c)
{
	return c == 0x0640 || (c >= 0x0621 && c <= 0x064A && arabic[c - 0x0621].n == 4);
}

static int joins_prev(unsigned int c)
{
	return c == 0x0640 || (c >= 0x0621 && c <= 0x064A && arabic[c - 0x0621].n >= 2);
}

static int shape_arabic(uint16_t *c, int n)
{
	int i, j, out = 0, prev_joins = 0;

	for (i = 0; i < n; i++) {
		unsigned int x = c[i];
		int before, after = 0;

		if (gfx_is_mark(x)) {
			c[out++] = x;
			continue;
		}
		before = prev_joins && joins_prev(x);
		for (j = i + 1; j < n && gfx_is_mark(c[j]); j++)
			;
		if (x == 0x0644 && j < n && (c[j] == 0x0622 || c[j] == 0x0623 || c[j] == 0x0625 || c[j] == 0x0627)) {
			unsigned int lig = c[j] == 0x0622 ? 0xFEF5 : c[j] == 0x0623 ? 0xFEF7 : c[j] == 0x0625 ? 0xFEF9 : 0xFEFB;

			c[out++] = lig + before;
			for (i++; i < j; i++)
				c[out++] = c[i];
			prev_joins = 0;
			continue;
		}
		if (j < n)
			after = joins_next(x) && joins_prev(c[j]);
		prev_joins = joins_next(x);
		if (x >= 0x0621 && x <= 0x064A && arabic[x - 0x0621].n) {
			int form = before ? (after ? 3 : 1) : (after ? 2 : 0);

			x = 0xFE00 + arabic[x - 0x0621].iso + (form < arabic[x - 0x0621].n ? form : 0);
		}
		c[out++] = x;
	}
	return out;
}

enum dir { NEUTRAL, LTR, RTL, NUMBER };

static enum dir direction(unsigned int c)
{
	if ((c >= '0' && c <= '9') || (c >= 0x0660 && c <= 0x0669) || (c >= 0x06F0 && c <= 0x06F9))
		return NUMBER;
	if ((c >= 0x0590 && c < 0x0900 && c != 0x060C && c != 0x061B && c != 0x061F) || (c >= 0xFB1D && c <= 0xFEFC))
		return RTL;
	if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0x00C0 && c < 0x0590 && c != 0x00D7 && c != 0x00F7) ||
	    (c >= 0x0E00 && c < 0x2000))
		return LTR;
	return NEUTRAL;
}

static unsigned int mirror(unsigned int c)
{
	static const char pairs[] = "()[]{}<>";
	const char *p = c < 128 && c ? strchr(pairs, (int)c) : 0;

	return p ? (unsigned int)pairs[(p - pairs) ^ 1] : c;
}

static void reverse(uint16_t *c, uint8_t *level, int from, int to)
{
	for (to--; from < to; from++, to--) {
		uint16_t t = c[from];
		uint8_t l = level[from];

		c[from] = c[to];
		level[from] = level[to];
		c[to] = t;
		level[to] = l;
	}
}

static unsigned int next_cp(const char **s)
{
	const unsigned char *p = (const void *)*s;
	unsigned int c = *p++;
	int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;

	if (more)
		c &= 0x3F >> more;
	while (more-- && (*p & 0xC0) == 0x80)
		c = c << 6 | (*p++ & 0x3F);
	*s = (const char *)p;
	return c > 0xFFFF ? '?' : c;
}

int gfx_shape(const char *utf8, uint16_t *out, int *rtl)
{
	uint8_t level[SHAPE_MAX];
	int n = 0, i, j, base = -1, any = 0, lv, max = 0;
	enum dir last;

	while (*utf8 && n < SHAPE_MAX) {
		out[n] = next_cp(&utf8);
		if (direction(out[n]) == RTL)
			any = 1;
		if (base < 0 && (direction(out[n]) == LTR || direction(out[n]) == RTL))
			base = direction(out[n]) == RTL;
		n++;
	}
	*rtl = base == 1;
	if (!any)
		return n;
	n = shape_arabic(out, n);
	/* levels: letters by their script, numbers left to right inside the run they follow, neutrals between two of
	 * the same direction join it, else the line's */
	last = base ? RTL : LTR;
	for (i = 0; i < n; i++) {
		enum dir d = direction(out[i]);

		/* "11:30", "1.5": a separator between two digits is part of the number */
		if (d == NEUTRAL && i && i + 1 < n && direction(out[i - 1]) == NUMBER && direction(out[i + 1]) == NUMBER &&
		    out[i] < 128 && strchr(".,:/", out[i]))
			d = NUMBER;
		if (gfx_is_mark(out[i])) {
			level[i] = i ? level[i - 1] : base;
		} else if (d == LTR) {
			level[i] = base ? 2 : 0;
			last = LTR;
		} else if (d == RTL) {
			level[i] = 1;
			last = RTL;
		} else if (d == NUMBER) {
			level[i] = last == RTL || base ? 2 : 0;
		} else {
			enum dir next = base ? RTL : LTR;

			for (j = i + 1; j < n; j++) {
				enum dir e = direction(out[j]);

				if (e != NEUTRAL) {
					next = e == NUMBER ? last : e;
					break;
				}
			}
			level[i] = next == last ? (last == RTL ? 1 : base ? 2 : 0) : base;
		}
	}
	for (i = 0; i < n; i++) {
		if (level[i] & 1)
			out[i] = mirror(out[i]);
		if (level[i] > max)
			max = level[i];
	}
	for (lv = max; lv > 0; lv--)
		for (i = 0; i < n; i = j + 1) {
			for (j = i; j < n && level[j] >= lv; j++)
				;
			if (j > i)
				reverse(out, level, i, j);
		}
	/* a reversed run has its marks before their letter: put them back behind it */
	for (i = 0; i < n; i = j + 1) {
		for (j = i; j < n && gfx_is_mark(out[j]) && (level[j] & 1); j++)
			;
		if (j > i && j < n)
			reverse(out, level, i, j + 1);
	}
	return n;
}
