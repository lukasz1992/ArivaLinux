/*
 * ALi C3503D SGDMA (phys 0x1800F000): memory-to-memory DMA, 8 channels with
 * a ring of 16-byte copy nodes each; channels 0..3 also detect MPEG start
 * codes (00 00 01 xx) in the copied data and log their addresses in a ring.
 * The vendor firmware copies video PES payload into the decoder's VBV with it
 * and reads picture/NAL boundaries from the start-code ring, or scans a
 * buffer the CPU already filled (dst = src, write disabled).
 *
 * Register use follows the vendor firmware's HAL sequences and the vendor reference code.
 * The video path polls, as the firmware does; the interrupt is not used.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/platform_data/ali-idle.h>
#include <linux/platform_data/ali-sgdma.h>

#define NCHANS		8
#define NSC		4		/* channels 0..3 detect start codes */
#define NODES		255		/* per channel; indices run mod NODES */
#define NODE_SIZE	16
#define SC_ENTRIES	0x1000		/* 4-byte entries */
#define MAX_NODE_LEN	0x100000	/* firmware splits copies at 1 MiB */
#define ADDR_MASK	0x0FFFFFFF	/* the engine reaches the low 256 MiB only */

#define R_NODE_BASE(c)	(0x00 + 4 * (c))	/* u32 phys, 16-byte aligned */
#define R_NODE_CNT(c)	(0x20 + (c))		/* u8 */
#define R_WR(c)		(0x28 + (c))		/* u8: next node to fill (kick) */
#define R_RD(c)		(0x30 + (c))		/* u8: hardware progress; idle when RD == WR */
#define R_41		0x41
#define R_42		0x42
#define R_IE		0x43			/* per-channel interrupt enable */
#define R_45		0x45
#define R_46		0x46
#define R_IST		0x47			/* per-channel interrupt status, W1C */
#define R_EN		0x48			/* channel enable bitmap */
#define R_PRIO		0x4A
#define R_START		0x4B			/* bit 0: strobe, self-clearing */
#define R_SC_EN		0x4C
#define R_EP3		0x4D			/* remove emulation-prevention bytes */
#define R_4E		0x4E
#define R_SC_INSIDE	0x4F
#define R_SC_BASE(c)	(0x60 + 4 * (c))	/* u32 phys */
#define R_SC_LEN(c)	(0x70 + 2 * (c))	/* u16, entries */
#define R_SC_RD(c)	(0x78 + 2 * (c))	/* u16, software */
#define R_SC_WR(c)	(0x80 + 2 * (c))	/* u16, hardware */
#define R_SC_LO(c)	(0x88 + 2 * (c))	/* u8 */
#define R_SC_HI(c)	(0x89 + 2 * (c))	/* u8 */
#define R_LAST_WR(c)	(0xB0 + 4 * (c))	/* u32 phys */
#define R_LATENCY	0xC0

#define NODE_SYNC	BIT(31)		/* interrupt after this node */
#define NODE_CONT	BIT(30)		/* not the first node since open: start-code state carries over */
#define NODE_NOWRITE	BIT(29)

#define SYS_CLK_GATE	0x18000064	/* bit 12: SGDMA1 clock gated (vendor reference) */

struct ali_sgdma_chan {
	struct ali_sgdma *sg;
	unsigned int idx;
	bool used, sc, started;
	u8 wr;				/* software copy of WR */
	u16 sc_rd;
	void *nodes;			/* cached allocation; accessed through KSEG1 */
	void __iomem *nodes_uc;
	u32 *sc_ring;
	void __iomem *sc_uc;
};

struct ali_sgdma {
	struct device *dev;
	void __iomem *regs;
	struct mutex lock;		/* channel allocation and shared bitmaps */
	bool strobed;
	struct ali_sgdma_chan ch[NCHANS];
};

static struct ali_sgdma *sgdma;


static void set_bit8(struct ali_sgdma *sg, unsigned int reg, unsigned int bit, bool on)
{
	u8 v = readb(sg->regs + reg);

	writeb(on ? v | BIT(bit) : v & ~BIT(bit), sg->regs + reg);
}

