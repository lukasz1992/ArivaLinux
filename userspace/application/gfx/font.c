/*
 * font.c: bitmap fonts with 4 levels of coverage (2 bpp), made by tools/mkfont.py.
 * File: "AFN1", u16 faces, u16 0; per face: u16 line, u16 glyphs, u32 offset of the glyph table, u32 offset of the
 * bitmaps; glyph table (sorted by code point): u16 cp, u8 advance, i8 x, i8 y (from the line's top), u8 w, u8 h,
 * u8 0, u32 bitmap offset.  A bitmap is w * h 2-bit values, row after row, least significant bits first.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gfx.h"
#include "shape.h"

struct face { uint16_t line, n; uint32_t glyphs, bits; };
struct glyph { uint16_t cp; uint8_t adv; int8_t x, y; uint8_t w, h, pad; uint32_t off; };

void gfx_ramp(uint8_t out[4], uint8_t fg, uint8_t bg);
uint8_t gfx_ramp_half(uint8_t fg, uint8_t bg);

static int loaded;
static struct face faces[GFX_FACES];
static const uint8_t *data[GFX_FACES];	/* a block per face: no-MMU, one block for all would have to be 512 KiB */

/* GFX_MONO (teletext) is not held whole: a page is in one alphabet, so the block has the common part and one of these.
 * It is taken at start for the largest of them and filled from the file when the alphabet changes. */
static const struct { uint16_t lo, hi; } alphabets[GFX_ALPHABETS] = {
	{ 1, 0 },		/* Latin: the common part alone */
	{ 0x400, 0x52F },	/* Cyrillic */
	{ 0x370, 0x3FF },	/* Greek */
};
static struct face mono_file;		/* GFX_MONO as the file has it */
static int font_fd = -1, mono_alphabet = -1;
static uint8_t *mono;
static size_t mono_size;

/* a glyph the block takes for the alphabet a (Hebrew and Arabic: the teletext decoder has none of them) */
static int wanted(unsigned int cp, int a)
{
	int i;

	if ((cp >= 0x590 && cp <= 0x6FF) || (cp >= 0xFB50 && cp <= 0xFEFF))
		return 0;
	if (cp == 0x3A9)	/* the ohm sign of the supplementary set (G2): on Latin pages too */
		return 1;
	for (i = 1; i < GFX_ALPHABETS; i++)
		if (cp >= alphabets[i].lo && cp <= alphabets[i].hi)
			return i == a;
	return 1;
}

static size_t bitmap_size(const struct glyph *g)
{
	return (g->w * g->h + 3u) / 4;
}

/* the glyphs of alphabet a into out (NULL: only counted): their table, then their bitmaps.  The bytes; 0: a bad file.
 * *n: the glyphs, *bits: where the bitmaps begin */
static size_t mono_build(int a, uint8_t *out, unsigned int *n, size_t *bits)
{
	struct glyph part[32];
	unsigned int i, j, k, count = 0;
	size_t len = 0;

	for (i = 0; i < mono_file.n; i += 32) {
		k = mono_file.n - i < 32 ? mono_file.n - i : 32;
		if (pread(font_fd, part, k * sizeof(part[0]), mono_file.glyphs + i * sizeof(part[0])) !=
		    (ssize_t)(k * sizeof(part[0])))
			return 0;
		for (j = 0; j < k; j++)
			if (wanted(part[j].cp, a)) {
				len += bitmap_size(&part[j]);
				count++;
			}
	}
	*n = count;
	*bits = count * sizeof(struct glyph);
	if (!out)
		return *bits + len;
	len = count = 0;
	for (i = 0; i < mono_file.n; i += 32) {
		k = mono_file.n - i < 32 ? mono_file.n - i : 32;
		if (pread(font_fd, part, k * sizeof(part[0]), mono_file.glyphs + i * sizeof(part[0])) !=
		    (ssize_t)(k * sizeof(part[0])))
			return 0;
		for (j = 0; j < k; j++) {
			struct glyph g = part[j];
			size_t s = bitmap_size(&g);

			if (!wanted(g.cp, a))
				continue;
			if (*bits + len + s > mono_size ||
			    pread(font_fd, out + *bits + len, s, mono_file.bits + g.off) != (ssize_t)s)
				return 0;
			g.off = len;
			memcpy(out + count++ * sizeof(g), &g, sizeof(g));
			len += s;
		}
	}
	return *bits + len;
}

