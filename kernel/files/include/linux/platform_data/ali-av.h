/*
 * ALi C3503D A/V pipeline: the in-kernel interfaces between ali-dmx (demux, STC, decoder feed), ali-ve
 * (/dev/alive: decoder, VBV/AU/SC rings) and ali-vpo (/dev/alivpo: video layer).  Userspace sees
 * include/uapi/linux/ali-ve.h and ali-vpo.h.
 */
#ifndef __LINUX_PLATFORM_DATA_ALI_AV_H
#define __LINUX_PLATFORM_DATA_ALI_AV_H

#include <linux/errno.h>
#include <linux/types.h>
#include <uapi/linux/ali-ve.h>

/* ---- ali-dmx -------------------------------------------------------------------------------------------- */
#if IS_ENABLED(CONFIG_ALI_DMX)
/* the demux STC (PCR + elapsed time), 90 kHz, 33 bits; -EAGAIN before the first PCR, -ENODEV no demux.
 * Any context (takes a spinlock with interrupts off). */
int ali_dmx_read_stc(unsigned int dmx, u64 *stc);
#else
static inline int ali_dmx_read_stc(unsigned int dmx, u64 *stc) { return -ENODEV; }
#endif

/* ---- ali-vpo -------------------------------------------------------------------------------------------- */
#if IS_ENABLED(CONFIG_ALI_VPO)
/* frame slots queued, shown or not yet handed back by the video layer (bit = slot).  Any context. */
u32 ali_vpo_busy_slots(void);
#else
static inline u32 ali_vpo_busy_slots(void) { return 0; }
#endif

/* ---- ali-ve decoder rings (producer: ali-dmx decoder feed, consumer: /dev/alive ALI_VE_IOCRING) ---------
 *
 * The rings live in the pool's VBV region: the VBV ring is its first ALI_VE_RING_VBV_SIZE bytes, the AU ring,
 * the SC ring and the control page (struct ali_ve_ring_ctl) are in the last ALI_VE_RING_META bytes.
 * The producer runs in the demux pump thread (process context, may sleep briefly).
 */
#define ALI_VE_RING_META	0x30000UL	/* 192 KiB at the end of ALI_VBV_SIZE: ctl, AU, SC rings, then the AVC scratch */
#define ALI_VE_AVC_SCRATCH_SIZE	0x10000UL	/* VE+0x54 scratch (OEM size), after the SC ring */
#define ALI_VE_RING_AU_COUNT	1024		/* struct ali_ve_au, 40 KiB */
#define ALI_VE_RING_SC_COUNT	8192		/* struct ali_ve_sc, 64 KiB */
/* layout inside the META area: ctl page at +0, AU ring at +0x1000, SC ring at +0x1000 + 1024 * 40 (8-aligned) */

struct ali_ve_ring_space {
	void *vbv;			/* kernel address of the VBV ring (cached; the SGDMA writes it: the producer
					 * invalidates / the consumer reads after the SGDMA finished) */
	phys_addr_t vbv_phys;
	u32 size;			/* ring size, bytes */
	u32 wr;				/* where the next AU starts */
	u32 free;			/* bytes that may be written from wr on (wrapping), keeping one byte gap */
	u32 au_free, sc_free;		/* free records */
};

#if IS_ENABLED(CONFIG_ALI_VE)
/* around the copies into the VBV ring: see ali-ve.c */
bool ali_ve_ring_dma_begin(unsigned int dmx, u32 *gen);
void ali_ve_ring_dma_end(unsigned int dmx);
/* 0 and the current space when a consumer is attached to demux dmx (ALI_VE_IOCRING), else -ENODEV */
int ali_ve_ring_begin(unsigned int dmx, struct ali_ve_ring_space *s);
/*
 * Publish one AU whose bytes are already in the VBV ring at au->offset .. +au->len (wrapping), with its start
 * codes (offsets in the VBV ring); new_wr = the VBV write index after it.  sc may be NULL with nsc 0.
 * Wakes the consumer (POLLPRI).  -ENOSPC if the AU or SC ring is full (nothing published).
 */
int ali_ve_ring_commit(unsigned int dmx, const struct ali_ve_au *au, const struct ali_ve_sc *sc,
		       unsigned int nsc, u32 new_wr);
/* data was dropped (ring full / CC error): counters in the control page, POLLERR once */
void ali_ve_ring_drop(unsigned int dmx, u32 dropped_pes, u32 cc_errors, bool overflow);
#else
static inline bool ali_ve_ring_dma_begin(unsigned int dmx, u32 *gen) { return false; }
static inline void ali_ve_ring_dma_end(unsigned int dmx) { }
static inline int ali_ve_ring_begin(unsigned int dmx, struct ali_ve_ring_space *s) { return -ENODEV; }
static inline int ali_ve_ring_commit(unsigned int dmx, const struct ali_ve_au *au, const struct ali_ve_sc *sc,
				     unsigned int nsc, u32 new_wr) { return -ENODEV; }
static inline void ali_ve_ring_drop(unsigned int dmx, u32 dropped_pes, u32 cc_errors, bool overflow) { }
#endif

#endif