static void __iomem *uncached(void *p)
{
	return (void __iomem *)CKSEG1ADDR(virt_to_phys(p));
}

/* first open after close: firmware strobes R_START bit 0 and waits for it to clear */
static void sg_strobe(struct ali_sgdma *sg)
{
	int i;

	if (sg->strobed)
		return;
	writeb(readb(sg->regs + R_START) | 1, sg->regs + R_START);
	for (i = 0; i < 1000 && (readb(sg->regs + R_START) & 1); i++)
		udelay(1);
	if (readb(sg->regs + R_START) & 1)
		dev_warn(sg->dev, "start strobe did not clear\n");
	sg->strobed = true;
}

struct ali_sgdma_chan *ali_sgdma_open(unsigned int flags, const struct ali_sgdma_sc_range *sc)
{
	struct ali_sgdma *sg = sgdma;
	struct ali_sgdma_chan *ch = NULL;
	static const u8 order_plain[NCHANS] = { 4, 5, 6, 7, 0, 1, 2, 3 };
	bool want_sc = flags & ALI_SGDMA_SC;
	unsigned int i, c;

	if (!sg)
		return ERR_PTR(-EPROBE_DEFER);
	if (want_sc && !sc)
		return ERR_PTR(-EINVAL);
	mutex_lock(&sg->lock);
	for (i = 0; i < (want_sc ? NSC : NCHANS); i++) {
		c = want_sc ? i : order_plain[i];
		if (!sg->ch[c].used) {
			ch = &sg->ch[c];
			break;
		}
	}
	if (!ch) {
		mutex_unlock(&sg->lock);
		return ERR_PTR(-EBUSY);
	}
	c = ch->idx;
	ch->used = true;
	ch->sc = want_sc;
	ch->started = false;
	ch->wr = 0;
	writeb(0, sg->regs + R_WR(c));
	writeb(0, sg->regs + R_RD(c));		/* vendor A_SgdmaChHwEnable zeroes both */
	writel(virt_to_phys(ch->nodes) & ADDR_MASK & ~15, sg->regs + R_NODE_BASE(c));
	writeb(NODES, sg->regs + R_NODE_CNT(c));
	set_bit8(sg, R_EN, c, true);
	set_bit8(sg, R_PRIO, c, flags & ALI_SGDMA_PRIO_HIGH);
	if (want_sc) {
		ch->sc_rd = 0;
		writew(0, sg->regs + R_SC_RD(c));
		writew(SC_ENTRIES, sg->regs + R_SC_LEN(c));
		writeb(sc->lo, sg->regs + R_SC_LO(c));
		writeb(sc->hi, sg->regs + R_SC_HI(c));
		set_bit8(sg, R_SC_INSIDE, c, sc->inside);
		writel(virt_to_phys(ch->sc_ring) & ADDR_MASK & ~15, sg->regs + R_SC_BASE(c));
		set_bit8(sg, R_SC_EN, c, true);
	}
	set_bit8(sg, R_EP3, c, flags & ALI_SGDMA_REMOVE_EP3);
	sg_strobe(sg);
	mutex_unlock(&sg->lock);
	return ch;
}
EXPORT_SYMBOL_GPL(ali_sgdma_open);

void ali_sgdma_close(struct ali_sgdma_chan *ch)
{
	struct ali_sgdma *sg = ch->sg;
	unsigned int c = ch->idx;

	ali_sgdma_drain(ch);
	mutex_lock(&sg->lock);
	set_bit8(sg, R_EN, c, false);
	set_bit8(sg, R_IE, c, false);
	if (c < NSC) {
		set_bit8(sg, R_SC_EN, c, false);
		set_bit8(sg, R_4E, c, false);
	}
	set_bit8(sg, R_EP3, c, false);
	ch->used = false;
	/* firmware re-strobes after a close; do it only with no other channel running */
	if (!readb(sg->regs + R_EN))
		sg->strobed = false;
	mutex_unlock(&sg->lock);
}
EXPORT_SYMBOL_GPL(ali_sgdma_close);

static unsigned int nodes_free(struct ali_sgdma_chan *ch)
{
	unsigned int rd = readb(ch->sg->regs + R_RD(ch->idx));

	return (rd + NODES - ch->wr - 1) % NODES;
}

