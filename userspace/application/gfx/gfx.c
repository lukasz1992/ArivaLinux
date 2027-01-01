/* gfx.c: palette, surfaces, drawing into surfaces, layer composition.  See gfx.h. */
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "gfx.h"

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* ---- palette ------------------------------------------------------------------------------------------------- */
static uint32_t pal[GFX_BANK_B];	/* bank A; bank B has the same colours */
static int npal = 1;			/* index 0: transparent */

/* the indices after bank B are teletext's: its 32 colours, then the in-between shades of its letters.  They change with
 * the page, which the table above (entries for good) could not stand */
#define TTX_BASE	(2 * GFX_BANK_B)
#define TTX_SHADES	(256 - TTX_BASE - 32)
static uint32_t ttx_pal[256 - TTX_BASE];
static struct { uint8_t fg, bg, num; } shade[TTX_SHADES];
static int nshades;

static uint32_t colour_of(uint8_t i)
{
	return i >= TTX_BASE ? ttx_pal[i - TTX_BASE] : pal[i % GFX_BANK_B];
}
static int bank_level[2] = { 255, 255 };
static int pal_dirty = 1;

uint8_t gfx_color(uint32_t argb)
{
	int i, best = 0;
	long d, bestd = 0x7FFFFFFF;

	if (!(argb >> 24))
		return 0;
	for (i = 1; i < npal; i++)
		if (pal[i] == argb)
			return (uint8_t)i;
	if (npal < GFX_BANK_B) {
		pal[npal] = argb;
		pal_dirty = 1;
		return (uint8_t)npal++;
	}
	for (i = 1; i < npal; i++) {		/* full: the nearest one */
		int k;

		for (d = 0, k = 0; k < 32; k += 8) {
			long e = (long)((pal[i] >> k) & 255) - (long)((argb >> k) & 255);

			d += e * e;
		}
		if (d < bestd)
			bestd = d, best = i;
	}
	return (uint8_t)best;
}

uint8_t gfx_color_own(uint32_t argb)
{
	if (npal >= GFX_BANK_B)
		return gfx_color(argb);
	pal[npal] = argb;
	pal_dirty = 1;
	return (uint8_t)npal++;
}

void gfx_recolor(uint8_t color, uint32_t argb)
{
	if (color && color < npal && pal[color] != argb) {
		pal[color] = argb;
		pal_dirty = 1;
	}
}

void gfx_fade(int bank, int level)
{
	level = level < 0 ? 0 : level > 255 ? 255 : level;
	if (bank_level[!!bank] != level) {
		bank_level[!!bank] = level;
		pal_dirty = 1;
	}
}

static void palette_upload(void)
{
	uint32_t out[256] = { 0 };
	int i, b;

	for (b = 0; b < 2; b++)
		for (i = 1; i < npal; i++)
			out[b * GFX_BANK_B + i] = (pal[i] & 0x00FFFFFF) | ((pal[i] >> 24) * bank_level[b] / 255) << 24;
	for (i = 0; i < 256 - TTX_BASE; i++)
		out[TTX_BASE + i] = (ttx_pal[i] & 0x00FFFFFF) | ((ttx_pal[i] >> 24) * bank_level[0] / 255) << 24;
	gfx_be_palette(out);
	pal_dirty = 0;
}

/* colour between two palette entries, num/den of the way from bg to fg (alpha-weighted: a transparent end does not
 * darken the other) */
static uint8_t mix(uint8_t fg, uint8_t bg, int num, int den)
{
	uint32_t f = colour_of(fg), b = bg ? colour_of(bg) : 0;
	unsigned int af = f >> 24, ab = b >> 24, fw = af * num, bw = ab * (den - num), a = (fw + bw) / den, out, k;

	if (!(fw + bw))
		return 0;
	out = a << 24;
	for (k = 0; k < 24; k += 8)
		out |= ((((f >> k) & 255) * fw + ((b >> k) & 255) * bw) / (fw + bw)) << k;
	if (fg < TTX_BASE && bg < TTX_BASE)
		return gfx_color(out);
	for (k = 0; k < (unsigned int)nshades; k++)
		if (shade[k].fg == fg && shade[k].bg == bg && shade[k].num == num)
			return TTX_BASE + 32 + k;
	if (nshades == TTX_SHADES)
		return fg;		/* (not smoothed) */
	shade[k].fg = fg;
	shade[k].bg = bg;
	shade[k].num = num;
	ttx_pal[32 + k] = out;
	nshades++;
	pal_dirty = 1;
	return TTX_BASE + 32 + k;
}

