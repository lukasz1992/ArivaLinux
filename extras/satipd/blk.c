/*
 * blk.c - the only bulk memory of satipd: 64 KiB blocks from mmap.
 * malloc() is not used for blocks (musl's chunk header would turn 64 KiB into 128 KiB on a no-MMU box).
 * The interface (blk_alloc / blk_ref / blk_free) is the place to swap the backing later, e.g. for memory
 * leased from the video driver: nothing outside this file knows how the 64 KiB are obtained.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "satipd.h"

static unsigned in_use;

/* Free bytes of the Normal zone and its largest contiguous block (/proc/buddyinfo: free blocks per order).  The kernel's
 * buffers and, without an MMU, every mmap come from that zone only: the total of sysinfo() also counts the Movable zone
 * and can show megabytes while Normal is empty.  No such file (host): no limit. */
unsigned long mem_free(unsigned long *largest)
{
	FILE *f = fopen("/proc/buddyinfo", "re");
	unsigned long sum = 0, best = 0, page = (unsigned long)sysconf(_SC_PAGESIZE);
	char line[256];

	if (!f) {
		if (largest)
			*largest = ~0UL >> 1;
		return ~0UL >> 1;
	}
	while (fgets(line, sizeof(line), f)) {
		char *p = strstr(line, "Normal"), *e;
		unsigned order;

		if (!p)
			continue;
		p += strlen("Normal");
		for (order = 0;; order++, p = e) {
			unsigned long n = strtoul(p, &e, 10);

			if (e == p)
				break;
			sum += n * (page << order);
			if (n && page << order > best)
				best = page << order;
		}
	}
	fclose(f);
	if (largest)
		*largest = best;
	return sum;
}

struct blk *blk_alloc(void)
{
	struct blk *b;
	void *m;

	/* a client slower than the stream must not take the last memory of the system: from here on TS is dropped */
	if (in_use && mem_free(NULL) < MEM_RESERVE + BLK_SIZE)
		return NULL;
	b = malloc(sizeof(*b));			/* the small header only */
	if (!b)
		return NULL;
	m = mmap(NULL, BLK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) {
		free(b);
		return NULL;
	}
	b->mem = m;
	b->refs = 1;
	in_use++;
	return b;
}

void blk_ref(struct blk *b)
{
	b->refs++;
}

void blk_free(struct blk *b)
{
	if (!b || --b->refs)
		return;
	munmap(b->mem, BLK_SIZE);
	free(b);
	in_use--;
}

unsigned blk_in_use(void)
{
	return in_use;
}
