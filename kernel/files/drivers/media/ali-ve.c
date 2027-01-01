/*
 * /dev/alive: video-engine interface for the ALi C3503D.
 *
 * MPEG-2 pictures are decoded directly through the VE registers; H.264 is
 * driven by userspace as a queue of register writes that the engine's
 * command fetcher executes (ALI_VE_IOCAVC).  All stream and frame buffers
 * live in the boot-time reserved video pool (ali-video-pool.h): on a no-MMU
 * machine a contiguous multi-megabyte allocation fails once memory is
 * fragmented.
 */
#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <uapi/linux/ali-ve.h>
#include <linux/platform_data/ali-av.h>
#include <linux/platform_data/ali-video-pool.h>
#include <linux/platform_data/ali-idle.h>
#include <linux/platform_data/ali-sys.h>

#define VE_PHYS		0x18004200UL
#define VE_CONSOLE	0x18004000UL
#define SYS_BASE	0x18000000UL
#define SYS_RESET	0x80		/* byte: bit 1 resets VE */
#define SYS_ENABLE	0x28		/* byte: bit 1 enables the block */
/* the interrupt enable (SYS+0x38 bit 1, IRQ 9) is the interrupt controller's: request_irq() / free_irq() set it */
#define SYS_IRQ_ST	0x30		/* byte: bit 1 = VE status */

#define VE_HEADER	0x00		/* picture coding parameters (type, f_codes, ...) */
#define VE_CTRL		0x10		/* modes; b3 = interrupt on finished */
#define VE_START	0x14
#define VE_STATUS	0x18
#define VE_MB_POS	0x0C
#define VE_MB_CNT	0x20
#define VE_VBV_ST	0x24
#define VE_BITS		0x28		/* start offset in bits (the decoder leaves where it stopped here) */
#define VE_AVAIL	0x2C		/* bits available from there */
#define VE_VBV_END	0x30
/* Frame slot table, the page 0xB8004300 (VE + 0x100): slot i = luma at +8i, chroma at +8i+4, full physical byte addresses;
 * VE_REF_SEL picks reconstruction/forward/backward slots among the 3.  Without it the engine writes at whatever the
 * registers held: that is what corrupted memory in the first MPEG-2 driver (it only filled VE+0x40.., which the A54
 * firmware uses for something else). */
/* MPEG-2 frame table (vendor firmware, format v1): entry i = (chroma >> 9) << 16 | (luma >> 9) & 0xFFFF, the
 * upper address bits come from the VE_WINDOW byte (32 MiB window).  VE_REF_SEL picks the entries; like the firmware we
 * keep it at recon = 0, fwd = 1, bwd = 2 (0x0A00) and rewrite the table for every picture. */
#define VE_FRAME_TAB(i)	(0x40 + 4 * (i))
#define VE_REF_FIXED	((0U << 14) | (1U << 11) | (2U << 8))
/* The page 0xB8004300 belongs to the MAF (motion adaptive deinterlacer), NOT to the frames.
 * Words 0..5 = three (luma, chroma) VALUE plane pairs (48 B per MB: the engine's private motion history), word 6 =
 * frame indices for the 2-bit-per-MB flag maps (current << 24 | older << 8 | previous), word 7 = flag map base (one
 * 0xC00 B map per frame slot).  The display engine never reads the VALUE planes; the CPU turns the flag map of a new
 * frame into the DE's MAF buffer (VP+0x160).  The MAF writes there whenever VE_CTRL bit 15 is set. */
#define VE_MAF_LUMA(i)	(0x100 + 8 * (i))
#define VE_MAF_CHROMA(i) (0x104 + 8 * (i))
#define VE_MAF_SLOTS	3
#define VE_MAF_IDX	0x118
#define VE_MAF_FLAGS	0x11C
#define MAF_VAL(set, c)	(ALI_MAF_OFF + ALI_NFRAMES * ALI_MAF_FLAG_SIZE + (2 * (set) + (c)) * ALI_MAF_PLANE_SIZE)
#define VE_AUX_20	0x120		/* firmware constant 0x00061009 */
#define VE_AUX_24	0x124		/* firmware constant 0x80000E0E */
#define VE_WINDOW	0x78		/* byte */
#define VE_QUANT	0x80
#define VE_REF_SEL	0xC0
#define VE_ERROR	0xC4
#define VE_AVC_STATUS	0x88		/* H.264 (revision 2): b0 finished, b1 error, W1C */

#define VE_ST_IRQ	0x03U		/* VE_STATUS: b0 picture finished, b1 error (W1C) */
#define VE_IRQ		9
#define MAX_FRAMES	ALI_NFRAMES
#define VE_QUEUE_DEPTH	8		/* submitted pictures not finished (queued + running) */
#define VE_DONE_DEPTH	16		/* finished pictures not read: pending + unread <= this */

struct ve_dev {
	struct cdev cdev;
	struct device *dev;
	void __iomem *ve, *console;
	struct mutex lock;
	wait_queue_head_t wait;
	int done, error, avc_done, avc_mode;
	u32 avc_stat;

	void *vbv;
	phys_addr_t vbv_phys;
	size_t vbv_size, luma_size;
	phys_addr_t frame_phys[MAX_FRAMES];
	size_t frame_size;
	unsigned int nframes;
	void *avc_ring;
	phys_addr_t avc_ring_phys;
	/* asynchronous decoding: the worker runs queued pictures in order; qlock guards the fields below */
	struct workqueue_struct *wq;
	struct work_struct work;
	spinlock_t qlock;
	struct list_head queue;			/* struct ve_job, submitted, not started */
	unsigned int pending;			/* submitted, not finished (queued + running) */
	u32 dpb, decoding;			/* frame slot masks (bit = slot) */
	struct ali_ve_done done_rec[VE_DONE_DEPTH];	/* finished, not read */
	unsigned int done_head, done_count;
	unsigned int done_gen;			/* bumped by a flush */
	struct mutex rlock;			/* one read() at a time */
	wait_queue_head_t done_wait;
	unsigned int maf_prev, maf_old;		/* flag-map indices of earlier frames */
	unsigned int maf_cur;			/* H.264: the flag-map index (slot) of the picture being decoded */

	/* decoder rings: the indices here are authoritative, the control page mirrors them (under ring_lock) */
	spinlock_t ring_lock;
	wait_queue_head_t ring_wait;
	bool ring_on;				/* a ring is attached (ALI_VE_IOCRING by the owner) */
	u32 ring_gen;				/* changes with every attach and detach */
	struct mutex ring_dma;			/* held by the demux while it copies into the VBV ring */
	/* the decoder's owner: the first file that changed its state (v->lock).  Only it may change the state
	 * (ALI_VE_IOCRING, SUBMIT, AVC, FLUSH, ...); other files (a status tool) get -EBUSY, read-only ioctls
	 * stay open to all.  Its close flushes everything and frees the decoder for the next client. */
	struct file *owner;
	unsigned int users;			/* open files: the state goes with the last close or the owner's */
	u32 vbv_wr, vbv_rd, au_wr, au_rd, sc_wr, sc_rd;
	bool ring_err, ring_discont;		/* POLLERR pending (overflow) / next AU gets ALI_VE_AU_DISCONT */
};

/* one picture as the MPEG-2 registers see it; the stream is at off .. off + len in the VBV */
struct ve_pic {
	u32 header;
	u32 recon, fwd, bwd;
	u16 mbw, mbh;
	u8 intra[64], nonintra[64];
	u32 off, len;
	bool ring;		/* in the VBV ring: the next AU follows the picture, nothing may be written after it */
};

/* a submitted picture: MPEG-2 uses pic, H.264 the copied register writes */
struct ve_job {
	struct list_head node;
	u32 seq;
	u8 codec, recon;
	bool ref;
	struct ve_pic pic;
	u32 count;
	struct ali_ve_avc_write w[];
};

static dev_t ve_devno;
static struct class *ve_class;
static struct ve_dev *ve_state;

/* console+0 for H.264: 1 on this engine revision (firmware hwver 2); the old DECV_AVC of other chips writes 3 */
#define AVC_CONSOLE_MODE	1

static u32 ve_read(struct ve_dev *v, unsigned int reg)
{
	return readl(v->ve + reg);
}

static void ve_write(struct ve_dev *v, unsigned int reg, u32 val)
{
	writel(val, v->ve + reg);
}

static irqreturn_t ve_irq(int irq, void *arg)
{
	struct ve_dev *v = arg;
	u32 st, q = readl(v->console + 0xCC);

	if (v->avc_mode) {
		/* H.264: the command queue raises the interrupt when it is done; the OEM ISR tests
		 * console+0xCC bit 0 and clears it by writing 1.  The queue ends with a wait on VE+0x88 bit 0. */
		if (q & 0x01) {
			writel(q, v->console + 0xCC);
			v->avc_done = 1;
			wake_up(&v->wait);
			return IRQ_HANDLED;
		}
		/* another VE cause on the level-triggered line: acknowledge it or it fires forever */
		st = ve_read(v, VE_STATUS) & VE_ST_IRQ;
		if (st) {
			ve_write(v, VE_STATUS, st);
			return IRQ_HANDLED;
		}
		return IRQ_NONE;
	}
	st = ve_read(v, VE_STATUS) & VE_ST_IRQ;
	if (!st)
		return IRQ_NONE;
	/* b0 finished, b1 error: both are W1C interrupt causes.  Acknowledge every one that is set, or a level-triggered
	 * line stays asserted (nothing else clears it) and the single CPU spends its time in this handler. */
	ve_write(v, VE_STATUS, st);
	v->error = ve_read(v, VE_ERROR);
	if (st & 0x02 && !v->error)
		v->error = 1;
	v->done = 1;
	wake_up(&v->wait);
	return IRQ_HANDLED;
}