uint8_t gfx_ttx_colours(const uint32_t argb[32])
{
	if (memcmp(ttx_pal, argb, 32 * sizeof(*argb))) {
		memcpy(ttx_pal, argb, 32 * sizeof(*argb));
		pal_dirty = 1;
	}
	nshades = 0;		/* the page is drawn anew */
	return TTX_BASE;
}

uint8_t gfx_ramp_half(uint8_t fg, uint8_t bg)
{
	return mix(fg, bg, 1, 2);
}

/* ---- surfaces ------------------------------------------------------------------------------------------------ */
/*
 * A surface is cut into strips of at most 64 KiB: they come from the program's arena (common/arena.h), and when that
 * is full from the ordinary zone.  Requests above that go to the Movable zone, which is small (3.7 MB on the receiver)
 * and is where exec finds the 512 KiB in one piece that a program needs; strips put there left the shell unable to run
 * anything.
 */
static uint8_t *map(size_t len)
{
	void *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return m == MAP_FAILED ? NULL : m;
}

static struct gfx_surf *surf_in_strips(int w, int h, uint8_t bank, int piece)
{
	int pitch = (w + 3) & ~3, strip = piece / pitch, n, i;
	struct gfx_surf *s;

	if (w <= 0 || h <= 0 || pitch > 4092 || !strip)
		return NULL;
	n = (h + strip - 1) / strip;
	s = calloc(1, sizeof(*s) + n * sizeof(s->mem[0]));
	if (!s)
		return NULL;
	s->w = w;
	s->h = h;
	s->pitch = pitch;
	s->strip = strip;
	s->nstrips = n;
	s->bank = bank;
	for (i = 0; i < n; i++) {
		/* mmap, not malloc: a malloc header would double the block on no-MMU */
		s->mem[i] = map((size_t)MIN(strip, h - i * strip) * pitch);
		if (!s->mem[i]) {
			gfx_surf_free(s);
			return NULL;
		}
	}
	return s;
}

/* after a film memory is in small pieces: where 64 KiB ones are not to be had, smaller ones usually are */
struct gfx_surf *gfx_surf_new(int w, int h, uint8_t bank)
{
	struct gfx_surf *s = NULL;
	int piece;

	for (piece = GFX_TILE_MAX; !s && piece >= 8 * 1024; piece /= 2)
		s = surf_in_strips(w, h, bank, piece);
	return s;
}

void gfx_surf_free(struct gfx_surf *s)
{
	int i;

	if (!s)
		return;
	for (i = 0; i < s->nstrips; i++)
		if (s->mem[i])
			munmap(s->mem[i], (size_t)MIN(s->strip, s->h - i * s->strip) * s->pitch);
	free(s);
}

static inline uint8_t banked(const struct gfx_surf *s, uint8_t c)
{
	return c && c < GFX_BANK_B ? c + s->bank : c;
}

void gfx_fill(struct gfx_surf *s, int x, int y, int w, int h, uint8_t c)
{
	int x1 = MIN(x + w, s->w), y1 = MIN(y + h, s->h);

	x = MAX(x, 0);
	for (y = MAX(y, 0); y < y1; y++)
		if (x1 > x)
			memset(gfx_row(s, y) + x, banked(s, c), x1 - x);
}

static void put(struct gfx_surf *s, int x, int y, uint8_t c)
{
	if ((unsigned int)x < (unsigned int)s->w && (unsigned int)y < (unsigned int)s->h && (c || !s->keyed))
		gfx_row(s, y)[x] = banked(s, c);
}

