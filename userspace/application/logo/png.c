/* png.c: see png.h.  Rows are unfiltered as the inflate sink hands them over.  The 160 scale needs the even row
 * kept; the 80 scale sums 4 rows per output row in acc80, so the picture is never held in memory. */
#include <string.h>
#include "mem.h"
#include "png.h"
#include "inflate.h"
#include "logopal.h"

#define W 320
#define H 240

struct png {
	const uint8_t *p; size_t n, pos;	/* the PNG; pos = next byte of the chunk stream */
	uint32_t left;				/* bytes left in the current IDAT chunk */
	int idat;				/* 1 while IDAT chunks follow */
	uint8_t pal[256 * 3]; int npal;
	uint8_t trns[256]; int ntrns;
	int bd, stride;
	uint8_t prev[W + 1], cur[W + 1];	/* filter byte + stride bytes */
	uint8_t acc[W * 8];			/* even and odd row: r,g,b,a per pixel */
	uint32_t acc80[80][4];			/* 4 rows of r*a, g*a, b*a, a summed per 4 columns */
	int fill, y;
	uint8_t *c160, *c80;
};
_Static_assert(sizeof(struct png) <= 5600, "B_PNG");
#define S (*(struct png *)(lf_block[1] + B_PNG))

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* next IDAT byte of the zlib stream; the chunk CRCs are skipped, another chunk type ends the stream */
static int idat_byte(void *c)
{
	(void)c;
	while (S.left == 0) {
		uint32_t len, type;
		if (!S.idat) return -1;
		S.pos += 4;				/* CRC of the chunk just read */
		if (S.pos > S.n || S.n - S.pos < 8) return -1;
		len = be32(S.p + S.pos); type = be32(S.p + S.pos + 4);
		if (type != 0x49444154u) return -1;	/* the IDAT chunks must be consecutive */
		S.pos += 8;
		if (len > S.n - S.pos) return -1;
		S.left = len;
	}
	S.left--;
	return S.p[S.pos++];
}

