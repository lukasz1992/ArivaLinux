#ifndef _UAPI_LINUX_ALI_VE_H
#define _UAPI_LINUX_ALI_VE_H

#include <linux/types.h>

/* ALi C3503D video engine (VE / DECV_AVC) userspace interface. */
#define ALI_VE_IOC_MAGIC 'V'

struct ali_ve_alloc {
	__u32 width;		/* picture width in pixels */
	__u32 height;		/* picture height in pixels */
	__u32 frames;		/* number of frame buffers (1..8, ALI_NFRAMES); 0: only the stream buffer, the frames
				 * follow with ALI_VE_IOCFRAMES once the stream's headers are known */
	__u32 vbv_size;		/* stream buffer size in bytes */
};

/* MPEG-2 only (ALI_VE_IOCDECODE); H.264 pictures go through the command queue (ALI_VE_IOCAVC) */
struct ali_ve_picture {
	__u32 header;		/* VE +0x00: picture coding parameters */
	__u32 recon, fwd, bwd;	/* frame buffer indices */
	__u16 mbw, mbh;		/* macroblock size */
	__u8 intra[64], nonintra[64];
	__u32 len;		/* stream bytes */
	__u64 data;		/* userspace pointer to the stream bytes */
};

struct ali_ve_status {
	__u32 status;		/* VE +0x18 */
	__u32 mbs;		/* macroblocks decoded */
	__u32 bits;		/* bits consumed */
	__u32 error;		/* VE +0xC4 */
};

/* One write into the AVC command queue: value -> VE register at "offset". */
struct ali_ve_avc_write {
	__u32 offset;		/* 0x00..0x1FF, relative to 0xB8004200 */
	__u32 value;
};

struct ali_ve_avc {
	__u32 count;		/* number of writes (<= 496) */
	__u32 flags;		/* ALI_VE_AVC_*: the motion data for the display's deinterlacer (0: none) */
	__u64 writes;		/* userspace pointer to struct ali_ve_avc_write[] */
};
/* ali_ve_avc.flags.  SLOT: bits 15..8 hold the frame slot the picture is decoded into.  MAF: the engine writes the
 * picture's motion flags (needs +0x80 bit 10 in the writes) into the flag map of that slot, which the display turns
 * into its deinterlacer map; without MAF the map is set to "moving" (the display interpolates each field, as bob).
 * FIELD: a field picture; BFF: its pair is bottom field first. */
#define ALI_VE_AVC_SLOT		(1U << 0)
#define ALI_VE_AVC_MAF		(1U << 1)
#define ALI_VE_AVC_FIELD	(1U << 2)
#define ALI_VE_AVC_BFF		(1U << 3)
#define ALI_VE_AVC_SLOT_SHIFT	8

#define ALI_VE_IOCALLOC  _IOW(ALI_VE_IOC_MAGIC, 1, struct ali_ve_alloc)
#define ALI_VE_IOCDECODE _IOW(ALI_VE_IOC_MAGIC, 2, struct ali_ve_picture)
#define ALI_VE_IOCSTATUS _IOR(ALI_VE_IOC_MAGIC, 3, struct ali_ve_status)
#define ALI_VE_IOCFREE   _IO(ALI_VE_IOC_MAGIC, 5)	/* the frames; the stream buffer goes with the close */
#define ALI_VE_IOCAVC    _IOW(ALI_VE_IOC_MAGIC, 6, struct ali_ve_avc)

struct ali_ve_pool {			/* physical addresses for the H.264 command words */
	__u64 vbv;			/* VBV region (stream ring, then its META tail) */
	__u64 frames;			/* frame slot 0 (0 before the frames are set up); slot n: ALI_VE_IOCFRAMES */
	__u64 mbcol;			/* VE+0x50: MB col region */
	__u64 neigh;			/* VE+0x54: the engine's scratch (in the VBV region's META tail; 0 before ALLOC) */
	__u64 maf;			/* VE+0x58: the MB-neighbour region (the name is historical: not the MAF) */
	__u32 frame_size, vbv_size;	/* bytes of one picture's frame store, of the VBV given to ALI_VE_IOCALLOC */
};

/*
 * ALI_VE_IOCFRAMES: the frame slots for the stream's picture size, packed; after ALI_VE_IOCALLOC (frames 0), and again
 * when the size changes.  Slot n is at phys + n * stride, its chroma luma_size further on.  It takes exactly
 * frames x stride bytes of the video pool, the rest stays free for the kernel.  The stream buffer and an attached
 * ring are not touched; the contents of the slots are lost when their layout changes.
 * EBUSY: pictures are queued for decoding, or the video layer (/dev/alivpo) holds a slot that would move: stop it
 * first (ALI_VPO_IOCENABLE 0).  EINVAL: the picture is too large.
 */
