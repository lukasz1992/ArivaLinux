/*
 * vmem.h: the decoder's memory in the video pool, taken in two steps: the stream buffer when a source starts, the
 * frame stores once the decoder has parsed the picture size.  The kernel keeps the rest of the pool.
 */
#ifndef VMEM_H
#define VMEM_H
#include <stdint.h>

#include "ali-ve.h"

/* the stream buffer (the whole VBV region; before the ring is attached: ALLOC detaches it); 0 or -1 */
int vmem_open(int fd);
/* `want` frame stores for a coded size (at most 8, fewer when they do not fit); again for another size.  The pictures
   on screen lie in the old stores: when these move, the layer is blanked first.  0 with *f filled in, or -1 */
int vmem_frames(int fd, unsigned int codec, unsigned int width, unsigned int height, unsigned int want,
		struct ali_ve_frames *f);
#endif
