/* arena.h: no MMU: a block must be contiguous, and after some running there may be none.  A program takes its memory
 * when it starts (regions, the largest first) and hands it out itself from then on.  Up to half a page: slabs of one
 * size; more: runs of whole pages (page aligned, so anonymous mmap can be served too).  What does not fit goes to the
 * kernel and is counted.  Thread safe.  arena_malloc.c puts malloc and friends on top. */
#ifndef ARENA_H
#define ARENA_H

#include <stddef.h>

#define ARENA_PAGE	4096u
#define ARENA_REGIONS	24

/* take the regions (bytes each, rounded down to pages; 0 ends the list).  The bytes taken */
size_t arena_init(const size_t *bytes);
/* the same from n pieces of 64 KiB: early on most of them lie side by side and become a few large regions, without
 * taking the large blocks, which are few and which starting a program needs */
size_t arena_init_pieces(unsigned int n);
void *arena_get(size_t n);		/* n bytes, contents undefined, 16-byte aligned (pages: page aligned); NULL: none */
void *arena_pages(size_t n);		/* zeroed whole pages for n bytes, from the regions only; NULL: they are full */
int arena_put(void *p);			/* 1: p was from the regions and is free again; 0: not ours */
size_t arena_size(const void *p);	/* the usable bytes of an arena_get() / arena_pages() block; 0: not ours */

struct arena_stats {
	size_t total, used, peak;	/* bytes of the regions, in use, the most in use */
	unsigned long misses;		/* requests the regions could not serve */
	size_t miss_largest;
	unsigned long bad_frees;	/* free() of what was not in use */
};
void arena_stats(struct arena_stats *s);
/* called (without the lock) for each request the regions could not serve: to log it */
extern void (*arena_on_miss)(size_t n, const void *caller);
void arena_missed(size_t n, const void *caller);
/* arena_malloc.c, 1: anonymous mmap goes to the kernel, uncounted: a program sets it while it starts, for what it takes
 * once and keeps */
extern int arena_mmap_os;

#endif
