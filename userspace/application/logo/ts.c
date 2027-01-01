/* ts.c: see ts.h.  Sections of PID_CAROUSEL: a section may start in the packet after its first byte, a packet may
 * hold several sections, stuffing (0xFF) ends the sections of a packet. */
#include <string.h>
#include "mem.h"
#include "ts.h"

int ts_pid_pics = 4155, ts_pid_sec = 4160;

static ts_pes_fn pes_cb;
static ts_sec_fn sec_cb;

/* TS byte stream: a partial packet waits here until 188 bytes are in */
static uint8_t part[188];
static size_t part_n;

/* the picture PES being built */
#define pes (lf_block[0] + A_PES)
static size_t pes_n;
static int pes_on, pes_bad;

/* the section being built */
#define sec (lf_block[2] + C_SECTION)
static size_t sec_n;		/* bytes of it so far */
static size_t sec_want;		/* 3 + section_length once the header is in; 0 before */
static int sec_on;

#define crc_tab ((uint32_t *)(lf_block[0] + A_CRC))

static void crc_init(void)
{
	uint32_t i; int k;
	for (i = 0; i < 256; i++) {
		uint32_t c = i << 24;
		for (k = 0; k < 8; k++) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
		crc_tab[i] = c;
	}
}

/* MPEG-2 CRC over a whole section including its CRC_32: 0 when intact */
static uint32_t crc32_mpeg(const uint8_t *b, size_t n)
{
	uint32_t c = 0xFFFFFFFFu; size_t i;
	for (i = 0; i < n; i++) c = (c << 8) ^ crc_tab[((c >> 24) ^ b[i]) & 0xFF];
	return c;
}

void ts_init(ts_pes_fn on_pes, ts_sec_fn on_sec)
{
	pes_cb = on_pes; sec_cb = on_sec;
	part_n = 0; pes_n = 0; pes_on = 0; pes_bad = 0; sec_n = 0; sec_want = 0; sec_on = 0;
	crc_init();
}

static void pes_end(void)
{
	if (pes_on && !pes_bad && pes_n && pes_cb) pes_cb(pes, pes_n);
	pes_on = 0; pes_n = 0; pes_bad = 0;
}

static void pes_feed(int pusi, const uint8_t *pay, size_t n)
{
	if (pusi) { pes_end(); pes_on = 1; }
	if (!pes_on || pes_bad) return;
	if (n > TS_PES_MAX - pes_n) { pes_bad = 1; return; }
	memcpy(pes + pes_n, pay, n);
	pes_n += n;
}

void ts_section_direct(const uint8_t *s, size_t n)
{
	if (sec_cb && n >= 3 && n <= TS_SEC_MAX) sec_cb(s, n);
}

/* bytes of the section in progress; a complete section is checked and delivered, a bad one dropped (sec_on = 0).
 * Returns the bytes used. */
static size_t sec_bytes(const uint8_t *b, size_t n)
{
	size_t used = 0;
	while (used < n && sec_on) {
		size_t take = n - used;
		if (sec_want == 0) {
			if (take > 3 - sec_n) take = 3 - sec_n;
		} else if (take > sec_want - sec_n) {
			take = sec_want - sec_n;
		}
		memcpy(sec + sec_n, b + used, take);
		sec_n += take; used += take;
		if (sec_want == 0 && sec_n == 3) {
			sec_want = 3 + ((((size_t)sec[1] & 0x0F) << 8) | sec[2]);
			if (sec_want > TS_SEC_MAX || sec_want < 4) sec_on = 0;
		}
		if (sec_on && sec_want && sec_n == sec_want) {
			if (crc32_mpeg(sec, sec_want) == 0 && sec_cb) sec_cb(sec, sec_want);
			sec_on = 0;
		}
	}
	return used;
}

/* sections that start in pay: a new one starts at each byte that is not stuffing (0xFF) */
static void sec_run(const uint8_t *pay, size_t n)
{
	size_t p = 0;
	while (p < n) {
		if (!sec_on) {
			if (pay[p] == 0xFF) break;
			sec_on = 1; sec_n = 0; sec_want = 0;
		}
		p += sec_bytes(pay + p, n - p);
	}
}

static void sec_feed(int pusi, const uint8_t *pay, size_t n)
{
	if (pusi) {
		size_t ptr;
		if (n < 1) return;
		ptr = pay[0];
		if (ptr + 1 > n) { sec_on = 0; return; }
		if (sec_on) { sec_bytes(pay + 1, ptr); sec_on = 0; }	/* the section before the pointer: done or dropped */
		sec_run(pay + 1 + ptr, n - 1 - ptr);
	} else if (sec_on) {
		sec_run(pay, n);
	}
}

static void packet(const uint8_t *p)
{
	int pid, pusi, afc, off = 4;
	if (p[0] != 0x47 || (p[1] & 0x80)) return;	/* sync byte; transport_error_indicator */
	pid = ((p[1] & 0x1F) << 8) | p[2];
	pusi = (p[1] & 0x40) != 0;
	afc = (p[3] >> 4) & 3;
	if (!(afc & 1)) return;				/* no payload */
	if (afc & 2) {
		if (p[4] > 183) return;
		off = 5 + p[4];
	}
	if (pid == ts_pid_pics) pes_feed(pusi, p + off, 188 - off);
	else if (pid == ts_pid_sec) sec_feed(pusi, p + off, 188 - off);
}

void ts_packet(const uint8_t *p) { packet(p); }

void ts_push(const uint8_t *b, size_t n)
{
	while (n) {
		size_t take;
		if (part_n == 0 && n >= 188 && b[0] == 0x47) {
			packet(b); b += 188; n -= 188;
			continue;
		}
		take = 188 - part_n;
		if (take > n) take = n;
		memcpy(part + part_n, b, take);
		part_n += take; b += take; n -= take;
		if (part_n < 188) break;
		if (part[0] == 0x47) { packet(part); part_n = 0; }
		else { memmove(part, part + 1, 187); part_n = 187; }	/* lost sync: slide by one byte */
	}
}

void ts_flush(void) { pes_end(); }
