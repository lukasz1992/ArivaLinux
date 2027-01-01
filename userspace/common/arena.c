#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "arena.h"

/* the kind of a page: free, the head of a run (len: its pages), the rest of a run, else 3 + the slab's class */
enum { FREE, HEAD, TAIL, SLAB };

#define CLASSES	8
static const uint16_t class_size[CLASSES] = { 16, 32, 64, 128, 256, 512, 1024, 2048 };

struct slot { struct slot *next; };

struct region {
	unsigned char *base;
	unsigned int pages;
	uint8_t *kind;
	uint16_t *len;			/* HEAD: pages of the run; SLAB: slots in use */
	uint32_t (*map)[8];		/* SLAB: which slots are in use: a second free() must not give one out twice */
};

/* what a page costs in the tables */
#define TABLE_PER_PAGE	(32 + 2 + 1)

static struct region reg[ARENA_REGIONS];
static unsigned int nreg;
static struct slot *avail[CLASSES];
static struct arena_stats st;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
void (*arena_on_miss)(size_t n, const void *caller);

/* mmap through the kernel also when the program's mmap is replaced (arena_malloc.c) */
void *arena_os_map(size_t n) __attribute__((weak));

static void *os_map(size_t n)
{
	void *p;

	if (arena_os_map)
		return arena_os_map(n);
	p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

size_t arena_init(const size_t *bytes)
{
	for (; *bytes && nreg < ARENA_REGIONS; bytes++) {
		struct region *r = &reg[nreg];
		unsigned int pages = (unsigned int)(*bytes / ARENA_PAGE);
		unsigned char *m;
		size_t table;

		if (!pages || pages > 0xFFFF)
			continue;
		/* the tables in front, in pages of their own: the data stays page aligned */
		table = (pages * TABLE_PER_PAGE + ARENA_PAGE - 1) / ARENA_PAGE * ARENA_PAGE;
		m = os_map(table + (size_t)pages * ARENA_PAGE);
		if (!m)
			continue;
		r->map = (uint32_t (*)[8])m;
		r->len = (uint16_t *)(m + pages * 32);
		r->kind = m + pages * 34;
		memset(m, 0, pages * TABLE_PER_PAGE);
		r->base = m + table;
		r->pages = pages;
		nreg++;
		st.total += (size_t)pages * ARENA_PAGE;
	}
	return st.total;
}

size_t arena_init_pieces(unsigned int n)
{
	static unsigned char *piece[128];
	unsigned int i, k, got = 0;
	unsigned char *table;
	const unsigned int size = 65536, pages = size / ARENA_PAGE;

	for (i = 0; i < n && got < sizeof(piece) / sizeof(piece[0]); i++) {
		unsigned char *p = os_map(size);

		if (!p)
			break;
		for (k = got++; k && piece[k - 1] > p; k--)
			piece[k] = piece[k - 1];
		piece[k] = p;
	}
	table = got ? os_map((size_t)got * pages * TABLE_PER_PAGE) : NULL;
	if (!table)
		return st.total;
	memset(table, 0, (size_t)got * pages * TABLE_PER_PAGE);
	for (i = 0; i < got && nreg < ARENA_REGIONS; i = k) {
		struct region *r = &reg[nreg++];

		for (k = i + 1; k < got && piece[k] == piece[k - 1] + size; k++)
			;
		r->base = piece[i];
		r->pages = (k - i) * pages;
		r->map = (uint32_t (*)[8])table;
		r->len = (uint16_t *)(table + r->pages * 32);
		r->kind = table + r->pages * 34;
		table += r->pages * TABLE_PER_PAGE;
		st.total += (size_t)r->pages * ARENA_PAGE;
	}
	return st.total;
}

static struct region *region_of(const void *p)
{
	const unsigned char *c = p;

	for (unsigned int i = 0; i < nreg; i++)
		if (c >= reg[i].base && c < reg[i].base + (size_t)reg[i].pages * ARENA_PAGE)
			return &reg[i];
	return NULL;
}

/* best fit over all regions: the large free runs stay whole */
static unsigned char *run_take(unsigned int n)
{
	struct region *best = NULL;
	unsigned int at = 0, size = ~0u;

	for (unsigned int i = 0; i < nreg; i++) {
		struct region *r = &reg[i];

		for (unsigned int p = 0; p < r->pages;) {
			unsigned int e = p;

			if (r->kind[p] != FREE) {
				p++;
				continue;
			}
			while (e < r->pages && r->kind[e] == FREE)
				e++;
			if (e - p >= n && e - p < size) {
				best = r;
				at = p;
				size = e - p;
			}
			p = e;
		}
	}
	if (!best)
		return NULL;
	best->kind[at] = HEAD;
	memset(best->kind + at + 1, TAIL, n - 1);
	best->len[at] = (uint16_t)n;
	st.used += (size_t)n * ARENA_PAGE;
	if (st.used > st.peak)
		st.peak = st.used;
	return best->base + (size_t)at * ARENA_PAGE;
}

static void run_give(struct region *r, unsigned int at, unsigned int n)
{
	memset(r->kind + at, FREE, n);
	st.used -= (size_t)n * ARENA_PAGE;
}

static int class_of(size_t n)
{
	int c = 0;

	while (class_size[c] < n)
		c++;
	return c;
}

static void *slab_take(int c)
{
	struct slot *s = avail[c];
	struct region *r;

	if (!s) {
		unsigned char *pg = run_take(1);

		if (!pg)
			return NULL;
		r = region_of(pg);
		r->kind[(pg - r->base) / ARENA_PAGE] = (uint8_t)(SLAB + c);
		r->len[(pg - r->base) / ARENA_PAGE] = 0;
		for (unsigned int o = ARENA_PAGE; o >= class_size[c]; o -= class_size[c]) {
			s = (struct slot *)(pg + o - class_size[c]);
			s->next = avail[c];
			avail[c] = s;
		}
		s = avail[c];
	}
	avail[c] = s->next;
	r = region_of(s);
	{
		size_t o = (size_t)((unsigned char *)s - r->base);
		unsigned int bit = (unsigned int)(o % ARENA_PAGE / class_size[c]);

		r->len[o / ARENA_PAGE]++;
		r->map[o / ARENA_PAGE][bit / 32] |= 1u << bit % 32;
	}
	return s;
}

void arena_missed(size_t n, const void *caller)
{
	pthread_mutex_lock(&lock);
	st.misses++;
	if (n > st.miss_largest)
		st.miss_largest = n;
	pthread_mutex_unlock(&lock);
	if (arena_on_miss)
		arena_on_miss(n, caller);
}

void *arena_get(size_t n)
{
	void *p;

	if (!n)
		n = 1;
	pthread_mutex_lock(&lock);
	if (n <= class_size[CLASSES - 1])
		p = slab_take(class_of(n));
	else
		p = n <= (size_t)0xFFFF * ARENA_PAGE ? run_take((unsigned int)((n + ARENA_PAGE - 1) / ARENA_PAGE)) : NULL;
	pthread_mutex_unlock(&lock);
	return p;
}

void *arena_pages(size_t n)
{
	size_t bytes = (n + ARENA_PAGE - 1) / ARENA_PAGE * ARENA_PAGE;
	void *p = NULL;

	if (!n || n > (size_t)0xFFFF * ARENA_PAGE)
		return NULL;
	pthread_mutex_lock(&lock);
	p = run_take((unsigned int)(bytes / ARENA_PAGE));
	pthread_mutex_unlock(&lock);
	return p ? memset(p, 0, bytes) : NULL;
}

/* a free() of what is not in use (twice, or of a pointer into a block): counted, said, and otherwise ignored */
static void bad_free(void)
{
	static const char msg[] = "arena: bad free() ignored\n";

	st.bad_frees++;
	if (write(2, msg, sizeof(msg) - 1) < 0)
		return;
}

int arena_put(void *p)
{
	struct region *r = region_of(p);	/* (the regions do not change after arena_init) */
	unsigned int at, off;

	if (!r)
		return 0;
	at = (unsigned int)(((unsigned char *)p - r->base) / ARENA_PAGE);
	off = (unsigned int)((uintptr_t)p & (ARENA_PAGE - 1));
	pthread_mutex_lock(&lock);
	if (r->kind[at] >= SLAB) {
		int c = r->kind[at] - SLAB;
		unsigned int bit = off / class_size[c];
		struct slot *s = p;

		if (off % class_size[c] || !(r->map[at][bit / 32] & 1u << bit % 32)) {
			bad_free();
		} else {
			r->map[at][bit / 32] &= ~(1u << bit % 32);
			s->next = avail[c];
			avail[c] = s;
			if (!--r->len[at]) {	/* the page is empty: its slots leave the list, the page is free again */
				unsigned char *pg = r->base + (size_t)at * ARENA_PAGE;

				for (struct slot **l = &avail[c]; *l;)
					if ((unsigned char *)*l >= pg && (unsigned char *)*l < pg + ARENA_PAGE)
						*l = (*l)->next;
					else
						l = &(*l)->next;
				run_give(r, at, 1);
			}
		}
	} else if (r->kind[at] == HEAD && !off) {
		run_give(r, at, r->len[at]);
	} else {
		bad_free();
	}
	pthread_mutex_unlock(&lock);
	return 1;
}

size_t arena_size(const void *p)
{
	struct region *r = region_of(p);
	unsigned int at;
	size_t n = 0;

	if (!r)
		return 0;
	at = (unsigned int)(((const unsigned char *)p - r->base) / ARENA_PAGE);
	pthread_mutex_lock(&lock);
	if (r->kind[at] >= SLAB)
		n = class_size[r->kind[at] - SLAB];
	else if (r->kind[at] == HEAD)
		n = (size_t)r->len[at] * ARENA_PAGE;
	pthread_mutex_unlock(&lock);
	return n;
}

void arena_stats(struct arena_stats *s)
{
	pthread_mutex_lock(&lock);
	*s = st;
	pthread_mutex_unlock(&lock);
}