int ali_sgdma_copy(struct ali_sgdma_chan *ch, phys_addr_t dst, phys_addr_t src, size_t len,
		   unsigned int flags)
{
	struct ali_sgdma *sg = ch->sg;
	bool nowrite = flags & ALI_SGDMA_SCAN_ONLY;
	unsigned int need = DIV_ROUND_UP(len, MAX_NODE_LEN);

	if (!len)
		return 0;
	if (nowrite)
		dst = src;
	/* written so that it cannot wrap: src + len overflows for a len near the type's maximum */
	if (src > ADDR_MASK || dst > ADDR_MASK || len > ADDR_MASK + 1 - src || len > ADDR_MASK + 1 - dst)
		return -EINVAL;
	if (nodes_free(ch) < need)
		return -EAGAIN;
	dma_cache_wback((unsigned long)phys_to_virt(src), len);
	if (!nowrite)
		dma_cache_wback_inv((unsigned long)phys_to_virt(dst), len);
	while (len) {
		size_t n = min_t(size_t, len, MAX_NODE_LEN);
		void __iomem *node = ch->nodes_uc + ch->wr * NODE_SIZE;
		u32 w2 = (n - 1) | (ch->started ? NODE_CONT : 0) | (nowrite ? NODE_NOWRITE : 0);

		writel(src & ADDR_MASK, node + 0);
		writel(dst & ADDR_MASK, node + 4);
		writel(w2, node + 8);
		writel(0, node + 12);
		readl(node + 12);	/* firmware reads the node back before the kick (vendor reference writes it twice) */
		ch->started = true;
		ch->wr = (ch->wr + 1) % NODES;
		writeb(ch->wr, sg->regs + R_WR(ch->idx));
		src += n;
		dst += n;
		len -= n;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(ali_sgdma_copy);

int ali_sgdma_wait(struct ali_sgdma_chan *ch, unsigned int timeout_ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(timeout_ms) + 1;

	while (readb(ch->sg->regs + R_RD(ch->idx)) != ch->wr) {
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		ali_usleep_range_idle(20, 100);
	}
	return 0;
}
EXPORT_SYMBOL_GPL(ali_sgdma_wait);

/* Wait for the last copy however long it takes: on return the channel writes no memory.  For a destination that is given
 * back afterwards; giving it back under a running copy would corrupt its next user. */
void ali_sgdma_drain(struct ali_sgdma_chan *ch)
{
	unsigned int secs = 0;

	while (ali_sgdma_wait(ch, 1000))
		if (!(secs++ % 10))
			dev_err(ch->sg->dev, "channel %u: waiting for the copies to end (RD %u WR %u)\n", ch->idx,
				readb(ch->sg->regs + R_RD(ch->idx)), ch->wr);
}
EXPORT_SYMBOL_GPL(ali_sgdma_drain);

int ali_sgdma_get_sc(struct ali_sgdma_chan *ch, phys_addr_t *prefix, u8 *code)
{
	struct ali_sgdma *sg = ch->sg;
	u32 e;

	if (!ch->sc)
		return -EINVAL;
	if (ch->sc_rd == (readw(sg->regs + R_SC_WR(ch->idx)) % SC_ENTRIES))
		return -ENODATA;
	/* entry = address of the code byte, right after 00 00 01; upper bits may carry flags */
	e = readl(ch->sc_uc + 4 * ch->sc_rd) & ADDR_MASK;
	*code = readb((void __iomem *)CKSEG1ADDR(e));
	*prefix = e - 3;	/* may precede the buffer start when the prefix straddled a wrap */
	ch->sc_rd = (ch->sc_rd + 1) % SC_ENTRIES;
	writew(ch->sc_rd, sg->regs + R_SC_RD(ch->idx));
	return 0;
}
EXPORT_SYMBOL_GPL(ali_sgdma_get_sc);

/* the start-code ring is full: the engine has had no room for further entries, start codes may be lost */
bool ali_sgdma_sc_full(struct ali_sgdma_chan *ch)
{
	unsigned int wr;

	if (!ch->sc)
		return false;
	wr = readw(ch->sg->regs + R_SC_WR(ch->idx)) % SC_ENTRIES;
	return (wr + SC_ENTRIES - ch->sc_rd) % SC_ENTRIES >= SC_ENTRIES - 1;
}
EXPORT_SYMBOL_GPL(ali_sgdma_sc_full);

phys_addr_t ali_sgdma_last_wr(struct ali_sgdma_chan *ch)
{
	return readl(ch->sg->regs + R_LAST_WR(ch->idx)) & ADDR_MASK;
}
EXPORT_SYMBOL_GPL(ali_sgdma_last_wr);

/* --- init ------------------------------------------------------------------- */
static void sg_hw_init(struct ali_sgdma *sg)
{
	void __iomem *gate = ioremap(SYS_CLK_GATE, 4);
	unsigned long flags;

	if (gate) {
		local_irq_save(flags);
		writel(readl(gate) & ~BIT(12), gate);
		local_irq_restore(flags);
		iounmap(gate);
	}
	writeb(0, sg->regs + R_EN);
	writeb(0, sg->regs + R_42);
	writeb(0, sg->regs + R_IE);
	writeb(0, sg->regs + R_SC_EN);
	writeb(0, sg->regs + R_41);
	writeb(0, sg->regs + R_PRIO);
	writeb(0, sg->regs + R_EP3);
	writeb(0, sg->regs + R_4E);
	writeb(0xFF, sg->regs + R_46);
	writeb(0x0F, sg->regs + R_IST);
	writeb(0xF0, sg->regs + R_45);
	writel(0xFFFF, sg->regs + R_LATENCY);
}

static int ali_sgdma_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct ali_sgdma *sg;
	unsigned int c;

	sg = devm_kzalloc(&pdev->dev, sizeof(*sg), GFP_KERNEL);
	if (!sg)
		return -ENOMEM;
	sg->dev = &pdev->dev;
	mutex_init(&sg->lock);
	sg->regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(sg->regs))
		return PTR_ERR(sg->regs);
	for (c = 0; c < NCHANS; c++) {
		struct ali_sgdma_chan *ch = &sg->ch[c];

		ch->sg = sg;
		ch->idx = c;
		/* allocated once at boot: below 256 MiB, 16-byte aligned, used uncached */
		ch->nodes = (void *)devm_get_free_pages(&pdev->dev, GFP_KERNEL | __GFP_ZERO, 0);
		if (!ch->nodes)
			return -ENOMEM;
		dma_cache_wback_inv((unsigned long)ch->nodes, NODES * NODE_SIZE);
		ch->nodes_uc = uncached(ch->nodes);
		if (c >= NSC)
			continue;
		ch->sc_ring = (u32 *)devm_get_free_pages(&pdev->dev, GFP_KERNEL | __GFP_ZERO,
							 get_order(SC_ENTRIES * 4));
		if (!ch->sc_ring)
			return -ENOMEM;
		dma_cache_wback_inv((unsigned long)ch->sc_ring, SC_ENTRIES * 4);
		ch->sc_uc = uncached(ch->sc_ring);
	}
	sg_hw_init(sg);
	platform_set_drvdata(pdev, sg);
	sgdma = sg;
	dev_info(&pdev->dev, "SGDMA: %u channels (%u with start-code detection)\n", NCHANS, NSC);
	return 0;
}

static int ali_sgdma_remove(struct platform_device *pdev)
{
	struct ali_sgdma *sg = platform_get_drvdata(pdev);
	unsigned int c;

	/* the users (ali-dmx) hold channels and import the symbols: unloading waits for them; unbinding is off */
	for (c = 0; c < NCHANS; c++)
		if (sg->ch[c].used)
			dev_warn(&pdev->dev, "channel %u still open at remove\n", c);
	writeb(0, sg->regs + R_EN);
	writeb(0, sg->regs + R_SC_EN);
	sgdma = NULL;
	return 0;
}

static struct platform_driver ali_sgdma_driver = {
	.probe = ali_sgdma_probe,
	.remove = ali_sgdma_remove,
	.driver = { .name = "ali-sgdma", .suppress_bind_attrs = true },
};

module_platform_driver(ali_sgdma_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ALi C3503D SGDMA with MPEG start-code detection");
