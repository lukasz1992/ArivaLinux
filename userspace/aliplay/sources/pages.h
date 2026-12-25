/*
 * pages.h - large buffers straight from mmap: exactly the pages asked for.
 *
 * No-MMU: every mapping is one physically contiguous block of 2^n pages (the unused tail is given back).  musl's
 * malloc adds its header and rounds to its own size classes, so e.g. malloc(32768) maps 36 KiB (a 64 KiB block) and
 * malloc(4096) 16 KiB.  Sizes here should be multiples of the page or close below them.
 */
#ifndef PAGES_H
#define PAGES_H

#include <stddef.h>
#include <sys/mman.h>

/* zeroed; NULL when there is no memory */
static inline void *pages_alloc(size_t n)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

/* n: the size given to pages_alloc(); p may be NULL */
static inline void pages_free(void *p, size_t n)
{
	if (p)
		munmap(p, n);
}

#endif
