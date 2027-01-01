/* arena_malloc.c: the program's malloc, calloc, realloc, free, aligned_alloc and anonymous mmap served by arena.c
 * (a static program: these definitions take the place of the C library's, also for calls made inside it).  Linked with
 * -Wl,--wrap=__mmap,--wrap=__munmap,--wrap=__unmapself, so that thread stacks, which the library maps itself, come from there too.
 * What the regions cannot serve goes to the kernel. */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "arena.h"

void *__real___mmap(void *start, size_t len, int prot, int flags, int fd, off_t off);
int __real___munmap(void *start, size_t len);
_Noreturn void __real___unmapself(void *base, size_t len);

/* A detached thread ends by unmapping the stack it stands on (__unmapself: a bare system call, past __munmap).  Ours
 * cannot go back while the thread runs on it: it is noted with the thread's id, the thread exits, and the next
 * allocation that finds the thread gone takes the stack back.  No locks: the thread is half torn down. */
#define ZOMBIES	16
static struct { void *volatile p; volatile int tid; } zombie[ZOMBIES];

static void reap(void)
{
	int e = errno;

	for (int i = 0; i < ZOMBIES; i++) {
		int tid = zombie[i].tid;

		if (tid && syscall(SYS_tgkill, getpid(), tid, 0) < 0 && errno == ESRCH &&
		    __sync_bool_compare_and_swap(&zombie[i].tid, tid, 0)) {
			arena_put(zombie[i].p);
			__sync_synchronize();
			zombie[i].p = NULL;
		}
	}
	errno = e;
}

_Noreturn void __wrap___unmapself(void *base, size_t len)
{
	if (!arena_size(base))
		__real___unmapself(base, len);
	for (int i = 0; i < ZOMBIES; i++)
		if (__sync_bool_compare_and_swap(&zombie[i].p, NULL, base)) {
			zombie[i].tid = (int)syscall(SYS_gettid);
			break;
		}
	/* (none free: the stack stays taken, which is safe) */
	for (;;)
		syscall(SYS_exit, 0);
}
/* a block for the kernel, when the regions have none: its size in front */
struct os_hdr { uint32_t magic, len, total; void *raw; };
#define OS_MAGIC	0x41724e61u

void *arena_os_map(size_t n)
{
	void *p = __real___mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

static void *get(size_t n, size_t align, const void *caller)
{
	struct os_hdr *h;
	unsigned char *raw, *p;
	size_t total;

	reap();
	p = arena_get(align > 16 && n <= 2048 ? 2049 : n);	/* (whole pages: page aligned) */
	if (p)
		return p;
	arena_missed(n, caller);
	if (align < 16)
		align = 16;
	if (n > SIZE_MAX - sizeof(*h) - align || !(raw = arena_os_map(total = n + sizeof(*h) + align - 16))) {
		errno = ENOMEM;
		return NULL;
	}
	p = (unsigned char *)(((uintptr_t)raw + sizeof(*h) + align - 1) & ~(uintptr_t)(align - 1));
	h = (struct os_hdr *)p - 1;
	*h = (struct os_hdr){ OS_MAGIC, (uint32_t)n, (uint32_t)total, raw };
	return p;
}

static size_t size_of(void *p)
{
	size_t n = arena_size(p);

	return n ? n : ((struct os_hdr *)p)[-1].len;
}

void *malloc(size_t n)
{
	return get(n, 16, __builtin_return_address(0));
}

void free(void *p)
{
	struct os_hdr *h;
	int e = errno;

	if (p && !arena_put(p)) {
		h = (struct os_hdr *)p - 1;
		if (h->magic == OS_MAGIC) {
			h->magic = 0;
			__real___munmap(h->raw, h->total);
		}
	}
	errno = e;
}

void *calloc(size_t a, size_t b)
{
	size_t n;
	void *p;

	if (__builtin_mul_overflow(a, b, &n)) {
		errno = ENOMEM;
		return NULL;
	}
	p = get(n, 16, __builtin_return_address(0));
	return p ? memset(p, 0, n) : NULL;
}

void *realloc(void *old, size_t n)
{
	size_t was;
	void *p;

	if (!old)
		return get(n, 16, __builtin_return_address(0));
	if (!n) {
		free(old);
		return NULL;
	}
	was = size_of(old);
	if (n <= was && n > was / 2)
		return old;
	p = get(n, 16, __builtin_return_address(0));
	if (p) {
		memcpy(p, old, n < was ? n : was);
		free(old);
	}
	return p;
}

void *aligned_alloc(size_t align, size_t n)
{
	/* 16 is what every block has; more only up to a page, which runs of pages have */
	if (align & (align - 1) || align > ARENA_PAGE) {
		errno = EINVAL;
		return NULL;
	}
	return get(n, align, __builtin_return_address(0));
}

void *memalign(size_t align, size_t n)
{
	return aligned_alloc(align, n);
}

int posix_memalign(void **res, size_t align, size_t n)
{
	void *p;

	if (align < sizeof(void *) || align & (align - 1))
		return EINVAL;
	p = aligned_alloc(align, n);
	if (!p)
		return ENOMEM;
	*res = p;
	return 0;
}

size_t malloc_usable_size(void *p)
{
	return p ? size_of(p) : 0;
}

int arena_mmap_os;

/* anonymous memory of the program and of the library (thread stacks, stdio): from the regions if it is there */
static void *map(void *start, size_t len, int prot, int flags, int fd, off_t off, const void *caller)
{
	void *p;

	if (!arena_mmap_os && !start && (flags & MAP_ANONYMOUS) && !(flags & (MAP_SHARED | MAP_FIXED)) && len) {
		reap();
		p = arena_pages(len);
		if (p)
			return p;
		arena_missed(len, caller);
	}
	return __real___mmap(start, len, prot, flags, fd, off);
}

static int unmap(void *start, size_t len)
{
	size_t have = arena_size(start);

	if (!have)
		return __real___munmap(start, len);
	if (len > have - ARENA_PAGE)	/* a part of a block (nobody here does that) would free all of it: kept */
		arena_put(start);
	return 0;
}

void *mmap(void *start, size_t len, int prot, int flags, int fd, off_t off)
{
	return map(start, len, prot, flags, fd, off, __builtin_return_address(0));
}

int munmap(void *start, size_t len)
{
	return unmap(start, len);
}

void *__wrap___mmap(void *start, size_t len, int prot, int flags, int fd, off_t off)
{
	return map(start, len, prot, flags, fd, off, __builtin_return_address(0));
}

int __wrap___munmap(void *start, size_t len)
{
	return unmap(start, len);
}