static void ve_reset(struct ve_dev *v)
{
	/* SYS is shared with other drivers: the set and the clear are separate locked changes around the sleep */
	ali_sys_modify(SYS_RESET, 8, 0, 0x02);
	ali_msleep_idle(5);
	ali_sys_modify(SYS_RESET, 8, 0x02, 0);
	ali_sys_modify(SYS_ENABLE, 8, 0, 0x02);
	writel(0, v->console);		/* 0 selects MPEG-2 (H.264: AVC_CONSOLE_MODE, ve_avc_prepare) */
	v->avc_mode = 0;
	/* vdec_hal_init_register: quick mode, VLD/IQ/IS 0, no pull-down, reconstruction written, no ADPCM, irq on finished, 4:2:0, MPEG-2 */
	ve_write(v, VE_CTRL, ve_read(v, VE_CTRL) | 0x20000000U);
	ve_write(v, VE_CTRL, ve_read(v, VE_CTRL) & ~(0x08020000U | 0x00000800U | 0x00004000U | 0x00003000U));
	ve_write(v, VE_CTRL, (ve_read(v, VE_CTRL) & ~0x7FU) | 0x08U);
	ve_write(v, VE_START, ve_read(v, VE_START) & 0xE7FFFFF0U);
	ve_write(v, VE_START, (ve_read(v, VE_START) & 0xF8FFFFF0U) | (2U << 24));
}

/* ALI_VE_IOCFRAMES (and ALLOC with frames): take the frame stores for this picture size */
static int ve_set_frames(struct ve_dev *v, struct ali_ve_frames *q)
{
	struct ali_pool_frames f;
	unsigned int i;
	int ret;

	if (!v->vbv || q->codec > ALI_VE_CODEC_H264)
		return -EINVAL;
	ret = ali_pool_layout(q->codec == ALI_VE_CODEC_H264, q->width, q->height, q->frames, &f);
	if (ret)
		return ret;
	/* a picture that ended with an error may have left the engine running: it must not write the old stores any more */
	if (v->nframes)
		ve_reset(v);
	ret = ali_pool_set_frames(&f);
	if (ret)
		return ret;
	spin_lock(&v->qlock);
	v->dpb = 0;				/* the references were in the old stores */
	spin_unlock(&v->qlock);
	v->frame_size = f.size;
	v->luma_size = f.luma;
	v->nframes = f.count;
	for (i = 0; i < f.count; i++)
		v->frame_phys[i] = ali_pool_phys(ALI_FRAMES_OFF + i * f.stride);
	/* Slots keep the pictures they hold (a seek sets them up again) and a picture that failed to decode may show them.
	 * What held anything else was cleared when the pool took it: a user's file never gets on the screen. */
	q->frames = f.count;
	q->stride = f.stride;
	q->luma_size = f.luma;
	q->phys = v->frame_phys[0];
	pr_debug("alive: %u frames at %pa, stride %u KiB\n", f.count, &v->frame_phys[0], f.stride >> 10);
	return 0;
}

static int ve_alloc(struct ve_dev *v, struct ali_ve_alloc *a)
{
	if (a->vbv_size < 4096 || a->vbv_size > ALI_VBV_SIZE || a->frames > ALI_NFRAMES)
		return -EINVAL;
	if (v->vbv)
		ve_reset(v);			/* again on the same file: (ve_free) */
	/* all buffers come from the boot-time reservation, never from the buddy allocator */
	ali_pool_get(ALI_POOL_VE);
	v->nframes = 0;
	v->vbv_size = a->vbv_size;
	v->vbv = ali_pool_virt(ALI_VBV_OFF);
	v->vbv_phys = ali_pool_phys(ALI_VBV_OFF);
	memset(v->vbv, 0, v->vbv_size);
	dma_cache_wback_inv((unsigned long)v->vbv, v->vbv_size);
	/* flag maps 0xFF ("static"), VALUE planes zero */
	memset(ali_pool_virt(ALI_MAF_OFF), 0xFF, ALI_NFRAMES * ALI_MAF_FLAG_SIZE);
	memset(ali_pool_virt(MAF_VAL(0, 0)), 0, 4 * ALI_MAF_PLANE_SIZE);
	dma_cache_wback_inv((unsigned long)ali_pool_virt(ALI_MAF_OFF), ALI_MAF_SIZE);
	v->maf_prev = v->maf_old = v->maf_cur = 0;
	if (a->frames) {
		struct ali_ve_frames q = {
			.codec = ALI_VE_CODEC_MPEG2, .width = a->width, .height = a->height, .frames = a->frames,
		};

		return ve_set_frames(v, &q);
	}
	return 0;
}

/* the decoder's client is gone (no job left, the ring detached): the memory goes back.  The last picture may have ended
 * with an error and the engine still be running: the reset stops its DMA first. */
static void ve_free(struct ve_dev *v)
{
	if (v->vbv)
		ve_reset(v);
	v->vbv = NULL;
	v->avc_ring = NULL;
	v->nframes = 0;
	ali_pool_put(ALI_POOL_VE);
}

static int ve_mpeg2_run(struct ve_dev *v, const struct ve_pic *p);

/* the engine writes mbw x mbh macroblocks into the frame: never more than the frame holds (tiles of 32 x 16 px,
 * 512 B: an odd mbw takes one more; luma, then the chroma at luma_size) */
static bool ve_mb_ok(struct ve_dev *v, u16 mbw, u16 mbh)
{
	size_t w = ALIGN(mbw, 2), rows = DIV_ROUND_UP(mbh, 2);

	return mbw && mbh && mbw <= 128 && mbh <= 72 && v->luma_size <= v->frame_size &&
	       w * rows * 512 <= v->luma_size &&
	       w * DIV_ROUND_UP(rows, 2) * 512 <= v->frame_size - v->luma_size;
}

/* IOCDECODE: the stream is copied to the start of the VBV */
static int ve_decode_mpeg2(struct ve_dev *v, struct ali_ve_picture *p)
{
	struct ve_pic pic = {
		.header = p->header, .recon = p->recon, .fwd = p->fwd, .bwd = p->bwd,
		.mbw = p->mbw, .mbh = p->mbh, .off = 0, .len = p->len,
	};

	if (!v->vbv || p->recon >= v->nframes || p->len > v->vbv_size - 4096 || !ve_mb_ok(v, p->mbw, p->mbh))
		return -EINVAL;
	if (copy_from_user(v->vbv, (const void __user *)(uintptr_t)p->data, p->len))
		return -EFAULT;
	memcpy(pic.intra, p->intra, sizeof(pic.intra));
	memcpy(pic.nonintra, p->nonintra, sizeof(pic.nonintra));
	return ve_mpeg2_run(v, &pic);
}

/*
 * Decode the MPEG-2 picture at p->off .. +p->len of the VBV (bounds and slots checked by the caller).  Process
 * context; the caller owns the engine (IOCDECODE with no pictures pending, or the worker).  The 2 KiB after the
 * picture end (tail and zero pad) are overwritten: keep them free when pictures are stored back to back.
 */
