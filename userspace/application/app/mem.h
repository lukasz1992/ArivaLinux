/* mem.h: no MMU: a block must be contiguous, and after a while of running there may be none.  What the application
 * keeps is therefore taken when it starts (main.c), and what it needs for a while comes from its arena
 * (../../common/arena.h), which malloc() and mmap() use as well. */
#ifndef APP_MEM_H
#define APP_MEM_H

#include <stddef.h>
#include <sys/mman.h>

#define MEM_BLOCK	65536

/* n bytes for good (zeroed pages, exactly as many as asked); NULL: none */
static inline void *mem_keep(size_t n)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

/* n bytes for a while (zeroed whole pages); NULL: none.  Any thread.  mem_release() takes the same n */
void *mem_block(size_t n);
void mem_release(void *p, size_t n);

#endif
