/*
 * ALi C3503D DMX0: TS ring, 48 hardware PID filters, PCR capture and the
 * standard DVB demux/dvr devices (/dev/dvb/adapter0/demux0, dvr0).
 *
 * Live TS: demod -> TSI input (board description) -> TS_A -> DMX0. Playback: writing to dvr0
 * (opened O_WRONLY) feeds the TS generator (TSG), which TSI then routes to
 * DMX0 instead of the demod, so recorded streams pass the same hardware
 * filters. The ring lives in the boot-time reserved video pool.
 *
 * CSA: the DSC block is a memory-to-memory DMA engine, not part of the TS
 * path. With control words set through ca0 (CA_SET_DESCR / CA_SET_PID, as
 * oscam does) the pump thread copies ring packets to a bounce buffer, lets
 * DSC descramble them into a second one and filters the result, like the
 * vendor firmware's DMX task.
 *
 * Register use follows the vendor firmware (DMX "M37" variant, chip 0x10051).
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-idle.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/dvb/ca.h>

#include "dvbdev.h"
#include <linux/platform_data/ali-av.h>
#include <linux/platform_data/ali-dvb.h>
#include <linux/platform_data/ali-sgdma.h>
#include <linux/platform_data/ali-video-pool.h>
#include "dvb_demux.h"
#include "dmxdev.h"

#define TSI_PHYS	0x1801A000UL
#define TSI_SIZE	0x20
#define PACKETS		8192U		/* DMX_HW_WR is 13 bits (0x1FFF): 8192 is the hardware maximum */
#define TS_PACKET	188U
#define RING_SIZE	(PACKETS * TS_PACKET)
#define NFILTERS	48		/* hardware PID filters */
#define NFEEDS		48		/* simultaneous feeds (one demux0 open each), as many as the HW filters; 4.3 KB each */
#define POLL		20000
/* packets per dvb_demux call: dvb_dmx_swfilter_packets runs with interrupts off for the whole batch, and a long
 * window delays the TSG done interrupt (a gap in file playback) and can overrun the UART receive FIFO */
#define BATCH		64U

/* CTRL is written byte-wise (+00 mode, +01 sync byte, +02 sync mode): a 32-bit store would wipe the sync byte */
#define DMX_CTRL	0x00		/* u8 */
#define CTRL_DROP_ERR	0x02
#define CTRL_BYPASS	0x04		/* every packet to the ring */
#define CTRL_TS_IN	0x20
#define CTRL_PCR	0x80		/* PCR capture on the filter in DMX_PCR_FLT */
#define DMX_CTRL_SYNC	0x01
#define DMX_CTRL_2	0x02
#define DMX_CTRL_RESET	0x01000000U	/* in the 32-bit word, self-clearing */
#define DMX_PCR		0x30		/* u32: PCR base bits 32..1 */
#define DMX_PCR_LSB	0x34		/* bit 0: PCR base bit 0 */
#define DMX_PCR_FLT	0x36		/* u8: hardware filter carrying the PCR */
#define DMX_FLT_EN	0x40		/* u8 bitmaps, one bit per filter */
#define DMX_FLT_EN2	0x50
#define DMX_FLT_IDX	0x60		/* u8: filter index */
#define DMX_FLT_CMD	0x62		/* u8: 2 = load, cleared by hardware */
#define DMX_FLT_VALUE	0x64		/* (pid >> 8) & 0x1F | (pid & 0xFF) << 8 */
#define DMX_FLT_MASK	0x68
#define DMX_BUF_MODE	0xB0
#define DMX_BUF_BASE	0xC0
#define DMX_BUF_LEN	0x140		/* u16, packets */
#define DMX_BUF_TH	0x142		/* u16 */
#define DMX_HW_WR	0x1C0		/* u16 per channel (stride 4); channel 0 = united ring */
#define DMX_SW_RD	0x1C2
#define DMX_TH_IE	0x300
#define DMX_OVF_IE	0x320		/* ring full: hardware stops writing and drops */
#define DMX_OVF_ST	0x330		/* W1C */
#define DMX_FIFO_IE	0x340		/* DMA FIFO overflow: needs a reset */
#define DMX_FIFO_ST	0x344		/* W1C */
#define DMX_PCR_IE	0x350
#define DMX_PCR_ST	0x354		/* W1C */

/* TSI routing */
#define TSI_ATTR(input)	(input)		/* input attribute: 0x83 = on, SYNC/VALID active high */
#define TSI_TS_A	0x08		/* low nibble: source of TS_A (an input number) */
#define TSI_TS_B	0x09
#define TSI_DMX_SEL	0x0B		/* bit 0: DMX0 <- TS_B */
#define TSI_SRC_TSG	2

/* TS generator, phys 0x18026000 */
#define TSG_ADDR	0x00		/* u32: phys & 0x3FFFFFF0 | 1 (ready) */
#define TSG_LEN		0x08		/* u16: length / 16 */
#define TSG_CMD		0x0C		/* u8: 1 start, 3 next buffer, 2 stop */
#define TSG_SYNC	0x20
#define TSG_CLK		0x24		/* u8 clock divider; +0x25 mode */
#define TSG_IE		0x28		/* 0x80 transfer done, 0x10 sync error */
#define TSG_ST		0x29		/* W1C */
#define TSG_CHUNK_PKTS	64		/* 12032 B: a multiple of 188, 16 and 752 */
#define TSG_CHUNK	(TSG_CHUNK_PKTS * TS_PACKET)
#define TSG_NCHUNKS	8

/* Rate cap of file playback (dvr0 -> TSG): about 396 Mbit/s / tsg_div, measured with tools/diag/tsgbench (null
 * packets from RAM, 2026-12-16): 24 = 16.5, 16 = 24.8, 12 = 32.9, 8 = 49.2, 6 = 65.5, 4 = 97.9, 2 = 192 Mbit/s.
 * Playback is paced by the decoder's clock, not by the TSG: the divider only has to leave room above the stream.
 * With TSG_PAD packets of every 64 being null, the data rate cap is 3/4 of that (49 Mbit/s at 6). */
static int tsg_div = 6;
module_param(tsg_div, int, 0644);
MODULE_PARM_DESC(tsg_div, "TSG output clock divider: rate cap of file playback, about 396 Mbit/s / tsg_div");

/* Every data chunk starts and ends with TSG_PAD null packets, as the vendor firmware and the old SDK do: without
 * them the TSG lost a packet at the data <-> null chunk transitions (ts_cc_errors, measured on a low-bitrate
 * stream: 5 lost in 6 plays without, 0 with). */
#define TSG_PAD		8

struct hw_flt {
	u16 pid;
	u16 users;		/* feeds sharing this PID; 0 = free */
};

struct ali_tsg {
	void __iomem *regs;
	int irq;
	u8 *chunk[TSG_NCHUNKS];
	unsigned int head, tail;	/* chunks submitted / completed (free-running) */
	unsigned int fill;		/* data bytes in chunk[head % N] being filled */
	unsigned int off, cap;		/* where the data of that chunk starts, how much it takes (TSG_PAD) */
	u8 st_or;			/* every TSG status bit seen */
	bool running;
	bool null_active;		/* the transfer in progress is the null chunk (keepalive) */
	u8 *null_chunk;
	unsigned long starts, nulls;	/* starts from idle (cmd 1), null chunks sent */
	unsigned long st_sync;		/* done interrupts with the sync error bit (0x10) */
	unsigned long stall_lost;	/* chunks dropped by a stall restart (ali_dmx_write) */
	spinlock_t lock;
	wait_queue_head_t wq;
	struct mutex wlock;		/* writers */
};

/* DSC (descrambler), phys 0x18034000; layout from the vendor reference DSC register block */
#define DSC_CFG		0x00		/* [19:16] stream id, [28] set at init */
#define DSC_PID_CTL	0x04		/* [13:8] PID RAM index, [0] write */
#define DSC_PID_A	0x08
#define DSC_KEY_CTL	0x10		/* [14:8] key slot, [0] write, [16] even half, [17] odd half, [25:24] 0 = key RAM */
#define DSC_KEY_ODD	0x14		/* +14, +18 */
#define DSC_KEY_EVEN	0x1C		/* +1C, +20 */
#define DSC_PID_C	0x34
#define DSC_PID_B	0x38
#define DSC_CONF	0x40
#define DSC_SEQ		0x50
#define DSC_AUX_CTL	0x54		/* per-entry state RAM, cleared when an entry is written */
#define DSC_SRC		0x80
#define DSC_DST		0x84
#define DSC_LEN		0x88		/* TS mode: packets, must be even */
#define DSC_DMA		0x90
#define DMA_IE		0x3000
#define DMA_START	BIT(16)
#define DMA_CSA		0x60000
#define DMA_TS		BIT(24)
#define DSC_ST		0x94		/* bit 4 done, bits 0/5 error, W1C; bit 8 busy */
#define DSC_CMDQ_CFG	0xD8		/* [16] command queue on (left on by the boot loader) */
#define DSC_PIDS	64
#define DSC_KEYS	64		/* ca descramblers = key slots */
#define DSC_PKTS	128		/* packets per DMA */
#define DSC_STREAM	0		/* stream id = DMX index */
#define SYS_RESET	0x18000084	/* bit 16: DSC */

