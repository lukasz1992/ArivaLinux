/*
 * sub.c: DVB subtitles.  Regions are pixel maps of CLUT entries, filled by the run length coded objects; the page says
 * which regions are on the screen and where.  Each region is mapped on its own (no MMU: small blocks).
 */
#include <string.h>
#include <sys/mman.h>
#include "sub.h"
#include "../app/mem.h"

#define CLUTS 4
#define OBJECTS 16
#define REGION_MAX (720 * 576)
#define BE16(p) (((p)[0] << 8) | (p)[1])

struct object { uint16_t id, x, y; };
static struct region {
	uint8_t *pix;
	int w, h, size;
	uint8_t id, depth, clut, nobjects, used;
	struct object object[OBJECTS];
} regions[SUB_REGIONS];
static struct clut { uint8_t id, used; uint32_t argb[256]; } cluts[CLUTS];
static struct { uint8_t region; uint16_t x, y; } page[SUB_REGIONS];
static int npage, width, height, timeout;
static uint16_t page_id;

static void drop_regions(void)
{
	int i;

	for (i = 0; i < SUB_REGIONS; i++)
		if (regions[i].pix)
			mem_release(regions[i].pix, regions[i].size);
	memset(regions, 0, sizeof(regions));
	memset(cluts, 0, sizeof(cluts));
	npage = 0;
}

void sub_reset(uint16_t p)
{
	drop_regions();
	page_id = p;
	width = 720, height = 576;
	timeout = 0;
}

/* ---- colours ------------------------------------------------------------------------------------------------ */
static uint32_t rgb(int y, int cr, int cb, int t)
{
	int c = 298 * (y - 16), d = cb - 128, e = cr - 128;
	int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;

	if (!y)
		return 0;
	r = r < 0 ? 0 : r > 255 ? 255 : r;
	g = g < 0 ? 0 : g > 255 ? 255 : g;
	b = b < 0 ? 0 : b > 255 ? 255 : b;
	return (uint32_t)(255 - t) << 24 | r << 16 | g << 8 | b;
}

/* the default table: a colour per bit, at full or half strength */
static void clut_default(struct clut *c, int depth)
{
	int i;

	memset(c->argb, 0, sizeof(c->argb));
	if (depth == 1) {
		c->argb[1] = 0xFFFFFFFF, c->argb[2] = 0xFF000000, c->argb[3] = 0xFF808080;
		return;
	}
	for (i = 1; i < 256; i++) {
		int v = i & 8 ? 128 : 255;

		c->argb[i] = 0xFF000000u | (i & 1 ? v << 16 : 0) | (i & 2 ? v << 8 : 0) | (i & 4 ? v : 0);
	}
}

static struct clut *clut_of(int id, int depth, int make)
{
	int i;

	for (i = 0; i < CLUTS; i++)
		if (cluts[i].used && cluts[i].id == id)
			return &cluts[i];
	for (i = 0; make && i < CLUTS; i++)
		if (!cluts[i].used) {
			cluts[i].used = 1;
			cluts[i].id = id;
			clut_default(&cluts[i], depth);
			return &cluts[i];
		}
	return NULL;
}

static void clut_segment(const uint8_t *p, int n)
{
	struct clut *c = n >= 2 ? clut_of(p[0], 2, 1) : NULL;
	int i = 2;

	while (c && i + 4 <= n) {
		int id = p[i], flags = p[i + 1];

		i += 2;
		if (flags & 1) {
			if (i + 4 > n)
				break;
			c->argb[id] = rgb(p[i], p[i + 1], p[i + 2], p[i + 3]);
			i += 4;
		} else {
			int v = BE16(p + i);

			c->argb[id] = rgb(v >> 10 << 2, (v >> 6 & 15) << 4, (v >> 2 & 15) << 4, (v & 3) << 6);
			i += 2;
		}
	}
}

/* ---- pixels ------------------------------------------------------------------------------------------------- */
struct bits { const uint8_t *p, *end; int at; };

static int get(struct bits *b, int n)
{
	int v = 0;

	while (n--) {
		if (b->p >= b->end)
			return 0;
		v = v << 1 | (*b->p >> (7 - b->at) & 1);
		if (++b->at == 8)
			b->at = 0, b->p++;
	}
	return v;
}