struct ali_ve_frames {
	__u32 codec;			/* ALI_VE_CODEC_*: the tile layout */
	__u32 width, height;		/* coded picture (frame) size in pixels */
	__u32 frames;			/* in: slots wanted; out: slots given (at most 8, ALI_NFRAMES) */
	__u32 stride;			/* out: bytes from one slot to the next */
	__u32 luma_size;		/* out: bytes of the luma = offset of the chroma in a slot */
	__u64 phys;			/* out: physical address of slot 0 */
};
#define ALI_VE_IOCFRAMES _IOWR(ALI_VE_IOC_MAGIC, 16, struct ali_ve_frames)

struct ali_ve_stream {
	__u32 len;
	__u64 data;
};

#define ALI_VE_IOCPOOL   _IOR(ALI_VE_IOC_MAGIC, 7, struct ali_ve_pool)
#define ALI_VE_IOCVBV    _IOW(ALI_VE_IOC_MAGIC, 8, struct ali_ve_stream)
/* zero-copy: the AU is already in the mmap'ed VBV; only flush the caches for the engine */
#define ALI_VE_IOCVBVFLUSH _IOW(ALI_VE_IOC_MAGIC, 15, struct ali_ve_stream)
/* ali_ve_avc_write.offset flag: not a write but a wait (queue record type 4, mask 1) until the register reads value */
#define ALI_VE_AVC_WAIT  0x10000
/* like ALI_VE_AVC_WAIT but the record carries mask 0 (the vendor firmware ends an H.264 run with such a wait, value 0x836FFF00) */
#define ALI_VE_AVC_WAIT0 0x20000

/*
 * ---- Ring mode ------------------------------------------------------------------------------------------------
 *
 * Live decoding from the demux.  The video PID is opened on demux0 with DMX_SET_PES_FILTER, output
 * DMX_OUT_DECODER, pes_type DMX_PES_VIDEO0: the pump strips TS/PES and copies the elementary stream with the
 * SGDMA into the VBV ring, records one access unit (AU = PES payload) per PES and the start codes the SGDMA
 * found (ALI_VE_AU_RAP is not set by ali-dmx: the consumer finds random access points in the start codes).
 * Every AU is contiguous in the VBV ring (see ALI_VE_AU_PAD).  Userspace maps the rings (mmap of /dev/alive at
 * the offsets ALI_VE_IOCRING returns; on the no-MMU box this is the pool memory itself, no copy), parses headers
 * there and gives space back with ALI_VE_IOCCONSUME.  Decoding is asynchronous: ALI_VE_IOCSUBMIT queues a
 * picture and returns, read() gives struct ali_ve_done records as pictures finish.
 *
 * poll(): POLLIN = a struct ali_ve_done can be read, POLLPRI = new AUs in the ring, POLLERR = ring overflow
 * (the PES being received was dropped, also when the ring was full; the next AU carries ALI_VE_AU_DISCONT and the
 * consumer resynchronises at the next random access point).
 */
#define ALI_VE_AU_PTS		(1 << 0)	/* pts valid (33 bits, 90 kHz) */
#define ALI_VE_AU_DTS		(1 << 1)	/* dts valid */
#define ALI_VE_AU_RAP		(1 << 2)	/* random access point: sequence header / IDR / recovery point seen */
#define ALI_VE_AU_DISCONT	(1 << 3)	/* data lost before this AU (CC error, overflow, PCR discontinuity) */
#define ALI_VE_AU_ERROR		(1 << 4)	/* transport error indicator or scrambled packet in this AU */
#define ALI_VE_AU_STC_JUMP	(1 << 5)	/* the STC was re-set (PCR jump) before this AU: reset the A/V clocks */
#define ALI_VE_AU_PAD		(1 << 6)	/* no data: the bytes up to the ring end are unused, skip the record.  ali-dmx
						 * keeps every AU contiguous: an AU that would cross the ring end is moved to
						 * offset 0 and the gap behind it is published as a PAD record */

struct ali_ve_au {			/* one PES payload in the VBV ring */
	__u32 offset;			/* in the VBV ring; offset + len never passes the ring end */
	__u32 len;
	__u64 pts, dts;
	__u32 flags;			/* ALI_VE_AU_* */
	__u32 sc_first;			/* index of its first start code in the SC ring */
	__u32 sc_count;			/* number of its start codes */
	__u32 reserved;
};

struct ali_ve_sc {			/* a start code 00 00 01 xx found by the SGDMA */
	__u32 offset;			/* in the VBV ring, of the byte xx */
	__u8 code;			/* xx (H.264: NAL header byte) */
	__u8 reserved[3];
};

/*
 * Ring indices, in the shared control page (ctl_off).  The kernel writes *_wr and the counters, userspace only
 * reads them; *_rd are moved by ALI_VE_IOCCONSUME.  Indices count bytes (VBV) or records (AU, SC) and wrap at
 * the ring size.
 */