void gfx_round(struct gfx_surf *s, int x, int y, int w, int h, int r, uint8_t c, uint8_t under)
{
	uint8_t edge[5];
	int i, j, sx, sy;

	r = MIN(r, MIN(w, h) / 2);
	gfx_fill(s, x, y + r, w, h - 2 * r, c);
	gfx_fill(s, x + r, y, w - 2 * r, r, c);
	gfx_fill(s, x + r, y + h - r, w - 2 * r, r, c);
	edge[0] = under;
	edge[4] = c;
	for (i = 1; i < 4; i++)
		edge[i] = mix(c, under, i, 4);
	for (j = 0; j < r; j++)
		for (i = 0; i < r; i++) {
			int in = 0, v;

			/* 2 x 2 samples of the quarter circle, in quarter pixels */
			for (sy = 1; sy < 4; sy += 2)
				for (sx = 1; sx < 4; sx += 2) {
					int dx = 4 * (r - i) - sx, dy = 4 * (r - j) - sy;

					in += dx * dx + dy * dy <= 16 * r * r;
				}
			v = edge[in];
			put(s, x + i, y + j, v);
			put(s, x + w - 1 - i, y + j, v);
			put(s, x + i, y + h - 1 - j, v);
			put(s, x + w - 1 - i, y + h - 1 - j, v);
		}
}

/* used by font.c */
void gfx_ramp(uint8_t out[4], uint8_t fg, uint8_t bg)
{
	out[0] = bg;
	out[1] = mix(fg, bg, 1, 3);
	out[2] = mix(fg, bg, 2, 3);
	out[3] = fg;
}

/* ---- layers -------------------------------------------------------------------------------------------------- */
#define RECTS 12

static struct gfx_layer layers[GFX_LAYERS];
static int nlayers;

struct damage { struct gfx_rect r[RECTS]; int n; };
static struct damage cur, prev;

static int clip(struct gfx_rect *out, struct gfx_rect a, struct gfx_rect b)
{
	int x1 = MIN(a.x + a.w, b.x + b.w), y1 = MIN(a.y + a.h, b.y + b.h);

	out->x = MAX(a.x, b.x);
	out->y = MAX(a.y, b.y);
	out->w = x1 - out->x;
	out->h = y1 - out->y;
	return out->w > 0 && out->h > 0;
}

static struct gfx_rect bound(struct gfx_rect a, struct gfx_rect b)
{
	int x1 = MAX(a.x + a.w, b.x + b.w), y1 = MAX(a.y + a.h, b.y + b.h);
	struct gfx_rect u = { MIN(a.x, b.x), MIN(a.y, b.y), 0, 0 };

	u.w = x1 - u.x;
	u.h = y1 - u.y;
	return u;
}

static void damage_add(struct damage *d, struct gfx_rect r)
{
	const struct gfx_rect screen = { 0, 0, GFX_W, GFX_H };
	struct gfx_rect t;
	int i;

	if (!clip(&r, r, screen))
		return;
	for (i = 0; i < d->n; i++)
		if (clip(&t, d->r[i], r)) {	/* overlapping: one rectangle, then add that */
			r = bound(r, d->r[i]);
			d->r[i] = d->r[--d->n];
			i = -1;
		}
	if (d->n == RECTS) {
		r = bound(r, d->r[--d->n]);
		damage_add(d, r);
		return;
	}
	d->r[d->n++] = r;
}

struct gfx_layer *gfx_layer_add(struct gfx_surf *surf, int x, int y, int w, int h)
{
	struct gfx_layer *l;

	if (nlayers == GFX_LAYERS)
		return NULL;
	l = &layers[nlayers++];
	memset(l, 0, sizeof(*l));
	l->surf = surf;
	l->x = x;
	l->y = y;
	l->w = w;
	l->h = h;
	l->visible = 1;
	l->dirty = 1;
	return l;
}

struct gfx_layer *gfx_layer_fill(uint8_t color, int x, int y, int w, int h)
{
	struct gfx_layer *l = gfx_layer_add(NULL, x, y, w, h);

	if (l)
		l->color = color;
	return l;
}

struct gfx_layer *gfx_layer_draw(int x, int y, int w, int h, uint8_t bank,
				 void (*draw)(struct gfx_surf *screen, void *arg), void *arg)
{
	struct gfx_layer *l = gfx_layer_add(NULL, x, y, w, h);

	if (l) {
		l->draw = draw;
		l->arg = arg;
		l->color = bank;
	}
	return l;
}

struct gfx_layer *gfx_layer_at(int i)
{
	static struct gfx_layer none;

	return i >= 0 && i < nlayers ? &layers[i] : &none;	/* a view without layers */
}

void gfx_layer_changed(struct gfx_layer *l)
{
	if (l)
		l->dirty = 1;
}

int gfx_layers_mark(void)
{
	return nlayers;
}

