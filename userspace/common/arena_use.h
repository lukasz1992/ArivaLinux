/* arena_use.h: how a daemon takes its arena (arena.h) and says how it is doing.  Everything is weak: a build without
 * arena.c (host tests, sanitizers) runs on the C library's allocator and these do nothing. */
#ifndef ARENA_USE_H
#define ARENA_USE_H

#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "arena.h"

#pragma weak arena_init
#pragma weak arena_init_pieces
#pragma weak arena_stats
#pragma weak arena_on_miss
#pragma weak arena_mmap_os

static const char *arena_who;

/* a line on stderr without printf (which some daemons do without) */
static inline void arena_put_line(const char *what, const unsigned long *v, const char *const *unit, int n)
{
	char b[200];
	size_t at = 0;
	const char *part[3] = { arena_who, ": arena: ", what };

	for (int i = 0; i < 3; i++) {
		size_t l = strlen(part[i]);

		memcpy(b + at, part[i], l);
		at += l;
	}
	for (int i = 0; i < n && at + 40 < sizeof(b); i++) {
		char d[24];
		int k = 0;
		unsigned long x = v[i];
		size_t l = strlen(unit[i]);

		do
			d[k++] = (char)('0' + x % 10);
		while ((x /= 10));
		while (k)
			b[at++] = d[--k];
		memcpy(b + at, unit[i], l);
		at += l;
	}
	b[at++] = '\n';
	if (write(2, b, at) < 0)
		return;
}

static inline void arena_miss_line(size_t n, const void *caller)
{
	static unsigned int said;
	static const char *const unit[2] = { " bytes from the kernel, caller ", "" };
	unsigned long v[2] = { (unsigned long)n, (unsigned long)(uintptr_t)caller };

	if (said < 20) {
		said++;
		arena_put_line("", v, unit, 2);
	}
}

/* at the start, while memory is in one piece.  regions: bytes each, 0 ends */
static inline void arena_take(const char *who, const size_t *regions)
{
	size_t want = 0, got;
	static const char *const unit[2] = { " KiB of ", "" };
	unsigned long v[2];

	arena_who = who;
	if (!arena_init)
		return;
	arena_on_miss = arena_miss_line;
	for (int i = 0; regions[i]; i++)
		want += regions[i];
	got = arena_init(regions);
	if (got < want) {
		v[0] = got >> 10;
		v[1] = want >> 10;
		arena_put_line("only ", v, unit, 2);
	}
}

/* the same with pieces of 64 KiB (arena_init_pieces) */
static inline void arena_take_pieces(const char *who, unsigned int n)
{
	static const char *const unit[2] = { " KiB of ", "" };
	unsigned long v[2];

	arena_who = who;
	if (!arena_init_pieces)
		return;
	arena_on_miss = arena_miss_line;
	v[0] = arena_init_pieces(n) >> 10;
	v[1] = n * 64ul;
	if (v[0] < v[1])
		arena_put_line("only ", v, unit, 2);
}

/* 1: the program starts, what it maps now is for good and comes from the kernel; 0: it runs */
static inline void arena_starting(int on)
{
	if (&arena_mmap_os)
		arena_mmap_os = on;
}

static inline void arena_report(void)
{
	static const char *const unit[6] = { " of ", " KiB used, peak ", ", misses ", " (largest ", "), bad frees ", "" };
	struct arena_stats s;
	unsigned long v[6];

	if (!arena_stats)
		return;
	arena_stats(&s);
	v[0] = s.used >> 10;
	v[1] = s.total >> 10;
	v[2] = s.peak >> 10;
	v[3] = s.misses;
	v[4] = (unsigned long)s.miss_largest;
	v[5] = s.bad_frees;
	arena_put_line("", v, unit, 6);
}

/* one line when the most ever in use has grown by 16 KiB, or something had to come from the kernel */
static inline void arena_report_growth(void)
{
	static size_t peak;
	static unsigned long misses;
	struct arena_stats s;

	if (!arena_stats)
		return;
	arena_stats(&s);
	if (s.peak < peak + 16384 && s.misses == misses)
		return;
	peak = s.peak;
	misses = s.misses;
	arena_report();
}

#endif
