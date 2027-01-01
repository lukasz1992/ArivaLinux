/*
 * ttx.c: the teletext decoder, after sat-cli's (TeletextStore, TeletextScreen, TeletextCharsets).  Pages are collected
 * all the time, so that they are there when asked for.  Rows are written straight into the page (the newest sub-page is
 * what is kept).  Character sets: the Latin ones with their national subsets, Cyrillic, Greek; the tables are
 * those of section 15 of the standard.  Pages are allocated in 64 KiB blocks (no MMU).
 */
#include <string.h>
#include <sys/mman.h>
#include "ttx.h"
#include "../app/mem.h"

#define BLOCK 65536
#define BLOCKS 16
#define TRIPLETS 104		/* of X/26: eight packets */

/* the colours of X/28 or M/29 (format 1) */
struct colours {
	uint16_t map[32];	/* 12 bit: red in the low four, then green, blue */
	uint8_t have;		/* 1: map[16..31], 2: map[0..15] */
	uint8_t row, remap, substitute;
};

struct page {
	uint32_t version;
	uint16_t subcode, links[4];
	uint8_t national, suppress, ntriplets;
	int16_t charset;		/* from X/28; -1: not designated */
	uint32_t triplet[TRIPLETS];	/* X/26 */
	struct colours colours;		/* X/28 */
	uint8_t row[25][40];		/* row[0]: the 32 characters of the header from column 8 */
};

static struct page *pages[800];
static uint8_t *block[BLOCKS];
static int nblocks, used;
static int open_page[9];		/* number of the page each magazine is sending; 0: none */
static int mag_charset[9];
static struct colours mag_colours[9];	/* M/29 */
static uint8_t clock_row[32];
static uint32_t version, clock_version;
static int region;

/* ---- error protection --------------------------------------------------------------------------------------- */
static int unham84(uint8_t b)
{
	static const uint8_t code[16] = { 0x15, 0x02, 0x49, 0x5E, 0x64, 0x73, 0x38, 0x2F, 0xD0, 0xC7, 0x8C, 0x9B, 0xA1,
					  0xB6, 0xFD, 0xEA };
	int i;

	for (i = 0; i < 16; i++)
		if (__builtin_popcount(code[i] ^ b) <= 1)	/* one wrong bit is put right */
			return i;
	return -1;
}

static int unham2418(const uint8_t *p)
{
	uint32_t v = p[0] | p[1] << 8 | (uint32_t)p[2] << 16;
	int k, pos, syndrome = 0;

	for (k = 0; k < 5; k++) {
		int ones = 0;

		for (pos = 1; pos < 24; pos++)
			if (pos & 1 << k)
				ones += v >> (pos - 1) & 1;
		if (!(ones & 1))
			syndrome |= 1 << k;
	}
	if (syndrome) {
		if (__builtin_parity(v) || syndrome > 23)
			return -1;
		v ^= 1u << (syndrome - 1);
	}
	return (v >> 2 & 1) | (v >> 4 & 7) << 1 | (v >> 8 & 0x7F) << 4 | (v >> 16 & 0x7F) << 11;
}

static uint8_t parity(uint8_t b)
{
	return __builtin_parity(b) ? b & 0x7F : ' ';
}

/* ---- the pages ---------------------------------------------------------------------------------------------- */
static struct page *page_of(int number, int make)
{
	struct page **p;

	if (number < 100 || number > 899)
		return NULL;
	p = &pages[number - 100];
	if (!*p && make) {
		if (!nblocks || used + (int)sizeof(**p) > BLOCK) {
			void *m;

			if (nblocks == BLOCKS)
				return NULL;
			m = mem_block(BLOCK);
			if (!m)
				return NULL;
			block[nblocks++] = m;
			used = 0;
		}
		*p = (struct page *)(block[nblocks - 1] + used);
		used += (sizeof(**p) + 7) & ~7;
		memset(*p, 0, sizeof(**p));
		(*p)->charset = -1;
		memset((*p)->row, ' ', sizeof((*p)->row));
	}
	return *p;
}