void gfx_mono_alphabet(enum gfx_alphabet a)
{
	unsigned int n;
	size_t bits;

	if (!mono || (int)a == mono_alphabet || (unsigned int)a >= GFX_ALPHABETS)
		return;
	faces[GFX_MONO].n = 0;		/* the block is written over */
	mono_alphabet = -1;
	if (!mono_build(a, mono, &n, &bits))
		return;		/* (no letters until it is tried again, at the next page) */
	faces[GFX_MONO].n = n;
	faces[GFX_MONO].bits = bits;
	mono_alphabet = a;
}

/* the block for GFX_MONO, taken for the largest alphabet; Latin to begin with */
static int mono_load(void)
{
	unsigned int n;
	size_t bits, s;
	int a;

	mono_file = faces[GFX_MONO];
	for (a = 0; a < GFX_ALPHABETS; a++) {
		s = mono_build(a, NULL, &n, &bits);
		if (!s)
			return 0;
		if (s > mono_size)
			mono_size = s;
	}
	mono = mmap(NULL, mono_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mono == MAP_FAILED) {
		mono = NULL;
		return 0;
	}
	data[GFX_MONO] = mono;
	faces[GFX_MONO].n = 0;
	gfx_mono_alphabet(GFX_LATIN);
	return mono_alphabet == GFX_LATIN;
}

int gfx_font_load(const char *path)
{
	struct { char magic[4]; uint16_t n, zero; } head;
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC), i, ok;

	if (fd < 0)
		return -1;
	ok = !fstat(fd, &st) && read(fd, &head, sizeof(head)) == sizeof(head) && !memcmp(head.magic, "AFN1", 4) &&
	     head.n == GFX_FACES && read(fd, faces, sizeof(faces)) == sizeof(faces);
	for (i = 0; ok && i < GFX_FACES; i++) {
		if (i == GFX_MONO)
			continue;		/* below: a part of it at a time */
		size_t end = i + 1 < GFX_FACES ? faces[i + 1].glyphs : (size_t)st.st_size, size = end - faces[i].glyphs;
		void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		ok = size <= (size_t)st.st_size && p != MAP_FAILED && pread(fd, p, size, faces[i].glyphs) == (ssize_t)size;
		data[i] = p;
		faces[i].bits -= faces[i].glyphs;
		if (ok) {		/* nothing in the face may point past its block */
			const struct glyph *g = p;
			int k;

			ok = faces[i].bits <= size && faces[i].n * sizeof(*g) <= size;
			for (k = 0; ok && k < faces[i].n; k++)
				ok = faces[i].bits + g[k].off + (g[k].w * g[k].h + 3u) / 4 <= size;
		}
	}
	if (ok) {
		font_fd = fd;		/* kept: the alphabets are read from it */
		ok = mono_load();
	}
	if (!ok)
		close(fd);
	loaded = ok;
	return ok ? 0 : -1;		/* on failure the program ends: nothing to undo */
}

int gfx_line_height(enum gfx_face f)
{
	return loaded ? faces[f].line : 0;
}