static int ve_mpeg2_run(struct ve_dev *v, const struct ve_pic *p)
{
	static const u8 tail[4] = { 0, 0, 1, 0xB7 };
	unsigned int i;
	size_t len;

	/* the H.264 path pulses the VE reset: restore the MPEG-2 setup, not just the console mode */
	if (v->avc_mode)
		ve_reset(v);
	writel(0, v->console);			/* MPEG-2, after a possible AVC run */
	if (p->ring || READ_ONCE(v->ring_on)) {
		/* never write into an attached ring (ve_ring_attach refuses with pictures queued; this is the last guard) */
		/* the stream goes on after the picture: the engine stops at the next (non-slice) start code, which the
		 * consumer only submits once it has arrived; the bytes are DMA-written and already invalidated */
		len = p->len + sizeof(tail);
	} else {
		memcpy((u8 *)v->vbv + p->off + p->len, tail, sizeof(tail));
		memset((u8 *)v->vbv + p->off + p->len + sizeof(tail), 0, 2052);
		len = (p->len + sizeof(tail) + 2048 + 3) & ~3U;
		dma_cache_wback_inv((unsigned long)v->vbv + p->off, len + 4);
	}

	writeb(v->vbv_phys >> 25, v->ve + VE_WINDOW);
	{
		/* entries 0/1/2 = recon/fwd/bwd frame (a missing reference points at the reconstruction frame) */
		unsigned int idx[3] = { p->recon, p->fwd < v->nframes ? p->fwd : p->recon,
					p->bwd < v->nframes ? p->bwd : p->recon };

		for (i = 0; i < 3; i++) {
			phys_addr_t y = v->frame_phys[idx[i]], c = y + v->luma_size;

			if ((y >> 25) != (v->vbv_phys >> 25) || (c >> 25) != (v->vbv_phys >> 25))
				return -EINVAL;		/* outside the VE_WINDOW the engine would wrap into other memory */
			ve_write(v, VE_FRAME_TAB(i), (u32)((c >> 9) & 0xFFFF) << 16 | (u32)((y >> 9) & 0xFFFF));
		}
		/* [A54] frame picture: pairs 0 and 2 = VALUE set 0, pair 1 = the other set (field pictures alternate
		 * the sets per field: to do with the field-picture flag in the decode request) */
		for (i = 0; i < VE_MAF_SLOTS; i++) {
			unsigned int set = i == 1;

			ve_write(v, VE_MAF_LUMA(i), (u32)ali_pool_phys(MAF_VAL(set, 0)));
			ve_write(v, VE_MAF_CHROMA(i), (u32)ali_pool_phys(MAF_VAL(set, 1)));
		}
		ve_write(v, VE_MAF_IDX, p->recon << 24 | v->maf_old << 8 | v->maf_prev);
		v->maf_old = v->maf_prev;
		v->maf_prev = p->recon;
	}
	ve_write(v, VE_MAF_FLAGS, (u32)ali_pool_phys(ALI_MAF_OFF));
	ve_write(v, VE_AUX_20, 0x00061009U);
	ve_write(v, VE_AUX_24, 0x80000E0EU);
	ve_write(v, VE_BITS, 0);
	/* VBV_END stays the end of the whole VBV: a wrapping ring (ALI_VE_IOCRING) needs VBV_ST/VBV_END = its bounds */
	ve_write(v, VE_VBV_END, (ve_read(v, VE_VBV_END) & 0xFF000000U) |
				(((u32)v->vbv_phys + v->vbv_size - 1) & 0xFFFFFFU));
	ve_write(v, VE_AVAIL, (u32)(len * 8) & 0x03FFFFFFU);
	ve_write(v, VE_VBV_ST, (ve_read(v, VE_VBV_ST) & 0xC0000000U) |
				(((u32)v->vbv_phys + p->off) & 0xFFFFFFU) |
				((((u32)v->vbv_phys + p->off) & 0x07000000U) << 3) | (5U << 24));
	ve_write(v, VE_REF_SEL, (ve_read(v, VE_REF_SEL) & 0xFFFE00FFU) |
				VE_REF_FIXED);
	/* reconstruction written; no deblocking, down-scaled view, ADPCM, MA filter, simplified B, concealment, pull-down */
	/* bit 15 stays set (firmware: 0x20008008): it enables the reconstruction write; cleared, the engine decodes but
	 * writes nothing, and with the old mask the engine hung */
	ve_write(v, VE_CTRL, (ve_read(v, VE_CTRL) & ~0x000DCF00U) | 0x8000U);
	ve_write(v, 0x58, 0x01010101U);	/* firmware writes these two before every picture */
	ve_write(v, 0x5C, 0x00000101U);
	ve_write(v, 0x118, 0xFF00FFFFU);	/* firmware: per picture flags (first value) */
	ve_write(v, VE_REF_SEL, ve_read(v, VE_REF_SEL) & ~0x01000000U);
	ve_write(v, VE_HEADER, p->header);
	ve_write(v, 0x08, (u32)p->mbw << 8 | p->mbh);
	for (i = 0; i < 64; i++) {
		ve_write(v, VE_QUANT, 0x4000U | (i << 8) | p->intra[i]);
		ve_write(v, VE_QUANT, (i << 8) | p->nonintra[i]);
	}
	ve_write(v, VE_START, (ve_read(v, VE_START) & 0xF8FFFFF0U) | (2U << 24));
	ve_write(v, VE_MB_CNT, 0);
	ve_write(v, VE_ERROR, 0);
	ve_write(v, VE_STATUS, 0xFFFFFFFFU);
	ve_write(v, VE_MB_POS, 0);
	for (i = 0; i < 100 && (ve_read(v, VE_STATUS) & 0x00153F00U); i++)
		cpu_relax();

	v->done = 0;
	v->error = 0;
	ve_write(v, VE_START, (ve_read(v, VE_START) & ~0xFU) | 0xFU);
	/* IRQ 9 comes once per picture (221 of 221 on the box).  The vendor firmware polls VE_STATUS instead, so a lost
	 * interrupt is still covered: the status is also looked at every 8 ms (2 ticks). */
	{
		unsigned long stop = jiffies + msecs_to_jiffies(300);
		u32 st;

		while (!ali_wait_event_timeout_idle(v->wait, READ_ONCE(v->done), msecs_to_jiffies(8))) {
			st = ve_read(v, VE_STATUS) & VE_ST_IRQ;
			if (st) {
				ve_write(v, VE_STATUS, st);	/* W1C */
				v->error = ve_read(v, VE_ERROR);
				if (st & 0x02 && !v->error)
					v->error = 1;
				v->done = 1;
				pr_warn_ratelimited("alive: MPEG-2 picture done without an interrupt, status=%08x\n", st);
				break;
			}
			if (time_after(jiffies, stop)) {
				pr_warn("alive: MPEG-2 decode timeout, status=%08x mbs=%u; engine reset\n",
					ve_read(v, VE_STATUS), ve_read(v, VE_MB_CNT) & 0x1FFF);
				ve_reset(v);		/* stops the DMA of a stuck picture */
				return -ETIMEDOUT;
			}
		}
	}
	return v->error ? -EIO : 0;
}

/*
 * Decoder rings (linux/platform_data/ali-av.h).  Everything lives in the pool's VBV region: the VBV ring is its
 * start, the control page, AU ring and SC ring its META tail.  Offsets below are relative to the VBV region
 * (the mmap offsets of ALI_VE_IOCRING).  The consumer maps the region directly (no-MMU), so the META part is
 * CPU-written and coherent with userspace; only the VBV ring is DMA-written (see ali_ve_ring_commit).
 */
#define VE_RING_VBV	(ALI_VBV_SIZE - ALI_VE_RING_META)	/* VBV ring bytes */
#define VE_RING_CTL	VE_RING_VBV
#define VE_RING_AU	(VE_RING_CTL + 0x1000)
#define VE_RING_SC	(VE_RING_AU + ALI_VE_RING_AU_COUNT * sizeof(struct ali_ve_au))
#define VE_RING_END	(VE_RING_SC + ALI_VE_RING_SC_COUNT * sizeof(struct ali_ve_sc))
#define VE_AVC_SCRATCH	ALIGN(VE_RING_END, 0x1000)	/* VBV-region offset of the VE+0x54 scratch */

/* The engine masters the bus with addresses it is given: one that points outside the video pool corrupts the kernel
 * (that is what hung the first MPEG-2 driver), and one near 0x04000000 runs past the end of DRAM, which hangs the
 * chip.  The engine writes a whole area from each address, so every address is checked with the extent the engine
 * covers from it, against the one pool region it belongs to; the AVC command ring itself is never a target. */
#define AVC_VBV_MAX	0x100000	/* H.264 stream bytes (IOCVBV) */

/* is [addr, addr + size) inside the pool region [off, off + len) (size 0: addr may be the region end) */
static bool ve_dma_in(u32 addr, u32 size, unsigned long off, unsigned long len)
{
	u32 a = addr & 0x1FFFFFFFU;		/* drop the KSEG bits avc.c ORs in */
	u32 base = ali_pool_phys(off);

	return a >= base && size <= len && a - base <= len - size;
}

/* one frame store as the engine writes it for the picture size of VE+0x00 (mbh - 1 in bits 7..0, mbw - 1 in bits
 * 15..8, frame_mbs_only in bit 18): luma tiles, then chroma tiles (16 x 32 px, 512 B; avc.c lays the stores out
 * the same way) */
static void ve_avc_store(u32 header, u32 *luma, u32 *chroma)
{
	u32 mbw = ((header >> 8) & 0xFF) + 1, rows = ((header & 0xFF) + 1) * (header & (1U << 18) ? 1 : 2);

	*luma = mbw * ((rows + 1) / 2) * 512;
	*chroma = mbw * (((rows + 1) / 2 + 1) / 2) * 512;
}

static int ve_avc_check(const struct ve_dev *ve, const struct ali_ve_avc_write *w, unsigned int n, bool maf)
{
	/* the engine is reset before every run: without a VE+0x00 write in the list its picture size is unknown, so
	 * assume the largest one the register can hold (then no frame address passes) */
	u32 luma = 0, chroma = 0, l, c, have_y = 0, have_c = 0, index = 0;
	bool have_header = false, have_slot = false, indexed = false, was_indexed;
	int item = -1;
	unsigned int i;
	unsigned long frames = ve->nframes ? ve->nframes * ALI_SZ8K(ve->frame_size) : 0;

	for (i = 0; i < n; i++)
		if (w[i].offset == VE_HEADER) {
			ve_avc_store(w[i].value, &l, &c);
			luma = max(luma, l);
			chroma = max(chroma, c);
			have_header = true;
		}
	if (!have_header)
		ve_avc_store(0xFFFFU, &luma, &chroma);

	for (i = 0; i < n; i++) {
		u32 off = w[i].offset & 0x1FFU, v = w[i].value;

		was_indexed = indexed;
		indexed = false;
		if (w[i].offset & ~(0x1FFU | ALI_VE_AVC_WAIT | ALI_VE_AVC_WAIT0))
			return -EINVAL;
		if (off >= 0x100)		/* 0xB8004300/0x400 pages (MAF, DView): not through the queue */
			return -EINVAL;
		if ((w[i].offset & (ALI_VE_AVC_WAIT | ALI_VE_AVC_WAIT0)) == (ALI_VE_AVC_WAIT | ALI_VE_AVC_WAIT0))
			return -EINVAL;
		if (w[i].offset & (ALI_VE_AVC_WAIT | ALI_VE_AVC_WAIT0))
			continue;
		switch (off) {
		case 0x80:			/* b10: the engine writes motion data where page 0x4300 points */
			if ((v & (1U << 10)) && !maf)
				return -EINVAL;
			break;
		case 0x30:			/* VBV start (bits 27..8): the engine reads the stream from here */
			if (!ve_dma_in(v & 0x0FFFFF00U, 1, ALI_VBV_OFF, ALI_VBV_SIZE))
				return -EINVAL;
			break;
		case 0x3C:			/* VBV end (bits 27..8), may be the region end */
			if (!ve_dma_in(v & 0x0FFFFF00U, 0, ALI_VBV_OFF, ALI_VBV_SIZE))
				return -EINVAL;
			break;
		case 0x50:			/* MB col data of every frame slot, from this base */
			if (!ve_dma_in(v, ALI_MBCOL_SIZE, ALI_MBCOL_OFF, ALI_MBCOL_SIZE))
				return -EINVAL;
			break;
		case 0x54:			/* scratch: the META tail of the VBV region (ALI_VE_IOCPOOL .neigh) */
			if (!ve_dma_in(v, ALI_VE_AVC_SCRATCH_SIZE, ALI_VBV_OFF + VE_AVC_SCRATCH, ALI_VE_AVC_SCRATCH_SIZE))
				return -EINVAL;
			break;
		case 0x58:			/* MB neighbour scratch */
			if (!ve_dma_in(v, ALI_MBNEIGH_SIZE, ALI_MBNEIGH_OFF, ALI_MBNEIGH_SIZE))
				return -EINVAL;
			break;
		case 0x44:			/* buffer table index: items 3 (luma) and 4 (chroma) carry frame addresses */
			item = v & 0x80000000U ? (int)(v & 0xFF) : -1;
			index = v >> 8 & 0xFF;
			indexed = v & 0x80000000U;
			/* items 5 and 6 also carry addresses, of unknown extent: aliplay does not use them */
			if (item == 5 || item == 6)
				return -EINVAL;
			continue;
		case 0x48:
			/* only right after its index: otherwise nobody knows which entry the engine changes.
			 * any place in the frame stores this client was given: what follows them is not the engine's */
			if (!was_indexed || (item == 3 && !ve_dma_in(v, luma, ALI_FRAMES_OFF, frames)) ||
			    (item == 4 && !ve_dma_in(v, chroma, ALI_FRAMES_OFF, frames)))
				return -EINVAL;
			if (item == 3 && index < 32)
				have_y |= BIT(index);
			if (item == 4 && index < 32)
				have_c |= BIT(index);
			item = -1;
			continue;
		case 0x4C:			/* the slot decoded into: its addresses come from this list, not from an older one */
			if (v >= 32 || !(have_y & have_c & BIT(v)))
				return -EINVAL;
			have_slot = true;
			break;
		case 0x84:			/* start */
			if (!have_slot)
				return -EINVAL;
			break;
		}
		item = -1;
	}
	return 0;
}

