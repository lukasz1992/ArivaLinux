#ifndef _UAPI_LINUX_ALI_VPO_H
#define _UAPI_LINUX_ALI_VPO_H

#include <linux/types.h>

/*
 * ALi C3503D main-picture (video) layer, /dev/alivpo.
 *
 * The layer shows pictures straight from the decoder's frame slots (the video pool, ali-video-pool.h): the
 * application queues a slot with ALI_VPO_IOCQUEUE, the field interrupt latches it on screen at the next field
 * of the right parity and, once the next picture has replaced it on screen, the slot number comes back
 * through read() (one __u32 per slot; poll() for POLLIN).  The last picture stays on screen until another
 * one is queued or the layer is disabled; disabling hands back every slot.
 *
 * The layer's visibility, opacity and output window, and the order of all layers, are sysfs attributes of the
 * platform device, /sys/devices/platform/ali-vpo/{enable,alpha,window,layer_order} (see drivers/media/ali-vpo.c);
 * ALI_VPO_IOCCONFIG describes only the stream.
 */
#define ALI_VPO_IOC_MAGIC 'P'

#define ALI_VPO_CODEC_MPEG2	0	/* MPEG-2 macroblock tiling of the frame slot */
#define ALI_VPO_CODEC_H264	1	/* H.264 tiling */

