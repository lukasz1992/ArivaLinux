/* mem.c: see mem.h */
#include <stddef.h>
#include "mem.h"
#include "../app/mem.h"

uint8_t *lf_block[3];

int lf_take(void)
{
	int i;

	for (i = 0; i < 3; i++)
		if (!(lf_block[i] = mem_block(LF_BLOCK))) {
			lf_give();
			return -1;
		}
	return 0;
}

void lf_give(void)
{
	int i;

	for (i = 0; i < 3; i++) {
		mem_release(lf_block[i], LF_BLOCK);
		lf_block[i] = NULL;
	}
}
