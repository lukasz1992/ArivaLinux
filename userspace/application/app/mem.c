/* mem.c: see mem.h.  Its users are not all at work at once: the read-ahead of an internet stream, the pages of teletext,
 * the regions of DVB subtitles, the copy of the channel list while it is edited, the surfaces of the screens. */
#include "mem.h"

void *mem_block(size_t n)
{
	return mem_keep(n);
}

void mem_release(void *p, size_t n)
{
	if (p)
		munmap(p, n);
}
