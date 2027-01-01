/* sub.h: DVB subtitles (EN 300 743): the display sets of one page, from their PES packets */
#ifndef APPLICATION_SUB_H
#define APPLICATION_SUB_H

#include <stdint.h>

#define SUB_REGIONS 8

struct sub_region {
	int x, y, w, h;			/* on the display of the stream (sub_size) */
	const uint8_t *pix;		/* w x h CLUT entries */
	const uint32_t *argb;		/* the 256 colours of the entries */
};

void sub_reset(uint16_t page);
int sub_pes(const uint8_t *pes, int len);	/* 1: a display set is complete */
int sub_regions(struct sub_region *out);	/* of the page as it is now; 0: nothing to show */
void sub_size(int *w, int *h);
int sub_timeout(void);				/* seconds the page stays */

#endif