struct ali_ve_ring_ctl {
	__u32 vbv_wr, vbv_rd;
	__u32 au_wr, au_rd;
	__u32 sc_wr, sc_rd;
	__u32 dropped_pes;		/* PES dropped (ring full, waiting for a RAP) */
	__u32 cc_errors;
	__u32 overflows;
	__u32 reserved[7];
};

struct ali_ve_ring {			/* ALI_VE_IOCRING */
	__u32 dmx;			/* in: demux number (0) */
	__u32 flags;			/* in: 0 */
	__u64 vbv_off;			/* out: mmap offsets of /dev/alive (page aligned) and sizes */
	__u64 au_off;
	__u64 sc_off;
	__u64 ctl_off;			/* struct ali_ve_ring_ctl */
	__u32 vbv_size;			/* bytes */
	__u32 au_count;			/* struct ali_ve_au records */
	__u32 sc_count;			/* struct ali_ve_sc records */
	__u32 reserved;
};

struct ali_ve_consume {			/* ALI_VE_IOCCONSUME: everything before these indices may be overwritten */
	__u32 vbv_rd, au_rd, sc_rd;
	__u32 reserved;
};

#define ALI_VE_CODEC_MPEG2	0
#define ALI_VE_CODEC_H264	1

#define ALI_VE_PIC_FIELD	(1 << 0)	/* field picture (these three: not done yet, EOPNOTSUPP) ... */
#define ALI_VE_PIC_BOTTOM	(1 << 1)	/* ... the bottom field */
#define ALI_VE_PIC_SECOND	(1 << 2)	/* second field of a frame (motion-adaptive deinterlacer history) */
#define ALI_VE_PIC_REF		(1 << 3)	/* reference: the slot stays held by the DPB until ALI_VE_IOCRELEASE */
#define ALI_VE_SLOT_NONE	0xFF

struct ali_ve_submit {			/* ALI_VE_IOCSUBMIT: one picture, decoded in submission order */
	__u32 seq;			/* the caller's number, returned in struct ali_ve_done */
	__u8 codec;			/* ALI_VE_CODEC_* */
	__u8 recon;			/* frame slot written */
	__u8 fwd, bwd;			/* MPEG-2 reference slots or ALI_VE_SLOT_NONE (H.264: in the writes) */
	__u32 flags;			/* ALI_VE_PIC_* */
	/* MPEG-2: the picture's bytes in the VBV ring (ALI_VE_IOCRING) or, without a ring, the stream copied
	 * with ALI_VE_IOCVBV (offset from its start) */
	__u32 vbv_offset, vbv_len;
	__u32 header;			/* VE +0x00: picture coding parameters */
	__u16 mbw, mbh;
	__u8 intra[64], nonintra[64];
	/* H.264: the register writes of the picture, as ALI_VE_IOCAVC */
	__u32 count;			/* (offset 156: writes lands on 160, no padding) */
	__u64 writes;			/* userspace pointer to struct ali_ve_avc_write[] */
};

struct ali_ve_done {			/* read() on /dev/alive, one per finished picture */
	__u32 seq;
	__u32 status;			/* VE +0x18 */
	__u32 mbs;			/* macroblocks decoded */
	__u32 error;			/* VE +0xC4, 0 = clean */
	__u64 decode_ns;		/* time in the engine */
};

struct ali_ve_slots {			/* ALI_VE_IOCSLOTS: who holds which frame slot (bit = slot) */
	__u32 dpb;			/* referenced by the decoder (ALI_VE_PIC_REF, not released yet) */
	__u32 decoding;			/* submitted, not finished */
	__u32 display;			/* queued or shown on /dev/alivpo */
	__u32 free;			/* none of these */
};

#define ALI_VE_IOCRING    _IOWR(ALI_VE_IOC_MAGIC, 9, struct ali_ve_ring)
#define ALI_VE_IOCCONSUME _IOW(ALI_VE_IOC_MAGIC, 10, struct ali_ve_consume)
#define ALI_VE_IOCSUBMIT  _IOW(ALI_VE_IOC_MAGIC, 11, struct ali_ve_submit)
#define ALI_VE_IOCRELEASE _IOW(ALI_VE_IOC_MAGIC, 12, __u32)	/* slot mask the DPB no longer references */
#define ALI_VE_IOCSLOTS   _IOR(ALI_VE_IOC_MAGIC, 13, struct ali_ve_slots)
/* the owner as producer of the ring, in the demux's place: it has written [offset, offset + len) at vbv_wr through its
 * mapping (or publishes an ALI_VE_AU_PAD), this writes the cache back and publishes the record */
#define ALI_VE_IOCCOMMIT  _IOW(ALI_VE_IOC_MAGIC, 17, struct ali_ve_au)
#define ALI_VE_IOCFLUSH   _IO(ALI_VE_IOC_MAGIC, 14)	/* channel change: drop rings, pending pictures, DPB holds */

#endif /* _UAPI_LINUX_ALI_VE_H */