#define ALI_VPO_DEINT_WEAVE	0	/* frame fetch: the hardware takes the lines of each output field */
#define ALI_VPO_DEINT_BOB	1	/* progressive output of interlaced pictures: one source field per output frame */
#define ALI_VPO_DEINT_MAF	2	/* motion adaptive: the display engine's deinterlacer with the decoder's motion map
					 * (the picture's slot in the MAF flag area) and the previous picture, which stays
					 * held until the next one has replaced the current; the first picture, or one without
					 * a map, is shown with BOB.  Only for progressive output. */

/*
 * The display mixes in BT.709 YCbCr (the output matrix is BT.709 in every mode), so BT.601 pictures go through
 * the layer's 3x3 colour matrix (vendor firmware tables).  AUTO: up to 576 lines BT.601 (625-line primaries
 * above 480 lines, else 525-line), larger pictures BT.709.  BT601 is the plain BT.601 -> BT.709 matrix; the
 * 625/525 variants are the A54's (matrix and primaries of PAL / NTSC material).
 */
#define ALI_VPO_CS_AUTO		0
#define ALI_VPO_CS_BT709	1
#define ALI_VPO_CS_BT601	2
#define ALI_VPO_CS_BT601_625	3
#define ALI_VPO_CS_BT601_525	4

struct ali_vpo_config {
	__u16 width, height;		/* coded picture size (the decoder's, sets the line stride) */
	__u16 crop_x, crop_y, crop_w, crop_h;	/* the part of it the stream wants shown (dar is of that part);
						 * crop_w == 0: all of it.  The sysfs crop, when set, goes first */
	__s16 dst_x, dst_y;		/* ignored, use sysfs (window) */
	__u16 dst_w, dst_h;		/* ignored, use sysfs (window) */
	__u8 codec;			/* ALI_VPO_CODEC_* */
	__u8 deint;			/* ignored, use sysfs (deint: auto, weave, bob, maf) */
	__u8 alpha;			/* ignored, use sysfs (alpha) */
	__u8 colorspace;		/* ALI_VPO_CS_*: the picture's YCbCr matrix / primaries */
	__u32 background;		/* ignored, use sysfs (background) */
	__u32 order;			/* ignored, use sysfs (layer_order) */
	/* fitting the picture's display aspect into the window */
	__u8 aspect;			/* ignored, use sysfs (aspect: stretch, letterbox, panscan) */
	__u8 dar;			/* picture display aspect ALI_VPO_DAR_* (from the sequence header / VUI); what the sysfs
					 * aspect fits into the window, UNKNOWN: stretch */
	__u8 reserved[6];
};

#define ALI_VPO_ASPECT_STRETCH	0	/* fill the window */
#define ALI_VPO_ASPECT_LETTERBOX 1	/* whole picture, bars (pillar- or letterbox) in the background colour */
#define ALI_VPO_ASPECT_PANSCAN	2	/* fill the window, crop the excess (centre) */

#define ALI_VPO_DAR_UNKNOWN	0	/* = the window's */
#define ALI_VPO_DAR_4_3		1
#define ALI_VPO_DAR_16_9	2
#define ALI_VPO_DAR_221_1	3

#define ALI_VPO_PROGRESSIVE	(1 << 0)	/* progressive picture (frame), no field order */
#define ALI_VPO_BFF		(1 << 1)	/* interlaced, bottom field first */
/* the interrupt decides by pts against the clock (ALI_VPO_IOCCLOCK): show when pts <= stc + 1/2 field, else
 * the current picture is repeated (held) a field more; a picture more than 10 s early (a broken pts) is shown
 * anyway; drop when later pictures are also due.  A dropped picture's slot comes back through read() like a
 * shown one */
#define ALI_VPO_SYNC		(1 << 2)

struct ali_vpo_frame {
	__u32 slot;			/* frame slot 0..ALI_NFRAMES-1 */
	__u32 c_off;			/* chroma offset in the slot, 0 = where the decoder puts it (ALI_VE_IOCFRAMES) */
	__u32 flags;			/* ALI_VPO_* */
	__u32 fields;			/* display time in output fields (interlaced) or frames (progressive), 0 = 1 */
	__u64 pts;			/* opaque, for the application */
};

struct ali_vpo_status {
	__u32 vsyncs;			/* output fields/frames since load (wraps) */
	__u32 queued;			/* pictures waiting to be shown */
	__s32 shown;			/* slot on screen, -1 = none */
	__u32 width, height, interlaced;	/* output */
	__u64 shown_pts;
	__u64 vsync_ns;			/* CLOCK_MONOTONIC of the last field interrupt */
	__u32 dropped, repeated;	/* ALI_VPO_SYNC pictures dropped / fields repeated */
	__s64 stc;			/* the clock at the last field interrupt, 90 kHz, -1 = not running */
};

/* ALI_VPO_IOCCLOCK: the clock ALI_VPO_SYNC pictures are timed against */
#define ALI_VPO_CLOCK_FREE	0	/* free running from the first queued pts */
#define ALI_VPO_CLOCK_DMX	1	/* the demux STC (PCR, the master clock) */

struct ali_vpo_clock {
	__u32 source;			/* ALI_VPO_CLOCK_* */
	__u32 dmx;			/* demux number for ALI_VPO_CLOCK_DMX */
	__s32 delay;			/* ignored, use sysfs (delay, ms) */
	__u32 reserved;
};

#define ALI_VPO_IOCCONFIG	_IOW(ALI_VPO_IOC_MAGIC, 1, struct ali_vpo_config)
#define ALI_VPO_IOCQUEUE	_IOW(ALI_VPO_IOC_MAGIC, 2, struct ali_vpo_frame)
#define ALI_VPO_IOCENABLE	_IOW(ALI_VPO_IOC_MAGIC, 3, __u32)	/* start (1) / stop (0) the stream (not sysfs enable) */
#define ALI_VPO_IOCSTATUS	_IOR(ALI_VPO_IOC_MAGIC, 4, struct ali_vpo_status)
#define ALI_VPO_IOCFLUSH	_IO(ALI_VPO_IOC_MAGIC, 5)	/* drop the queue (not the shown picture) */
#define ALI_VPO_IOCCLOCK	_IOW(ALI_VPO_IOC_MAGIC, 6, struct ali_vpo_clock)

/*
 * ALI_VPO_IOCSTC: set the FREE clock to stc (90 kHz) now, running or held (ALI_VPO_STC_HOLD).  For an audio master:
 * the player steers the video clock by the sound card's position and holds it while the sound waits for input, so
 * a slow source stalls both instead of pulling them apart.  A held clock keeps the shown picture.  Only for
 * ALI_VPO_CLOCK_FREE (EINVAL otherwise); ALI_VPO_IOCCLOCK with another source and IOCFLUSH go back to "starts at the first
 * picture".
 */
struct ali_vpo_stc {
	__s64 stc;
	__u32 flags;			/* ALI_VPO_STC_* */
	__u32 reserved;
};
#define ALI_VPO_STC_HOLD	(1 << 0)
#define ALI_VPO_IOCSTC		_IOW(ALI_VPO_IOC_MAGIC, 7, struct ali_vpo_stc)

#endif