/*
 * H.264 on the C3503D (firmware "hwver 2", chip ids 0x1004e..0x10051): before every queue run the vendor
 * firmware resets the engine and re-selects H.264 (0xB8000080 = 2, delay, 0; 0xB8000028 |= 2;
 * console+0 = 1), then clears the queue state (console+C0 = 0, VE+88 = 7 (W1C),
 * console+CC = 1) and writes console+4 = 0.  Console+0 = 3 is the old DECV_AVC value
 * for older chips; with it the queue runs but the decoder never finishes a slice.
 */
static void ve_avc_prepare(struct ve_dev *v)
{
	ali_sys_modify(SYS_RESET, 8, 0, 0x02);
	/* firmware: delay of 50 us.  Busy: without high resolution timers a sleep lasts until the next tick (up to
	 * 4 ms), before every picture, and 1080p50 has 20 ms for one */
	udelay(50);
	ali_sys_modify(SYS_RESET, 8, 0x02, 0);
	ali_sys_modify(SYS_ENABLE, 8, 0, 0x02);
	writel(AVC_CONSOLE_MODE, v->console);
	writel(0, v->console + 0xC0);
	ve_write(v, VE_AVC_STATUS, 7);		/* W1C: finished, error, ... */
	writel(1, v->console + 0xCC);		/* clear "queue done" */
	writel(0, v->console + 0x04);
}

/* run copied and checked H.264 register writes on the engine and wait for the queue to finish */
static void ve_avc_maf(struct ve_dev *v, unsigned int slot, u32 flags);

static int ve_avc_exec(struct ve_dev *v, const struct ali_ve_avc_write *w, unsigned int count, int maf_slot, u32 flags)
{
	unsigned int i;
	u8 *rec;
	dma_addr_t phys;

	if (!v->avc_ring) {
		v->avc_ring = ali_pool_virt(ALI_AVC_RING_OFF);
		v->avc_ring_phys = ali_pool_phys(ALI_AVC_RING_OFF);
		memset(v->avc_ring, 0, ALI_AVC_RING_SIZE);
	}
	ve_avc_prepare(v);
	if (maf_slot >= 0)
		ve_avc_maf(v, (unsigned int)maf_slot, flags);
	v->avc_mode = 1;
	rec = v->avc_ring;
	for (i = 0; i < count; i++) {
		/* record layout: value, then mask | addr[3:0] << 4, addr[11:4], type << 4 (low nibble 0);
		 * addr is the 12-bit offset into page 0xB8004000, type 1 = write (mask 0xF), 4 = wait (mask 1) */
		bool wait = w[i].offset & (ALI_VE_AVC_WAIT | ALI_VE_AVC_WAIT0);
		u8 mask = w[i].offset & ALI_VE_AVC_WAIT0 ? 0x0 : wait ? 0x1 : 0xF;
		u32 addr = 0x200U + (w[i].offset & 0x1FFU);

		*(u32 *)rec = w[i].value;
		rec[4] = (u8)(((addr & 0xF) << 4) | mask);
		rec[5] = (u8)((addr & 0xFFF) >> 4);
		rec[6] = (u8)((wait ? 4 : 1) << 4);
		rec[7] = 0;
		rec += 8;
	}
	dma_cache_wback_inv((unsigned long)v->avc_ring, 4096);
	phys = v->avc_ring_phys;
	writel((u32)(phys & 0x0FFFFF00U) | 0x10000000U, v->console + 0xC0);
	writel(count, v->console + 0xC4);
	v->avc_done = 0;
	v->avc_stat = 0;
	writel(1, v->console + 0xC8);	/* kick */
	if (!ali_wait_event_timeout_idle(v->wait, v->avc_done, msecs_to_jiffies(300))) {
		/* diagnostics first: the engine is not reset here, so the registers still show where the queue stopped */
		pr_warn("alive: AVC queue timeout, %u records: VE+88 %08x +18 %08x | console C0 %08x C4 %08x C8 %08x CC %08x\n",
			count, ve_read(v, VE_AVC_STATUS), ve_read(v, VE_STATUS),
			readl(v->console + 0xC0), readl(v->console + 0xC4),
			readl(v->console + 0xC8), readl(v->console + 0xCC));
		pr_warn("alive: AVC VE regs +00 %08x +04 %08x +08 %08x +0C %08x +10 %08x +14 %08x +80 %08x +84 %08x\n",
			ve_read(v, 0x00), ve_read(v, 0x04), ve_read(v, 0x08), ve_read(v, 0x0C),
			ve_read(v, 0x10), ve_read(v, 0x14), ve_read(v, 0x80), ve_read(v, 0x84));
		pr_warn("alive: AVC ring[0..3] %08x %08x | %08x %08x | %08x %08x | %08x %08x\n",
			((u32 *)v->avc_ring)[0], ((u32 *)v->avc_ring)[1], ((u32 *)v->avc_ring)[2], ((u32 *)v->avc_ring)[3],
			((u32 *)v->avc_ring)[4], ((u32 *)v->avc_ring)[5], ((u32 *)v->avc_ring)[6], ((u32 *)v->avc_ring)[7]);
		/* stop the stuck queue now: left running it may still write the frame the caller reuses or shows */
		v->avc_stat = ve_read(v, VE_AVC_STATUS);
		ve_avc_prepare(v);
		return -ETIMEDOUT;
	}
	v->avc_stat = ve_read(v, VE_AVC_STATUS);
	if (v->avc_stat & 2)
		return -EIO;
	pr_debug("alive: AVC queue done, %u records, VE+88 %08x\n", count, v->avc_stat);
	return 0;
}

static void *ve_ring_vbv(void)
{
	return ali_pool_virt(ALI_VBV_OFF);
}

static struct ali_ve_ring_ctl *ve_ring_ctl(void)
{
	return ali_pool_virt(ALI_VBV_OFF + VE_RING_CTL);
}

static struct ali_ve_au *ve_ring_au(u32 i)
{
	return (struct ali_ve_au *)ali_pool_virt(ALI_VBV_OFF + VE_RING_AU) + i;
}

static struct ali_ve_sc *ve_ring_sc(u32 i)
{
	return (struct ali_ve_sc *)ali_pool_virt(ALI_VBV_OFF + VE_RING_SC) + i;
}

/* free slots of a ring of n entries, one always kept empty so that wr == rd means empty */
static u32 ve_ring_free(u32 wr, u32 rd, u32 n)
{
	return (rd + n - wr - 1) % n;
}

/* may the consumer move rd to nrd without passing wr */
static bool ve_ring_rd_ok(u32 rd, u32 nrd, u32 wr, u32 n)
{
	return nrd < n && (nrd + n - rd) % n <= (wr + n - rd) % n;
}

/* copy the indices to the control page (ring_lock held) */
static void ve_ring_mirror(struct ve_dev *v)
{
	struct ali_ve_ring_ctl *ctl = ve_ring_ctl();

	ctl->vbv_wr = v->vbv_wr;
	ctl->vbv_rd = v->vbv_rd;
	ctl->au_wr = v->au_wr;
	ctl->au_rd = v->au_rd;
	ctl->sc_wr = v->sc_wr;
	ctl->sc_rd = v->sc_rd;
}

/* drop the ring: detached, indices and counters zero; on return the demux no longer writes the VBV (process context) */
static void ve_ring_flush(struct ve_dev *v)
{
	unsigned long flags;

	if (!v->vbv)
		return;				/* never set up: the memory is not ours */
	spin_lock_irqsave(&v->ring_lock, flags);
	v->ring_on = false;
	v->ring_gen++;
	v->vbv_wr = v->vbv_rd = v->au_wr = v->au_rd = v->sc_wr = v->sc_rd = 0;
	v->ring_err = v->ring_discont = false;
	memset(ve_ring_ctl(), 0, sizeof(struct ali_ve_ring_ctl));
	spin_unlock_irqrestore(&v->ring_lock, flags);
	/* a copy that started before ring_on went off ends first */
	mutex_lock(&v->ring_dma);
	mutex_unlock(&v->ring_dma);
	wake_up_interruptible(&v->ring_wait);
}