struct ali_dsc {
	void __iomem *regs, *rst;
	struct dvb_device *cadev;
	struct mutex lock;		/* PID/key RAM and DMA */
	s16 pid[DSC_PIDS];		/* -1 = free */
	u8 key[DSC_PIDS];
	u8 cw[DSC_KEYS][2][8];		/* even, odd: replayed after a reset */
	DECLARE_BITMAP(cw_set, 2 * DSC_KEYS);	/* bit 2*k + parity */
	unsigned int npids;
	u8 *src, *dst;
	unsigned long dmas, errors;
	unsigned int fails;		/* consecutive DMA failures */
	bool broken;			/* too many: pass packets through scrambled */
};

/*
 * Decoder feed (DMX_OUT_DECODER, DMX_PES_VIDEO0): the payload of the video PES goes from the TS ring (or the DSC
 * output) straight into the VBV ring of ali-ve with the SGDMA, which also logs the start codes.  One AU = one PES.
 * An AU never wraps: when it would cross the ring end it is moved to offset 0 (SGDMA, ring to ring) and the gap is
 * published as an ALI_VE_AU_PAD record, so the decoders always see contiguous pictures.
 */
#define VF_MAX_SC	512		/* start codes kept per AU (1080 MPEG-2: 68 slices + headers) */
#define VF_GUARD	256		/* bytes kept free before the ring end */

struct vfeed {
	struct dvb_demux_feed *feed;	/* NULL = off */
	struct ali_sgdma_chan *ch;
	u16 pid;
	bool cc_valid, in_au;
	bool sc_full;			/* the start-code ring overflowed during this AU: its list is incomplete */
	u8 cc;
	u32 gen;			/* the ring in_au belongs to (ali_ve_ring_dma_begin) */
	u32 size;			/* VBV ring size, from ali_ve_ring_begin */
	phys_addr_t vbv_phys;
	u32 start, pos;			/* AU being received: [start, pos), pos <= size - VF_GUARD */
	u32 room;			/* bytes the consumer left free from start (last ali_ve_ring_begin) */
	u32 flags;
	u64 pts, dts;
	unsigned int nsc;
	struct ali_ve_sc sc[VF_MAX_SC];	/* part of the device (probe): no allocation per feed start */
	u32 lost_pes, cc_errors;	/* not yet reported to ali-ve */
	unsigned long aus, pads, moves, drops, sc_lost, dma_errors;
};

struct ali_dmx {
	struct dvb_adapter *adapter;
	struct dvb_demux demux;
	struct dmxdev dmxdev;
	struct dmx_frontend fe_hw, fe_mem;
	int (*connect_frontend)(struct dmx_demux *, struct dmx_frontend *);
	struct device *dev;
	void __iomem *regs, *tsi;
	int irq;
	void *ring;
	phys_addr_t ring_phys;
	struct task_struct *thread;
	struct mutex lock;	/* hardware filters, CTRL, reset */
	struct hw_flt flt[NFILTERS];
	struct dvb_demux_feed *spill[NFEEDS];	/* feeds served by BYPASS: no free HW filter */
	unsigned int full_ts;	/* feeds asking for PID 0x2000 */
	int pcr_flt;		/* hardware filter used for PCR, -1 = off */
	unsigned int pcr_users;	/* PCR feeds on pcr_flt: capture goes off with the last one */
	u16 pcr_pid;
	unsigned int rd;
	unsigned int wr_seen;	/* DMX_HW_WR at the last look, and when it last moved (hw_done) */
	unsigned long wr_moved;
	int ts_src;		/* TSI input feeding DMX0: demod_src or TSI_SRC_TSG */
	int demod_src;		/* TSI input of the demodulator */
	bool drop_null;		/* BYPASS and nobody asked for PID 0x1FFF: the pump drops null packets in playback */
	/* set by the interrupt, handled by the thread */
	unsigned long events;
#define EV_RING_OVF	0
#define EV_FIFO_OVF	1
	/* last captured PCR (90 kHz) and when */
	spinlock_t pcr_lock;
	u64 pcr;
	ktime_t pcr_time;
	bool pcr_valid;
	struct ali_tsg tsg;
	struct ali_dsc *dsc;
	struct vfeed vf;		/* under lock */
	unsigned long sync_errors, ring_overflows, fifo_overflows, resets;
	unsigned long ts_cc_errors;		/* every PID the hardware passes on (tracing the input path) */
	u8 ts_cc[8192];				/* last CC + 0x10 per PID, 0 = not seen */
};

static struct ali_dmx *dmx_state;

static void vfeed_lost(struct ali_dmx *d);

static unsigned int hw_wr(struct ali_dmx *d)
{
	return readw(d->regs + DMX_HW_WR) & 0x1FFF & (PACKETS - 1);
}

/*
 * The last packet the hardware wrote: DMX_HW_WR can move on before the packet's data is in memory (seen as a packet
 * with the content of the ring's previous lap, about once per 100k packets), so the pump stays one packet behind.
 * The input does stop at times: the hardware filters drop the TSG's null packets, playback ends, the signal goes.
 * Once DMX_HW_WR has stood still for more than 4 ms the last packet is surely in memory and the pump takes it too,
 * so neither the last packet of a section nor the disconnect wait hangs on input that never comes.
 * Called by the pump with d->lock held.
 */
static unsigned int hw_done(struct ali_dmx *d)
{
	unsigned int wr = hw_wr(d);

	if (wr != d->wr_seen) {
		d->wr_seen = wr;
		d->wr_moved = jiffies;
	} else if (time_after(jiffies, d->wr_moved + msecs_to_jiffies(4))) {
		return wr;
	}
	return wr == d->rd ? wr : (wr - 1) & (PACKETS - 1);
}

static void sw_rd(struct ali_dmx *d, unsigned int idx)
{
	writew((u16)idx, d->regs + DMX_SW_RD);
}

/* CTRL bits are changed in process context only; the interrupt never writes CTRL */
static void dmx_ctrl(struct ali_dmx *d, u8 clear, u8 set)
{
	u8 old = readb(d->regs + DMX_CTRL), v = (old & ~clear) | set;

	if (v != old)		/* a rewrite of the same value may resynchronise the input (and lose a packet) */
		writeb(v, d->regs + DMX_CTRL);
}

/* --- hardware PID filters ----------------------------------- */
static void flt_enable(struct ali_dmx *d, int idx, bool on)
{
	void __iomem *r = d->regs + DMX_FLT_EN + idx / 8;
	u8 bit = 1U << (idx % 8);

	writeb(on ? readb(r) | bit : readb(r) & ~bit, r);
}

static int flt_load(struct ali_dmx *d, int idx, u16 pid)
{
	int tries;

	flt_enable(d, idx, false);
	writel(((pid >> 8) & 0x1F) | (pid & 0xFF) << 8, d->regs + DMX_FLT_VALUE);
	writel(0, d->regs + DMX_FLT_MASK);
	writeb(idx & 0x3F, d->regs + DMX_FLT_IDX);
	writeb(2, d->regs + DMX_FLT_CMD);
	for (tries = 0; tries < POLL; tries++)
		if (!(readb(d->regs + DMX_FLT_CMD) & 2))
			break;
	if (tries == POLL)
		return -ETIMEDOUT;
	flt_enable(d, idx, true);
	return 0;
}

static int flt_find(struct ali_dmx *d, u16 pid)
{
	int i;

	for (i = 0; i < NFILTERS; i++)
		if (d->flt[i].users && d->flt[i].pid == pid)
			return i;
	return -1;
}

/*
 * BYPASS sends every packet to the ring; dvb_demux filters in software.  In file playback the TSG fills every gap
 * with null packets (keepalive, up to the TSG rate, about 65 Mbit/s), which BYPASS would hand to dvb_demux and to
 * a full-TS dvr reader: drop_null lets the pump discard them, unless a feed asked for PID 0x1FFF itself.
 */
static void update_bypass(struct ali_dmx *d)
{
	unsigned int i, spilled = 0;
	bool null_wanted = flt_find(d, 0x1FFF) >= 0;

	for (i = 0; i < NFEEDS; i++) {
		spilled += d->spill[i] != NULL;
		if (d->spill[i] && d->spill[i]->pid == 0x1FFF)
			null_wanted = true;
	}
	d->drop_null = (d->full_ts || spilled) && !null_wanted;
	dmx_ctrl(d, CTRL_BYPASS, d->full_ts || spilled ? CTRL_BYPASS : 0);
}

/* PCR capture: filter index, interrupt, CTRL bit 7 */
static void pcr_apply(struct ali_dmx *d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->pcr_lock, flags);
	d->pcr_valid = false;
	spin_unlock_irqrestore(&d->pcr_lock, flags);
	if (d->pcr_flt < 0) {
		dmx_ctrl(d, CTRL_PCR, 0);
		writeb(0, d->regs + DMX_PCR_IE);
		return;
	}
	writeb(d->pcr_flt, d->regs + DMX_PCR_FLT);
	writeb(1, d->regs + DMX_PCR_IE);
	dmx_ctrl(d, 0, CTRL_PCR);
}

