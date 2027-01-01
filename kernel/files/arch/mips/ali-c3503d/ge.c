/*
 * ALi C3503D 2D engine, GE_M36F at 0x1800A000, interrupt INTC bit 4.  Only what the OSD needs: fills and copies of
 * 8 bpp (CLUT8) rectangles into the framebuffer, the copy optionally leaving out index 0.
 *
 * A command is one entry of the engine's HQ command list: the header 0x0201FFFF and 30 register values.  The layout
 * and the constant values are the ones the Ariva 54 firmware writes (traced in AliSimulator); the colour key is the
 * vendor's "pattern key before the palette".  Several commands go into one list and raise one interrupt.
 */
#include <linux/completion.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-ge.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/addrspace.h>
#include <asm/cacheflush.h>

#include "ali.h"

#define GE_BASE		0x1800A000UL
#define GE_CTRL		0x00
#define GE_CMD		0x04
#define GE_STATUS	0x08
#define GE_HQ_START	0x10
#define GE_HQ_END	0x14

#define GE_CTRL_INIT	0x001E0000
#define GE_CTRL_GO	0x80000000
#define GE_CMD_HQ	2
#define GE_ST_HQ	0x01

#define GE_WORDS	31
#define GE_LIST_HDR	0x0201FFFF	/* load all 17 register groups, run */
#define GE_IRQ		(ALI_INTC_IRQ_BASE + 4)

#define GE_PF_CLUT8	0x0000C000
#define GE_PF_SUBLE	0x00400000	/* as the firmware sets on source and pattern formats */
#define GE_PHYS_END	0x04000000UL	/* 64 MiB of RAM */

static DEFINE_MUTEX(ge_lock);
static DECLARE_COMPLETION(ge_done);
static void __iomem *ge_regs;
static u32 *ge_list;
static bool ge_broken;

static irqreturn_t ge_irq(int irq, void *data)
{
	u32 st = readl(ge_regs + GE_STATUS);

	if (!st)
		return IRQ_NONE;
	writel(st, ge_regs + GE_STATUS);
	if (st & GE_ST_HQ)
		complete(&ge_done);
	return IRQ_HANDLED;
}

/* ge_lock held */
static int ge_init(void)
{
	static const struct { u16 reg; u32 val; } init[] = {
		{ 0xA0, 0x01234567 }, { 0xA4, 0x89ABCDEF }, { 0x84, 0xFF }, { 0x38, 1 }, { 0x48, 1 },
		{ 0x54, 1 }, { 0x64, 0x1C }, { 0x9C, 1 }, { GE_CTRL, GE_CTRL_INIT }, { 0xF0, 0x08000000 },
	};
	unsigned int i;
	int ret;

	if (ge_regs)
		return 0;
	ge_list = kmalloc(ALI_GE_MAX * GE_WORDS * 4, GFP_KERNEL);
	if (!ge_list)
		return -ENOMEM;
	ge_regs = ioremap(GE_BASE, 0x100);
	if (!ge_regs) {
		kfree(ge_list);
		return -ENOMEM;
	}
	for (i = 0; i < ARRAY_SIZE(init); i++)
		writel(init[i].val, ge_regs + init[i].reg);
	writel(readl(ge_regs + GE_STATUS), ge_regs + GE_STATUS);
	ret = request_irq(GE_IRQ, ge_irq, 0, "ali-ge", NULL);
	if (ret) {
		iounmap(ge_regs);
		kfree(ge_list);
		ge_regs = NULL;
	}
	return ret;
}

/* the source of a blit from memory: check it and write the cache back; returns its physical address */
static int ge_source(const struct ali_ge_cmd *c, u32 *phys)
{
	unsigned long addr = c->src;
	u32 first, len, pa;

	if (!c->spitch || c->spitch > 0xFFF || c->sx + c->w > c->spitch || c->sy + c->h > 0xFFF)
		return -EINVAL;
	if (addr < CKSEG0 || addr >= CKSEG0 + 0x40000000UL)	/* KSEG0 / KSEG1: what a no-MMU program has */
		return -EFAULT;
	pa = CPHYSADDR(addr);
	first = c->sy * c->spitch + c->sx;
	len = (c->h - 1) * c->spitch + c->w;
	if (pa >= GE_PHYS_END || first + len > GE_PHYS_END - pa)
		return -EFAULT;
	if (addr < CKSEG1)
		dma_cache_wback_inv(addr + first, len);
	*phys = pa;
	return 0;
}