/* ALI_VE_IOCRING: attach the ring for the decoder's owner (ve_ioctl lets only the owner here); again: reset it */
static int ve_ring_attach(struct ve_dev *v, struct ali_ve_ring *r)
{
	unsigned long flags;
	int ret = 0;

	if (r->dmx || r->flags || !v->vbv)
		return -EINVAL;
	/* a queued picture would see the VBV as it was at submit: a non-ring one writes its tail and pad into it, a ring
	 * one reads the old ring's bytes.  Attach (or reset the ring) only with the queue empty. */
	spin_lock(&v->qlock);
	ret = v->pending ? -EBUSY : 0;
	spin_unlock(&v->qlock);
	if (ret)
		return ret;
	spin_lock_irqsave(&v->ring_lock, flags);
	v->ring_on = true;
	v->ring_gen++;
	v->vbv_wr = v->vbv_rd = v->au_wr = v->au_rd = v->sc_wr = v->sc_rd = 0;
	v->ring_err = v->ring_discont = false;
	memset(ve_ring_ctl(), 0, sizeof(struct ali_ve_ring_ctl));
	spin_unlock_irqrestore(&v->ring_lock, flags);
	r->vbv_off = 0;
	r->au_off = VE_RING_AU;
	r->sc_off = VE_RING_SC;
	r->ctl_off = VE_RING_CTL;
	r->vbv_size = VE_RING_VBV;
	r->au_count = ALI_VE_RING_AU_COUNT;
	r->sc_count = ALI_VE_RING_SC_COUNT;
	return 0;
}

/* ALI_VE_IOCCONSUME: only the owner (ve_ioctl) may move the read indices, not past the write indices */
static int ve_ring_consume(struct ve_dev *v, const struct ali_ve_consume *c)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&v->ring_lock, flags);
	if (!v->ring_on) {
		ret = -EINVAL;
	} else if (!ve_ring_rd_ok(v->vbv_rd, c->vbv_rd, v->vbv_wr, VE_RING_VBV) ||
		   !ve_ring_rd_ok(v->au_rd, c->au_rd, v->au_wr, ALI_VE_RING_AU_COUNT) ||
		   !ve_ring_rd_ok(v->sc_rd, c->sc_rd, v->sc_wr, ALI_VE_RING_SC_COUNT)) {
		ret = -EINVAL;
	} else {
		v->vbv_rd = c->vbv_rd;
		v->au_rd = c->au_rd;
		v->sc_rd = c->sc_rd;
		ve_ring_mirror(v);
	}
	spin_unlock_irqrestore(&v->ring_lock, flags);
	return ret;
}

/*
 * H.264 motion data for the display's deinterlacer: the page 0xB8004300 written directly (not through the queue),
 * as the A54 firmware's H.264 path with engine v2 does:
 *   items 0..5  VALUE planes: one (luma, chroma) pair for all three (the firmware's single-buffer layout)
 *   item 6      flag-map indices: current << 24 | previous << 20 | the one before (decode order; rotated per picture)
 *   item 7      flag-map base (one 0xC00 B map per index: we use the frame slot, as the display expects)
 *   item 8      0x61210, bit 30 when a field pair is bottom field first
 *   item 9      field picture << 31 | 0x1010
 * The engine writes only with +0x80 bit 10 (set by userspace in its writes).  A picture without motion data gets
 * a "moving" map (2 per MB): the display then interpolates each field (bob) instead of weaving stale flags.
 */
static void ve_avc_maf_moving(unsigned int slot)
{
	void *map = ali_pool_virt(ALI_MAF_OFF + slot * ALI_MAF_FLAG_SIZE);

	memset(map, 0xAA, ALI_MAF_FLAG_SIZE);
	dma_cache_wback_inv((unsigned long)map, ALI_MAF_FLAG_SIZE);
}

/* the page after the engine reset of ve_avc_prepare() (the reset clears it: the engine would write from address 0),
 * on every queue run of the picture; the indices move on with a new picture (another slot) only */
static void ve_avc_maf(struct ve_dev *v, unsigned int slot, u32 flags)
{
	unsigned int i;

	if (slot != v->maf_cur) {
		v->maf_old = v->maf_prev;
		v->maf_prev = v->maf_cur;
		v->maf_cur = slot;
	}
	for (i = 0; i < VE_MAF_SLOTS; i++) {
		ve_write(v, VE_MAF_LUMA(i), (u32)ali_pool_phys(MAF_VAL(0, 0)));
		ve_write(v, VE_MAF_CHROMA(i), (u32)ali_pool_phys(MAF_VAL(0, 1)));
	}
	ve_write(v, VE_MAF_IDX, slot << 24 | v->maf_prev << 20 | v->maf_old);
	ve_write(v, VE_MAF_FLAGS, (u32)ali_pool_phys(ALI_MAF_OFF));
	ve_write(v, VE_AUX_20, 0x00061210U | (flags & ALI_VE_AVC_BFF ? 0x40000000U : 0));
	ve_write(v, VE_AUX_24, (flags & ALI_VE_AVC_FIELD ? 0x80000000U : 0) | 0x1010U);
}