static int paeth(int a, int b, int c)
{
	int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
	return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

/* the palette index of a weighted colour: the nearest of logo_pal[1..15] (lowest index wins ties) */
static uint8_t nearest(const uint32_t col[3])
{
	int k, j, best = 0; int64_t bestd = -1;
	for (k = 0; k < 15; k++) {
		int64_t d = 0;
		for (j = 0; j < 3; j++) {
			int64_t e = (int64_t)col[j] - (int64_t)((logo_pal[k + 1] >> (16 - 8 * j)) & 0xFF);
			d += e * e;
		}
		if (bestd < 0 || d < bestd) { bestd = d; best = k; }
	}
	return (uint8_t)(best + 1);
}

/* one 2x2 block -> canvas index: the even row is acc[0..W), the odd row acc[W..2W), 4 bytes (r,g,b,a) each */
static uint8_t block(int x2)
{
	int x = 2 * x2, j, k, r;
	uint32_t A = 0, sum[3] = { 0, 0, 0 }, col[3];
	for (j = 0; j < 2; j++)
		for (r = 0; r < 2; r++) {
			const uint8_t *q = S.acc + 4 * ((r ? W : 0) + x + j);
			A += q[3];
			for (k = 0; k < 3; k++) sum[k] += (uint32_t)q[k] * q[3];
		}
	if (A < 512) return 0;			/* mean alpha < 128 */
	for (k = 0; k < 3; k++) col[k] = (sum[k] + A / 2) / A;
	return nearest(col);
}

/* the 80 canvas: after each 4th source row, the 4 columns' sums become one pixel each */
static void block80(int y80)
{
	int x8, k;
	for (x8 = 0; x8 < 80; x8++) {
		uint32_t col[3];
		uint8_t v = 0;
		if (S.acc80[x8][3] >= 2048) {	/* mean alpha over the 16 pixels >= 128 */
			for (k = 0; k < 3; k++) col[k] = (S.acc80[x8][k] + S.acc80[x8][3] / 2) / S.acc80[x8][3];
			v = nearest(col);
		}
		S.c80[y80 * 80 + x8] = v;
		memset(S.acc80[x8], 0, sizeof S.acc80[x8]);
	}
}

static void row_done(void)
{
	uint8_t *c = S.cur + 1, *pv = S.prev + 1;
	int f = S.cur[0], x, per = 8 / S.bd, mask = (1 << S.bd) - 1;
	for (x = 0; x < S.stride; x++) {
		int a = x ? c[x - 1] : 0, b = pv[x], cc = x ? pv[x - 1] : 0, pr;
		switch (f) {
		case 0: pr = 0; break;
		case 1: pr = a; break;
		case 2: pr = b; break;
		case 3: pr = (a + b) >> 1; break;
		default: pr = paeth(a, b, cc); break;
		}
		c[x] = (uint8_t)(c[x] + pr);
	}
	/* palette index -> r,g,b,alpha; an index past the palette is transparent black (as in lgref.py) */
	for (x = 0; x < W; x++) {
		int idx = S.bd == 8 ? c[x] : (c[x / per] >> (8 - S.bd * (x % per + 1))) & mask;
		uint8_t *q = S.acc + 4 * (W * (S.y & 1) + x);
		if (idx < S.npal) {
			q[0] = S.pal[3 * idx]; q[1] = S.pal[3 * idx + 1]; q[2] = S.pal[3 * idx + 2];
			q[3] = (uint8_t)(idx < S.ntrns ? S.trns[idx] : 255);
		} else {
			q[0] = q[1] = q[2] = q[3] = 0;
		}
		{
			uint32_t *s = S.acc80[x / 4];
			s[0] += (uint32_t)q[0] * q[3]; s[1] += (uint32_t)q[1] * q[3];
			s[2] += (uint32_t)q[2] * q[3]; s[3] += q[3];
		}
	}
	if (S.y & 1) {
		int x2;
		for (x2 = 0; x2 < W / 2; x2++) S.c160[(S.y / 2) * (W / 2) + x2] = block(x2);
	}
	if (S.y % 4 == 3) block80(S.y / 4);
	memcpy(S.prev, S.cur, S.stride + 1);
	S.fill = 0;
	S.y++;
}

static int row_byte(void *c, uint8_t b)
{
	(void)c;
	S.cur[S.fill++] = b;
	if (S.fill == S.stride + 1) {
		if (S.cur[0] > 4) return -1;
		if (S.y >= H) return -1;
		row_done();
	}
	return 0;
}

int png_logo(const uint8_t *p, size_t n, uint8_t *c160, uint8_t *c80)
{
	static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	size_t q = 8; int ihdr = 0, plte = 0; uint32_t len = 0, type;
	memset(c160, 0, 160 * 120);
	memset(c80, 0, 80 * 60);
	memset(&S, 0, sizeof S);
	if (n < 8 || memcmp(p, sig, 8)) return -1;
	S.c160 = c160; S.c80 = c80;
	for (;;) {
		const uint8_t *d;
		if (n - q < 12) return -1;
		len = be32(p + q); type = be32(p + q + 4); d = p + q + 8;
		if (len > n - q - 12) return -1;
		if (type == 0x49484452u) {		/* IHDR */
			int w, h, ct, comp, flt, il;
			if (len != 13 || ihdr) return -1;
			w = (int)be32(d); h = (int)be32(d + 4);
			S.bd = d[8]; ct = d[9]; comp = d[10]; flt = d[11]; il = d[12];
			if (w != W || h != H || ct != 3 || comp || flt || il) return -1;
			if (S.bd != 1 && S.bd != 2 && S.bd != 4 && S.bd != 8) return -1;
			ihdr = 1;
		} else if (type == 0x504c5445u) {	/* PLTE */
			if (!ihdr || len % 3 || len > 768) return -1;
			memcpy(S.pal, d, len); S.npal = (int)(len / 3); plte = 1;
		} else if (type == 0x74524e53u) {	/* tRNS (palette alpha; longer than the palette is allowed) */
			S.ntrns = len > 256 ? 256 : (int)len;
			memcpy(S.trns, d, (size_t)S.ntrns);
		} else if (type == 0x49444154u) {	/* IDAT */
			break;
		} else if (type == 0x49454e44u) {
			return -1;
		}
		q += 12 + (size_t)len;
	}
	if (!ihdr || !plte) return -1;
	S.p = p; S.n = n; S.pos = q + 8; S.left = len; S.idat = 1;
	S.stride = (W * S.bd + 7) / 8;
	{
		int z0 = idat_byte(NULL), z1 = idat_byte(NULL);
		if (z0 < 0 || z1 < 0 || (z0 & 0x0f) != 8 || ((z0 << 8) | z1) % 31) return -1;
	}
	if (infl_raw(idat_byte, NULL, row_byte, NULL)) return -1;
	return (S.y == H && S.fill == 0) ? 0 : -1;
}