void gfx_layers_pop(int mark)
{
	while (nlayers > mark)
		damage_add(&cur, layers[--nlayers].shown);
}

void gfx_layers_clear(void)
{
	gfx_layers_pop(0);
}

/* what a layer covers now: its rectangle, cut to its surface */
static struct gfx_rect extent(const struct gfx_layer *l)
{
	struct gfx_rect r = { l->x, l->y, l->w, l->h }, s;

	if (!l->visible)
		r.w = 0;
	if (l->surf) {
		s.x = l->x - l->sx;
		s.y = l->y - l->sy;
		s.w = l->surf->w;
		s.h = l->surf->h;
		if (!clip(&r, r, s))
			r.w = r.h = 0;
	}
	return r;
}

static uint32_t signature(const struct gfx_layer *l)
{
	const int v[] = { l->x, l->y, l->w, l->h, l->sx, l->sy, l->color, l->key, l->visible, (int)(intptr_t)l->surf };
	uint32_t h = 2166136261u;
	unsigned int i;

	for (i = 0; i < sizeof(v) / sizeof(v[0]); i++)
		h = (h ^ (uint32_t)v[i]) * 16777619u;
	return h;
}

static void paint(struct gfx_rect d)
{
	struct gfx_rect r;
	int i, base = -1;

	/* start at the highest opaque layer that covers the whole rectangle */
	for (i = nlayers - 1; i >= 0 && base < 0; i--) {
		const struct gfx_layer *l = &layers[i];

		if ((l->draw ? l->solid : !l->surf || !l->key) && l->visible && clip(&r, d, extent(l)) && r.w == d.w &&
		    r.h == d.h)
			base = i;
	}
	if (base < 0)
		gfx_be_fill(d, 0);
	for (i = base < 0 ? 0 : base; i < nlayers; i++) {
		const struct gfx_layer *l = &layers[i];

		if (!clip(&r, d, extent(l)))
			continue;
		if (l->draw) {
			static union {
				struct gfx_surf s;
				char room[sizeof(struct gfx_surf) + sizeof(uint8_t *)];
			} win;

			win.s = (struct gfx_surf){ .w = l->w, .h = l->h, .strip = l->h, .nstrips = 1,
						   .bank = l->color, .keyed = 1 };
			gfx_be_window(&win.s, extent(l));
			l->draw(&win.s, l->arg);
		} else if (l->surf)
			gfx_be_blit(l->surf, l->sx + r.x - l->x, l->sy + r.y - l->y, r, l->key);
		else
			gfx_be_fill(r, l->color);
	}
}

static int two_pages = 1;

int gfx_frame(void)
{
	struct damage all;
	int i;

	for (i = 0; i < nlayers; i++) {
		struct gfx_layer *l = &layers[i];
		uint32_t sig = signature(l);

		if (sig == l->sig && !l->dirty)
			continue;
		damage_add(&cur, l->shown);
		l->shown = extent(l);
		damage_add(&cur, l->shown);
		l->sig = sig;
		l->dirty = 0;
	}
	if (!cur.n && !prev.n && !pal_dirty)
		return 0;
	/* the back page is two frames old: repaint this frame's changes and the last one's */
	all = cur;
	if (two_pages)
		for (i = 0; i < prev.n; i++)
			damage_add(&all, prev.r[i]);
	/* a drawn layer is painted as a whole: what lies over any part of it is painted again too */
	for (i = 0; i < nlayers; i++) {
		struct gfx_rect r;
		int k;

		for (k = 0; layers[i].draw && k < all.n; k++)
			if (clip(&r, all.r[k], extent(&layers[i]))) {
				damage_add(&all, extent(&layers[i]));
				break;
			}
	}
	for (i = 0; i < all.n; i++)
		paint(all.r[i]);
	if (pal_dirty)
		palette_upload();
	two_pages = gfx_be_present();
	prev = cur;
	cur.n = 0;
	return 1;
}

void gfx_redraw(void)
{
	const struct gfx_rect screen = { 0, 0, GFX_W, GFX_H };

	damage_add(&cur, screen);
}

int gfx_open(void)
{
	const struct gfx_rect screen = { 0, 0, GFX_W, GFX_H };

	if (gfx_be_open())
		return -1;
	damage_add(&cur, screen);
	prev = cur;
	pal_dirty = 1;
	return 0;
}

void gfx_close(void)
{
	gfx_be_close();
}
