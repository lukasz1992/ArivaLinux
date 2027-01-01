/* carousel.c: see carousel.h.  Offsets as in the reference scripts (logos-canal-2026-12-29/scripts/dsmcc2.py, biop.py):
 * DSM-CC message at 8 (protocol 0x11, type 0x03), body at 20 + adaptation_length, the section's CRC is the last 4. */
#include <string.h>
#include "mem.h"
#include "carousel.h"
#include "inflate.h"
#include "map.h"

#define MAX_BLOCKS 64
#define PAGE 4096u

struct db_stat carousel_stat;

static struct {
	int have;
	uint32_t mod_id, size, bsize, nb;
	uint8_t ver;
	uint64_t got;
} cur;
#define modbuf (lf_block[2] + C_MODULE)

void carousel_reset(void) { cur.have = 0; }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

/* ---- sqlite: leaf table pages, records of the channels table (15 columns) ---- */

/* sqlite varint: 1..9 bytes, big-endian, 7 bits each (the 9th byte all 8) */
static int varint(const uint8_t *b, size_t n, size_t *pos, uint64_t *v)
{
	uint64_t r = 0; int k;
	for (k = 0; k < 9; k++) {
		uint8_t c;
		if (*pos >= n) return -1;
		c = b[(*pos)++];
		if (k == 8) { r = (r << 8) | c; break; }
		r = (r << 7) | (c & 0x7F);
		if (!(c & 0x80)) break;
	}
	*v = r;
	return 0;
}

/* bytes of a column with this serial type */
static unsigned slen(uint64_t t)
{
	if (t == 0 || t == 8 || t == 9) return 0;
	if (t == 7) return 8;
	if (t == 5) return 6;
	if (t <= 6) return (unsigned)(t == 6 ? 8 : t);
	if (t % 2 == 0) return (unsigned)((t - 12) / 2);
	return (unsigned)((t - 13) / 2);
}

