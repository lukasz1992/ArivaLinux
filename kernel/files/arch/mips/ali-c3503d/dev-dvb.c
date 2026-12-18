/*
 * ALi C3503D SoC: DVB blocks (S3505 demodulator, DMX0 + TSI + TSG + DSC, SGDMA1) and the video pool.
 * Addresses and IRQs are fixed by the SoC, not by the board.
 */
#include <linux/init.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/platform_data/ali-video-pool.h>

#include "ali.h"

/* DVB-S2 demod: internal S3505, byte registers 0x00..0x1BF, polled (no IRQ). */
static struct resource ali_nim_resources[] = {
	{
		.name	= "ali-s3505-reg",
		.start	= 0x1804C000,
		.end	= 0x1804C1FF,
		.flags	= IORESOURCE_MEM,
	},
};

/* DMX0 (ring, 48 PID filters, PCR), TSI routing and the TS generator */
static struct resource ali_dmx_resources[] = {
	{
		.name	= "dmx0",
		.start	= 0x18022000,
		.end	= 0x180223FF,
		.flags	= IORESOURCE_MEM,
	},
	{
		.name	= "tsi",
		.start	= 0x1801A000,
		.end	= 0x1801A01F,
		.flags	= IORESOURCE_MEM,
	},
	{
		.name	= "tsg",		/* TS generator: dvr0 playback through DMX0 */
		.start	= 0x18026000,
		.end	= 0x1802603F,
		.flags	= IORESOURCE_MEM,
	},
	{
		.name	= "dsc",		/* CSA descrambler (memory-to-memory DMA) */
		.start	= 0x18034000,
		.end	= 0x180340FF,
		.flags	= IORESOURCE_MEM,
	},
	DEFINE_RES_IRQ_NAMED(ALI_INTC_IRQ_BASE + 7, "dmx0"),	/* INTC bit 7: PCR, ring/FIFO overflow */
	DEFINE_RES_IRQ_NAMED(ALI_INTC_IRQ_BASE + 6, "tsg"),	/* INTC bit 6 */
};

/* SGDMA1: memory-to-memory DMA, start-code detection (polled; IRQ would be INTC bit 12) */
static struct resource ali_sgdma_resources[] = {
	DEFINE_RES_MEM(0x1800F000, 0xD0),
};

/* The decoder, DMX and GMA share one contiguous reserved block: no holes between buffers. */
void __init ali_reserve_video_pool(void)
{
	memblock_reserve(ALI_VIDEO_POOL_PHYS, ALI_VIDEO_POOL_SIZE);
	pr_info("ALI video pool: 0x%08lx + %lu KiB reserved as one block\n",
		ALI_VIDEO_POOL_PHYS, ALI_VIDEO_POOL_SIZE >> 10);
}

void __init ali_dvb_devices_init(void)
{
	ali_add("ali-s3505", -1, ali_nim_resources, ARRAY_SIZE(ali_nim_resources));
	ali_add("ali-dmx0", -1, ali_dmx_resources, ARRAY_SIZE(ali_dmx_resources));
	ali_add("ali-sgdma", -1, ali_sgdma_resources, ARRAY_SIZE(ali_sgdma_resources));
}