/* --- DMX0 setup, firmware boot order (reset) ------------------ */
static void dmx_hw_init(struct ali_dmx *d)
{
	int i;

	writel(0, d->regs + DMX_FLT_EN);
	writel(0, d->regs + DMX_FLT_EN + 4);
	writel(0, d->regs + DMX_FLT_EN + 8);
	writeb(0, d->regs + DMX_CTRL);
	writel(readl(d->regs + DMX_CTRL) | DMX_CTRL_RESET, d->regs + DMX_CTRL);
	for (i = 0; i < POLL; i++)
		if (!(readl(d->regs + DMX_CTRL) & DMX_CTRL_RESET))
			break;
	if (i == POLL)
		dev_warn(d->dev, "DMX0 reset did not complete\n");
	writeb(CTRL_DROP_ERR, d->regs + DMX_CTRL);
	writeb(0x05, d->regs + DMX_CTRL_2);
	writeb(0x47, d->regs + DMX_CTRL_SYNC);
	writeb(0x2C, d->regs + 0x16);
	writeb(0x2C, d->regs + 0x1A);
	for (i = 0; i < 6; i++) {
		writeb(0, d->regs + DMX_FLT_EN + i);
		writeb(0, d->regs + DMX_FLT_EN2 + i);
	}
	writel(0x00010000U, d->regs + DMX_BUF_MODE);
	writel((u32)d->ring_phys, d->regs + DMX_BUF_BASE);
	writew(PACKETS, d->regs + DMX_BUF_LEN);
	writew(0x50, d->regs + DMX_BUF_TH);
	writeb(0, d->regs + DMX_TH_IE);
	writeb(1, d->regs + DMX_OVF_IE);
	writeb(1, d->regs + DMX_FIFO_IE);
	writeb(0, d->regs + DMX_PCR_FLT);
	writeb(0, d->regs + DMX_PCR_IE);
	writel(1, d->regs + DMX_OVF_ST);
	writel(1, d->regs + DMX_FIFO_ST);
	writel(1, d->regs + DMX_PCR_ST);
	for (i = 0; i < NFILTERS; i++)
		writew(0, d->regs + DMX_SW_RD + 4 * i);
	/* the reset may leave HW_WR where it was: never replay old ring contents */
	d->rd = hw_wr(d);
	d->wr_seen = d->rd;
	d->wr_moved = jiffies;
	sw_rd(d, d->rd);
	writeb(CTRL_TS_IN | CTRL_DROP_ERR, d->regs + DMX_CTRL);
}

/*
 * Reset after lost sync, FIFO overflow or a source switch: boot sequence,
 * then reload the state. Called with d->lock held; the pump thread holds it
 * too while it walks the ring, so d->rd never moves under it.
 */
static void dmx_recover(struct ali_dmx *d)
{
	int i;

	dmx_hw_init(d);
	for (i = 0; i < NFILTERS; i++)
		if (d->flt[i].users && flt_load(d, i, d->flt[i].pid))
			dev_warn(d->dev, "filter %d reload failed\n", i);
	update_bypass(d);
	pcr_apply(d);
	vfeed_lost(d);
	d->resets++;
}

/* --- decoder feed: video PES -> SGDMA -> VBV ring of ali-ve ------------------ */
static bool is_video_decoder_feed(struct dvb_demux_feed *feed)
{
	return feed->type == DMX_TYPE_TS && (feed->ts_type & TS_DECODER) && feed->pes_type == DMX_PES_VIDEO0;
}

/* lock held */
static int vfeed_start(struct ali_dmx *d, struct dvb_demux_feed *feed)
{
	static const struct ali_sgdma_sc_range all = { 0, 0xFF, true };
	struct vfeed *v = &d->vf;

	if (v->feed)
		return -EBUSY;
	v->ch = ali_sgdma_open(ALI_SGDMA_SC | ALI_SGDMA_PRIO_HIGH, &all);
	if (IS_ERR_OR_NULL(v->ch)) {
		int ret = v->ch ? PTR_ERR(v->ch) : -EBUSY;

		v->ch = NULL;
		return ret;
	}
	v->pid = feed->pid;
	v->cc_valid = v->in_au = false;
	v->lost_pes = v->cc_errors = 0;
	v->feed = feed;
	return 0;
}

/* lock held */
static void vfeed_stop(struct ali_dmx *d)
{
	struct vfeed *v = &d->vf;

	if (!v->feed)
		return;
	v->feed = NULL;
	ali_sgdma_close(v->ch);
	v->ch = NULL;
}

static bool vfeed_wait(struct vfeed *v)
{
	if (!ali_sgdma_wait(v->ch, 50))
		return true;
	v->dma_errors++;
	return false;
}

/* collect the start codes found so far; outside an AU, or outside [start, pos) (a dropped or moved AU), they are
 * skipped */
static void vfeed_pop_sc(struct vfeed *v)
{
	phys_addr_t prefix;
	u8 code;

	if (ali_sgdma_sc_full(v->ch)) {
		v->sc_full = true;
		v->sc_lost++;
	}
	while (!ali_sgdma_get_sc(v->ch, &prefix, &code)) {
		phys_addr_t at = prefix + 3;		/* the code byte */
		u32 off;

		if (!v->in_au || at < v->vbv_phys || at >= v->vbv_phys + v->size)
			continue;
		off = at - v->vbv_phys;
		if (off < v->start || off >= v->pos)
			continue;
		if (v->nsc >= VF_MAX_SC) {
			v->sc_lost++;
			continue;
		}
		v->sc[v->nsc].offset = off;
		v->sc[v->nsc].code = code;
		memset(v->sc[v->nsc].reserved, 0, sizeof(v->sc[v->nsc].reserved));
		v->nsc++;
	}
}

/* forget the AU being received; the next one starts at the next PES */
static void vfeed_drop(struct vfeed *v, bool overflow)
{
	if (v->in_au || overflow) {
		v->lost_pes++;
		v->drops++;
	}
	v->in_au = false;
	ali_ve_ring_drop(0, v->lost_pes, v->cc_errors, overflow);
	v->lost_pes = v->cc_errors = 0;
}

/* publish the AU [start, pos) */
static void vfeed_commit(struct vfeed *v)
{
	struct ali_ve_au au;
	int ret;

	if (!v->in_au)
		return;
	if (v->pos == v->start) {
		v->in_au = false;
		return;
	}
	if (!vfeed_wait(v)) {
		vfeed_drop(v, false);
		return;
	}
	vfeed_pop_sc(v);
	if (v->sc_full) {		/* the consumer would cut the AU at the wrong places */
		vfeed_drop(v, false);
		return;
	}
	memset(&au, 0, sizeof(au));
	au.offset = v->start;
	au.len = v->pos - v->start;
	au.pts = v->pts;
	au.dts = v->dts;
	au.flags = v->flags;
	if (v->lost_pes || v->cc_errors) {
		ali_ve_ring_drop(0, v->lost_pes, v->cc_errors, false);	/* marks this AU DISCONT */
		v->lost_pes = v->cc_errors = 0;
	}
	ret = ali_ve_ring_commit(0, &au, v->sc, v->nsc, v->pos % v->size);
	if (ret) {
		vfeed_drop(v, ret == -ENOSPC);
		return;
	}
	v->in_au = false;
	v->aus++;
}

/* a new PES: the AU starts at the ring's write index (fresh ali_ve_ring_begin) */
static bool vfeed_begin(struct vfeed *v)
{
	struct ali_ve_ring_space sp;

	if (ali_ve_ring_begin(0, &sp))
		return false;			/* no consumer attached: nothing to do */
	v->size = sp.size;
	v->vbv_phys = sp.vbv_phys;
	v->start = v->pos = sp.wr;
	v->room = sp.au_free > 1 ? sp.free : 0;	/* 2 records: a PAD may come first */
	v->nsc = 0;
	v->sc_full = false;
	v->flags = 0;
	v->pts = v->dts = 0;
	v->in_au = true;
	return true;
}

/* more room may have been consumed meanwhile */
static void vfeed_refresh(struct vfeed *v)
{
	struct ali_ve_ring_space sp;

	if (!ali_ve_ring_begin(0, &sp) && sp.wr == v->start && sp.au_free > 1)
		v->room = sp.free;
}

/* the AU would cross the ring end: publish the gap as PAD and move what was received to offset 0 */
static bool vfeed_move(struct vfeed *v, u32 more)
{
	u32 len = v->pos - v->start, gap = v->size - v->start;
	struct ali_ve_au pad;

	if (len + more > v->size / 2)
		return false;			/* an AU this large is not a picture: give up on it */
	if (gap + len + more > v->room)
		vfeed_refresh(v);
	if (gap + len + more > v->room || !vfeed_wait(v))
		return false;
	/* the start codes of the old copy are dropped; the copy below finds them again */
	vfeed_pop_sc(v);
	v->nsc = 0;
	memset(&pad, 0, sizeof(pad));
	pad.offset = v->start;
	pad.len = gap;
	pad.flags = ALI_VE_AU_PAD;
	if (ali_ve_ring_commit(0, &pad, NULL, 0, 0))
		return false;
	v->pads++;
	v->room -= gap;
	v->start = 0;
	v->pos = len;
	if (len) {
		v->moves++;
		if (ali_sgdma_copy(v->ch, v->vbv_phys, v->vbv_phys + v->size - gap, len, 0))
			return false;
	}
	return true;
}

