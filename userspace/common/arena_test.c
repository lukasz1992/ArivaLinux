/* host test: cc -Wall -Wextra -O2 -g -fsanitize=address,undefined arena_test.c arena.c -lpthread */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "arena.h"

#define LIVE	400

static void *worker(void *arg)
{
	unsigned int seed = (unsigned int)(uintptr_t)arg;
	struct { unsigned char *p; size_t n; unsigned char tag; } a[LIVE] = { 0 };

	for (int i = 0; i < 300000; i++) {
		int k = rand_r(&seed) % LIVE;

		if (a[k].p) {
			for (size_t j = 0; j < a[k].n; j++)
				assert(a[k].p[j] == a[k].tag);	/* nobody else wrote into it */
			assert(arena_put(a[k].p));
			a[k].p = NULL;
			continue;
		}
		unsigned int r = (unsigned int)rand_r(&seed) % 100;
		size_t n = r < 80 ? 1 + (unsigned int)rand_r(&seed) % 2048 : r < 97 ? 2049 + (unsigned int)rand_r(&seed) % 30000 :
			   60000 + (unsigned int)rand_r(&seed) % 70000;
		unsigned char *p = arena_get(n);

		if (!p)
			continue;
		assert(!((uintptr_t)p & 15) && arena_size(p) >= n);
		if (n > 2048)
			assert(!((uintptr_t)p & (ARENA_PAGE - 1)));
		a[k].p = p;
		a[k].n = n;
		a[k].tag = (unsigned char)rand_r(&seed);
		memset(p, a[k].tag, n);
	}
	for (int k = 0; k < LIVE; k++)
		if (a[k].p)
			assert(arena_put(a[k].p));
	return NULL;
}

/* "pieces": 64 KiB each, side by side but for a gap after every seventh, given out in a muddle */
static int in_pieces;

void *arena_os_map(size_t n)
{
	static unsigned char *area;
	static unsigned int turn;
	unsigned int k;

	if (!in_pieces || n != 65536)
		return aligned_alloc(ARENA_PAGE, (n + ARENA_PAGE - 1) / ARENA_PAGE * ARENA_PAGE);
	if (!area)
		area = aligned_alloc(65536, 64 * 65536);
	k = turn++ * 13 % 32;
	return area + (k + k / 7) * 65536u;
}

int main(int argc, char **argv)
{
	(void)argv;
	in_pieces = argc > 1;
	static const size_t regions[] = { 1024 * 1024, 512 * 1024, 256 * 1024, 256 * 1024, 0 };
	struct arena_stats s;
	pthread_t t[4];
	int local;

	assert((in_pieces ? arena_init_pieces(32) : arena_init(regions)) == 2048 * 1024);
	assert(!arena_put(&local) && !arena_size(&local));
	assert(!arena_get(3 * 1024 * 1024) && !arena_pages(0));
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, worker, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	arena_stats(&s);
	printf("peak %zu of %zu KiB, used at the end %zu\n", s.peak / 1024, s.total / 1024, s.used);
	assert(!s.used);				/* everything came back, empty slab pages too */
	size_t one = in_pieces ? 7 * 65536 : 1024 * 1024;
	void *big = arena_pages(one);			/* and in one piece */
	assert(big);
	for (size_t i = 0; i < one; i += 4096)
		assert(!((char *)big)[i]);
	assert(arena_put(big));
	puts("arena: OK");
	return 0;
}
