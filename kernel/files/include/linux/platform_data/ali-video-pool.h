#ifndef __ALI_VIDEO_POOL_H
#define __ALI_VIDEO_POOL_H

/*
 * Boot-time reserved pool for the C3503D video path (see MEMORY_MAP.txt v3).
 * One contiguous memblock_reserve(), no holes.  Source priority:
 *   [A54] vendor firmware behaviour > [REF] vendor reference code > [PORT]
 *   earlier reimplementation for a different chip (silicon v1, not A54's v2).
 *
 * Order, low to high: GMA FB, DE aux, TS ring | AVC cmd ring, VBV ring, MAF,
 * MB col, MB neighbour, frames | top (GMA heads).  Frames and VBV must share
 * the top 32 MiB window, so everything the VE does not master (FB, DE aux, TS
 * ring) lies below the VE regions, which form one block.
 *
 * The VE block is taken only while video is decoded or shown (ali_pool_get and
 * friends below).  What every stream needs lies at its start, the frame stores
 * follow, packed for the picture size: the memory in use is always one range
 * from the start of the block and the rest, up to ALI_TOP_OFF, is free.
 * The GMA heads at the very top (2 KiB in all: two heads at 0x0 and 0x400) are uncached-only and shield the
 * end of DRAM from CPU prefetch (prefetch past 0x04000000 hangs the chip).
 *
 * Hardware constraints (verified in the buffer layout checks below):
 *  - VBV and frames in one 32 MiB VE_WINDOW window (phys >> 25) [M, MPEG-2].
 *  - frames addressed as phys >> 9 in 16-bit registers, 8 KiB base [A54/M];
 *    every region up to the frames is a multiple of 8 KiB, as is the pool.
 *  - AVC command ring: 496 x 8 B = 0xF80; base masked with 0x0FFFFF00.
 *  - the top region (>= 256 B) is uncached/DMA-only.
 */
#define ALI_SZ8K(x)		(((x) + 0x1FFFUL) & ~0x1FFFUL)

#ifdef CONFIG_ALI_OSD_1080
#define ALI_OSD_WIDTH		1920
#define ALI_OSD_HEIGHT		1080
#else
#define ALI_OSD_WIDTH		1280
#define ALI_OSD_HEIGHT		720
#endif

#define ALI_VIDEO_POOL_END	0x04000000UL	/* end of the 64 MiB RAM */

#define ALI_FB_OFF		0x00000000UL
/* always 1920x1080x16: also holds 1280x720 ARGB8888 (3.5 of 3.96 MiB), so the layout does not depend on the OSD */
#define ALI_FB_SIZE		ALI_SZ8K(1920UL * 1080UL * 2UL)
/* display engine: 2 x 0x6E8 B filter/EPEC coefficient blocks (VP+0x1E4, 16-byte aligned) and the
 * per-slot MAF flag buffers the CPU prepares per frame for VP+0x160 (rows * 32 B, 1 KiB aligned) */
#define ALI_DE_AUX_OFF		(ALI_FB_OFF + ALI_FB_SIZE)
#define ALI_DE_AUX_SIZE		0x0000A000UL
#define ALI_DE_COEF(i)		(ALI_DE_AUX_OFF + (i) * 0x800UL)
/* the deinterlacer's motion map of the picture in frame slot i (ali-vpo; <= 72 rows x 32 B) */
#define ALI_DE_MAF(i)		(ALI_DE_AUX_OFF + 0x2000UL + (i) * 0x1000UL)
#define ALI_TS_RING_OFF		(ALI_DE_AUX_OFF + ALI_DE_AUX_SIZE)
#define ALI_TS_RING_SIZE	0x00178000UL	/* 8192 x 188 = 0x178000: the 13-bit DMX_HW_WR counter wraps here */
#define ALI_AVC_RING_OFF	(ALI_TS_RING_OFF + ALI_TS_RING_SIZE)
#define ALI_AVC_RING_SIZE	0x00002000UL	/* 496 x 8 B = 0xF80, rounded up */
/* the largest frame store; the stores of a stream are packed ali_pool_frames.stride apart */
#define ALI_FRAME_SIZE		0x00300000UL	/* [A54] 1920x1088: 34*0xF000+0x800 + 17*0xF000+0x2800 */
/* L4.1 1080: 4 DPB + current + displayed + previous (MAF) + 1 so the decoder can work ahead of the display
 * (with only 7, B-pyramid streams decode just in time and lose b pictures) */
#define ALI_NFRAMES		8
/* MAF: one 2-bit-per-MB flag map (0xC00 B) per frame slot, then 2 sets of VALUE planes
 * (48 B per MB, 120x72 MB, luma and chroma: 0x65400 each) used ping-pong */