static const struct glyph *find(enum gfx_face f, unsigned int cp)
{
	const struct glyph *g = (const void *)data[f];
	int lo = 0, hi = faces[f].n - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;

		if (g[mid].cp == cp)
			return &g[mid];
		if (g[mid].cp < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return cp == '?' ? NULL : find(f, '?');
}

static int width(enum gfx_face f, const uint16_t *cp, int n)
{
	int i, w = 0;

	for (i = 0; i < n; i++) {
		const struct glyph *g = find(f, cp[i]);

		w += g ? g->adv : 0;
	}
	return w;
}

int gfx_text_width(enum gfx_face f, const char *s)
{
	uint16_t cp[SHAPE_MAX];
	int rtl, n;

	if (!loaded)
		return 0;
	n = gfx_shape(s, cp, &rtl);
	return width(f, cp, n);
}

static int level_at(enum gfx_face f, const struct glyph *g, int k)
{
	return data[f][faces[f].bits + g->off + (k >> 2)] >> (2 * (k & 3)) & 3;
}

/* join: coverage adds to what a neighbour left there (two half-covered edges of a connection make a whole) */
static void draw(struct gfx_surf *s, int x, int y, enum gfx_face f, const struct glyph *g, const uint8_t ramp[4],
		 int join)
{
	int i, j, k = 0, r;

	for (j = 0; j < g->h; j++)
		for (i = 0; i < g->w; i++, k++) {
			int v = level_at(f, g, k), px = x + g->x + i, py = y + g->y + j;

			if (v && (unsigned int)px < (unsigned int)s->w && (unsigned int)py < (unsigned int)s->h) {
				uint8_t *p = &gfx_row(s, py)[px], c;

				if (join)
					for (r = 3; r > 0; r--)
						if (*p == (ramp[r] && ramp[r] < GFX_BANK_B ? ramp[r] + s->bank : ramp[r])) {
							v = v + r > 3 ? 3 : v + r;
							break;
						}
				c = ramp[v];
				*p = c && c < GFX_BANK_B ? c + s->bank : c;
			}
		}
}

/*
 * The marks of one letter (Arabic vowels, Hebrew points, Thai vowels and tones): centred on it (Thai: at its right),
 * each clear of the ink that is already in its columns, above or below.
 */
static void draw_marks(struct gfx_surf *s, int x, int y, enum gfx_face f, const struct glyph *base,
		       const uint16_t *cp, int n, const uint8_t ramp[4])
{
	int top[64], bottom[64], i, j, k, order, gap = 1 + faces[f].line / 40;

	/* the letter's highest and lowest ink per column; columns are relative to its origin, from -16 */
	for (i = 0; i < 64; i++)
		top[i] = 1000, bottom[i] = -1000;
	for (j = 0, k = 0; j < base->h; j++)
		for (i = 0; i < base->w; i++, k++) {
			int c = base->x + i + 16;

			if (level_at(f, base, k) && c >= 0 && c < 64) {
				if (base->y + j < top[c])
					top[c] = base->y + j;
				if (base->y + j > bottom[c])
					bottom[c] = base->y + j;
			}
		}
	for (order = 0; order < 2; order++)		/* the shadda sits next to the letter, the vowel over it */
		for (k = 0; k < n; k++) {
			const struct glyph *m = find(f, cp[k]);
			unsigned int u = cp[k];
			int below, mx, my, c;
			struct glyph moved;

			if (!m || (u == 0x0651) != (order == 0))
				continue;
			below = u == 0x064D || u == 0x0650 || u == 0x0655 || u == 0x0656 || (u >= 0x05B0 && u <= 0x05B8) ||
				u == 0x05BB || u == 0x05BD || (u >= 0x0E38 && u <= 0x0E3A);
			mx = u >= 0x0E00 && u < 0x0E80 ? base->x + base->w - m->w - 1 : base->x + (base->w - m->w) / 2;
			my = m->y;
			/* Arabic and Hebrew: the font's own height suits no letter in particular, sit on the ink instead */
			if (u >= 0x0590 && u < 0x0700 && u != 0x05BC)
				my = below ? -1000 : 1000;
			if (u != 0x05BC) {		/* the dagesh is inside the letter: where the font has it */
				for (i = 0; i < m->w; i++) {
					c = mx + i + 16;
					if (c < 0 || c >= 64)
						continue;
					if (below && bottom[c] + 1 + gap > my)
						my = bottom[c] + 1 + gap;
					if (!below && top[c] - gap - m->h < my)
						my = top[c] - gap - m->h;
				}
				for (i = 0; i < m->w; i++) {
					c = mx + i + 16;
					if (c < 0 || c >= 64)
						continue;
					if (below)
						bottom[c] = my + m->h - 1;
					else
						top[c] = my;
				}
			}
			if (my == 1000 || my == -1000)		/* no ink in these columns (a space) */
				my = m->y;
			moved = *m;
			moved.x = mx;
			moved.y = my;
			draw(s, x, y, f, &moved, ramp, 0);
		}
}

/* a line that does not fit is cut at its logical end: on the right, or on the left if it reads from the right */
int gfx_text(struct gfx_surf *s, int x, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg, const char *text)
{
	uint16_t cp[SHAPE_MAX + 1];
	uint8_t ramp[4];
	int rtl, n, i, j, from = 0, used = 0, w;

	if (!loaded)
		return 0;
	gfx_ramp(ramp, fg, bg);
	n = gfx_shape(text, cp, &rtl);
	w = width(f, cp, n);
	if (w > maxw) {
		int room = maxw - width(f, (const uint16_t[]){ 0x2026 }, 1);

		if (room < 0)
			return 0;
		if (rtl) {
			while (from < n && w > room)
				w -= width(f, &cp[from++], 1);
			cp[--from] = 0x2026;
		} else {
			while (n && w > room)
				w -= width(f, &cp[--n], 1);
			cp[n++] = 0x2026;
		}
	}
	for (i = from; i < n; i = j) {
		const struct glyph *g = find(f, cp[i]);
		unsigned int u = cp[i];

		for (j = i + 1; j < n && gfx_is_mark(cp[j]); j++)
			;
		if (!g)
			continue;
		draw(s, x + used, y, f, g, ramp, (u >= 0xFE70 && u <= 0xFEFF) || u == 0x0640);
		if (j > i + 1)
			draw_marks(s, x + used, y, f, g, cp + i + 1, j - i - 1, ramp);
		used += g->adv;
	}
	return used;
}

/* one intermediate colour only: teletext pairs its 8 colours freely, and the palette is shared with everything */
void gfx_cell(struct gfx_surf *s, int x, int y, unsigned int ch, uint8_t fg, uint8_t bg, int flags)
{
	int tall = flags & GFX_CELL_DOUBLE ? 2 : 1, i, j, k, n;
	const struct glyph *g;
	uint8_t ramp[4];

	gfx_fill(s, x, y, GFX_CELL_W, GFX_CELL_H * tall, bg);
	if (flags & GFX_CELL_MOSAIC) {
		int gap = flags & GFX_CELL_SEPARATED ? 4 : 0;

		for (i = 0; i < 6; i++)
			if (ch >> i & 1)
				gfx_fill(s, x + (i & 1) * GFX_CELL_W / 2 + gap, y + (i / 2) * GFX_CELL_H / 3 * tall,
					 GFX_CELL_W / 2 - gap, GFX_CELL_H / 3 * tall - gap, fg);
		return;
	}
	if (!loaded || ch == ' ')
		return;
	g = find(GFX_MONO, ch);
	if (!g)
		return;
	ramp[0] = bg;
	ramp[1] = gfx_ramp_half(fg, bg);
	ramp[2] = ramp[3] = fg;
	for (j = 0, k = 0; j < g->h; j++)
		for (i = 0; i < g->w; i++, k++) {
			int v = level_at(GFX_MONO, g, k), px = x + g->x + i;

			for (n = 0; v && n < tall; n++) {
				int py = y + (g->y + j) * tall + n;

				if ((unsigned int)px < (unsigned int)s->w && (unsigned int)py < (unsigned int)s->h) {
					uint8_t c = ramp[v];

					gfx_row(s, py)[px] = c && c < GFX_BANK_B ? c + s->bank : c;
				}
			}
		}
}