static int region_of(const char *lang)
{
	static const struct { char code[4]; uint8_t region; } t[] = {
		{ "pol", 8 }, { "tur", 16 }, { "hrv", 24 }, { "scr", 24 }, { "slv", 24 }, { "srp", 24 }, { "scc", 24 },
		{ "bos", 24 }, { "ron", 24 }, { "rum", 24 }, { "rus", 32 }, { "bul", 32 }, { "ukr", 32 }, { "est", 32 },
		{ "lav", 32 }, { "lit", 32 }, { "ell", 48 }, { "gre", 48 },
	};
	unsigned int i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (!strcmp(lang, t[i].code))
			return t[i].region;
	return 0;
}

void ttx_reset(const char *lang)
{
	int i;

	for (i = 0; i < nblocks; i++)
		mem_release(block[i], BLOCK);
	nblocks = used = 0;
	memset(pages, 0, sizeof(pages));
	memset(open_page, 0, sizeof(open_page));
	for (i = 0; i < 9; i++)
		mag_charset[i] = -1;
	memset(mag_colours, 0, sizeof(mag_colours));
	memset(clock_row, ' ', sizeof(clock_row));
	version++;
	clock_version = version;
	region = region_of(lang);
}

static void header(int mag, const uint8_t *p)
{
	int h[8], i, number, subcode, serial, erase;
	uint8_t text[32];
	struct page *pg;

	for (i = 0; i < 8; i++)
		if ((h[i] = unham84(p[2 + i])) < 0)
			return;
	serial = h[7] & 1;
	if (serial)
		memset(open_page, 0, sizeof(open_page));
	open_page[mag] = 0;
	if (h[0] > 9 || h[1] > 9)	/* time filling headers and data pages: nothing to show */
		return;
	number = mag * 100 + h[1] * 10 + h[0];
	subcode = h[2] | (h[3] & 7) << 4 | h[4] << 8 | (h[5] & 3) << 12;
	erase = h[3] & 8;
	for (i = 0; i < 32; i++)
		text[i] = parity(p[10 + i]);
	if (memcmp(clock_row, text, 32)) {
		memcpy(clock_row, text, 32);
		clock_version = ++version;
	}
	pg = page_of(number, 1);
	if (!pg)
		return;
	open_page[mag] = number;
	if (erase || pg->subcode != subcode) {
		memset(pg->row, ' ', sizeof(pg->row));
		memset(&pg->colours, 0, sizeof(pg->colours));
		pg->version = ++version;
	}
	pg->subcode = subcode;
	pg->suppress = h[6] & 1;
	pg->national = (h[7] & 2) << 1 | (h[7] & 4) >> 1 | (h[7] & 8) >> 3;	/* C12 C13 C14 */
	pg->ntriplets = 0;
	if (memcmp(pg->row[0], text, 32) || !pg->version) {
		memcpy(pg->row[0], text, 32);
		pg->version = ++version;
	}
}

/* X/28 and M/29, format 1: the primary character set */
static int charset(const uint8_t *p)
{
	int d = unham84(p[2]), t = unham2418(p + 3);

	if ((d != 0 && d != 4) || t < 0 || (t & 0x0F))
		return -1;
	return t >> 7 & 0x7F;
}

/* n bits of the 13 triplets of a packet, from bit at on */
static unsigned int bits(const int *t, int at, int n)
{
	unsigned int v = 0;
	int i;

	for (i = 0; i < n; i++)
		v |= (t[(at + i) / 18] >> (at + i) % 18 & 1u) << i;
	return v;
}

/* X/28 and M/29, format 1: the colour map (CLUTs 2 and 3, or with designation 4 CLUTs 0 and 1) and what goes with it.
 * 1: c has changed */