/* queue the copy of len payload bytes at src (physical) */
static bool vfeed_put(struct vfeed *v, phys_addr_t src, u32 len)
{
	int ret;

	if (v->pos + len > v->size - VF_GUARD && !vfeed_move(v, len))
		return false;
	if (v->pos - v->start + len > v->room) {
		vfeed_refresh(v);
		if (v->pos - v->start + len > v->room)
			return false;
	}
	ret = ali_sgdma_copy(v->ch, v->vbv_phys + v->pos, src, len, 0);
	if (ret == -EAGAIN) {			/* node ring full */
		if (!vfeed_wait(v))
			return false;
		vfeed_pop_sc(v);
		ret = ali_sgdma_copy(v->ch, v->vbv_phys + v->pos, src, len, 0);
	}
	if (ret)
		return false;
	v->pos += len;
	return true;
}

static u64 pes_ts(const u8 *p)
{
	return (u64)((p[0] >> 1) & 7) << 30 | (u64)p[1] << 22 | (u64)(p[2] >> 1) << 15 | (u64)p[3] << 7 | p[4] >> 1;
}

static void vfeed_packet(struct vfeed *v, const u8 *p, phys_addr_t phys)
{
	unsigned int afc = (p[3] >> 4) & 3, off = 4;
	bool pusi = p[1] & 0x40, discont = false;
	u8 cc = p[3] & 0x0F;

	if (afc & 2) {
		if (p[4] > 183)
			return;
		if (p[4])
			discont = p[5] & 0x80;
		off = 5 + p[4];
	}
	if (!(afc & 1) || off >= TS_PACKET)
		return;				/* no payload: the counter does not move */
	if (v->cc_valid && !discont) {
		if (cc == v->cc)
			return;			/* duplicate packet */
		if (cc != ((v->cc + 1) & 0x0F)) {
			v->cc_errors++;
			v->cc = cc;
			vfeed_drop(v, false);
			if (!pusi)
				return;
		}
	}
	v->cc = cc;
	v->cc_valid = true;
	if ((p[1] & 0x80) || (p[3] & 0xC0)) {	/* transport error / still scrambled */
		if (pusi) {
			/* the AU before is complete; the PES starting here has no usable header: it is lost */
			vfeed_commit(v);
			v->in_au = false;
			v->lost_pes++;
		} else if (v->in_au) {
			v->flags |= ALI_VE_AU_ERROR;
		}
		return;
	}
	if (pusi) {
		const u8 *h = p + off;
		unsigned int hl;

		vfeed_commit(v);
		/* PES header: 00 00 01 stream_id len(2) flags(2) header_data_length, all in this packet */
		if (off + 9 > TS_PACKET || h[0] || h[1] || h[2] != 1 || off + 9 + h[8] > TS_PACKET) {
			vfeed_drop(v, false);
			return;
		}
		if (!vfeed_begin(v))
			return;
		hl = h[8];
		if ((h[7] & 0x80) && hl >= 5) {
			v->pts = pes_ts(h + 9);
			v->flags |= ALI_VE_AU_PTS;
			if ((h[7] & 0x40) && hl >= 10) {
				v->dts = pes_ts(h + 14);
				v->flags |= ALI_VE_AU_DTS;
			}
		}
		if (discont)
			v->flags |= ALI_VE_AU_DISCONT;
		off += 9 + hl;
	} else if (!v->in_au) {
		return;				/* waiting for the next PES */
	}
	if (off < TS_PACKET && !vfeed_put(v, phys + off, TS_PACKET - off))
		vfeed_drop(v, true);
}

/* lock held: packets were lost (ring overflow, DMX0 reset) */
static void vfeed_lost(struct ali_dmx *d)
{
	struct vfeed *v = &d->vf;

	if (!v->feed)
		return;
	v->cc_valid = false;
	vfeed_drop(v, true);
}

/* lock held; pkt/phys: n packets the SGDMA can read until this returns */
static void vfeed_packets(struct ali_dmx *d, const u8 *pkt, phys_addr_t phys, unsigned int n)
{
	struct vfeed *v = &d->vf;
	unsigned int i;
	u32 gen;

	if (!v->feed)
		return;
	if (!ali_ve_ring_dma_begin(0, &gen)) {	/* no decoder: the VBV is not ours to write */
		v->in_au = v->cc_valid = false;
		return;
	}
	if (gen != v->gen) {
		v->gen = gen;
		v->in_au = v->cc_valid = false;
	}
	for (i = 0; i < n; i++, pkt += TS_PACKET, phys += TS_PACKET)
		if (pkt[0] == 0x47 && (((pkt[1] & 0x1F) << 8) | pkt[2]) == v->pid)
			vfeed_packet(v, pkt, phys);
	/* the caller reuses the packets' memory: every copy must be done */
	if (!vfeed_wait(v))
		vfeed_drop(v, false);
	else if (v->in_au)
		vfeed_pop_sc(v);
	/* the decoder may give the VBV back as soon as this ends: no copy may be left, also after a timeout above */
	ali_sgdma_drain(v->ch);
	ali_ve_ring_dma_end(0);
}

/* --- feeds ------------------------------------------------------------------ */
static bool is_pcr_feed(struct dvb_demux_feed *feed)
{
	return feed->type == DMX_TYPE_TS && feed->pes_type == DMX_PES_PCR0;
}

static int ali_dmx_start_feed(struct dvb_demux_feed *feed)
{
	struct ali_dmx *d = feed->demux->priv;
	int i, free = -1, ret = 0;

	mutex_lock(&d->lock);
	if (feed->pid == 0x2000) {	/* full TS in the DVB API */
		d->full_ts++;
		goto out;
	}
	if (feed->pid > 0x1FFF) {
		ret = -EINVAL;
		goto out;
	}
	if (is_video_decoder_feed(feed)) {
		ret = vfeed_start(d, feed);
		if (ret)
			goto out;
	}
	i = flt_find(d, feed->pid);
	if (i >= 0) {
		d->flt[i].users++;
		goto pcr;
	}
	for (i = 0; i < NFILTERS; i++) {
		if (!d->flt[i].users) {
			free = i;
			break;
		}
	}
	if (free >= 0) {
		ret = flt_load(d, free, feed->pid);
		if (!ret) {
			d->flt[free].pid = feed->pid;
			d->flt[free].users = 1;
			i = free;
			goto pcr;
		}
	}
	/* no hardware filter left (or it failed): fall back to BYPASS */
	ret = -ENOSPC;
	if (is_pcr_feed(feed)) {
		/* BYPASS would pass the packets on, but DMX_GET_STC would never get a PCR */
		dev_warn(d->dev, "no hardware filter for PCR PID 0x%x: PCR feed refused\n", feed->pid);
		goto vf;
	}
	for (i = 0; i < NFEEDS; i++) {
		if (!d->spill[i]) {
			d->spill[i] = feed;
			ret = 0;
			break;
		}
	}
vf:
	if (ret && d->vf.feed == feed)
		vfeed_stop(d);
	goto out;
pcr:
	/* the hardware captures PCR only from a hardware filter */
	if (is_pcr_feed(feed)) {
		if (d->pcr_flt == i) {
			d->pcr_users++;
		} else {
			d->pcr_flt = i;
			d->pcr_users = 1;
			d->pcr_pid = feed->pid;
			pcr_apply(d);
		}
	}
out:
	if (!ret)
		update_bypass(d);
	mutex_unlock(&d->lock);
	return ret;
}

static int ali_dmx_stop_feed(struct dvb_demux_feed *feed)
{
	struct ali_dmx *d = feed->demux->priv;
	int i, ret = -EINVAL;

	mutex_lock(&d->lock);
	if (d->vf.feed == feed)
		vfeed_stop(d);
	if (feed->pid == 0x2000) {
		if (d->full_ts)
			d->full_ts--;
		ret = 0;
		goto out;
	}
	for (i = 0; i < NFEEDS; i++) {
		if (d->spill[i] == feed) {
			d->spill[i] = NULL;
			ret = 0;
			goto out;
		}
	}
	i = flt_find(d, feed->pid);
	if (i >= 0) {
		/* another PCR feed may share the filter (same PID): capture stops with the last one */
		if (is_pcr_feed(feed) && d->pcr_flt == i && (!d->pcr_users || !--d->pcr_users)) {
			d->pcr_flt = -1;
			pcr_apply(d);
		}
		if (!--d->flt[i].users) {
			flt_enable(d, i, false);
			if (d->pcr_flt == i) {
				d->pcr_flt = -1;
				pcr_apply(d);
			}
		}
		ret = 0;
	}
out:
	update_bypass(d);
	mutex_unlock(&d->lock);
	return ret;
}

/*
 * DMX_GET_STC: the last hardware-captured PCR base, advanced by the time
 * since it was captured (90 kHz, base 1).
 */
static int ali_dmx_get_stc(struct dmx_demux *demux, unsigned int num, u64 *stc,
			   unsigned int *base)
{
	struct ali_dmx *d = ((struct dvb_demux *)demux)->priv;
	unsigned long flags;
	u64 pcr;
	s64 ns;
	bool valid;

	if (num != 0)
		return -EINVAL;
	spin_lock_irqsave(&d->pcr_lock, flags);
	valid = d->pcr_valid;
	pcr = d->pcr;
	ns = ktime_to_ns(ktime_sub(ktime_get(), d->pcr_time));
	spin_unlock_irqrestore(&d->pcr_lock, flags);
	if (!valid)
		return -EAGAIN;
	*stc = (pcr + div_u64((u64)ns * 9, 100000)) & ((1ULL << 33) - 1);
	*base = 1;
	return 0;
}

