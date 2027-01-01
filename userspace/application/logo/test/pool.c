/* pool.c: app/mem.c for the tests: with poisoned guards between the buffers (../mem.h) */
#include <stdlib.h>
#include "../mem.h"
#include "../../app/mem.h"
#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/asan_interface.h>
#else
#define ASAN_POISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#define ASAN_UNPOISON_MEMORY_REGION(p, n) ((void)(p), (void)(n))
#endif

void *mem_block(size_t n)
{
	static const int end[3][5] = { { A_PES, A_TAR, A_CRC, A_END, 0 }, { B_LARGE, B_SMALL, B_MAP, B_PNG, B_END },
				       { C_SECTION, C_END, 0 } };
	static int which;
	char *p = calloc(1, n);
	int i;

	for (i = 0; p && LF_GAP && i < 5 && end[which % 3][i]; i++)
		ASAN_POISON_MEMORY_REGION(p + end[which % 3][i] - LF_GAP, LF_GAP);
	which++;
	return p;
}

void mem_release(void *p, size_t n)
{
	if (p)
		ASAN_UNPOISON_MEMORY_REGION(p, n);
	free(p);
}