static int colour_map(const uint8_t *p, struct colours *c)
{
	struct colours new = *c;
	int d = unham84(p[2]), t[13], i, first;

	if (d != 0 && d != 4)
		return 0;
	for (i = 0; i < 13; i++)
		if ((t[i] = unham2418(p + 3 + i * 3)) < 0)
			return 0;
	if (bits(t, 0, 7))		/* page function and coding of an ordinary page */
		return 0;
	first = d ? 0 : 16;
	for (i = 0; i < 16; i++)
		new.map[first + i] = bits(t, 28 + 12 * i, 12);
	new.have |= d ? 2 : 1;
	new.row = bits(t, 225, 5);
	new.substitute = bits(t, 230, 1);
	new.remap = bits(t, 231, 3);
	if (!memcmp(&new, c, sizeof(new)))
		return 0;
	*c = new;
	return 1;
}

static void packet(const uint8_t *p)
{
	int a = unham84(p[0]), b = unham84(p[1]), mag, y, i, c;
	struct page *pg;

	if (a < 0 || b < 0)
		return;
	mag = (a | b << 4) & 7;
	if (!mag)
		mag = 8;
	y = (a | b << 4) >> 3;
	if (!y) {
		header(mag, p);
		return;
	}
	if (y == 29) {
		if ((c = charset(p)) >= 0)
			mag_charset[mag] = c;
		if (colour_map(p, &mag_colours[mag % 9]))
			version++;	/* (the pages of the magazine look different: seen at their next change) */
		return;
	}
	pg = page_of(open_page[mag], 0);
	if (!pg || y > 28)
		return;
	if (y <= 24) {
		for (i = 0; i < 40; i++)
			if (__builtin_parity(p[2 + i]) && pg->row[y][i] != (p[2 + i] & 0x7F)) {
				pg->row[y][i] = p[2 + i] & 0x7F;
				pg->version = ++version;
			}
	} else if (y == 26) {
		for (i = 0; i < 13 && pg->ntriplets < TRIPLETS; i++)
			if ((c = unham2418(p + 3 + i * 3)) >= 0)
				pg->triplet[pg->ntriplets++] = c;
		pg->version = ++version;
	} else if (y == 27 && !unham84(p[2])) {
		for (i = 0; i < 4; i++) {
			int h[6], k, m;

			for (k = 0; k < 6; k++)
				if ((h[k] = unham84(p[3 + i * 6 + k])) < 0)
					break;
			if (k < 6 || h[0] > 9 || h[1] > 9) {
				pg->links[i] = 0;
				continue;
			}
			m = (mag & 7) ^ (h[3] >> 3 | h[5] >> 2 << 1);	/* the magazine bits are relative */
			pg->links[i] = (m ? m : 8) * 100 + h[1] * 10 + h[0];
		}
	} else if (y == 28) {
		if ((c = charset(p)) >= 0)
			pg->charset = c;
		if (colour_map(p, &pg->colours))
			pg->version = ++version;
	}
}

static uint8_t reverse(uint8_t b)
{
	b = b >> 4 | b << 4;
	b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
	return (b & 0xAA) >> 1 | (b & 0x55) << 1;
}

void ttx_pes(const uint8_t *p, int len)
{
	int i, k;

	if (len < 10 || p[0] || p[1] || p[2] != 1 || p[3] != 0xBD)
		return;
	i = 9 + p[8];
	if (i >= len || p[i] < 0x10 || p[i] > 0x1F)	/* data_identifier of EBU teletext */
		return;
	for (i++; i + 2 <= len && i + 2 + p[i + 1] <= len; i += 2 + p[i + 1])
		if ((p[i] == 0x02 || p[i] == 0x03) && p[i + 1] == 0x2C) {
			uint8_t d[42];

			/* field and line, framing code, 42 bytes sent most significant bit first */
			for (k = 0; k < 42; k++)
				d[k] = reverse(p[i + 4 + k]);
			packet(d);
		}
}

/* ---- character sets ----------------------------------------------------------------------------------------- */
enum { LATIN, SERBIAN, RUSSIAN, UKRAINIAN, GREEK };
enum { NONE, CZECH, ENGLISH, ESTONIAN, FRENCH, GERMAN, ITALIAN, LETTISH, POLISH, SPANISH, ROMANIAN, SERBO_CROAT,
       SWEDISH, TURKISH };