/* the same for the other drivers (ali-vpo); linux/platform_data/ali-av.h */
int ali_dmx_read_stc(unsigned int dmx, u64 *stc)
{
	struct ali_dmx *d = READ_ONCE(dmx_state);
	unsigned int base;

	if (!d || dmx != 0)
		return -ENODEV;
	return ali_dmx_get_stc(&d->demux.dmx, 0, stc, &base);
}
EXPORT_SYMBOL_GPL(ali_dmx_read_stc);

/* --- interrupt: status only, never CTRL (chip >= 0x1004a: W1C) */
static irqreturn_t dmx_irq(int irq, void *arg)
{
	struct ali_dmx *d = arg;
	irqreturn_t ret = IRQ_NONE;

	if (readl(d->regs + DMX_OVF_ST) & 1) {
		writel(1, d->regs + DMX_OVF_ST);
		set_bit(EV_RING_OVF, &d->events);
		ret = IRQ_HANDLED;
	}
	if (readl(d->regs + DMX_PCR_ST) & 1) {
		u64 pcr = (u64)readl(d->regs + DMX_PCR) << 1 | (readb(d->regs + DMX_PCR_LSB) & 1);

		spin_lock(&d->pcr_lock);
		d->pcr = pcr;
		d->pcr_time = ktime_get();
		d->pcr_valid = true;
		spin_unlock(&d->pcr_lock);
		writel(1, d->regs + DMX_PCR_ST);
		ret = IRQ_HANDLED;
	}
	if (readl(d->regs + DMX_FIFO_ST) & 1) {
		writel(1, d->regs + DMX_FIFO_ST);
		set_bit(EV_FIFO_OVF, &d->events);
		ret = IRQ_HANDLED;
	}
	if (ret == IRQ_HANDLED && d->thread)
		wake_up_process(d->thread);
	return ret;
}

/* --- CSA descrambler (DSC) ---------------------------------------------------- */

/* PID RAM entry n: CSA1/2, 64-bit key from key RAM slot k, TS mode */
static void dsc_pid_write(struct ali_dsc *c, unsigned int n, int pid, unsigned int k)
{
	u32 a = 0, b = 0, cc = 0;
	const u32 st = DSC_STREAM;

	if (pid >= 0) {
		a = (k & 0x1F) | (u32)pid << 5 | (st & 7) << 18 | BIT(21) |
		    ((st >> 3) & 1) << 22 | ((k >> 5) & 1) << 23;
		b = ((k >> 6) & 3) | BIT(12) | ((st >> 4) & 0xF) << 16 | 0xA << 20;
		cc = k & 0x7F;
	}
	writel((readl(c->regs + DSC_PID_CTL) & 0xC0FF) | n << 8, c->regs + DSC_PID_CTL);
	writel(a, c->regs + DSC_PID_A);
	writel(b, c->regs + DSC_PID_B);
	writel(cc, c->regs + DSC_PID_C);
	writel(readl(c->regs + DSC_PID_CTL) | 1, c->regs + DSC_PID_CTL);
	/* clear the entry's state */
	writel(0, c->regs + 0x58);
	writel(0, c->regs + 0x5C);
	writel(0, c->regs + 0x60);
	writel(0, c->regs + 0x64);
	writel(0, c->regs + 0x68);
	writel((readl(c->regs + DSC_PID_CTL) & 0x80FF) | (n & 0x7F) << 8, c->regs + DSC_AUX_CTL);
	writel(readl(c->regs + DSC_AUX_CTL) | 1, c->regs + DSC_AUX_CTL);
}

/* key RAM slot k, even (low) or odd (high) half; words big-endian */
static void dsc_key_write(struct ali_dsc *c, unsigned int k, bool odd, const u8 *cw)
{
	u32 v = readl(c->regs + DSC_KEY_CTL) & ~(3U << 24);
	unsigned int off = odd ? DSC_KEY_ODD : DSC_KEY_EVEN;

	v = odd ? (v | BIT(17)) & ~BIT(16) : (v | BIT(16)) & ~BIT(17);
	v = (v & ~0x7F00) | (k & 0x7F) << 8;
	writel(v, c->regs + DSC_KEY_CTL);
	writel(cw[0] << 24 | cw[1] << 16 | cw[2] << 8 | cw[3], c->regs + off);
	writel(cw[4] << 24 | cw[5] << 16 | cw[6] << 8 | cw[7], c->regs + off + 4);
	writel(v | 1, c->regs + DSC_KEY_CTL);
}

static void dsc_hw_init(struct ali_dsc *c)
{
	unsigned long flags;
	unsigned int n;

	/* SYS_RESET is shared, so no one may interleave the RMW */
	local_irq_save(flags);
	writel(readl(c->rst) | BIT(16), c->rst);
	local_irq_restore(flags);
	ali_msleep_idle(1);
	local_irq_save(flags);
	writel(readl(c->rst) & ~BIT(16), c->rst);
	local_irq_restore(flags);
	writel(readl(c->regs + DSC_CMDQ_CFG) & ~BIT(16), c->regs + DSC_CMDQ_CFG);
	writel(readl(c->regs + DSC_CFG) | BIT(28), c->regs + DSC_CFG);
	writel(0x3F, c->regs + DSC_ST);
	for (n = 0; n < DSC_PIDS; n++)
		dsc_pid_write(c, n, c->pid[n], c->key[n]);
	for (n = 0; n < 2 * DSC_KEYS; n++)
		if (test_bit(n, c->cw_set))
			dsc_key_write(c, n / 2, n & 1, c->cw[n / 2][n & 1]);
}

/*
 * Descramble n (even, <= DSC_PKTS) packets from c->src into c->dst. Packets
 * on PIDs without an entry are expected to pass unchanged.
 */
static int dsc_run(struct ali_dsc *c, unsigned int n)
{
	unsigned long timeout = jiffies + HZ / 50 + 1;
	u32 st;

	dma_cache_wback((unsigned long)c->src, n * TS_PACKET);
	dma_cache_inv((unsigned long)c->dst, n * TS_PACKET);
	writel((readl(c->regs + DSC_CFG) & ~0x000F0000) | DSC_STREAM << 16, c->regs + DSC_CFG);
	writel(0, c->regs + DSC_CONF);
	writel(readl(c->regs + DSC_SEQ) & ~BIT(4), c->regs + DSC_SEQ);
	writel(DMA_TS | DMA_CSA, c->regs + DSC_DMA);
	writel(n, c->regs + DSC_LEN);
	writel(virt_to_phys(c->src) & 0x1FFFFFFC, c->regs + DSC_SRC);
	writel(virt_to_phys(c->dst) & 0x1FFFFFFC, c->regs + DSC_DST);
	writel(DMA_TS | DMA_CSA | DMA_START, c->regs + DSC_DMA);
	/* ~128 packets take microseconds; polling avoids guessing the IRQ line */
	/* a 128-packet DMA takes microseconds: give up quickly rather than stall the pump */
	while (!((st = readl(c->regs + DSC_ST)) & 0x31)) {
		if (time_after(jiffies, timeout))
			break;
		cpu_relax();
	}
	writel(st & 0x33, c->regs + DSC_ST);
	c->dmas++;
	if ((st & 0x21) || !(st & 0x10)) {
		c->errors++;
		if (++c->fails >= 3) {
			/* do not let a dead descrambler stall the pump: CA_RESET / CA_SET_PID retries it */
			c->broken = true;
			pr_err_ratelimited("ali-dmx: DSC failing (status %#x), descrambling off\n", st);
		}
		dsc_hw_init(c);
		return -EIO;
	}
	c->fails = 0;
	return 0;
}

static void null_packet(u8 *p)
{
	memset(p, 0xFF, TS_PACKET);
	p[0] = 0x47;
	p[1] = 0x1F;
	p[2] = 0xFF;
	p[3] = 0x10;
}

/* hand packets to dvb_demux, through DSC when any PID is being descrambled */
static void deliver(struct ali_dmx *d, const u8 *pkt, unsigned int n)
{
	struct ali_dsc *c = d->dsc;

	if (!c || !READ_ONCE(c->npids) || READ_ONCE(c->broken)) {
		dvb_dmx_swfilter_packets(&d->demux, pkt, n);
		vfeed_packets(d, pkt, d->ring_phys + (pkt - (const u8 *)d->ring), n);
		return;
	}
	mutex_lock(&c->lock);
	while (n) {
		unsigned int k = min(n, (unsigned int)DSC_PKTS), len = k;

		memcpy(c->src, pkt, k * TS_PACKET);
		if (len & 1)
			null_packet(c->src + len++ * TS_PACKET);
		if (dsc_run(c, len))
			memcpy(c->dst, c->src, k * TS_PACKET);	/* still scrambled */
		dvb_dmx_swfilter_packets(&d->demux, c->dst, k);
		vfeed_packets(d, c->dst, virt_to_phys(c->dst), k);
		pkt += k * TS_PACKET;
		n -= k;
	}
	mutex_unlock(&c->lock);
}

static int dsc_find_pid(struct ali_dsc *c, int pid)
{
	unsigned int n;

	for (n = 0; n < DSC_PIDS; n++)
		if (c->pid[n] == pid)
			return n;
	return -1;
}

