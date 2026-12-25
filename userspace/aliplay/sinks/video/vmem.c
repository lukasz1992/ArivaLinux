/*
 * vmem.c: see vmem.h.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

#include "disp.h"
#include "info.h"
#include "ring.h"
#include "vmem.h"

#define VBV_REGION	0x300000u	/* ALI_VBV_SIZE: the whole VBV region, the ring is its start */
/* ali-dmx's TS ring (RING_SIZE = 8192 x 188, the ALI_TS_RING_SIZE region of the video pool): every packet the TSG
   or the front end delivers goes through it before the pump copies the video into the VBV ring */
#define TS_RING_BYTES	(8192u * 188u)

int vmem_open(int fd)
{
	struct ali_ve_alloc a = { .vbv_size = VBV_REGION };	/* frames 0: vmem_frames() */

	if (ioctl(fd, ALI_VE_IOCALLOC, &a) < 0) {
		perror("ALI_VE_IOCALLOC");
		return -1;
	}
	return 0;
}

int vmem_frames(int fd, unsigned int codec, unsigned int width, unsigned int height, unsigned int want,
		struct ali_ve_frames *f)
{
	struct ali_ve_frames q = { .codec = codec, .width = width, .height = height, .frames = want };
	int r = ioctl(fd, ALI_VE_IOCFRAMES, &q);

	if (r < 0 && errno == EBUSY) {
		disp_blank();
		r = ioctl(fd, ALI_VE_IOCFRAMES, &q);
	}
	if (r < 0) {
		perror("ALI_VE_IOCFRAMES");
		return -1;
	}
	*f = q;
	printf("vmem: %ux%u: %u frames x %u KiB = %u KiB\n", width, height, q.frames, q.stride >> 10,
	       q.frames * (q.stride >> 10));
	{
		/* "event info kernel": what this source holds.  pool_bytes = the frames (frames x frame_bytes, packed), the
		   whole VBV region (the stream ring and its AU / SC records, ALI_VE_IOCRING) and the demux's TS ring.  Not
		   counted: the pool's fixed regions every source shares whatever its format (OSD frame buffer, DE aux, AVC
		   command ring, MAF, MB col / neighbour) */
		struct info_kernel k = { .frames = q.frames, .frame_bytes = q.stride, .vbv_bytes = VBV_REGION,
					 .vbv_ring_bytes = ring_size(), .ts_ring_bytes = TS_RING_BYTES };

		ring_records(&k.au_records, &k.sc_records);
		k.pool_bytes = k.frames * k.frame_bytes + k.vbv_bytes + k.ts_ring_bytes;
		info_kernel(&k);
	}
	return 0;
}