#include "../tables/teletext.h"
static const char national_codes[] = "#$@[\\]^_`{|}~";

/* table 32: the low three bits of a 7 bit code are the national option bits of the page */
static int font_entry(int code, int *script, int *sub)
{
	static const uint8_t t[5][8] = {
		{ ENGLISH, GERMAN, SWEDISH, ITALIAN, FRENCH, SPANISH, CZECH, NONE },
		{ POLISH, GERMAN, SWEDISH, ITALIAN, FRENCH, NONE, CZECH, NONE },
		{ ENGLISH, GERMAN, SWEDISH, ITALIAN, FRENCH, SPANISH, TURKISH, NONE },
		{ NONE, NONE, NONE, NONE, NONE, SERBO_CROAT, NONE, ROMANIAN },
		{ 0xFF, GERMAN, ESTONIAN, LETTISH, 0xFF, 0xFF, CZECH, 0xFF },
	};

	*script = LATIN;
	*sub = NONE;
	if (code == 32 || code == 36 || code == 37) {
		*script = code == 32 ? SERBIAN : code == 36 ? RUSSIAN : UKRAINIAN;
		return 1;
	}
	if (code >= 0 && code < 40 && t[code >> 3][code & 7] != 0xFF) {
		*sub = t[code >> 3][code & 7];
		return 1;
	}
	if (code == 54 || code == 64 || code == 68) {
		*sub = code == 54 ? TURKISH : code == 64 ? ENGLISH : FRENCH;	/* Arabic: the Latin part */
		return 1;
	}
	if (code == 55) {
		*script = GREEK;
		return 1;
	}
	return 0;
}

static void font(int designated, int national, int *script, int *sub)
{
	int code = designated >= 0 ? designated : region;

	if (!font_entry((code & ~7) + national, script, sub) && !font_entry(code, script, sub))
		font_entry((region & ~7) + national, script, sub);
}

static uint16_t g0(int script, int sub, int c)
{
	const char *n;

	if (c == 0x7F)
		return 0x25A0;
	switch (script) {
	case LATIN:
		n = strchr(national_codes, c);
		return n ? subset[sub][n - national_codes] : c;
	case SERBIAN:
	case RUSSIAN:
	case UKRAINIAN: {
		/* one order for all three; the letters that differ are replaced */
		static const uint8_t ru[64] = {
			0x2E, 0x10, 0x11, 0x26, 0x14, 0x15, 0x24, 0x13, 0x25, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E,
			0x1F, 0x2F, 0x20, 0x21, 0x22, 0x23, 0x16, 0x12, 0x2C, 0x2A, 0x17, 0x28, 0x2D, 0x29, 0x27, 0x2B,
			0x4E, 0x30, 0x31, 0x46, 0x34, 0x35, 0x44, 0x33, 0x45, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E,
			0x3F, 0x4F, 0x40, 0x41, 0x42, 0x43, 0x36, 0x32, 0x4C, 0x4A, 0x37, 0x48, 0x4D, 0x49, 0x47, 0x00,
		};
		static const uint16_t sr[64] = {
			0x427, 0x410, 0x411, 0x426, 0x414, 0x415, 0x424, 0x413, 0x425, 0x418, 0x408, 0x41A, 0x41B, 0x41C,
			0x41D, 0x41E, 0x41F, 0x40C, 0x420, 0x421, 0x422, 0x423, 0x412, 0x403, 0x409, 0x40A, 0x417, 0x40B,
			0x416, 0x402, 0x428, 0x40F, 0x447, 0x430, 0x431, 0x446, 0x434, 0x435, 0x444, 0x433, 0x445, 0x438,
			0x458, 0x43A, 0x43B, 0x43C, 0x43D, 0x43E, 0x43F, 0x45C, 0x440, 0x441, 0x442, 0x443, 0x432, 0x453,
			0x459, 0x45A, 0x437, 0x45B, 0x436, 0x452, 0x448, 0x25A0,
		};
		uint16_t u;

		if (c == 0x26 && script != SERBIAN)
			return script == RUSSIAN ? 0x44B : 0x457;
		if (c < 0x40)
			return c;
		if (script == SERBIAN)
			return sr[c - 0x40];
		u = 0x400 + ru[c - 0x40];
		if (script == UKRAINIAN)
			u = u == 0x42A ? 0x406 : u == 0x44A ? 0x456 : u == 0x42D ? 0x404 : u == 0x44D ? 0x454 :
			    u == 0x42B ? 0x407 : u;
		return u;
	}
	default:			/* Greek */
		if (c == 0x3C || c == 0x3E)
			return c == 0x3C ? 0xAB : 0xBB;
		if (c < 0x40)
			return c;
		return c == 0x40 ? 0x390 : c == 0x52 ? 0x374 : c == 0x7E ? 0x3CE : 0x390 + c - 0x40;
	}
}