static int dsc_ioctl(struct file *file, unsigned int cmd, void *arg)
{
	struct dvb_device *dvbdev = file->private_data;
	struct ali_dsc *c = dvbdev->priv;
	int n, ret = 0;

	mutex_lock(&c->lock);
	if (cmd == CA_RESET || cmd == CA_SET_PID) {
		c->broken = false;
		c->fails = 0;
	}
	switch (cmd) {
	case CA_RESET:
		for (n = 0; n < DSC_PIDS; n++)
			c->pid[n] = -1;
		c->npids = 0;
		bitmap_zero(c->cw_set, 2 * DSC_KEYS);
		dsc_hw_init(c);
		break;
	case CA_GET_CAP: {
		struct ca_caps *cap = arg;

		memset(cap, 0, sizeof(*cap));
		cap->descr_num = DSC_KEYS;
		cap->descr_type = CA_ECD;
		break;
	}
	case CA_GET_DESCR_INFO: {
		struct ca_descr_info *info = arg;

		info->num = DSC_KEYS;
		info->type = CA_ECD;
		break;
	}
	case CA_SET_DESCR: {
		struct ca_descr *cd = arg;

		if (cd->index >= DSC_KEYS || cd->parity > 1) {
			ret = -EINVAL;
			break;
		}
		memcpy(c->cw[cd->index][cd->parity], cd->cw, 8);
		set_bit(2 * cd->index + cd->parity, c->cw_set);
		dsc_key_write(c, cd->index, cd->parity, cd->cw);
		break;
	}
	case CA_SET_PID: {
		struct ca_pid *cp = arg;

		if (cp->pid > 0x1FFF || cp->index >= DSC_KEYS) {
			ret = -EINVAL;
			break;
		}
		n = dsc_find_pid(c, cp->pid);
		if (cp->index < 0) {		/* remove */
			if (n >= 0) {
				c->pid[n] = -1;
				dsc_pid_write(c, n, -1, 0);
				c->npids--;
			}
			break;
		}
		if (n < 0)
			n = dsc_find_pid(c, -1);
		if (n < 0) {
			ret = -ENOSPC;
			break;
		}
		if (c->pid[n] < 0)
			c->npids++;
		c->pid[n] = cp->pid;
		c->key[n] = cp->index;
		dsc_pid_write(c, n, cp->pid, cp->index);
		break;
	}
	default:
		ret = -EOPNOTSUPP;
	}
	mutex_unlock(&c->lock);
	return ret;
}

static long dsc_fops_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return dvb_usercopy(file, cmd, arg, dsc_ioctl);
}

static const struct file_operations dsc_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= dsc_fops_ioctl,
	.open		= dvb_generic_open,
	.release	= dvb_generic_release,
	.llseek		= noop_llseek,
};

static const struct dvb_device dsc_template = {
	.users		= 4,
	.readers	= 4,
	.writers	= 4,
	.fops		= &dsc_fops,
};

static int dsc_probe(struct platform_device *pdev, struct ali_dmx *d)
{
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dsc");
	struct ali_dsc *c;
	unsigned int n;

	if (!res)
		return 0;
	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(c->regs))
		return PTR_ERR(c->regs);
	c->rst = devm_ioremap(&pdev->dev, SYS_RESET, 4);
	/* whole pages: cache-line aligned whatever the devres header size */
	c->src = (u8 *)devm_get_free_pages(&pdev->dev, GFP_KERNEL, get_order(DSC_PKTS * TS_PACKET));
	c->dst = (u8 *)devm_get_free_pages(&pdev->dev, GFP_KERNEL, get_order(DSC_PKTS * TS_PACKET));
	if (!c->rst || !c->src || !c->dst)
		return -ENOMEM;
	mutex_init(&c->lock);
	for (n = 0; n < DSC_PIDS; n++)
		c->pid[n] = -1;
	dsc_hw_init(c);
	d->dsc = c;
	return dvb_register_device(d->adapter, &c->cadev, &dsc_template, c, DVB_DEVICE_CA);
}

static void dsc_remove(struct ali_dmx *d)
{
	if (d->dsc && d->dsc->cadev)
		dvb_unregister_device(d->dsc->cadev);
}

/* --- TS pump --------------------------------------------------------------- */

/*
 * Pass n packets on, skipping any without the 0x47 sync byte. Returns false
 * when the whole batch is out of sync: the caller resets DMX0, as the
 * firmware's DMX task does on a bad sync byte.
 */
/* continuity of every PID as the pump sees it: tells input losses (TSG, TSI, DMX DMA) from the consumers' own */
static void ts_cc_check(struct ali_dmx *d, const u8 *p, unsigned int idx)
{
	unsigned int pid = ((p[1] & 0x1F) << 8) | p[2], cc = p[3] & 0x0F, last = d->ts_cc[pid];

	if (pid == 0x1FFF || !(p[3] & 0x10))
		return;				/* null packets, no payload: the counter does not move */
	if (last && !((p[3] & 0x20) && p[4] && (p[5] & 0x80)) && cc != (last & 0x0F) &&
	    cc != ((last + 1) & 0x0F)) {
		if (d->ts_cc_errors++ < 16)
			/* tsg.tail is the chunk being sent now: with TSG_NCHUNKS queued it can be ahead of the one that
			 * carried this packet, so it only dates the error */
			dev_info(d->dev, "CC: PID 0x%x expected %u got %u at ring packet %u, TSG tail chunk %u at the time\n",
				 pid, (last + 1) & 0x0F, cc, idx, d->tsg.tail);
	}
	d->ts_cc[pid] = 0x10 | cc;
}

static bool feed_packets(struct ali_dmx *d, const u8 *pkt, unsigned int n)
{
	unsigned int i, start = 0, bad = 0;
	/* only the TSG's keepalive nulls are dropped: a full-TS recording from the tuner keeps the stream as it came */
	bool drop_null = d->drop_null && d->ts_src == TSI_SRC_TSG;

	for (i = 0; i < n; i++) {
		const u8 *p = pkt + i * TS_PACKET;

		if (p[0] == 0x47) {
			/* ts_cc_check skips PID 0x1FFF as well, so dropping nulls leaves the CC trace unchanged */
			if (!drop_null || p[2] != 0xFF || (p[1] & 0x1F) != 0x1F) {
				ts_cc_check(d, p, d->rd + i);
				continue;
			}
		} else {
			bad++;
		}
		if (i > start)
			deliver(d, pkt + start * TS_PACKET, i - start);
		start = i + 1;
	}
	if (n > start)
		deliver(d, pkt + start * TS_PACKET, n - start);
	d->sync_errors += bad;
	return bad < n;
}

static void handle_events(struct ali_dmx *d)
{
	/* without an interrupt line, poll the status registers here */
	if (d->irq <= 0)
		dmx_irq(0, d);
	if (test_and_clear_bit(EV_FIFO_OVF, &d->events)) {
		d->fifo_overflows++;
		dev_warn_ratelimited(d->dev, "DMA FIFO overflow, resetting DMX0\n");
		mutex_lock(&d->lock);
		dmx_recover(d);
		mutex_unlock(&d->lock);
		clear_bit(EV_RING_OVF, &d->events);
	}
	if (test_and_clear_bit(EV_RING_OVF, &d->events)) {
		/* the hardware stopped writing at a full ring: drop it all */
		d->ring_overflows++;
		mutex_lock(&d->lock);
		d->rd = hw_wr(d);
		sw_rd(d, d->rd);
		vfeed_lost(d);
		mutex_unlock(&d->lock);
	}
}

static int dmx_thread(void *arg)
{
	struct ali_dmx *d = arg;
	u8 *pkt;

	while (!kthread_should_stop()) {
		unsigned int wr;

		handle_events(d);
		mutex_lock(&d->lock);
		wr = hw_done(d);
		if (wr != d->rd) {
			/*
			 * what the hardware wrote, up to the end of the ring, at most
			 * BATCH packets: dvb_demux filters a batch with interrupts off
			 */
			unsigned int n = min((wr > d->rd ? wr : PACKETS) - d->rd, BATCH);
			bool ok;

			pkt = (u8 *)d->ring + d->rd * TS_PACKET;
			dma_cache_inv((unsigned long)pkt, n * TS_PACKET);
			ok = feed_packets(d, pkt, n);
			d->rd = (d->rd + n) & (PACKETS - 1);
			sw_rd(d, d->rd);
			if (!ok) {
				dev_warn_ratelimited(d->dev, "lost TS sync, resetting DMX0\n");
				dmx_recover(d);
			}
			mutex_unlock(&d->lock);
			cond_resched();		/* PREEMPT_NONE: never starve userspace under full load */
			continue;
		}
		mutex_unlock(&d->lock);
		/* the interrupt wakes us early (wake_up_process); msleep would sleep on */
		schedule_timeout_interruptible(msecs_to_jiffies(8));
	}
	return 0;
}

/* --- TSG: playback through the hardware path ------------------------------- */

/* program buf; called with tsg->lock held */
static void tsg_kick_buf(struct ali_tsg *t, u8 *buf)
{
	writew(TSG_CHUNK >> 4, t->regs + TSG_LEN);
	writel((virt_to_phys(buf) & 0x3FFFFFF0) | 1, t->regs + TSG_ADDR);
	if (!t->running)
		t->starts++;
	writeb(t->running ? 3 : 1, t->regs + TSG_CMD);
	t->running = true;
}