static void run(struct region *r, int *x, int y, int n, int colour, int keep)
{
	if (y < r->h && !(keep && colour == 1))
		if (*x < r->w)
			memset(r->pix + y * r->w + *x, colour, *x + n > r->w ? r->w - *x : n);
	*x += n;
}

/* one field of an object: every second line from y */
static void field(struct region *r, const uint8_t *p, int len, int x0, int y, int keep)
{
	uint8_t map24[4] = { 0, 7, 8, 15 }, map28[4] = { 0, 0x77, 0x88, 0xFF }, map48[16];
	const uint8_t *end = p + len;
	int x = x0, i;

	for (i = 0; i < 16; i++)
		map48[i] = i * 0x11;
	while (p < end) {
		int type = *p++;
		struct bits b = { p, end, 0 };

		if (type == 0xF0) {
			x = x0;
			y += 2;
		} else if (type == 0x20 && p + 2 <= end) {
			for (i = 0; i < 4; i++)
				map24[i] = get(&b, 4);
			p += 2;
		} else if (type == 0x21 && p + 4 <= end) {
			for (i = 0; i < 4; i++)
				map28[i] = get(&b, 8);
			p += 4;
		} else if (type == 0x22 && p + 16 <= end) {
			for (i = 0; i < 16; i++)
				map48[i] = get(&b, 8);
			p += 16;
		} else if (type == 0x10) {
			for (;;) {
				int c = get(&b, 2), n = 1;

				if (!c) {
					if (get(&b, 1)) {
						n = get(&b, 3) + 3;
						c = get(&b, 2);
					} else if (!get(&b, 1)) {
						int s = get(&b, 2);

						if (!s)
							break;
						if (s == 1) {
							n = 2;
						} else {
							n = s == 2 ? get(&b, 4) + 12 : get(&b, 8) + 29;
							c = get(&b, 2);
						}
					}
				}
				run(r, &x, y, n, r->depth == 2 ? map24[c] : r->depth == 3 ? map28[c] : c, keep);
				if (b.p >= b.end)
					break;
			}
			p = b.p + (b.at > 0);
		} else if (type == 0x11) {
			for (;;) {
				int c = get(&b, 4), n = 1;

				if (!c) {
					if (!get(&b, 1)) {
						n = get(&b, 3);
						if (!n)
							break;
						n += 2;
					} else if (!get(&b, 1)) {
						n = get(&b, 2) + 4;
						c = get(&b, 4);
					} else {
						int s = get(&b, 2);

						if (s < 2) {
							n = s + 1;
						} else {
							n = s == 2 ? get(&b, 4) + 9 : get(&b, 8) + 25;
							c = get(&b, 4);
						}
					}
				}
				run(r, &x, y, n, r->depth == 3 ? map48[c] : c, keep);
				if (b.p >= b.end)
					break;
			}
			p = b.p + (b.at > 0);
		} else if (type == 0x12) {
			for (;;) {
				int c = get(&b, 8), n = 1;

				if (!c) {
					int s = get(&b, 1);

					n = get(&b, 7);
					if (!s && !n)
						break;
					if (s)
						c = get(&b, 8);
				}
				run(r, &x, y, n, c, keep);
				if (b.p >= b.end)
					break;
			}
			p = b.p;
		} else {
			break;
		}
	}
}

static void object_segment(const uint8_t *p, int n)
{
	int id, top, bottom, i, j;

	if (n < 7 || (p[2] >> 2 & 3))		/* only the run length coded pixels */
		return;
	id = BE16(p);
	top = BE16(p + 3);
	bottom = BE16(p + 5);
	if (7 + top + bottom > n)
		return;
	for (i = 0; i < SUB_REGIONS; i++) {
		struct region *r = &regions[i];

		for (j = 0; r->used && j < r->nobjects; j++) {
			if (r->object[j].id != id)
				continue;
			field(r, p + 7, top, r->object[j].x, r->object[j].y, p[2] & 2);
			field(r, p + 7 + (bottom ? top : 0), bottom ? bottom : top, r->object[j].x, r->object[j].y + 1,
			      p[2] & 2);
		}
	}
}

/* ---- regions and the page ----------------------------------------------------------------------------------- */
static struct region *region_of(int id, int make)
{
	int i;