#define ALI_MAF_FLAG_SIZE	0x00000C00UL
#define ALI_MAF_PLANE_SIZE	0x00065400UL
#define ALI_MAF_OFF		(ALI_VBV_OFF + ALI_VBV_SIZE)
#define ALI_MAF_SIZE		ALI_SZ8K(ALI_NFRAMES * ALI_MAF_FLAG_SIZE + 4 * ALI_MAF_PLANE_SIZE)
#define ALI_VBV_OFF		(ALI_AVC_RING_OFF + ALI_AVC_RING_SIZE)
#define ALI_VBV_SIZE		0x00300000UL	/* stream ring: ~1.5 s of 15 Mbit/s H.264 */
#define ALI_MBCOL_OFF		(ALI_MAF_OFF + ALI_MAF_SIZE)
#define ALI_MBCOL_SIZE		ALI_SZ8K(ALI_NFRAMES * (8160UL * 0x20 + 0x3000))	/* [A54] per frame slot */
#define ALI_MBNEIGH_OFF		(ALI_MBCOL_OFF + ALI_MBCOL_SIZE)
#define ALI_MBNEIGH_SIZE	0x00020000UL	/* [PORT] 0x20000 / [REF] 0xF000; VE+0x58 scratch, no table needed */
#define ALI_FRAMES_OFF		(ALI_MBNEIGH_OFF + ALI_MBNEIGH_SIZE)
#define ALI_FRAMES_SIZE		(ALI_NFRAMES * ALI_FRAME_SIZE)
#define ALI_TOP_OFF		(ALI_FRAMES_OFF + ALI_FRAMES_SIZE)
#define ALI_TOP_SIZE		0x00002000UL
#define ALI_FB_HEAD_SIZE	0x00000800UL	/* 0x280 head + copy at 0x400, two heads */
#define ALI_FB_HEAD_OFF		(ALI_TOP_OFF + ALI_TOP_SIZE - ALI_FB_HEAD_SIZE)	/* the last bytes of RAM */
#define ALI_VIDEO_POOL_SIZE	(ALI_TOP_OFF + ALI_TOP_SIZE)
#define ALI_VIDEO_POOL_PHYS	(ALI_VIDEO_POOL_END - ALI_VIDEO_POOL_SIZE)

/* everything the VE may master: AVC ring .. frames */
#define ALI_VE_DMA_START	ALI_AVC_RING_OFF
#define ALI_VE_DMA_END		ALI_TOP_OFF

#include <linux/mutex.h>
#include <linux/types.h>
#include <asm/io.h>

/* no gaps, no overlap, inside the pool; see MEMORY_MAP.txt v2 section 2 */
static inline void ali_pool_check_layout(void)
{
	BUILD_BUG_ON(ALI_VIDEO_POOL_SIZE & 0x1FFF);
	BUILD_BUG_ON((ALI_VIDEO_POOL_PHYS + ALI_FRAMES_OFF) & 0x1FFF);
	BUILD_BUG_ON(ALI_FRAMES_OFF + ALI_FRAMES_SIZE > ALI_FB_HEAD_OFF);
	/* VBV and frames in one 32 MiB window (MPEG-2 VE_WINDOW = phys >> 25) */
	BUILD_BUG_ON((ALI_VIDEO_POOL_PHYS + ALI_VBV_OFF) >> 25 !=
		     (ALI_VIDEO_POOL_PHYS + ALI_FRAMES_OFF + ALI_FRAMES_SIZE - 1) >> 25);
	/* VE_VBV_END takes 24 address bits: the VBV must not cross a 16 MiB boundary */
	BUILD_BUG_ON((ALI_VIDEO_POOL_PHYS + ALI_VBV_OFF) >> 24 !=
		     (ALI_VIDEO_POOL_PHYS + ALI_VBV_OFF + ALI_VBV_SIZE - 1) >> 24);
	BUILD_BUG_ON(((ALI_VIDEO_POOL_PHYS + ALI_FRAMES_OFF + ALI_FRAMES_SIZE) & 0x1FFFFFF) >> 9 > 0xFFFF);
	BUILD_BUG_ON(ALI_VIDEO_POOL_PHYS + ALI_AVC_RING_OFF > 0x0FFFFF00UL);
	BUILD_BUG_ON(ALI_DE_MAF(ALI_NFRAMES) > ALI_DE_AUX_OFF + ALI_DE_AUX_SIZE);
	/* the last region (GMA heads) is uncached-only: guards the DRAM end */
}

static inline void *ali_pool_virt(unsigned long off)
{
	ali_pool_check_layout();
	return (void *)phys_to_virt(ALI_VIDEO_POOL_PHYS + off);
}

static inline unsigned long ali_pool_phys(unsigned long off)
{
	return ALI_VIDEO_POOL_PHYS + off;
}

/*
 * Taking and giving back the VE block (arch/mips/ali-c3503d/pool.c).
 *
 * The decoder (ali-ve) takes the start of the block, [ALI_VE_DMA_START, ALI_FRAMES_OFF), when a client sets it up,
 * and the frame stores once the client has parsed the stream's headers.  The video layer (ali-vpo) keeps the block
 * while it holds pictures: after a seek the picture on screen outlives the decoder.  The block is free when both
 * have let go.  All functions: process context.
 */
enum ali_pool_user { ALI_POOL_VE, ALI_POOL_VPO };

struct ali_pool_frames {
	unsigned int count;		/* frame stores, 0 = none set up */
	u32 stride;			/* bytes from one store to the next (8 KiB aligned) */
	u32 luma;			/* bytes of the luma tiles: the chroma starts there */
	u32 size;			/* luma + chroma */
};

bool ali_pool_get(enum ali_pool_user who);
void ali_pool_put(enum ali_pool_user who);
/* the layout of count stores (at most ALI_NFRAMES, and what fits) for a coded picture size; -EINVAL: too large */
int ali_pool_layout(bool h264, unsigned int width, unsigned int height, unsigned int count,
		    struct ali_pool_frames *f);
/* set the stores up (the caller holds the pool as ALI_POOL_VE); -EBUSY: the video layer holds a store that would move */
int ali_pool_set_frames(const struct ali_pool_frames *f);

/* the stores in use, stable while the mutex is held */
extern struct mutex ali_pool_mutex;
extern struct ali_pool_frames ali_pool_frames;

#endif /* __ALI_VIDEO_POOL_H */