/* H.264 IOCAVC: copy and check the writes, then run them */
static int ve_avc_run(struct ve_dev *v, struct ali_ve_avc *a)
{
	struct ali_ve_avc_write *w;
	unsigned int slot = a->flags >> ALI_VE_AVC_SLOT_SHIFT & 0xFF;
	int ret;

	if (!v->vbv || !a->count || a->count > 496)
		return -EINVAL;
	if (a->flags & ~(ALI_VE_AVC_SLOT | ALI_VE_AVC_MAF | ALI_VE_AVC_FIELD | ALI_VE_AVC_BFF |
			 0xFFU << ALI_VE_AVC_SLOT_SHIFT) ||
	    (a->flags & ALI_VE_AVC_MAF && !(a->flags & ALI_VE_AVC_SLOT)) ||
	    (a->flags & ALI_VE_AVC_SLOT && (slot >= v->nframes || slot >= ALI_NFRAMES)))
		return -EINVAL;
	w = kcalloc(a->count, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	if (copy_from_user(w, (const void __user *)(uintptr_t)a->writes,
			   a->count * sizeof(*w))) {
		kfree(w);
		return -EFAULT;
	}
	if (ve_avc_check(v, w, a->count, a->flags & ALI_VE_AVC_MAF)) {
		kfree(w);
		return -EINVAL;
	}
	if (a->flags & ALI_VE_AVC_SLOT && !(a->flags & ALI_VE_AVC_MAF))
		ve_avc_maf_moving(slot);
	ret = ve_avc_exec(v, w, a->count, a->flags & ALI_VE_AVC_MAF ? (int)slot : -1, a->flags);
	kfree(w);
	return ret;
}

/*
 * Asynchronous decoding (ALI_VE_IOCSUBMIT).  The worker (ordered workqueue) runs queued pictures one at a time with
 * the functions of IOCDECODE / IOCAVC.  v->pending counts submitted pictures: while it is non-zero the worker owns
 * the engine and synchronous commands get -EBUSY.  Ioctls are serialised by v->lock; the worker takes only qlock,
 * never across a decode.  Flush waits for the worker under v->lock, which the worker does not need.
 */
static bool ve_engine_busy(struct ve_dev *v)
{
	bool busy;

	spin_lock(&v->qlock);
	busy = v->pending;
	spin_unlock(&v->qlock);
	return busy;
}

static void ve_work_fn(struct work_struct *work)
{
	struct ve_dev *v = container_of(work, struct ve_dev, work);

	for (;;) {
		struct ali_ve_done d;
		struct ve_job *j;
		u64 t0;
		int ret;

		spin_lock(&v->qlock);
		j = list_first_entry_or_null(&v->queue, struct ve_job, node);
		if (j)
			list_del(&j->node);
		spin_unlock(&v->qlock);
		if (!j)
			return;

		t0 = ktime_get_ns();
		if (j->codec == ALI_VE_CODEC_H264) {
			/* queued H.264 carries no motion data (IOCAVC only): the slot's map says "moving", as IOCAVC
			 * without ALI_VE_AVC_MAF, so the deinterlacer does not weave the flags of an older picture */
			ve_avc_maf_moving(j->recon);
			ret = ve_avc_exec(v, j->w, j->count, -1, 0);
		} else
			ret = ve_mpeg2_run(v, &j->pic);
		/* the same registers as ALI_VE_IOCSTATUS */
		d.seq = j->seq;
		d.status = ve_read(v, VE_STATUS);
		d.mbs = ve_read(v, VE_MB_CNT) & 0x1FFFU;
		d.error = ve_read(v, VE_ERROR);
		if (ret && !d.error)
			d.error = 1;		/* timeout or AVC error with a clean register: keep "0 = clean" */
		d.decode_ns = ktime_get_ns() - t0;

		spin_lock(&v->qlock);
		v->decoding &= ~(1U << j->recon);
		v->done_rec[(v->done_head + v->done_count) % VE_DONE_DEPTH] = d;
		v->done_count++;
		v->pending--;
		spin_unlock(&v->qlock);
		kfree(j);
		wake_up(&v->done_wait);
	}
}

static int ve_submit(struct ve_dev *v, const struct ali_ve_submit *s)
{
	struct ve_job *j;
	unsigned int n = 0;
	u32 bit, busy;
	bool ring = false;
	int ret = 0;

	if (!v->vbv || s->recon >= v->nframes)
		return -EINVAL;
	/* field pictures and the second field (MAF history): not programmed yet */
	if (s->flags & ~ALI_VE_PIC_REF)
		return -EOPNOTSUPP;
	if (s->codec == ALI_VE_CODEC_MPEG2) {
		if ((s->fwd != ALI_VE_SLOT_NONE && s->fwd >= v->nframes) ||
		    (s->bwd != ALI_VE_SLOT_NONE && s->bwd >= v->nframes) || !ve_mb_ok(v, s->mbw, s->mbh))
			return -EINVAL;
		/* the stream is in the VBV; the engine reads up to 2 KiB past its end (tail and pad).  A picture in the ring
		 * (every AU is contiguous there, ali-dmx) may start at any byte: VE_VBV_ST takes byte addresses; it lies
		 * inside the ring part (nothing is written after it, the next AU follows). */
		ring = READ_ONCE(v->ring_on);
		if (ring) {
			u32 end = min_t(u32, VE_RING_VBV, v->vbv_size);

			if (!s->vbv_len || s->vbv_len > end || s->vbv_offset > end - s->vbv_len)
				return -EINVAL;
		} else if (!s->vbv_len || s->vbv_len > v->vbv_size - 4096 ||
			   s->vbv_offset > v->vbv_size - 4096 - s->vbv_len || (s->vbv_offset & 3)) {
			return -EINVAL;
		}
	} else if (s->codec == ALI_VE_CODEC_H264) {
		if (s->fwd != ALI_VE_SLOT_NONE || s->bwd != ALI_VE_SLOT_NONE || !s->count || s->count > 496)
			return -EINVAL;
		n = s->count;
	} else {
		return -EINVAL;
	}

	j = kzalloc(sizeof(*j) + n * sizeof(j->w[0]), GFP_KERNEL);
	if (!j)
		return -ENOMEM;
	j->seq = s->seq;
	j->codec = s->codec;
	j->recon = s->recon;
	j->ref = !!(s->flags & ALI_VE_PIC_REF);
	j->count = n;
	if (n) {
		if (copy_from_user(j->w, (const void __user *)(uintptr_t)s->writes, n * sizeof(j->w[0]))) {
			ret = -EFAULT;
			goto out;
		}
		if (ve_avc_check(v, j->w, n, false)) {
			ret = -EINVAL;
			goto out;
		}
	} else {
		j->pic.header = s->header;
		j->pic.recon = s->recon;
		j->pic.fwd = s->fwd;
		j->pic.bwd = s->bwd;
		j->pic.mbw = s->mbw;
		j->pic.mbh = s->mbh;
		memcpy(j->pic.intra, s->intra, sizeof(j->pic.intra));
		memcpy(j->pic.nonintra, s->nonintra, sizeof(j->pic.nonintra));
		j->pic.off = s->vbv_offset;
		j->pic.len = s->vbv_len;
		j->pic.ring = ring;
	}

	bit = 1U << s->recon;
	busy = ali_vpo_busy_slots();
	spin_lock(&v->qlock);
	if (v->pending >= VE_QUEUE_DEPTH || v->pending + v->done_count >= VE_DONE_DEPTH)
		ret = -EAGAIN;
	else if ((v->dpb | v->decoding | busy) & bit)
		ret = -EBUSY;
	else {
		list_add_tail(&j->node, &v->queue);
		v->pending++;
		v->decoding |= bit;
		if (j->ref)
			v->dpb |= bit;
	}
	spin_unlock(&v->qlock);
	if (ret)
		goto out;
	queue_work(v->wq, &v->work);
	return 0;
out:
	kfree(j);
	return ret;
}

static void ve_slots(struct ve_dev *v, struct ali_ve_slots *s)
{
	u32 all = (1U << v->nframes) - 1;

	spin_lock(&v->qlock);
	s->dpb = v->dpb;
	s->decoding = v->decoding;
	spin_unlock(&v->qlock);
	s->display = ali_vpo_busy_slots();
	s->free = all & ~(s->dpb | s->decoding | s->display);
}

static int ve_release_slots(struct ve_dev *v, u32 mask)
{
	if (mask & ~((1U << v->nframes) - 1))
		return -EINVAL;
	spin_lock(&v->qlock);
	v->dpb &= ~mask;
	spin_unlock(&v->qlock);
	return 0;
}


/* drop queued pictures, wait for the running one, clear the completion ring and the DPB holds; v->lock held */
static void ve_flush(struct ve_dev *v)
{
	struct ve_job *j, *tmp;
	LIST_HEAD(drop);

	spin_lock(&v->qlock);
	list_for_each_entry(j, &v->queue, node)
		v->pending--;
	list_splice_init(&v->queue, &drop);
	spin_unlock(&v->qlock);
	list_for_each_entry_safe(j, tmp, &drop, node)
		kfree(j);

	flush_work(&v->work);		/* the running picture finishes and is recorded first */

	spin_lock(&v->qlock);
	v->done_head = 0;
	v->done_count = 0;
	v->done_gen++;
	v->dpb = 0;
	v->decoding = 0;		/* pending is 0 now: nothing decodes */
	spin_unlock(&v->qlock);
	ve_ring_flush(v);
}

static ssize_t ve_file_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct ve_dev *v = file->private_data;
	struct ali_ve_done d[VE_DONE_DEPTH];
	unsigned int i, n, gen;
	ssize_t ret = 0;

	if (count < sizeof(d[0]))
		return -EINVAL;
	/* the records belong to the owner: another reader would take them from it */
	if (READ_ONCE(v->owner) && READ_ONCE(v->owner) != file)
		return -EBUSY;
	n = min_t(size_t, count / sizeof(d[0]), VE_DONE_DEPTH);
	mutex_lock(&v->rlock);
	spin_lock(&v->qlock);
	while (!v->done_count) {
		spin_unlock(&v->qlock);
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		if (wait_event_interruptible(v->done_wait, READ_ONCE(v->done_count))) {
			ret = -ERESTARTSYS;
			goto out;
		}
		spin_lock(&v->qlock);
	}
	n = min_t(unsigned int, n, v->done_count);
	for (i = 0; i < n; i++)
		d[i] = v->done_rec[(v->done_head + i) % VE_DONE_DEPTH];
	gen = v->done_gen;
	spin_unlock(&v->qlock);

	if (copy_to_user(buf, d, n * sizeof(d[0]))) {
		ret = -EFAULT;
		goto out;
	}
	spin_lock(&v->qlock);
	if (gen == v->done_gen) {	/* not flushed meanwhile */
		v->done_head = (v->done_head + n) % VE_DONE_DEPTH;
		v->done_count -= n;
	}
	spin_unlock(&v->qlock);
	ret = n * sizeof(d[0]);
out:
	mutex_unlock(&v->rlock);
	return ret;
}

/* the ioctls that set up or use decoder state make the caller the owner; FREE, FLUSH and RELEASE only undo state
 * (owner only, but they do not make a file the owner); STATUS, POOL and SLOTS are read-only, open to all */
static bool ve_cmd_claims(unsigned int cmd)
{
	switch (cmd) {
	case ALI_VE_IOCALLOC: case ALI_VE_IOCDECODE: case ALI_VE_IOCAVC: case ALI_VE_IOCVBV:
	case ALI_VE_IOCVBVFLUSH: case ALI_VE_IOCRING: case ALI_VE_IOCCONSUME: case ALI_VE_IOCSUBMIT:
	case ALI_VE_IOCFRAMES:
		return true;
	}
	return false;
}