/* the composed letters of the Latin languages; mark: the low half of ISO 6937's accent byte; 0: no such letter */
uint16_t ttx_compose(int mark, int c)
{
	static const struct { uint8_t mark; char base; uint16_t u; } t[] = {
		{ 1, 'a', 0xE0 }, { 1, 'e', 0xE8 }, { 1, 'i', 0xEC }, { 1, 'o', 0xF2 }, { 1, 'u', 0xF9 }, { 1, 'A', 0xC0 },
		{ 1, 'E', 0xC8 }, { 2, 'a', 0xE1 }, { 2, 'e', 0xE9 }, { 2, 'i', 0xED }, { 2, 'o', 0xF3 }, { 2, 'u', 0xFA },
		{ 2, 'y', 0xFD }, { 2, 'c', 0x107 }, { 2, 'n', 0x144 }, { 2, 's', 0x15B }, { 2, 'z', 0x17A },
		{ 2, 'A', 0xC1 }, { 2, 'E', 0xC9 }, { 2, 'I', 0xCD }, { 2, 'O', 0xD3 }, { 2, 'U', 0xDA }, { 2, 'C', 0x106 },
		{ 2, 'N', 0x143 }, { 2, 'S', 0x15A }, { 2, 'Z', 0x179 }, { 3, 'a', 0xE2 }, { 3, 'e', 0xEA },
		{ 3, 'i', 0xEE }, { 3, 'o', 0xF4 }, { 3, 'u', 0xFB }, { 4, 'a', 0xE3 }, { 4, 'n', 0xF1 }, { 4, 'o', 0xF5 },
		{ 4, 'N', 0xD1 }, { 7, 'z', 0x17C }, { 7, 'Z', 0x17B }, { 7, 'e', 0x117 }, { 8, 'a', 0xE4 },
		{ 8, 'e', 0xEB }, { 8, 'i', 0xEF }, { 8, 'o', 0xF6 }, { 8, 'u', 0xFC }, { 8, 'A', 0xC4 }, { 8, 'O', 0xD6 },
		{ 8, 'U', 0xDC }, { 10, 'a', 0xE5 }, { 10, 'u', 0x16F }, { 10, 'A', 0xC5 }, { 11, 'c', 0xE7 },
		{ 11, 's', 0x15F }, { 11, 't', 0x163 }, { 11, 'C', 0xC7 }, { 14, 'a', 0x105 }, { 14, 'e', 0x119 },
		{ 14, 'A', 0x104 }, { 14, 'E', 0x118 }, { 15, 'c', 0x10D }, { 15, 's', 0x161 }, { 15, 'z', 0x17E },
		{ 15, 'r', 0x159 }, { 15, 'e', 0x11B }, { 15, 'C', 0x10C }, { 15, 'S', 0x160 }, { 15, 'Z', 0x17D },
		{ 1, 'I', 0xCC }, { 1, 'O', 0xD2 }, { 1, 'U', 0xD9 }, { 2, 'Y', 0xDD }, { 3, 'A', 0xC2 }, { 3, 'E', 0xCA },
		{ 3, 'I', 0xCE }, { 3, 'O', 0xD4 }, { 3, 'U', 0xDB }, { 4, 'A', 0xC3 }, { 4, 'O', 0xD5 }, { 8, 'E', 0xCB },
		{ 8, 'I', 0xCF }, { 8, 'y', 0xFF },
	};
	unsigned int i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (t[i].mark == mark && t[i].base == c)
			return t[i].u;
	return 0;
}