/* program chunk[tail] */
static void tsg_kick(struct ali_tsg *t)
{
	tsg_kick_buf(t, t->chunk[t->tail % TSG_NCHUNKS]);
}

/* ISR: transfer done -> next queued chunk, or stop when the queue is empty */
static irqreturn_t tsg_irq(int irq, void *arg)
{
	struct ali_tsg *t = arg;
	u8 st = readb(t->regs + TSG_ST);

	if (!st)
		return IRQ_NONE;
	t->st_or |= st;
	writeb(st, t->regs + TSG_ST);
	if (st & 0x10)
		t->st_sync++;
	if (st & 0x80) {
		spin_lock(&t->lock);
		if (t->null_active)
			t->null_active = false;
		else if (t->running && t->tail != t->head)
			t->tail++;
		if (t->tail != t->head) {
			tsg_kick(t);
		} else if (t->running && t->null_chunk) {
			/* keep the stream going: a restart from idle may cut a packet (DMX sync errors) */
			tsg_kick_buf(t, t->null_chunk);
			t->null_active = true;
			t->nulls++;
		} else {
			writeb(2, t->regs + TSG_CMD);
			t->running = false;
		}
		spin_unlock(&t->lock);
		wake_up(&t->wq);
	}
	return IRQ_HANDLED;
}

static void tsg_submit(struct ali_tsg *t)
{
	unsigned long flags;
	u8 *buf = t->chunk[t->head % TSG_NCHUNKS];

	dma_cache_wback((unsigned long)buf, TSG_CHUNK);
	spin_lock_irqsave(&t->lock, flags);
	t->head++;
	if (!t->running)
		tsg_kick(t);
	spin_unlock_irqrestore(&t->lock, flags);
	t->fill = 0;
}

static bool tsg_has_room(struct ali_tsg *t)
{
	return t->head - t->tail < TSG_NCHUNKS;
}

static void tsg_null_fill(u8 *buf, unsigned int from, unsigned int to)
{
	unsigned int i;

	for (i = from; i < to; i += TS_PACKET) {
		memset(buf + i, 0xFF, TS_PACKET);
		buf[i] = 0x47;
		buf[i + 1] = 0x1F;
		buf[i + 2] = 0xFF;
		buf[i + 3] = 0x10;
	}
}

/* null packets around the data of the chunk being filled (TSG_PAD, the unfilled tail), then send it */
static void tsg_seal(struct ali_tsg *t)
{
	u8 *buf = t->chunk[t->head % TSG_NCHUNKS];

	tsg_null_fill(buf, 0, t->off);
	tsg_null_fill(buf, t->off + t->fill, TSG_CHUNK);
	tsg_submit(t);
}

/* where a new chunk's data goes: TSG_PAD nulls at both ends */
static void tsg_layout(struct ali_tsg *t)
{
	t->off = TSG_PAD * TS_PACKET;
	t->cap = TSG_CHUNK - 2 * TSG_PAD * TS_PACKET;
}

/* pad the partly filled chunk with null packets and send it */
static void tsg_flush(struct ali_tsg *t)
{
	if (!t->fill)
		return;
	t->fill -= t->fill % TS_PACKET;		/* a trailing partial packet is dropped */
	if (t->fill)
		tsg_seal(t);
	t->fill = 0;
}

static void tsg_init(struct ali_tsg *t)
{
	writeb(0x47, t->regs + TSG_SYNC);
	writew(0xA000 | (tsg_div & 0xFF), t->regs + TSG_CLK);
	writeb(0x90, t->regs + TSG_IE);
	writeb(0xF0, t->regs + TSG_ST);
}

static void tsg_stop(struct ali_tsg *t)
{
	unsigned long flags;

	ali_wait_event_timeout_idle(t->wq, t->tail == t->head, HZ * 2);
	spin_lock_irqsave(&t->lock, flags);
	writeb(2, t->regs + TSG_CMD);
	t->running = false;
	t->null_active = false;
	t->tail = t->head;
	spin_unlock_irqrestore(&t->lock, flags);
}

/* dvr0 write while the memory frontend is connected */
static int ali_dmx_write(struct dmx_demux *demux, const char __user *buf, size_t count)
{
	struct ali_dmx *d = ((struct dvb_demux *)demux)->priv;
	struct ali_tsg *t = &d->tsg;
	size_t done = 0;
	int ret = 0;

	if (!demux->frontend || demux->frontend->source != DMX_MEMORY_FE)
		return -EINVAL;
	if (mutex_lock_interruptible(&t->wlock))
		return -ERESTARTSYS;
	while (done < count) {
		size_t n;

		if (!t->fill)
			tsg_layout(t);
		n = min_t(size_t, count - done, t->cap - t->fill);

		/* dmxdev holds its mutex across write(): never wait forever for a stalled TSG */
		ret = wait_event_interruptible_timeout(t->wq, tsg_has_room(t), HZ);
		if (ret <= 0) {
			if (!ret) {
				dev_warn_ratelimited(d->dev, "TSG stalled, restarting it (%u chunks lost)\n",
						     t->head - t->tail);
				t->stall_lost += t->head - t->tail;
				tsg_stop(t);
				tsg_init(t);
				done = 0;	/* what was queued is gone: the writer must know */
				ret = -EIO;
			}
			break;
		}
		ret = 0;
		if (copy_from_user(t->chunk[t->head % TSG_NCHUNKS] + t->off + t->fill, buf + done, n)) {
			ret = -EFAULT;
			break;
		}
		t->fill += n;
		done += n;
		if (t->fill == t->cap)
			tsg_seal(t);
	}
	mutex_unlock(&t->wlock);
	return done ? done : ret;
}

/* TSI: TS_A source = demod or TSG; DMX0 is reset around the switch */
static void route_ts_a(struct ali_dmx *d, int src)
{
	mutex_lock(&d->lock);
	dmx_ctrl(d, CTRL_TS_IN, 0);
	writeb((readb(d->tsi + TSI_TS_A) & 0xF0) | src, d->tsi + TSI_TS_A);
	d->ts_src = src;
	if (src == TSI_SRC_TSG && d->tsg.regs)
		writew(0xA000 | (tsg_div & 0xFF), d->tsg.regs + TSG_CLK);	/* tsg_div may have changed */
	memset(d->ts_cc, 0, sizeof(d->ts_cc));
	dmx_recover(d);
	mutex_unlock(&d->lock);
}

static int ali_dmx_connect_frontend(struct dmx_demux *demux, struct dmx_frontend *fe)
{
	struct ali_dmx *d = ((struct dvb_demux *)demux)->priv;
	int ret = d->connect_frontend(demux, fe);	/* fails unless disconnected first */

	if (!ret && fe && fe->source == DMX_MEMORY_FE) {
		tsg_init(&d->tsg);
		route_ts_a(d, TSI_SRC_TSG);
	}
	return ret;
}

/* dvr0 closed after writing: flush, stop the TSG and give TS_A back to the demod */
static int ali_dmx_disconnect_frontend(struct dmx_demux *demux)
{
	struct ali_dmx *d = ((struct dvb_demux *)demux)->priv;
	bool was_mem = demux->frontend && demux->frontend->source == DMX_MEMORY_FE;
	int i;

	if (was_mem && d->tsg.regs) {
		mutex_lock(&d->tsg.wlock);
		tsg_flush(&d->tsg);
		tsg_stop(&d->tsg);
		mutex_unlock(&d->tsg.wlock);
		/*
		 * let the pump pass on the last packets before the reset in route_ts_a: with the TSG stopped DMX_HW_WR
		 * stands still, and the pump takes the last packet too once it has for a few ms (hw_done)
		 */
		for (i = 0; i < 50 && hw_wr(d) != READ_ONCE(d->rd); i++)
			ali_msleep_idle(2);
		route_ts_a(d, d->demod_src);
	}
	mutex_lock(&d->demux.mutex);
	demux->frontend = NULL;
	mutex_unlock(&d->demux.mutex);
	return 0;
}

static int tsg_probe(struct platform_device *pdev, struct ali_dmx *d)
{
	struct ali_tsg *t = &d->tsg;
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "tsg");
	int i, ret;

	if (!res)
		return 0;		/* no TSG: dvr0 writes stay software-only */
	t->regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(t->regs))
		return PTR_ERR(t->regs);
	spin_lock_init(&t->lock);
	init_waitqueue_head(&t->wq);
	mutex_init(&t->wlock);
	for (i = 0; i < TSG_NCHUNKS; i++) {
		/* physically contiguous, 16-byte aligned, below 256 MiB */
		t->chunk[i] = (u8 *)devm_get_free_pages(&pdev->dev, GFP_KERNEL, get_order(TSG_CHUNK));
		if (!t->chunk[i])
			return -ENOMEM;
	}
	t->null_chunk = (u8 *)devm_get_free_pages(&pdev->dev, GFP_KERNEL, get_order(TSG_CHUNK));
	if (t->null_chunk) {
		for (i = 0; i < TSG_CHUNK_PKTS; i++)
			null_packet(t->null_chunk + i * TS_PACKET);
		dma_cache_wback((unsigned long)t->null_chunk, TSG_CHUNK);
	}
	t->irq = platform_get_irq_byname(pdev, "tsg");
	if (t->irq <= 0)
		return -ENODEV;
	writeb(0, t->regs + TSG_IE);
	ret = devm_request_irq(&pdev->dev, t->irq, tsg_irq, 0, "ali-tsg", t);
	if (ret)
		return ret;
	tsg_init(t);
	return 0;
}

