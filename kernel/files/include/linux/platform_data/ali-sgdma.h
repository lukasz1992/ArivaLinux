/*
 * ALi C3503D SGDMA: memory-to-memory scatter/gather DMA with hardware MPEG
 * start-code detection (vendor firmware DMA API: open, copy, get start code).
 */
#ifndef __ALI_SGDMA_H
#define __ALI_SGDMA_H

#include <linux/types.h>

struct ali_sgdma_chan;

/* open flags */
#define ALI_SGDMA_SC		0x02	/* start-code detection (channels 0..3) */
#define ALI_SGDMA_REMOVE_EP3	0x80	/* drop H.264/HEVC emulation-prevention 0x03 bytes */
#define ALI_SGDMA_PRIO_HIGH	0x10000

/* copy flags */
#define ALI_SGDMA_SCAN_ONLY	0x20	/* detect start codes, write nothing (dst = src) */

/*
 * Reported start codes (the byte after 00 00 01): inside ? [lo..hi] :
 * [0..lo) + (hi..0xFF]. Firmware: MPEG-2 {2, 0xB1, 0} (no slices),
 * H.264/HEVC {0, 0xFF, 1}, VC-1 {9, 0x20, 1}.
 */
struct ali_sgdma_sc_range {
	u8 lo, hi;
	bool inside;
};

struct ali_sgdma_chan *ali_sgdma_open(unsigned int flags, const struct ali_sgdma_sc_range *sc);
void ali_sgdma_close(struct ali_sgdma_chan *ch);
/* queue a copy of physical memory (< 256 MiB); -EAGAIN when the node ring is full */
int ali_sgdma_copy(struct ali_sgdma_chan *ch, phys_addr_t dst, phys_addr_t src, size_t len,
		   unsigned int flags);
/* wait until every queued node is done (process context) */
int ali_sgdma_wait(struct ali_sgdma_chan *ch, unsigned int timeout_ms);
/* the same without a limit: before the destination memory is given back */
void ali_sgdma_drain(struct ali_sgdma_chan *ch);
/* pop one start code: physical address of its 00 00 01 prefix and its value; -ENODATA if none */
int ali_sgdma_get_sc(struct ali_sgdma_chan *ch, phys_addr_t *prefix, u8 *code);
/* physical address just past the last byte written (with ALI_SGDMA_REMOVE_EP3: the real length) */
phys_addr_t ali_sgdma_last_wr(struct ali_sgdma_chan *ch);
bool ali_sgdma_sc_full(struct ali_sgdma_chan *ch);

#endif