/* an X/26 character with a diacritical mark */
static uint16_t accented(int script, int mark, int c)
{
	uint16_t u = mark ? ttx_compose(mark, c) : c == 0x2A ? '@' : 0;

	return u ? u : g0(script, NONE, c);
}

/* the supplementary set (Latin; the others share its punctuation) */
static uint16_t g2(int c)
{
	static const uint16_t t[96] = {
		0xA0, 0xA1, 0xA2, 0xA3, 0x24, 0xA5, 0x23, 0xA7, 0xA4, 0x2018, 0x201C, 0xAB, 0x2190, 0x2191, 0x2192, 0x2193,
		0xB0, 0xB1, 0xB2, 0xB3, 0xD7, 0xB5, 0xB6, 0xB7, 0xF7, 0x2019, 0x201D, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF,
		0x20, 0x2CB, 0x2CA, 0x2C6, 0x2DC, 0x2C9, 0x2D8, 0x2D9, 0xA8, 0x2E, 0x2DA, 0x2CF, 0x2CD, 0x2DD, 0x2DB, 0x2C7,
		0x2014, 0xB9, 0xAE, 0xA9, 0x2122, 0x266A, 0x20A0, 0x2030, 0x251, 0x20, 0x20, 0x20, 0x215B, 0x215C, 0x215D,
		0x215E, 0x3A9, 0xC6, 0xD0, 0xAA, 0x126, 0x20, 0x132, 0x13F, 0x141, 0xD8, 0x152, 0xBA, 0xDE, 0x166, 0x14A,
		0x149, 0x138, 0xE6, 0x111, 0xF0, 0x127, 0x131, 0x133, 0x140, 0x142, 0xF8, 0x153, 0xDF, 0xFE, 0x167, 0x14B,
		0x25A0,
	};

	return t[c - 0x20];
}

/* ---- the screen --------------------------------------------------------------------------------------------- */
/* one row: the control codes take a cell each, some act on it ("set-at"), the others after it */
static void level1(const uint8_t *bytes, int script, int sub, struct ttx_cell *out)
{
	int fg = 7, bg = 0, graphics = 0, conceal = 0, tall = 0, separated = 0, hold = 0, held = -1, held_sep = 0,
	    box = 0, x;

	for (x = 0; x < 40; x++) {
		int c = bytes[x] & 0x7F;
		struct ttx_cell *o = &out[x];

		if (c >= 0x20) {
			if (graphics && (c & 0x20)) {
				held = (c & 0x1F) | (c & 0x40) >> 1;
				held_sep = separated;
				*o = (struct ttx_cell){ held, fg, bg, TTX_MOSAIC | (separated ? TTX_SEPARATED : 0) };
			} else {
				*o = (struct ttx_cell){ g0(script, sub, c), fg, bg, 0 };
			}
		} else {
			switch (c) {		/* set-at */
			case 0x0C: if (tall) held = -1; tall = 0; break;
			case 0x0A: box = 0; break;
			case 0x18: conceal = 1; break;
			case 0x19: separated = 0; break;
			case 0x1A: separated = 1; break;
			case 0x1C: bg = 0; break;
			case 0x1D: bg = fg; break;
			case 0x1E: hold = 1; break;
			}
			if (hold && graphics && held >= 0)
				*o = (struct ttx_cell){ held, fg, bg, TTX_MOSAIC | (held_sep ? TTX_SEPARATED : 0) };
			else
				*o = (struct ttx_cell){ ' ', fg, bg, 0 };
		}
		o->flags |= (conceal ? TTX_CONCEALED : 0) | (tall ? TTX_DOUBLE : 0) | (box ? TTX_BOXED : 0);
		if (c < 0x20) {			/* set-after */
			if (c <= 0x07) {
				if (graphics)
					held = -1;
				fg = c, graphics = 0, conceal = 0;
			} else if (c >= 0x10 && c <= 0x17) {
				if (!graphics)
					held = -1;
				fg = c - 0x10, graphics = 1, conceal = 0;
			} else if (c == 0x0B) {
				box = 1;
			} else if (c == 0x0D) {
				if (!tall)
					held = -1;
				tall = 1;
			} else if (c == 0x1F) {
				hold = 0;
			}
		}
	}
}