static long ve_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ve_dev *v = file->private_data;
	struct ali_ve_alloc a;
	struct ali_ve_picture p;
	struct ali_ve_status s;
	struct ali_ve_avc avc;
	struct ali_ve_pool pool;
	struct ali_ve_stream stream;
	struct ali_ve_submit sub;
	struct ali_ve_slots slots;
	u32 mask;
	struct ali_ve_ring r;
	struct ali_ve_consume c;
	struct ali_ve_frames f;
	int ret = 0;

	if (_IOC_TYPE(cmd) != ALI_VE_IOC_MAGIC)
		return -ENOTTY;
	/* not under v->lock, which a picture being decoded holds: the producer must not wait for it */
	if (cmd == ALI_VE_IOCCOMMIT) {
		struct ali_ve_au au;

		if (READ_ONCE(v->owner) != file)
			return -EBUSY;
		if (copy_from_user(&au, (void __user *)arg, sizeof(au)))
			return -EFAULT;
		if (!v->vbv || au.offset >= VE_RING_VBV || au.len > VE_RING_VBV - au.offset)
			return -EINVAL;
		if (!(au.flags & ALI_VE_AU_PAD))
			dma_cache_wback_inv((unsigned long)ve_ring_vbv() + au.offset, au.len);
		return ali_ve_ring_commit(0, &au, NULL, 0, (au.offset + au.len) % VE_RING_VBV);
	}
	mutex_lock(&v->lock);
	/* one decoding client: the first file that changes the decoder's state owns it until it closes */
	if (ve_cmd_claims(cmd) || cmd == ALI_VE_IOCFREE || cmd == ALI_VE_IOCFLUSH || cmd == ALI_VE_IOCRELEASE) {
		if (v->owner && v->owner != file) {
			mutex_unlock(&v->lock);
			return -EBUSY;
		}
		if (!v->owner && ve_cmd_claims(cmd))
			WRITE_ONCE(v->owner, file);
	}
	/* the worker owns the engine and the VBV while pictures are queued */
	if (ve_engine_busy(v) && (cmd == ALI_VE_IOCALLOC || cmd == ALI_VE_IOCDECODE ||
				  cmd == ALI_VE_IOCAVC || cmd == ALI_VE_IOCVBV ||
				  cmd == ALI_VE_IOCVBVFLUSH || cmd == ALI_VE_IOCFRAMES)) {
		mutex_unlock(&v->lock);
		return -EBUSY;
	}
	/* an attached ring is the demux's: copies from userspace into the VBV would overwrite its access units */
	if (v->ring_on && (cmd == ALI_VE_IOCDECODE || cmd == ALI_VE_IOCVBV)) {
		mutex_unlock(&v->lock);
		return -EBUSY;
	}
	switch (cmd) {
	case ALI_VE_IOCALLOC:
		if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
			ret = -EFAULT;
		else {
			/* ve_alloc memsets the VBV: the rings go before it (ALLOC detaches, RING comes after it) */
			ve_ring_flush(v);
			ret = ve_alloc(v, &a);
		}
		break;
	case ALI_VE_IOCFRAMES:
		if (copy_from_user(&f, (void __user *)arg, sizeof(f))) {
			ret = -EFAULT;
			break;
		}
		ret = ve_set_frames(v, &f);
		if (!ret && copy_to_user((void __user *)arg, &f, sizeof(f)))
			ret = -EFAULT;
		break;
	case ALI_VE_IOCRING:
		if (copy_from_user(&r, (void __user *)arg, sizeof(r))) {
			ret = -EFAULT;
			break;
		}
		ret = ve_ring_attach(v, &r);
		if (!ret && copy_to_user((void __user *)arg, &r, sizeof(r))) {
			ve_ring_flush(v);
			ret = -EFAULT;
		}
		break;
	case ALI_VE_IOCCONSUME:
		if (copy_from_user(&c, (void __user *)arg, sizeof(c)))
			ret = -EFAULT;
		else
			ret = ve_ring_consume(v, &c);
		break;
	case ALI_VE_IOCDECODE:
		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			ret = -EFAULT;
		else
			ret = ve_decode_mpeg2(v, &p);	/* H.264 goes through ALI_VE_IOCAVC */
		break;
	case ALI_VE_IOCSTATUS:
		s.status = ve_read(v, VE_STATUS);
		s.mbs = ve_read(v, VE_MB_CNT) & 0x1FFFU;
		s.bits = ve_read(v, VE_BITS) & 0x07FFFFFFU;
		s.error = ve_read(v, VE_ERROR);
		ret = copy_to_user((void __user *)arg, &s, sizeof(s)) ? -EFAULT : 0;
		break;
	case ALI_VE_IOCAVC:
		if (copy_from_user(&avc, (void __user *)arg, sizeof(avc)))
			ret = -EFAULT;
		else
			ret = ve_avc_run(v, &avc);
		break;
	case ALI_VE_IOCPOOL:
		pool.vbv = v->vbv_phys;
		pool.frames = v->nframes ? v->frame_phys[0] : 0;
		pool.mbcol = ali_pool_phys(ALI_MBCOL_OFF);
		/* VE+0x54 (OEM: 0x10000 bytes): the unused tail of the VBV span; VE+0x58 (OEM: 0x20000 bytes) = the MB-neighbour
		 * region: the engine's own scratch (the OEM copies a table there; decoding does not need it, measured) */
		pool.neigh = v->vbv ? v->vbv_phys + VE_AVC_SCRATCH : 0;
		pool.maf = ali_pool_phys(ALI_MBNEIGH_OFF);
		pool.frame_size = (u32)v->frame_size;
		pool.vbv_size = (u32)v->vbv_size;
		ret = copy_to_user((void __user *)arg, &pool, sizeof(pool)) ? -EFAULT : 0;
		break;
	case ALI_VE_IOCVBV:
		if (copy_from_user(&stream, (void __user *)arg, sizeof(stream))) {
			ret = -EFAULT;
			break;
		}
		/* the stream goes to the start of the VBV (the ring part, the scratch is in the META tail) */
		if (!v->vbv || !stream.len || stream.len > min_t(size_t, v->vbv_size, AVC_VBV_MAX)) {
			ret = -EINVAL;
			break;
		}
		if (copy_from_user(v->vbv, (const void __user *)(uintptr_t)stream.data, stream.len)) {
			ret = -EFAULT;
			break;
		}
		dma_cache_wback_inv((unsigned long)v->vbv, stream.len);
		break;
	case ALI_VE_IOCVBVFLUSH:
		/* zero-copy: the AU was written straight into the mmap'ed VBV by userspace */
		if (copy_from_user(&stream, (void __user *)arg, sizeof(stream))) {
			ret = -EFAULT;
			break;
		}
		if (!v->vbv || !stream.len || stream.len > min_t(size_t, v->vbv_size, AVC_VBV_MAX)) {
			ret = -EINVAL;
			break;
		}
		dma_cache_wback_inv((unsigned long)v->vbv, stream.len);
		break;
	case ALI_VE_IOCFREE:
		/* only the frames: the stream buffer may be mapped, it goes back when the file (and its mapping) is gone */
		ve_flush(v);
		if (v->vbv) {
			static const struct ali_pool_frames none;

			ve_reset(v);		/* (ve_free) */
			ret = ali_pool_set_frames(&none);
			if (!ret)
				v->nframes = 0;
		}
		break;
	case ALI_VE_IOCSUBMIT:
		if (copy_from_user(&sub, (void __user *)arg, sizeof(sub)))
			ret = -EFAULT;
		else
			ret = ve_submit(v, &sub);
		break;
	case ALI_VE_IOCSLOTS:
		ve_slots(v, &slots);
		ret = copy_to_user((void __user *)arg, &slots, sizeof(slots)) ? -EFAULT : 0;
		break;
	case ALI_VE_IOCRELEASE:
		if (get_user(mask, (u32 __user *)arg))
			ret = -EFAULT;
		else
			ret = ve_release_slots(v, mask);
		break;
	case ALI_VE_IOCFLUSH:
		ve_flush(v);
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&v->lock);
	return ret;
}

static int ve_open(struct inode *inode, struct file *file)
{
	struct ve_dev *v = ve_state;

	file->private_data = v;
	mutex_lock(&v->lock);
	v->users++;
	mutex_unlock(&v->lock);
	return 0;
}

static int ve_release(struct inode *inode, struct file *file)
{
	struct ve_dev *v = file->private_data;

	mutex_lock(&v->lock);
	/* the owner's queued pictures, DPB holds and the ring go with it; a second open (a status tool) closing must
	 * not take them from the decoder */
	if (!--v->users || v->owner == file) {
		ve_flush(v);
		ve_free(v);
		WRITE_ONCE(v->owner, NULL);
	}
	mutex_unlock(&v->lock);
	return 0;
}

/* POLLPRI: new AUs in the ring; POLLERR: overflow, reported once (the next AU carries ALI_VE_AU_DISCONT) */
static unsigned int ve_poll(struct file *file, poll_table *wait)
{
	struct ve_dev *v = file->private_data;
	unsigned int mask = 0;
	unsigned long flags;

	poll_wait(file, &v->done_wait, wait);	/* POLLIN: a decoded picture's record */
	poll_wait(file, &v->ring_wait, wait);
	spin_lock(&v->qlock);
	if (v->done_count)
		mask |= POLLIN | POLLRDNORM;
	spin_unlock(&v->qlock);
	spin_lock_irqsave(&v->ring_lock, flags);
	if (v->ring_on && READ_ONCE(v->owner) == file) {
		if (v->au_wr != v->au_rd)
			mask |= POLLPRI;
		if (v->ring_err) {
			mask |= POLLERR;
			v->ring_err = false;
		}
	}
	spin_unlock_irqrestore(&v->ring_lock, flags);
	return mask;
}

/* no-MMU: the mapping is the pool memory itself (nommu.c calls get_unmapped_area, then mmap for the checks) */
static bool ve_mmap_ok(unsigned long pgoff, unsigned long len)
{
	return pgoff < (ALI_VBV_SIZE >> PAGE_SHIFT) &&
	       len <= ALI_VBV_SIZE - (pgoff << PAGE_SHIFT);
}

static unsigned long ve_get_unmapped_area(struct file *file, unsigned long addr, unsigned long len,
					  unsigned long pgoff, unsigned long flags)
{
	struct ve_dev *v = file->private_data;

	/* only the owner: its mapping holds the file, so the memory is not given back before the mapping is gone */
	if (!ve_mmap_ok(pgoff, len) || !v->vbv || READ_ONCE(v->owner) != file)
		return -EINVAL;
	return (unsigned long)ali_pool_virt(ALI_VBV_OFF + (pgoff << PAGE_SHIFT));
}

static int ve_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!(vma->vm_flags & VM_MAYSHARE) ||
	    !ve_mmap_ok(vma->vm_pgoff, vma->vm_end - vma->vm_start))
		return -EINVAL;
	return 0;
}

/* asked for every mmap, also one that would share a mapping the owner has: nobody else gets at the stream buffer (his
 * mapping would keep the owner's file, and with it the memory, after the owner is gone) */
static unsigned int ve_mmap_capabilities(struct file *file)
{
	struct ve_dev *v = file->private_data;

	if (READ_ONCE(v->owner) != file)
		return 0;
	return NOMMU_MAP_DIRECT | NOMMU_MAP_READ | NOMMU_MAP_WRITE;
}

static const struct file_operations ve_fops = {
	.owner = THIS_MODULE,
	.open = ve_open,
	.release = ve_release,
	.read = ve_file_read,
	.poll = ve_poll,
	.mmap = ve_mmap,
	.get_unmapped_area = ve_get_unmapped_area,
	.mmap_capabilities = ve_mmap_capabilities,
	.unlocked_ioctl = ve_ioctl,
};

/*
 * Producer API (demux pump thread).  The SGDMA (or the CPU) writes the AU into the VBV ring first; commit makes it
 * visible.  The DMA must have finished before commit.
 */

/* dma_cache_inv the VBV bytes [off, off + len), wrapping: the consumer reads them through the cached mapping */
static void ve_ring_inv(u32 off, u32 len)
{
	u8 *base = ve_ring_vbv();
	u32 first = min_t(u32, len, VE_RING_VBV - off);

	if (!len)
		return;
	dma_cache_inv((unsigned long)(base + off), first);
	if (len > first)
		dma_cache_inv((unsigned long)base, len - first);
}

