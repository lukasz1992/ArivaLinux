/* lgenc.c: see lgenc.h.  The plate is a rounded rectangle of one palette colour behind a dark logo; it is drawn
 * into the canvas before the crop, so the crop includes it. */
#include "lgenc.h"
#include "logopal.h"

#define PLATE_PCT 40		/* a logo is plated when this % of its opaque pixels are lost on the panel */
#define LOST_D2 3600		/* a pixel is lost when its colour is within 60 (RGB distance) of the panel colour ... */
#define BG_LUMA (299 * 20 + 587 * 28 + 114 * 40)	/* ... and not darker than the panel (black boxes stay visible) */
#define BG_R 20
#define BG_G 28
#define BG_B 40

static int channel(uint32_t c, int j) { return (int)((c >> (16 - 8 * j)) & 0xFF); }

static int lost_pixel(uint8_t idx)
{
	uint32_t c = logo_pal[idx];
	int dr = channel(c, 0) - BG_R, dg = channel(c, 1) - BG_G, db = channel(c, 2) - BG_B;
	long luma = 299L * channel(c, 0) + 587L * channel(c, 1) + 114L * channel(c, 2);
	return dr * dr + dg * dg + db * db < LOST_D2 && luma >= BG_LUMA;
}

/* the plate colour: the palette entry of the highest luma (lowest index on ties): white on this logo set */
static uint8_t plate_index(void)
{
	int k, best = 1; long bestl = -1;
	for (k = 1; k < 16; k++) {
		long l = 299L * channel(logo_pal[k], 0) + 587L * channel(logo_pal[k], 1) + 114L * channel(logo_pal[k], 2);
		if (l > bestl) { bestl = l; best = k; }
	}
	return (uint8_t)best;
}

/* the plate: the opaque box grown by margin, clipped to the canvas, rounded corners of radius r; only the
 * transparent pixels of it are filled */
static void draw_plate(uint8_t *c, int fw, int fh, int margin, int r)
{
	int x, y, x0 = fw, y0 = fh, x1 = -1, y1 = -1, X0, Y0, X1, Y1;
	uint8_t pi = plate_index();
	for (y = 0; y < fh; y++)
		for (x = 0; x < fw; x++)
			if (c[y * fw + x]) {
				if (x < x0) x0 = x;
				if (x > x1) x1 = x;
				if (y < y0) y0 = y;
				if (y > y1) y1 = y;
			}
	X0 = x0 - margin < 0 ? 0 : x0 - margin;
	Y0 = y0 - margin < 0 ? 0 : y0 - margin;
	X1 = x1 + margin > fw - 1 ? fw - 1 : x1 + margin;
	Y1 = y1 + margin > fh - 1 ? fh - 1 : y1 + margin;
	for (y = Y0; y <= Y1; y++)
		for (x = X0; x <= X1; x++) {
			int dx = x - X0 < X1 - x ? x - X0 : X1 - x, dy = y - Y0 < Y1 - y ? y - Y0 : Y1 - y;
			if (c[y * fw + x]) continue;
			if (dx < r && dy < r) {
				int a = 2 * r - 2 * dx - 1, b = 2 * r - 2 * dy - 1;
				if (a * a + b * b > 4 * r * r) continue;	/* outside the rounded corner */
			}
			c[y * fw + x] = pi;
		}
}

int lg_prepare(uint8_t *c160, uint8_t *c80, int plated[2])
{
	int k, i, opaque, lost, n;
	uint8_t *c[2]; int fw[2] = { 160, 80 }, fh[2] = { 120, 60 }, margin[2] = { 3, 2 }, rad[2] = { 3, 2 };
	c[0] = c160; c[1] = c80;
	for (k = 0; k < 2; k++) {
		n = fw[k] * fh[k]; opaque = 0; lost = 0; plated[k] = 0;
		for (i = 0; i < n; i++) if (c[k][i]) { opaque++; if (lost_pixel(c[k][i])) lost++; }
		if (opaque && lost * 100 >= PLATE_PCT * opaque) {
			draw_plate(c[k], fw[k], fh[k], margin[k], rad[k]);
			plated[k] = 1;
		}
	}
	for (i = 0; i < 80 * 60; i++) if (c80[i]) return 0;
	return -1;
}

/* crop c (fw x fh) to its opaque box and write its tokens at out; the box goes to x0,y0,w,h */
static int encode(const uint8_t *c, int fw, int fh, uint8_t *out, size_t *len, uint8_t box[4])
{
	int x, y, x0 = fw, y0 = fh, x1 = -1, y1 = -1;
	unsigned w, h, total, pos = 0, cx = 0, cy = 0;
	size_t o = 0;
	for (y = 0; y < fh; y++)
		for (x = 0; x < fw; x++)
			if (c[y * fw + x]) {
				if (x < x0) x0 = x;
				if (x > x1) x1 = x;
				if (y < y0) y0 = y;
				y1 = y;
			}
	if (x1 < 0) return -1;
	w = (unsigned)(x1 - x0 + 1); h = (unsigned)(y1 - y0 + 1); total = w * h;
	box[0] = (uint8_t)x0; box[1] = (uint8_t)y0; box[2] = (uint8_t)w; box[3] = (uint8_t)h;
	while (pos < total) {
		unsigned v = c[(y0 + cy) * fw + x0 + cx], run = 1, p = pos + 1, qx = cx + 1, qy = cy;
		if (qx == w) { qx = 0; qy++; }
		while (run < 16 && p < total && c[(y0 + qy) * fw + x0 + qx] == v) {	/* runs go on across rows */
			run++; p++;
			if (++qx == w) { qx = 0; qy++; }
		}
		out[o++] = (uint8_t)(v << 4 | (run - 1));
		pos += run; cx = qx; cy = qy;
	}
	*len = o;
	return 0;
}

int lg_build(const uint8_t *c160, const uint8_t *c80, int full, uint8_t *out, size_t *len)
{
	uint8_t box[2][4]; size_t l[2] = { 0, 0 }, hdr; int n = full ? 2 : 1;
	uint8_t *data;
	if (full && encode(c160, 160, 120, out + 4 + 7 * n, &l[0], box[0])) return -1;
	/* tokens: the 160 picture first (if any), the 80x60 one after it */
	hdr = 4 + 7 * (size_t)n;
	data = out + hdr + (full ? l[0] : 0);
	if (encode(c80, 80, 60, data, &l[1], box[1])) return -1;
	out[0] = 'L'; out[1] = 'G'; out[2] = 2; out[3] = (uint8_t)n;
	if (full) {
		out[4] = 0; out[5] = box[0][0]; out[6] = box[0][1]; out[7] = box[0][2]; out[8] = box[0][3];
		out[9] = (uint8_t)l[0]; out[10] = (uint8_t)(l[0] >> 8);
		out[11] = 1; out[12] = box[1][0]; out[13] = box[1][1]; out[14] = box[1][2]; out[15] = box[1][3];
		out[16] = (uint8_t)l[1]; out[17] = (uint8_t)(l[1] >> 8);
	} else {
		out[4] = 1; out[5] = box[1][0]; out[6] = box[1][1]; out[7] = box[1][2]; out[8] = box[1][3];
		out[9] = (uint8_t)l[1]; out[10] = (uint8_t)(l[1] >> 8);
	}
	*len = hdr + l[0] * (full ? 1 : 0) + l[1];
	return 0;
}

unsigned long lg_cost(unsigned long size, unsigned long namelen)
{
	return ((size + 3) & ~3ul) + 68ul * ((size + 4095) / 4096) + 40ul + namelen + 68ul;
}