/* --- probe ------------------------------------------------------------------ */
static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ali_dmx *d = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE,
			 "sync_errors=%lu ring_overflows=%lu fifo_overflows=%lu resets=%lu bypass=%d pcr_pid=%d csa_pids=%u csa_dmas=%lu csa_errors=%lu"
			 " video_pid=%d video_aus=%lu video_pads=%lu video_moves=%lu video_drops=%lu video_sc_lost=%lu video_dma_errors=%lu"
			 " tsg_starts=%lu tsg_chunks=%u tsg_nulls=%lu tsg_st_sync=%lu tsg_st_or=%02x tsg_stall_lost=%lu"
			 " ts_cc_errors=%lu\n",
			 d->sync_errors, d->ring_overflows, d->fifo_overflows, d->resets,
			 !!(readb(d->regs + DMX_CTRL) & CTRL_BYPASS),
			 d->pcr_flt >= 0 ? d->pcr_pid : -1,
			 d->dsc ? d->dsc->npids : 0, d->dsc ? d->dsc->dmas : 0,
			 d->dsc ? d->dsc->errors : 0,
			 d->vf.feed ? d->vf.pid : -1, d->vf.aus, d->vf.pads, d->vf.moves, d->vf.drops, d->vf.sc_lost,
			 d->vf.dma_errors, d->tsg.starts, d->tsg.tail, d->tsg.nulls, d->tsg.st_sync,
			 d->tsg.st_or, d->tsg.stall_lost, d->ts_cc_errors);
}
static DEVICE_ATTR_RO(stats);

/* interrupt sources and TS input off */
static void dmx_quiesce(struct ali_dmx *d)
{
	writeb(0, d->regs + DMX_PCR_IE);
	writeb(0, d->regs + DMX_OVF_IE);
	writeb(0, d->regs + DMX_FIFO_IE);
	dmx_ctrl(d, CTRL_TS_IN | CTRL_PCR, 0);
	if (d->tsg.regs)
		writeb(0, d->tsg.regs + TSG_IE);
}

static int dmx_probe(struct platform_device *pdev, struct dvb_adapter *adap)
{
	const struct ali_dvb_platform_data *pd = dev_get_platdata(&pdev->dev);
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct ali_dmx *d;
	int ret;

	BUILD_BUG_ON(RING_SIZE > ALI_TS_RING_SIZE);
	if (!pd || pd->ts_input >= TSI_TS_A || pd->ts_input == TSI_SRC_TSG) {
		dev_err(&pdev->dev, "no usable TS input in the board description\n");
		return -EINVAL;
	}
	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->adapter = adap;
	d->dev = &pdev->dev;
	d->pcr_flt = -1;
	d->demod_src = pd->ts_input;
	d->ts_src = d->demod_src;
	mutex_init(&d->lock);
	spin_lock_init(&d->pcr_lock);
	platform_set_drvdata(pdev, d);
	d->regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(d->regs))
		return PTR_ERR(d->regs);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "tsi");
	d->tsi = res ? devm_ioremap(&pdev->dev, res->start, resource_size(res)) :
		       devm_ioremap(&pdev->dev, TSI_PHYS, TSI_SIZE);
	if (!d->tsi)
		return -ENOMEM;
	/* TS ring comes from the boot reservation, not from the buddy allocator */
	d->ring = ali_pool_virt(ALI_TS_RING_OFF);
	d->ring_phys = ali_pool_phys(ALI_TS_RING_OFF);
	memset(d->ring, 0, RING_SIZE);
	dma_cache_wback_inv((unsigned long)d->ring, RING_SIZE);

	/* TSI: demod and TSG inputs on; TS_A -> DMX0 */
	writeb(pd->ts_attr, d->tsi + TSI_ATTR(d->demod_src));
	writeb(0x83, d->tsi + TSI_ATTR(TSI_SRC_TSG));
	writeb(d->demod_src, d->tsi + TSI_TS_A);
	writeb(0x00, d->tsi + TSI_DMX_SEL);
	dmx_hw_init(d);
	writeb(d->demod_src, d->tsi + TSI_TS_B);

	ret = tsg_probe(pdev, d);
	if (ret) {
		dev_warn(&pdev->dev, "TSG unavailable (%d), dvr0 playback in software\n", ret);
		d->tsg.regs = NULL;
	}

	d->irq = platform_get_irq_byname(pdev, "dmx0");
	if (d->irq > 0) {
		ret = devm_request_irq(&pdev->dev, d->irq, dmx_irq, 0, "ali-dmx0", d);
		if (ret) {
			dev_warn(&pdev->dev, "no IRQ %d (%d), polling the status\n", d->irq, ret);
			d->irq = 0;
		}
	}

	d->demux.dmx.capabilities = DMX_TS_FILTERING | DMX_SECTION_FILTERING |
				    DMX_MEMORY_BASED_FILTERING;
	d->demux.priv = d;
	d->demux.filternum = NFILTERS;
	d->demux.feednum = NFEEDS;
	d->demux.start_feed = ali_dmx_start_feed;
	d->demux.stop_feed = ali_dmx_stop_feed;
	ret = dvb_dmx_init(&d->demux);
	if (ret) {
		dmx_quiesce(d);
		return ret;
	}
	d->demux.dmx.get_stc = ali_dmx_get_stc;
	if (d->tsg.regs) {
		d->connect_frontend = d->demux.dmx.connect_frontend;
		d->demux.dmx.connect_frontend = ali_dmx_connect_frontend;
		d->demux.dmx.disconnect_frontend = ali_dmx_disconnect_frontend;
		d->demux.dmx.write = ali_dmx_write;
	}
	d->dmxdev.filternum = NFEEDS;
	d->dmxdev.demux = &d->demux.dmx;
	d->dmxdev.capabilities = 0;
	/* frontends before dvb_dmxdev_init publishes demux0/dvr0 */
	d->fe_hw.source = DMX_FRONTEND_0;
	d->fe_mem.source = DMX_MEMORY_FE;
	d->demux.dmx.add_frontend(&d->demux.dmx, &d->fe_hw);
	d->demux.dmx.add_frontend(&d->demux.dmx, &d->fe_mem);
	d->demux.dmx.connect_frontend(&d->demux.dmx, &d->fe_hw);
	ret = dvb_dmxdev_init(&d->dmxdev, adap);
	if (ret)
		goto release_dmx;

	d->thread = kthread_run(dmx_thread, d, "ali-dmx0");
	if (IS_ERR(d->thread)) {
		ret = PTR_ERR(d->thread);
		d->thread = NULL;
		goto release_dmxdev;
	}
	if (device_create_file(&pdev->dev, &dev_attr_stats))
		dev_warn(&pdev->dev, "no sysfs stats attribute\n");
	ret = dsc_probe(pdev, d);
	if (ret) {
		dev_warn(&pdev->dev, "CSA descrambler unavailable (%d)\n", ret);
		d->dsc = NULL;
	}
	dmx_state = d;
	dev_info(&pdev->dev, "DMX0: %u x 188 B ring at %pa, %u HW PID filters, %u feeds, IRQ %d%s%s\n",
		 PACKETS, &d->ring_phys, NFILTERS, NFEEDS, d->irq,
		 d->tsg.regs ? ", TSG playback" : "", d->dsc ? ", CSA" : "");
	return 0;

release_dmxdev:
	dvb_dmxdev_release(&d->dmxdev);
release_dmx:
	dvb_dmx_release(&d->demux);
	dmx_quiesce(d);
	return ret;
}

/* the adapter belongs to ali-s3505: hold it for as long as demux0/dvr0/ca0 exist */
static int ali_dmx_probe(struct platform_device *pdev)
{
	struct dvb_adapter *adap = ali_s3505_adapter_get();
	int ret;

	if (!adap)
		return -EPROBE_DEFER;
	ret = dmx_probe(pdev, adap);
	if (ret)
		ali_s3505_adapter_put(adap);
	return ret;
}

static int ali_dmx_remove(struct platform_device *pdev)
{
	struct ali_dmx *d = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_stats);
	/* no interrupt may wake the thread once kthread_stop has released it */
	dmx_quiesce(d);
	if (d->irq > 0)
		devm_free_irq(&pdev->dev, d->irq, d);
	kthread_stop(d->thread);
	dsc_remove(d);
	if (d->tsg.regs)
		tsg_stop(&d->tsg);
	dvb_dmxdev_release(&d->dmxdev);
	dvb_dmx_release(&d->demux);
	dmx_state = NULL;
	ali_s3505_adapter_put(d->adapter);
	return 0;
}

static struct platform_driver ali_dmx_driver = {
	.probe = ali_dmx_probe,
	.remove = ali_dmx_remove,
	.driver = { .name = "ali-dmx0" },
};

module_platform_driver(ali_dmx_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ALi C3503D DMX0: hardware PID filters, PCR capture, TSG playback, CSA descrambling");