static int hexval(uint8_t c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* 1..4 hex digits from *p, then the byte `stop` */
static int hexfield(const uint8_t *t, size_t n, size_t *p, uint32_t *v, uint8_t stop)
{
	size_t k = 0; uint32_t r = 0; int h;
	while (*p < n && (h = hexval(t[*p])) >= 0) {
		if (k == 4) return -1;
		r = (r << 4) | (uint32_t)h; k++; (*p)++;
	}
	if (!k || *p >= n || t[*p] != stop) return -1;
	*v = r;
	return 0;
}

/* the first "dvb":"dvb://onid.tsid.sid" in the uris text */
static int uri_addr(const uint8_t *t, size_t n, uint32_t *onid, uint32_t *tsid, uint32_t *sid)
{
	static const char key[] = "\"dvb\":\"dvb://";
	size_t i, kl = sizeof key - 1;
	for (i = 0; i + kl <= n; i++) {
		size_t p = i + kl; uint32_t a, b, c;
		if (memcmp(t + i, key, kl)) continue;
		if (hexfield(t, n, &p, &a, '.')) continue;
		p++;
		if (hexfield(t, n, &p, &b, '.')) continue;
		p++;
		if (hexfield(t, n, &p, &c, '"')) continue;
		*onid = a; *tsid = b; *sid = c;
		return 0;
	}
	return -1;
}

static void record(const uint8_t *r, size_t n)
{
	size_t p = 0, hl, q, body = 0; uint64_t hl64, t[16]; unsigned ncol = 0, i;
	uint64_t id = 0; int have_id = 0;
	uint32_t onid = 0, tsid = 0, sid = 0;
	carousel_stat.records++;
	if (varint(r, n, &p, &hl64) || hl64 < 1 || hl64 > n) return;
	hl = (size_t)hl64;
	q = p;
	while (q < hl) {
		if (ncol == 16 || varint(r, hl, &q, &t[ncol])) return;
		ncol++;
	}
	if (ncol != 15) return;			/* the channels table has 15 columns */
	body = hl;
	for (i = 0; i < ncol; i++) {
		unsigned len;
		if (t[i] == 10 || t[i] == 11) return;
		len = slen(t[i]);
		if (len > n - body) return;
		if (i == 0 && t[i] >= 1 && t[i] <= 9 && t[i] != 7) {
			uint64_t v = 0; unsigned k;
			if (t[i] == 8) v = 0;
			else if (t[i] == 9) v = 1;
			else for (k = 0; k < len; k++) v = (v << 8) | r[body + k];
			id = v; have_id = 1;
		}
		if (i == 12 && t[i] >= 13 && (t[i] & 1)) {
			if (!have_id) return;
			if (uri_addr(r + body, len, &onid, &tsid, &sid)) { carousel_stat.noaddr++; return; }
			if (map_add((uint32_t)id, onid, tsid, sid) == 0) carousel_stat.addresses++;
			else carousel_stat.badaddr++;
		}
		body += len;
	}
}

static void db_page(const uint8_t *pg, uint32_t pageno)
{
	size_t h = pageno == 1 ? 100 : 0, ncell, k;
	carousel_stat.pages++;
	if (pg[h] != 0x0d) return;		/* leaf table pages only */
	carousel_stat.leaves++;
	ncell = be16(pg + h + 3);
	if (h + 8 + 2 * ncell > PAGE) return;
	for (k = 0; k < ncell; k++) {
		size_t cp = be16(pg + h + 8 + 2 * k), p = cp; uint64_t plen, rid;
		if (cp < h + 8 + 2 * ncell || cp >= PAGE) continue;
		if (varint(pg, PAGE, &p, &plen) || varint(pg, PAGE, &p, &rid)) continue;
		if (plen > PAGE - 35) { carousel_stat.overflow++; continue; }	/* spills to overflow pages: not read */
		if (plen > PAGE - p) continue;
		record(pg + p, (size_t)plen);
	}
}

/* ---- tar (the sqlite member) of the inflated gzip ---- */

struct tar {
	int state;			/* 0 header, 1 sqlite data, 2 skip, 3 sqlite done */
	uint8_t hdr[512]; size_t hn;
	uint64_t left;
	uint8_t pg[PAGE]; size_t pn;
	uint32_t pageno, pages_want;
	int found;
};
_Static_assert(sizeof(struct tar) <= 4800, "A_TAR");
#define T (*(struct tar *)(lf_block[0] + A_TAR))

static int tar_header(void)
{
	const uint8_t *h = T.hdr;
	uint64_t sz = 0; size_t i, base = 0, k;
	int zero = 1;
	for (i = 0; i < 512; i++) if (h[i]) { zero = 0; break; }
	if (zero) { T.state = 3; return -1; }		/* end of archive */
	for (i = 0; i < 100 && h[i]; i++) if (h[i] == '/') base = i + 1;
	for (i = 124, k = 0; i < 136; i++) {		/* octal size, leading spaces allowed */
		uint8_t c = h[i];
		if (k == 0 && c == ' ') continue;
		if (c == 0 || c == ' ') break;
		if (c < '0' || c > '7') return -1;
		sz = sz * 8 + (c - '0');
		if (sz > (1ull << 31)) return -1;
		k++;
	}
	{
		int regular = h[156] == '0' || h[156] == 0;
		int sqlite = !strncmp((const char *)h + base, "channels.sqlite", 16) && h[base + 15] == 0;
		if (regular && sqlite && !T.found) {
			if (sz == 0 || sz % PAGE) return -1;
			T.found = 1; T.left = sz; T.pages_want = (uint32_t)(sz / PAGE);
			T.state = 1; T.pn = 0; T.pageno = 0;
		} else {
			uint64_t pad = (sz + 511) & ~511ull;
			T.left = pad;
			T.state = pad ? 2 : 0;
		}
	}
	return 0;
}

static int tar_byte(void *c, uint8_t b)
{
	(void)c;
	switch (T.state) {
	case 0:
		T.hdr[T.hn++] = b;
		if (T.hn < 512) return 0;
		T.hn = 0;
		return tar_header();
	case 1:
		T.pg[T.pn++] = b;
		if (T.pn == PAGE) { T.pn = 0; db_page(T.pg, ++T.pageno); }
		if (--T.left == 0) { T.state = 3; return -1; }	/* the whole database is read: stop the gzip here */
		return 0;
	case 2:
		if (--T.left == 0) T.state = 0;
		return 0;
	default:
		return -1;
	}
}

/* ---- gzip source over a buffer ---- */

static struct { const uint8_t *p; size_t n, i; } G;

static int gz_src(void *c)
{
	(void)c;
	if (G.i >= G.n) return -1;
	return G.p[G.i++];
}

/* gz -> tar -> channels.sqlite -> map.  0 only when the whole database was read */
static int db_from_gz(const uint8_t *gz, size_t n)
{
	memset(&T, 0, sizeof T);
	G.p = gz; G.n = n; G.i = 0;
	memset(&carousel_stat, 0, sizeof carousel_stat);
	map_clear();
	infl_gzip(gz_src, NULL, tar_byte, NULL);
	if (T.state != 3 || !T.found || T.pageno != T.pages_want || T.pn) { map_clear(); return -1; }
	return map_n > 0 ? 0 : -1;
}

/* ---- BIOP: the module holds the file object pds.tgz (a gzip; no other file in the module is one) ---- */

static int biop(const uint8_t *m, size_t n)
{
	size_t p = 0;
	while (n - p >= 12 && !memcmp(m + p, "BIOP", 4)) {
		size_t e, q; uint32_t msz, kl, il, cnt, clen; int k;
		if (m[p + 4] != 1 || m[p + 6] != 0) break;
		msz = be32(m + p + 8);
		if (msz > n - (p + 12)) return -1;
		e = p + 12 + msz; q = p + 12;
		/* objectKey, objectKind, objectInfo, service context, body length */
		if (q >= e || (uint32_t)m[q] + 1 > e - q) return -1;
		kl = m[q]; q += 1 + kl;
		if (e - q < 4) return -1;
		kl = be32(m + q); q += 4;
		if (kl > e - q) return -1;
		{
			int fil = (kl == 3 || kl == 4) && !memcmp(m + q, "fil", 3) && (kl == 3 || m[q + 3] == 0);
			q += kl;
			if (e - q < 2) return -1;
			il = be16(m + q); q += 2;
			if (il > e - q) return -1;
			q += il;
			if (q >= e) return -1;
			cnt = m[q]; q += 1;
			for (k = 0; k < (int)cnt; k++) {
				uint32_t sl;
				if (e - q < 6) return -1;
				sl = be16(m + q + 4); q += 6;
				if (sl > e - q) return -1;
				q += sl;
			}
			if (e - q < 4) return -1;
			q += 4;				/* message body length */
			if (fil) {
				if (e - q < 4) return -1;
				clen = be32(m + q); q += 4;
				if (clen > e - q) return -1;
				if (clen >= 18 && m[q] == 0x1f && m[q + 1] == 0x8b && db_from_gz(m + q, clen) == 0) return 0;
			}
		}
		p = e;
	}
	return -1;
}

/* ---- DSM-CC: DII (table 0x3B, id 0x1002) names the modules, DDB (0x3C, id 0x1003) carries their blocks ---- */

static void module_done(void)
{
	if (biop(modbuf, cur.size) == 0) map_ready = 1;
	else { map_clear(); cur.got = 0; }	/* wait for the next cycle */
}

static void dii(const uint8_t *s, size_t end, size_t p)
{
	uint32_t bsize, cdl, nm, i, best_size = 0, best_id = 0; uint8_t best_ver = 0; int found = 0;
	size_t q;
	if (end < p + 18) return;
	bsize = be16(s + p + 4);
	cdl = be16(s + p + 16);
	q = p + 18;
	if (cdl > end - q) return;
	q += cdl;
	if (end - q < 2) return;
	nm = be16(s + q); q += 2;
	for (i = 0; i < nm; i++) {
		uint32_t mid, sz, il; uint8_t ver;
		if (end - q < 8) return;
		mid = be16(s + q); sz = be32(s + q + 2); ver = s[q + 6]; il = s[q + 7];
		q += 8;
		if (il > end - q) return;
		q += il;
		if (sz && sz <= MOD_MAX && bsize && (sz + bsize - 1) / bsize <= MAX_BLOCKS && (!found || sz > best_size)) {
			found = 1; best_size = sz; best_id = mid; best_ver = ver;
		}
	}
	if (!found) return;
	if (!cur.have || cur.mod_id != best_id || cur.ver != best_ver || cur.size != best_size || cur.bsize != bsize) {
		cur.have = 1; cur.mod_id = best_id; cur.ver = best_ver; cur.size = best_size; cur.bsize = bsize;
		cur.nb = (best_size + bsize - 1) / bsize; cur.got = 0;
	}
}

static void ddb(const uint8_t *s, size_t end, size_t p)
{
	uint32_t bn, len, expect; uint8_t ver;
	uint64_t full;
	if (!cur.have || end < p + 6) return;
	ver = s[p + 2]; bn = be16(s + p + 4);
	if (be16(s + p) != cur.mod_id || ver != cur.ver || bn >= cur.nb) return;
	len = (uint32_t)(end - (p + 6));
	expect = bn == cur.nb - 1 ? cur.size - bn * cur.bsize : cur.bsize;
	if (len != expect || (cur.got >> bn) & 1) return;
	memcpy(modbuf + bn * cur.bsize, s + p + 6, len);
	cur.got |= 1ull << bn;
	full = cur.nb == 64 ? ~0ull : ((1ull << cur.nb) - 1);
	if (cur.got == full) module_done();
}

void carousel_section(const uint8_t *s, size_t n)
{
	uint32_t mid;
	size_t body;
	if (map_ready || n < 24) return;
	if (s[8] != 0x11 || s[9] != 0x03) return;
	mid = be16(s + 10);
	body = 20 + (size_t)s[17];
	if (body > n - 4) return;
	if (s[0] == 0x3B && mid == 0x1002) dii(s, n - 4, body);
	else if (s[0] == 0x3C && mid == 0x1003) ddb(s, n - 4, body);
}

#ifdef LF_TEST
/* test hooks (fuzzing): the gzip -> tar -> database path, and the BIOP module parser alone */
int carousel_test_gz(const uint8_t *p, size_t n) { return db_from_gz(p, n); }
int carousel_test_module(const uint8_t *p, size_t n) { return biop(p, n); }
#endif