	for (i = 0; i < SUB_REGIONS; i++)
		if (regions[i].used && regions[i].id == id)
			return &regions[i];
	for (i = 0; make && i < SUB_REGIONS; i++)
		if (!regions[i].used) {
			regions[i].id = id;
			return &regions[i];
		}
	return NULL;
}

static void region_segment(const uint8_t *p, int n)
{
	struct region *r;
	int w, h, i, fill, back;

	if (n < 10 || !(r = region_of(p[0], 1)))
		return;
	w = BE16(p + 2);
	h = BE16(p + 4);
	if (w <= 0 || h <= 0 || w > 1920 || h > 1080 || w * h > REGION_MAX)
		return;
	fill = p[1] & 8;
	if (r->pix && (r->w != w || r->h != h)) {
		fill = 1;
		r->used = 0;
		if (w * h > r->size) {	/* kept where the new size fits: no new mapping */
			mem_release(r->pix, r->size);
			r->pix = NULL;
		}
	}
	if (!r->pix) {
		void *m = mem_block(w * h);

		if (!m)
			return;
		r->pix = m;
		r->size = w * h;
		fill = 1;
	}
	r->used = 1;
	r->w = w, r->h = h;
	r->depth = p[6] >> 2 & 7;
	r->clut = p[7];
	back = r->depth == 3 ? p[8] : r->depth == 2 ? p[9] >> 4 : p[9] >> 2 & 3;
	if (fill)
		memset(r->pix, back, w * h);
	r->nobjects = 0;
	for (i = 10; i + 6 <= n && r->nobjects < OBJECTS;) {
		int type = p[i + 2] >> 6;
		struct object *o = &r->object[r->nobjects++];

		o->id = BE16(p + i);
		o->x = BE16(p + i + 2) & 0x0FFF;
		o->y = BE16(p + i + 4) & 0x0FFF;
		i += type == 1 || type == 2 ? 8 : 6;
	}
}

static void page_segment(const uint8_t *p, int n)
{
	int i;

	if (n < 2)
		return;
	if (p[1] >> 2 & 3)		/* acquisition point or mode change: everything is sent anew */
		drop_regions();
	timeout = p[0];
	npage = 0;
	for (i = 2; i + 6 <= n && npage < SUB_REGIONS; i += 6, npage++) {
		page[npage].region = p[i];
		page[npage].x = BE16(p + i + 2);
		page[npage].y = BE16(p + i + 4);
	}
}

int sub_pes(const uint8_t *p, int len)
{
	int i, n, seen = 0;

	if (len < 10 || p[0] || p[1] || p[2] != 1 || p[3] != 0xBD)
		return 0;
	i = 9 + p[8];
	if (i + 2 > len || p[i] != 0x20 || p[i + 1] != 0x00)
		return 0;
	for (i += 2; i + 6 <= len && p[i] == 0x0F; i += 6 + n) {
		int type = p[i + 1], of = BE16(p + i + 2);
		const uint8_t *d = p + i + 6;

		n = BE16(p + i + 4);
		if (i + 6 + n > len)
			break;
		/* colours and objects may come from the ancillary page */
		if (type == 0x12)
			clut_segment(d, n);
		else if (type == 0x13)
			object_segment(d, n);
		if (of != page_id)
			continue;
		seen = 1;
		if (type == 0x10) {
			page_segment(d, n);
		} else if (type == 0x11) {
			region_segment(d, n);
		} else if (type == 0x14 && n >= 5) {
			width = BE16(d + 1) + 1;
			height = BE16(d + 3) + 1;
		}
	}
	return seen;		/* a display set comes in one packet */
}

int sub_regions(struct sub_region *out)
{
	int i, n = 0;

	for (i = 0; i < npage; i++) {
		struct region *r = region_of(page[i].region, 0);
		struct clut *c;

		if (!r)
			continue;
		c = clut_of(r->clut, r->depth, 1);
		if (!c)
			continue;
		out[n++] = (struct sub_region){ page[i].x, page[i].y, r->w, r->h, r->pix, c->argb };
	}
	return n;
}

void sub_size(int *w, int *h)
{
	*w = width;
	*h = height;
}

int sub_timeout(void)
{
	return timeout;
}