static const struct colours *colours_of(const struct page *pg, int number)
{
	return pg && pg->colours.have ? &pg->colours : &mag_colours[number / 100 % 9];
}

void ttx_palette(int number, uint16_t map[32])
{
	/* CLUT 0 is softer than the standard's pure colours; CLUTs 1..3 are those of the standard */
	static const uint16_t standard[32] = {
		0x000, 0x33F, 0x3E3, 0x3EF, 0xF63, 0xE4E, 0xEE3, 0xFFF,
		0x000, 0x007, 0x070, 0x077, 0x700, 0x707, 0x770, 0x777,
		0x50F, 0x07F, 0x7F0, 0xBFF, 0xAC0, 0x005, 0x256, 0x77C,
		0x333, 0x77F, 0x7F7, 0x7FF, 0xF77, 0xF7F, 0xFF7, 0xDDD,
	};
	const struct page *pg = page_of(number, 0);
	const struct colours *m = &mag_colours[number / 100 % 9], *own = pg ? &pg->colours : m;
	int i;

	for (i = 0; i < 32; i++) {
		int bit = i < 16 ? 2 : 1;

		map[i] = own->have & bit ? own->map[i] : m->have & bit ? m->map[i] : standard[i];
	}
}

/* a level 1 colour code: it ends a foreground colour of X/26 after its column */
static int colour_code(uint8_t c)
{
	return c < 0x08 || (c >= 0x10 && c < 0x18);
}