/*
 * Around every stretch of copies into the VBV ring.  False: no ring is attached, the VBV may not be written (nothing
 * to end).  A *gen other than last time's: the ring was detached or reset meanwhile, an AU begun before is void.
 * Until the end call the ring stays the decoder's memory (ve_ring_flush waits).
 */
bool ali_ve_ring_dma_begin(unsigned int dmx, u32 *gen)
{
	struct ve_dev *v = ve_state;
	unsigned long flags;
	bool on;

	if (dmx || !v)
		return false;
	mutex_lock(&v->ring_dma);
	spin_lock_irqsave(&v->ring_lock, flags);
	on = v->ring_on;
	*gen = v->ring_gen;
	spin_unlock_irqrestore(&v->ring_lock, flags);
	if (!on)
		mutex_unlock(&v->ring_dma);
	return on;
}
EXPORT_SYMBOL_GPL(ali_ve_ring_dma_begin);

void ali_ve_ring_dma_end(unsigned int dmx)
{
	mutex_unlock(&ve_state->ring_dma);
}
EXPORT_SYMBOL_GPL(ali_ve_ring_dma_end);

int ali_ve_ring_begin(unsigned int dmx, struct ali_ve_ring_space *s)
{
	struct ve_dev *v = ve_state;
	unsigned long flags;
	int ret = 0;

	if (dmx)
		return -ENODEV;
	spin_lock_irqsave(&v->ring_lock, flags);
	if (!v->ring_on) {
		ret = -ENODEV;
	} else {
		s->vbv = ve_ring_vbv();
		s->vbv_phys = ali_pool_phys(ALI_VBV_OFF);
		s->size = VE_RING_VBV;
		s->wr = v->vbv_wr;
		s->free = ve_ring_free(v->vbv_wr, v->vbv_rd, VE_RING_VBV);
		s->au_free = ve_ring_free(v->au_wr, v->au_rd, ALI_VE_RING_AU_COUNT);
		s->sc_free = ve_ring_free(v->sc_wr, v->sc_rd, ALI_VE_RING_SC_COUNT);
	}
	spin_unlock_irqrestore(&v->ring_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(ali_ve_ring_begin);

/* au->sc_first and au->sc_count are set here; the SC records must lie inside the AU */
int ali_ve_ring_commit(unsigned int dmx, const struct ali_ve_au *au, const struct ali_ve_sc *sc,
		       unsigned int nsc, u32 new_wr)
{
	struct ve_dev *v = ve_state;
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	if (dmx)
		return -ENODEV;
	/* every AU is contiguous (ali-dmx moves one that would cross the ring end to offset 0 behind a PAD): the
	 * consumer and the engine read it in one piece, so one that wraps is refused */
	if (!au || nsc > ALI_VE_RING_SC_COUNT || (nsc && !sc) ||
	    au->offset >= VE_RING_VBV || au->len > VE_RING_VBV - au->offset || new_wr >= VE_RING_VBV ||
	    (au->offset + au->len) % VE_RING_VBV != new_wr)
		return -EINVAL;
	for (i = 0; i < nsc; i++)
		if (sc[i].offset >= VE_RING_VBV ||
		    (sc[i].offset + VE_RING_VBV - au->offset) % VE_RING_VBV >= au->len)
			return -EINVAL;

	spin_lock_irqsave(&v->ring_lock, flags);
	if (!v->ring_on) {
		ret = -ENODEV;
	} else if (au->offset != v->vbv_wr) {
		ret = -EINVAL;		/* the AU must start where ring_begin said */
	} else if (au->len > ve_ring_free(v->vbv_wr, v->vbv_rd, VE_RING_VBV) ||
		   !ve_ring_free(v->au_wr, v->au_rd, ALI_VE_RING_AU_COUNT) ||
		   nsc > ve_ring_free(v->sc_wr, v->sc_rd, ALI_VE_RING_SC_COUNT)) {
		ret = -ENOSPC;		/* nothing published */
	} else {
		struct ali_ve_au *rec = ve_ring_au(v->au_wr);

		ve_ring_inv(au->offset, au->len);
		*rec = *au;
		rec->sc_first = v->sc_wr;
		rec->sc_count = nsc;
		if (v->ring_discont) {
			rec->flags |= ALI_VE_AU_DISCONT;
			v->ring_discont = false;
		}
		for (i = 0; i < nsc; i++)
			*ve_ring_sc((v->sc_wr + i) % ALI_VE_RING_SC_COUNT) = sc[i];
		v->sc_wr = (v->sc_wr + nsc) % ALI_VE_RING_SC_COUNT;
		v->au_wr = (v->au_wr + 1) % ALI_VE_RING_AU_COUNT;
		v->vbv_wr = new_wr;
		ve_ring_mirror(v);
		wake_up_interruptible(&v->ring_wait);
	}
	spin_unlock_irqrestore(&v->ring_lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(ali_ve_ring_commit);

/* no consumer: nothing to count; with one, DISCONT goes on the next AU, POLLERR only for an overflow */
void ali_ve_ring_drop(unsigned int dmx, u32 dropped_pes, u32 cc_errors, bool overflow)
{
	struct ve_dev *v = ve_state;
	struct ali_ve_ring_ctl *ctl;
	unsigned long flags;

	if (dmx || !(dropped_pes || cc_errors || overflow))
		return;
	spin_lock_irqsave(&v->ring_lock, flags);
	if (v->ring_on) {
		ctl = ve_ring_ctl();
		ctl->dropped_pes += dropped_pes;
		ctl->cc_errors += cc_errors;
		v->ring_discont = true;
		if (overflow) {
			ctl->overflows++;
			v->ring_err = true;
			wake_up_interruptible(&v->ring_wait);
		}
	}
	spin_unlock_irqrestore(&v->ring_lock, flags);
}
EXPORT_SYMBOL_GPL(ali_ve_ring_drop);

static int __init ve_init(void)
{
	int ret;

	/* the rings: control page, AU ring and SC ring fit the META tail of the VBV region, page aligned mmap offsets */
	BUILD_BUG_ON(sizeof(struct ali_ve_ring_ctl) > 0x1000);
	BUILD_BUG_ON(VE_RING_AU & 0xFFF);
	BUILD_BUG_ON(VE_RING_SC & 0xFFF);
	BUILD_BUG_ON(VE_RING_SC & 7);
	BUILD_BUG_ON(VE_RING_END > ALI_VBV_SIZE);
	BUILD_BUG_ON(ALI_VE_RING_META > ALI_VBV_SIZE);
	BUILD_BUG_ON(VE_AVC_SCRATCH + ALI_VE_AVC_SCRATCH_SIZE > ALI_VBV_SIZE);

	ve_state = kzalloc(sizeof(*ve_state), GFP_KERNEL);
	if (!ve_state)
		return -ENOMEM;
	mutex_init(&ve_state->lock);
	init_waitqueue_head(&ve_state->wait);
	mutex_init(&ve_state->rlock);
	mutex_init(&ve_state->ring_dma);
	spin_lock_init(&ve_state->qlock);
	INIT_LIST_HEAD(&ve_state->queue);
	init_waitqueue_head(&ve_state->done_wait);
	spin_lock_init(&ve_state->ring_lock);
	init_waitqueue_head(&ve_state->ring_wait);
	ve_state->ve = ioremap(VE_PHYS, 0x200);
	ve_state->console = ioremap(VE_CONSOLE, 0x100);
	if (!ve_state->ve || !ve_state->console) {
		ret = -ENOMEM;
		goto unmap;
	}
	ve_state->wq = alloc_ordered_workqueue("ali-ve", 0);
	if (!ve_state->wq) {
		ret = -ENOMEM;
		goto unmap;
	}
	INIT_WORK(&ve_state->work, ve_work_fn);
	ret = request_irq(VE_IRQ, ve_irq, 0, "ali-ve", ve_state);
	if (ret)
		goto destroy_wq;
	ve_reset(ve_state);

	ret = alloc_chrdev_region(&ve_devno, 0, 1, "alive");
	if (ret)
		goto free_irq;
	cdev_init(&ve_state->cdev, &ve_fops);
	ve_state->cdev.owner = THIS_MODULE;
	ret = cdev_add(&ve_state->cdev, ve_devno, 1);
	if (ret)
		goto unreg_chrdev;
	ve_class = class_create(THIS_MODULE, "alive");
	if (IS_ERR(ve_class)) {
		ret = PTR_ERR(ve_class);
		goto del_cdev;
	}
	ve_state->dev = device_create(ve_class, NULL, ve_devno, NULL, "alive");
	if (IS_ERR(ve_state->dev)) {
		ret = PTR_ERR(ve_state->dev);
		goto del_class;
	}
	pr_info("alive: /dev/alive, VE at %08lx, IRQ %d\n", VE_PHYS, VE_IRQ);
	return 0;

del_class:
	class_destroy(ve_class);
del_cdev:
	cdev_del(&ve_state->cdev);
unreg_chrdev:
	unregister_chrdev_region(ve_devno, 1);
free_irq:
	free_irq(VE_IRQ, ve_state);
destroy_wq:
	destroy_workqueue(ve_state->wq);
unmap:
	iounmap(ve_state->console);
	iounmap(ve_state->ve);
	kfree(ve_state);
	return ret;
}

static void __exit ve_exit(void)
{
	device_destroy(ve_class, ve_devno);
	class_destroy(ve_class);
	cdev_del(&ve_state->cdev);
	unregister_chrdev_region(ve_devno, 1);
	ve_flush(ve_state);
	destroy_workqueue(ve_state->wq);
	free_irq(VE_IRQ, ve_state);
	ve_ring_flush(ve_state);
	ve_free(ve_state);
	iounmap(ve_state->console);
	iounmap(ve_state->ve);
	kfree(ve_state);
}

module_init(ve_init);
module_exit(ve_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ALi C3503D video engine (MPEG-2/AVC)");
