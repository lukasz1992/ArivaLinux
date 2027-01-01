/* target test of arena_malloc.c (static binary; on the PC under qemu-mipsel first):
 * mipsel-sdk-cc -I. arena_malloc_test.c arena.c arena_malloc.c -Wl,--wrap=__mmap,--wrap=__munmap,--wrap=__unmapself -lpthread */
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "arena.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); _exit(1); } } while (0)

static void *volatile sink;	/* keeps the compiler from dropping malloc/free pairs */

static size_t used(void)
{
	struct arena_stats s;

	arena_stats(&s);
	return s.used;
}

static void *worker(void *arg)
{
	unsigned int seed = (unsigned int)(uintptr_t)arg;
	struct { unsigned char *p; size_t n; unsigned char tag; } a[64] = { 0 };

	for (int i = 0; i < 4000; i++) {
		int k = rand_r(&seed) % 64;
		size_t n = 1 + (unsigned int)rand_r(&seed) % (rand_r(&seed) % 20 ? 1500 : 40000);
		unsigned char *p;

		for (size_t j = 0; a[k].p && j < a[k].n; j++)
			CHECK(a[k].p[j] == a[k].tag);
		p = realloc(a[k].p, n);		/* grows out of the regions now and then, and back */
		if (!p)
			continue;
		for (size_t j = 0; a[k].p && j < (n < a[k].n ? n : a[k].n); j++)
			CHECK(p[j] == a[k].tag);
		a[k].p = p;
		a[k].n = n;
		a[k].tag = (unsigned char)rand_r(&seed);
		memset(p, a[k].tag, n);
	}
	for (int k = 0; k < 64; k++)
		free(a[k].p);
	return NULL;
}

static volatile int ran;

static void *brief(void *arg)
{
	char b[2000];

	memset(b, 1, sizeof(b));
	sink = b;
	__sync_fetch_and_add(&ran, 1);
	return arg;
}

int main(void)
{
	static const size_t regions[] = { 256 * 1024, 256 * 1024, 0 };
	struct arena_stats s;
	pthread_attr_t at;
	pthread_t t[4];
	size_t before;
	void *p, *q;
	char line[64];
	FILE *f;

	CHECK(arena_init(regions) == 512 * 1024);
	p = sink = malloc(100);
	CHECK(p && arena_size(p) == 128);
	free(sink);
	p = sink = calloc(300, 100);
	CHECK(p && arena_size(p) == 32768 && !((char *)p)[29999]);
	free(sink);
	CHECK(!calloc((size_t)-1, 2));
	CHECK(!posix_memalign(&q, 4096, 100) && !((uintptr_t)q & 4095) && malloc_usable_size(q) >= 100);
	free(q);

	before = used();
	p = mmap(NULL, 70000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED && used() - before == 18 * ARENA_PAGE);
	CHECK(!munmap(p, 70000) && used() == before);

	f = fopen("/proc/version", "r");
	CHECK(f && fgets(line, sizeof(line), f) && !fclose(f));

	/* larger than the regions: from the kernel, counted, and freed again */
	p = sink = malloc(700 * 1024);
	CHECK(p && !arena_size(p) && malloc_usable_size(p) == 700 * 1024);
	memset(p, 1, 700 * 1024);
	free(sink);
	p = mmap(NULL, 700 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(p != MAP_FAILED && !munmap(p, 700 * 1024));
	arena_stats(&s);
	CHECK(s.misses == 2 && s.miss_largest == 700 * 1024);

	/* thread stacks come from the regions, and go back when the thread is joined */
	CHECK(!pthread_attr_init(&at) && !pthread_attr_setguardsize(&at, 0) && !pthread_attr_setstacksize(&at, 30 * 1024));
	before = used();
	for (int i = 0; i < 4; i++)
		CHECK(!pthread_create(&t[i], &at, worker, (void *)(uintptr_t)(i + 1)));
	CHECK(used() - before >= 4 * 30 * 1024);
	for (int i = 0; i < 4; i++)
		CHECK(!pthread_join(t[i], NULL));
	arena_stats(&s);
	fprintf(stderr, "used %zu peak %zu misses %lu\n", s.used, s.peak, s.misses);
	CHECK(s.used <= before + ARENA_PAGE);
	/* detached threads: their stacks come back too, though not at once */
	before = used();
	CHECK(!pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED));
	for (int i = 0; i < 200; i++) {
		pthread_t d;

		CHECK(!pthread_create(&d, &at, brief, NULL));
		while (ran <= i)
			usleep(100);
		usleep(200);
	}
	usleep(100000);
	free(sink = malloc(16));
	sink = malloc(16);
	free(sink);
	arena_stats(&s);
	fprintf(stderr, "after 200 detached: used %zu (before %zu), peak %zu, misses %lu\n", s.used, before, s.peak, s.misses);
	CHECK(s.used <= before + ARENA_PAGE);

	/* aligned blocks from the kernel are aligned too */
	q = sink = malloc(500 * 1024);
	p = aligned_alloc(4096, 100 * 1024);
	CHECK(p && !((uintptr_t)p & 4095));
	free(p);
	free(q);

	/* a second free() does nothing */
	p = sink = malloc(100);
	q = malloc(100);
	free(sink);
	free(sink);
	arena_stats(&s);
	CHECK(s.bad_frees == 1);
	p = malloc(100);
	CHECK(malloc(100) != p);
	fputs("arena_malloc: OK\n", stderr);
	return 0;
}