int ttx_format(int number, struct ttx_cell cell[TTX_ROWS][TTX_COLS], int links[4])
{
	const struct page *pg = page_of(number, 0);
	const struct colours *col;
	int script, sub, x, y, row = 0, i;
	uint32_t tall_rows = 0;
	uint8_t row_colour[TTX_ROWS];
	uint8_t head[40];
	char label[9];
	int alphabet;

	font(pg && pg->charset >= 0 ? pg->charset : mag_charset[number / 100 % 9], pg ? pg->national : 0, &script, &sub);
	alphabet = script == LATIN ? 0 : script == GREEK ? 2 : 1;
	for (y = 0; y < TTX_ROWS; y++)
		for (x = 0; x < TTX_COLS; x++)
			cell[y][x] = (struct ttx_cell){ ' ', 7, 0, 0 };
	for (i = 0; i < 4; i++)
		links[i] = pg ? pg->links[i] : 0;
	if (!pg || !pg->suppress) {
		memset(head, ' ', sizeof(head));
		memcpy(head + 8, pg ? pg->row[0] : clock_row, 32);
		memcpy(head + 32, clock_row + 24, 8);	/* the running clock */
		level1(head, script, sub, cell[0]);
		label[0] = 'P';
		label[1] = '0' + number / 100 % 10;
		label[2] = '0' + number / 10 % 10;
		label[3] = '0' + number % 10;
		for (x = 0; x < 8; x++)
			cell[0][x] = (struct ttx_cell){ x < 4 ? label[x] : ' ', 7, 0, 0 };
	}
	col = colours_of(pg, number);
	if (!pg)
		return alphabet;
	for (y = 1; y < TTX_ROWS; y++) {
		int tall = 0;

		level1(pg->row[y], script, sub, cell[y]);
		for (x = 0; x < 40; x++)
			tall |= y < TTX_ROWS - 2 && pg->row[y][x] == 0x0D;
		if (tall) {		/* the next row is not shown: it continues the backgrounds of this one */
			tall_rows |= 1u << y;
			y++;
		} else {
			for (x = 0; x < 40; x++)
				cell[y][x].flags &= ~TTX_DOUBLE;
		}
	}
	/* the row colour: the page's, or what X/26 gives a row (and with 0x60 all those after it) */
	memset(row_colour, col->row, sizeof(row_colour));
	for (i = 0; i < pg->ntriplets; i++) {
		int t = pg->triplet[i], address = t & 0x3F, mode = t >> 6 & 0x1F, data = t >> 11 & 0x7F;
		int r = address == 40 ? 24 : address - 40;

		if (address < 40)
			continue;
		if (mode == 0x1F || (mode >= 0x15 && mode <= 0x17))
			break;
		if (mode == 0x07 && address == 63)
			r = 0;
		else if (mode != 0x01)
			continue;
		for (y = r; y < TTX_ROWS && (data & 0x60) != 0x20 && (data & 0x60) != 0x40; y++) {
			row_colour[y] = data & 0x1F;
			if (!(data & 0x60) || !r)
				break;
		}
	}
	/* the level 1 colours 0..7 to their places in the map; black background may stand for the row colour */
	{
		static const uint8_t fg[8] = { 0, 0, 0, 8, 8, 16, 16, 16 }, bg[8] = { 0, 8, 16, 8, 16, 8, 16, 24 };

		for (y = 0; y < TTX_ROWS; y++)
			for (x = 0; x < TTX_COLS; x++) {
				struct ttx_cell *c = &cell[y][x];

				c->fg += fg[col->remap];
				c->bg = !c->bg && col->substitute ? row_colour[y] : c->bg + bg[col->remap];
			}
	}
	/* the characters packets X/26 put over the level 1 text */
	row = 0;
	for (i = 0; i < pg->ntriplets; i++) {
		int t = pg->triplet[i], address = t & 0x3F, mode = t >> 6 & 0x1F, data = t >> 11 & 0x7F;

		if (address >= 40) {
			int r = address - 40 ? address - 40 : 24;

			if (mode == 0x01 || mode == 0x04)
				row = r;
			else if (mode == 0x07)
				row = 0;
			else if (mode == 0x1F || (mode >= 0x15 && mode <= 0x17))
				break;		/* the end, or objects: not shown */
		} else if ((mode == 0x00 || mode == 0x03) && !(data & 0x60) && row < TTX_ROWS) {
			/* a colour from this column on, until level 1 sets one */
			for (x = address; x < TTX_COLS; x++) {
				uint8_t l1 = row ? pg->row[row][x] : x >= 8 ? pg->row[0][x - 8] : ' ';

				if (mode == 0x03) {
					if (x > address && (l1 == 0x1C || l1 == 0x1D))
						break;
					cell[row][x].bg = data & 0x1F;
				} else {
					cell[row][x].fg = data & 0x1F;
					if (colour_code(l1))
						break;
				}
			}
		} else if (data >= 0x20 && row < TTX_ROWS && (mode == 0x0F || mode >= 0x10)) {
			cell[row][address].ch = mode == 0x0F ? g2(data) : accented(script, mode - 0x10, data);
			cell[row][address].flags &= ~(TTX_MOSAIC | TTX_SEPARATED);
		}
	}
	for (y = 1; y < TTX_ROWS - 2; y++)
		if (tall_rows & 1u << y)
			for (x = 0; x < TTX_COLS; x++)
				cell[y + 1][x] = (struct ttx_cell){ ' ', cell[y][x].fg, cell[y][x].bg,
					(cell[y][x].flags & TTX_BOXED) | (cell[y][x].flags & TTX_DOUBLE ? TTX_COVERED : 0) };
	return alphabet;
}

uint32_t ttx_version(int number)
{
	const struct page *pg = page_of(number, 0);

	return pg ? pg->version : 0;
}

uint32_t ttx_clock_version(void)
{
	return clock_version;
}

int ttx_step(int number, int dir)
{
	int i, n = number;

	for (i = 0; i < 800; i++) {
		n = 100 + (n - 100 + dir + 800) % 800;
		if (pages[n - 100])
			return n;
	}
	return number;
}