static int ge_build(const struct ali_ge_dst *dst, const struct ali_ge_cmd *c, u32 *w)
{
	u32 pf = GE_PF_CLUT8 | dst->width, xy = c->y << 16 | c->x, wh = c->h << 16 | c->w;
	int ret;

	if (!c->w || !c->h || c->x + c->w > dst->width || c->y + c->h > dst->height)
		return -EINVAL;
	memset(w, 0, GE_WORDS * 4);
	w[0] = GE_LIST_HDR;
	w[2] = dst->phys;
	w[3] = pf;
	w[4] = dst->phys;
	w[5] = GE_PF_SUBLE | pf;
	w[9] = GE_PF_SUBLE | 0x1C;
	w[16] = xy;
	w[17] = wh;
	w[28] = 0xFF;				/* global alpha */
	w[29] = 0x01234567;			/* dither seeds */
	w[30] = 0x89ABCDEF;

	switch (c->op) {
	case ALI_GE_FILL:
		if (c->color > 0xFF)
			return -EINVAL;
		w[1] = 0x00200400;		/* fill with the draw colour, ROP pattern bypass */
		w[7] = GE_PF_SUBLE | 1;
		w[12] = c->color;
		w[13] = 0x200C;
		return 0;
	case ALI_GE_BLIT:
		w[1] = 0x00200008;		/* bitmap pattern, ROP pattern bypass */
		if (c->src) {
			ret = ge_source(c, &w[6]);
			if (ret)
				return ret;
			w[7] = GE_PF_SUBLE | GE_PF_CLUT8 | c->spitch;
		} else {
			if (c->sx + c->w > dst->width || c->sy + c->h > dst->height)
				return -EINVAL;
			w[6] = dst->phys;
			w[7] = GE_PF_SUBLE | pf;
		}
		w[13] = 0x3801;
		w[18] = xy;			/* (source = destination: not read with this ROP) */
		w[19] = c->sy << 16 | c->sx;
		w[20] = wh;
		if (c->flags & ALI_GE_KEY) {
			/* colour key: PTN pixels in the range w[14]..w[15] (0..0, index 0) are not written.  +0x84
			 * b30-31: key on the pattern, b24-25: match "in range" for the channel that carries the
			 * CLUT8 index.  With every channel left at "always" (0) each pixel matches and nothing at
			 * all is written (measured on the chip) */
			w[1] |= 1 << 20;
			w[28] |= 2U << 30 | 1 << 24;
		}
		return 0;
	}
	return -EINVAL;
}

int ali_ge_run(const struct ali_ge_dst *dst, const struct ali_ge_run __user *arg)
{
	const struct ali_ge_cmd __user *ucmds;
	struct ali_ge_run run;
	struct ali_ge_cmd c;
	unsigned int i, n;
	u32 start;
	int ret;

	if (copy_from_user(&run, arg, sizeof(run)))
		return -EFAULT;
	n = run.count;
	if (!n || n > ALI_GE_MAX)
		return -EINVAL;
	ucmds = (const void __user *)(unsigned long)run.cmds;

	mutex_lock(&ge_lock);
	ret = ge_broken ? -EIO : ge_init();
	if (ret)
		goto out;
	for (i = 0; i < n; i++) {
		if (copy_from_user(&c, &ucmds[i], sizeof(c))) {
			ret = -EFAULT;
			goto out;
		}
		ret = ge_build(dst, &c, ge_list + i * GE_WORDS);
		if (ret)
			goto out;
	}
	dma_cache_wback_inv((unsigned long)ge_list, n * GE_WORDS * 4);
	reinit_completion(&ge_done);
	start = CPHYSADDR(ge_list);
	writel(GE_CTRL_GO | GE_CTRL_INIT, ge_regs + GE_CTRL);
	writel(start, ge_regs + GE_HQ_START);
	writel(start + (n * GE_WORDS - 1) * 4, ge_regs + GE_HQ_END);
	writel(GE_CMD_HQ, ge_regs + GE_CMD);
	if (!wait_for_completion_timeout(&ge_done, msecs_to_jiffies(500))) {
		pr_err("ali-ge: no interrupt, status %08x; engine given up\n", readl(ge_regs + GE_STATUS));
		ge_broken = true;
		ret = -EIO;
	}
out:
	mutex_unlock(&ge_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(ali_ge_run);
