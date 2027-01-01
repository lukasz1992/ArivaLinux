/* inflate.c: see inflate.h.  Structure after puff.c (Mark Adler); every input read is checked. */
#include <string.h>
#include "mem.h"
#include "inflate.h"

#define WIN 32768u		/* history: the largest distance in deflate */

static struct {
	infl_src_fn src; void *sctx; infl_sink_fn sink; void *kctx;
	uint32_t bitbuf; int bitcnt;
	uint32_t total;			/* bytes output so far (distances may not reach before the start) */
} S;
#define window (lf_block[0] + A_WINDOW)	/* the last WIN bytes */

struct huff { uint16_t count[16]; uint16_t sym[288]; };

static const uint16_t lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const uint8_t lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const uint16_t dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,
	4097,6145,8193,12289,16385,24577 };
static const uint8_t dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
static const uint8_t clorder[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

/* -1 at the end of the input (or a bad read) */
static int bits(int n)
{
	int v;
	while (S.bitcnt < n) {
		int b = S.src(S.sctx);
		if (b < 0) return -1;
		S.bitbuf |= (uint32_t)b << S.bitcnt;
		S.bitcnt += 8;
	}
	v = (int)(S.bitbuf & ((1u << n) - 1));
	S.bitbuf >>= n; S.bitcnt -= n;
	return v;
}

/* canonical Huffman code: -1 if over-subscribed (incomplete codes are allowed; decoding then fails on the gap) */
static int construct(struct huff *h, const uint8_t *len, int n)
{
	uint16_t offs[16]; int i, left = 1;
	memset(h->count, 0, sizeof h->count);
	for (i = 0; i < n; i++) h->count[len[i]]++;
	for (i = 1; i < 16; i++) {
		left <<= 1; left -= h->count[i];
		if (left < 0) return -1;
	}
	offs[1] = 0;
	for (i = 1; i < 15; i++) offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
	for (i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (uint16_t)i;
	return 0;
}

static int decode(const struct huff *h)
{
	int code = 0, first = 0, index = 0, len;
	for (len = 1; len < 16; len++) {
		int count, b = bits(1);
		if (b < 0) return -1;
		code |= b;
		count = h->count[len];
		if (code - count < first) return h->sym[index + (code - first)];
		index += count; first += count; first <<= 1; code <<= 1;
	}
	return -1;
}

static int put(uint8_t b)
{
	window[S.total & (WIN - 1)] = b;
	S.total++;
	return S.sink(S.kctx, b);
}

static int copy(unsigned len, unsigned dist)
{
	if (dist == 0 || dist > WIN || dist > S.total) return -1;
	while (len--) if (put(window[(S.total - dist) & (WIN - 1)]) < 0) return -1;
	return 0;
}

static int codes(const struct huff *lc, const struct huff *dc)
{
	for (;;) {
		int sym = decode(lc), e;
		unsigned len, dist;
		if (sym < 0) return -1;
		if (sym < 256) { if (put((uint8_t)sym) < 0) return -1; continue; }
		if (sym == 256) return 0;
		sym -= 257;
		if (sym >= 29) return -1;
		if ((e = bits(lext[sym])) < 0) return -1;
		len = lbase[sym] + (unsigned)e;
		sym = decode(dc);
		if (sym < 0 || sym >= 30) return -1;
		if ((e = bits(dext[sym])) < 0) return -1;
		dist = dbase[sym] + (unsigned)e;
		if (copy(len, dist) < 0) return -1;
	}
}

static int dynamic(void)
{
	struct huff lc, dc, cl;
	uint8_t l[320];
	int nlen, ndist, ncode, i, index;
	if ((nlen = bits(5)) < 0 || (ndist = bits(5)) < 0 || (ncode = bits(4)) < 0) return -1;
	nlen += 257; ndist += 1; ncode += 4;
	if (nlen > 286 || ndist > 30) return -1;
	memset(l, 0, sizeof l);
	for (i = 0; i < ncode; i++) {
		int b = bits(3);
		if (b < 0) return -1;
		l[clorder[i]] = (uint8_t)b;
	}
	if (construct(&cl, l, 19)) return -1;
	memset(l, 0, sizeof l);
	for (index = 0; index < nlen + ndist;) {
		int sym = decode(&cl), rep = 1, e;
		uint8_t v = 0;
		if (sym < 0) return -1;
		if (sym < 16) { l[index++] = (uint8_t)sym; continue; }
		if (sym == 16) {
			if (index == 0) return -1;
			v = l[index - 1];
			if ((e = bits(2)) < 0) return -1;
			rep = 3 + e;
		} else if (sym == 17) {
			if ((e = bits(3)) < 0) return -1;
			rep = 3 + e;
		} else {
			if ((e = bits(7)) < 0) return -1;
			rep = 11 + e;
		}
		if (index + rep > nlen + ndist) return -1;
		while (rep--) l[index++] = v;
	}
	if (construct(&lc, l, nlen) || construct(&dc, l + nlen, ndist)) return -1;
	return codes(&lc, &dc);
}

static int fixed(void)
{
	struct huff lc, dc;
	uint8_t l[288];
	int i;
	for (i = 0; i < 144; i++) l[i] = 8;
	for (; i < 256; i++) l[i] = 9;
	for (; i < 280; i++) l[i] = 7;
	for (; i < 288; i++) l[i] = 8;
	construct(&lc, l, 288);
	for (i = 0; i < 30; i++) l[i] = 5;
	construct(&dc, l, 30);
	return codes(&lc, &dc);
}

int infl_raw(infl_src_fn src, void *sctx, infl_sink_fn sink, void *kctx)
{
	S.src = src; S.sctx = sctx; S.sink = sink; S.kctx = kctx;
	S.bitbuf = 0; S.bitcnt = 0; S.total = 0;
	for (;;) {
		int last, type, b;
		if ((last = bits(1)) < 0 || (type = bits(2)) < 0) return -1;
		if (type == 0) {			/* stored: skip to a byte boundary (the bits left are of the last byte) */
			int i, len, nlen;
			S.bitbuf = 0; S.bitcnt = 0;
			if ((b = S.src(S.sctx)) < 0) return -1;
			len = b;
			if ((b = S.src(S.sctx)) < 0) return -1;
			len |= b << 8;
			if ((b = S.src(S.sctx)) < 0) return -1;
			nlen = b;
			if ((b = S.src(S.sctx)) < 0) return -1;
			nlen |= b << 8;
			if ((len ^ 0xFFFF) != nlen) return -1;
			for (i = 0; i < len; i++) {
				if ((b = S.src(S.sctx)) < 0 || put((uint8_t)b) < 0) return -1;
			}
		} else if (type == 1) {
			if (fixed()) return -1;
		} else if (type == 2) {
			if (dynamic()) return -1;
		} else {
			return -1;
		}
		if (last) return 0;
	}
}

int infl_gzip(infl_src_fn src, void *sctx, infl_sink_fn sink, void *kctx)
{
	int i, b, flg;
	if ((b = src(sctx)) != 0x1f || (b = src(sctx)) != 0x8b) return -1;
	if ((b = src(sctx)) != 8 || (flg = src(sctx)) < 0) return -1;
	for (i = 0; i < 6; i++) if (src(sctx) < 0) return -1;	/* mtime, xfl, os */
	if (flg & 4) {				/* FEXTRA */
		int lo = src(sctx), hi = lo < 0 ? -1 : src(sctx), xl;
		if (hi < 0) return -1;
		xl = lo | hi << 8;
		for (i = 0; i < xl; i++) if (src(sctx) < 0) return -1;
	}
	if (flg & 8) { do { b = src(sctx); if (b < 0) return -1; } while (b); }	/* FNAME */
	if (flg & 16) { do { b = src(sctx); if (b < 0) return -1; } while (b); }	/* FCOMMENT */
	if (flg & 2) { if (src(sctx) < 0 || src(sctx) < 0) return -1; }		/* FHCRC */
	return infl_raw(src, sctx, sink, kctx);
}
