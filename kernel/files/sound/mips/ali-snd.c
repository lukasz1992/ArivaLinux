/*
 * ALi C3503D sound engine ("SND", 0xB8002000) as an ALSA card for the HDMI output (Ferguson Ariva 54)
 *
 * Register names, bit layouts, sequences and data formats follow the vendor firmware's behaviour on the A54.
 *
 *   device 0 "HDMI PCM": S16_LE / S32_LE stereo, 44.1 / 48 kHz, through the I2S ring to the transmitter's I2S
 *       input.  The ring holds frames of 2 header units + samples/2 units (16-byte units, 2 stereo samples of
 *       32 bits, data in the top bits); one ALSA period (1024 frames) = one ring frame, the sample-count
 *       interrupt (INTC bit 5) marks each played frame.
 *   device 1 "HDMI Bypass": IEC 61937 bursts carried as S16_LE stereo at 48 kHz (what players send to an
 *       IEC958 device with the non-audio bit), AC-3 (Pc 1).  Each 1536-frame period is one burst: its payload
 *       (Pa/Pb/Pc/Pd stripped, still in 16-bit words) goes to the S/PDIF rings (SPO and DDP-SPO, as the firmware)
 *       behind a 32-byte header, the data type to the IEC Pc register; the hardware makes the bursts again.  The
 *       I2S ring plays silent 1536-sample frames meanwhile: its interrupt paces the periods.  E-AC-3 (Pc 0x15)
 *       comes as 6144-frame bursts (4 periods) and is not taken; Pc 0x0B is DTS type I.
 *   The ring holds up to FILL_AHEAD periods; only periods the application has written go in, topped up from the
 *   interrupt and from .ack (each write).  When the ring is down to the frame playing and the next period is
 *   still not written, a silent frame goes in (not the stale buffer contents).  It takes no period from the
 *   buffer and does not move hw_ptr: the late data plays after it, so a writer that is behind gets its queue
 *   back.  (Skipping the period instead left a live stream with a short queue on silence for good, with bits of
 *   sound in between: its writes always came after their period had been given up.)
 *   controls: "PCM Playback Volume" 0..100 (the firmware's curve onto the engine's volume, +0x90 b23..16; it acts
 *       on PCM only and is inactive while the bypass device runs), "PCM Playback Switch" (off = the HDMI
 *       transmitter sends zeros instead of the audio: the audio-only mute, both modes).
 *
 * The transmitter's side (input select, channel status, N/CTS, mute) is set by drivers/video/fbdev/ali-hdmi.c
 * through ali_display_set_audio().  Only one device plays at a time.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_data/ali-sys.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <asm/addrspace.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

/* SYS block (shared with other drivers: every change through ali_sys_modify()) */
#define SYS_CLKGATE	0x060		/* b5: sound engine clock gated */
#define SYS_RESET	0x080		/* b5: sound engine reset */
#define SYS_APLL	0x154		/* b11..10: audio PLL family: 0 48 kHz, 1 44.1 kHz */

#define SND_INTF	0x04		/* b0..2 interfaces, b8..10 clocks, b16..18 DMA start (I2S, SPO, DDP-SPO) */
#define SND_INT_EN1	0x08		/* b0..2 sample-count interrupt enable */
#define SND_INT_ST1	0x0A		/* b0..2 sample-count status (write 1 clears) */
#define SND_INT_EN2	0x0C		/* b0..2 underrun, b16..18 resume interrupt enable */
#define SND_INT_UR	0x0D		/* underrun status */
#define SND_INT_RS	0x0F		/* resume status */
#define I2S_BASE	0x30
#define I2S_CTRL	0x34		/* b15..0 length (units), b17..16 channels, b21..20 sample length, b25 L/R */
#define I2S_LAST	0x38
#define I2S_CUR		0x3A
#define I2S_SAMP_THR	0x5C
#define SND_FADE	0x90		/* b15..8 fade speed, b23..16 volume */
#define SPO_BASE	0x100
#define SPO_LEN		0x104
#define SPO_LAST	0x108
#define SPO_CTRL	0x110		/* b2 PCM source, b4 valid bit, b16 bitstream mode */
#define SPO_PC		0x114		/* IEC 61937 Pc (data type) of the next frame */
#define SPO_FS		0x118
#define SPO_SAMP_THR	0x11C
#define SPO_CS_L	0x160
#define SPO_CS_R	0x164
#define DDP		0x80		/* the DDP-SPO registers: SPO's + 0x80 */

#define UNIT		16
#define PCM_PERIOD	1024
#define BS_PERIOD	1536		/* AC-3: one burst = 1536 frames */
#define RING_FRAMES	4		/* ring frames; FILL_AHEAD of them queued */
#define FILL_AHEAD	3
#define SPO_FRAME_MAX	(2 + 3840 / UNIT)	/* header + the largest AC-3 frame (640 kbit/s at 48 kHz) */

enum { DEV_PCM, DEV_BS };

struct ali_snd {
	struct device *dev;
	void __iomem *regs;
	int irq;
	struct snd_card *card;
	struct snd_kcontrol *vol_ctl;
	spinlock_t lock;
	struct mutex audio_lock;		/* mute and what goes to ali_display_set_audio() */
	struct snd_pcm_substream *sub;		/* the one playing (or NULL) */
	int kind;
	unsigned int volume;			/* 0..100 */
	bool mute;
	/* rings (uncached views and physical addresses) */
	void *i2s, *spo, *ddp;
	phys_addr_t i2s_phys, spo_phys, ddp_phys;
	unsigned int frame_units, i2s_units, spo_units, spo_wr;
	unsigned int played, filled;		/* ring frames played (ali_ring_done) / written into the ring */
	unsigned int done, data;		/* of them, periods of the buffer: hw_ptr / the next to take */
	bool has_data[RING_FRAMES];		/* the ring slot holds a period, not silence */
	bool running;				/* between trigger START and STOP */
	snd_pcm_uframes_t fill_pos;		/* buffer position of period "filled" (mod boundary) */
	unsigned long silent;			/* periods played as silence: not written in time */
	unsigned long hw_underruns;		/* the engine ran out of ring frames (interrupt serviced too late) */
	unsigned int bad_bursts;
	u8 bsframe[SPO_FRAME_MAX * UNIT];	/* the next S/PDIF frame (built in the interrupt) */
};

static inline u32 rd(struct ali_snd *s, unsigned int o) { return readl(s->regs + o); }
static inline void wr(struct ali_snd *s, unsigned int o, u32 v) { writel(v, s->regs + o); }
static inline void wr16(struct ali_snd *s, unsigned int o, u16 v) { writew(v, s->regs + o); }

/* The firmware's volume curve (snd_m36g_open): level 0..100 -> engine volume 0..255 */
static unsigned int ali_vol_reg(unsigned int i)
{
	if (i >= 100)
		return 255;
	if (i < 20)
		return i;
	if (i < 40)
		return 2 * i - 20;
	if (i < 60)
		return i * 255 / 100 - 42;
	return i * 360 / 100 - 105;
}

static void ali_set_volume_reg(struct ali_snd *s)
{
	u32 v = rd(s, SND_FADE);

	wr(s, SND_FADE, (v & ~0x00FFFF00) | (ali_vol_reg(s->volume) << 16) | 0x2000);
}

/* ---- ring filling (under s->lock) ---------------------------------------------------------------------- */
/*
 * Frames the application has written beyond the period about to go into the ring.  More than a buffer means
 * appl_ptr is behind fill_pos (a rewind, a reset while running, the end of a drain): nothing new, 0.
 */
static snd_pcm_uframes_t ali_ahead(struct ali_snd *s, struct snd_pcm_runtime *rt)
{
	snd_pcm_sframes_t ahead = (snd_pcm_sframes_t)rt->control->appl_ptr - (snd_pcm_sframes_t)s->fill_pos;

	if (ahead < 0)
		ahead += rt->boundary;
	return ahead > (snd_pcm_sframes_t)rt->buffer_size ? 0 : ahead;
}

/* has the application written the period about to go into the ring?  (draining: the rest of the data) */
static bool ali_period_ready(struct ali_snd *s, struct snd_pcm_runtime *rt)
{
	snd_pcm_uframes_t ahead = ali_ahead(s, rt);

	return ahead >= rt->period_size || (ahead > 0 && rt->status->state == SNDRV_PCM_STATE_DRAINING);
}

static void ali_next_period(struct ali_snd *s, struct snd_pcm_runtime *rt, bool data)
{
	s->has_data[s->filled % RING_FRAMES] = data;
	s->filled++;
	if (!data)
		return;
	s->data++;
	s->fill_pos += rt->period_size;
	if (s->fill_pos >= rt->boundary)
		s->fill_pos -= rt->boundary;
}

static void ali_fill_pcm(struct ali_snd *s, struct snd_pcm_runtime *rt, bool ready)
{
	unsigned int slot = s->filled % RING_FRAMES, period = s->data % rt->periods, i;
	u32 *dst = s->i2s + slot * s->frame_units * UNIT;
	void *src = rt->dma_area + frames_to_bytes(rt, period * rt->period_size);
	snd_pcm_uframes_t n = 0;

	if (ready)	/* draining: the last period may be partly written, the rest of it is stale */
		n = min_t(snd_pcm_uframes_t, ali_ahead(s, rt), rt->period_size);
	memset(dst, 0, 2 * UNIT);
	dst[0] = s->frame_units;			/* header: the frame's length in units */
	dst += 2 * UNIT / 4;
	if (rt->format == SNDRV_PCM_FORMAT_S16_LE) {
		const s16 *p = src;

		for (i = 0; i < 2 * n; i++)
			dst[i] = (u32)(u16)p[i] << 16;
	} else {
		memcpy(dst, src, 8 * n);
	}
	memset(dst + 2 * n, 0, 8 * (rt->period_size - n));	/* silence after the data (all of it when not ready) */
	ali_next_period(s, rt, ready);
	wr16(s, I2S_LAST, (s->filled % RING_FRAMES) * s->frame_units);
}

static void ali_spo_put(struct ali_snd *s, void *ring, const void *data, unsigned int units)
{
	unsigned int first = min(units, s->spo_units - s->spo_wr);

	memcpy(ring + s->spo_wr * UNIT, data, first * UNIT);
	if (units > first)
		memcpy(ring, data + first * UNIT, (units - first) * UNIT);
}

/* one bypass period: a silent I2S frame (the clock) and, if the period holds an AC-3 burst, its payload */
static void ali_fill_bs(struct ali_snd *s, struct snd_pcm_runtime *rt, bool ready)
{
	unsigned int slot = s->filled % RING_FRAMES, period = s->data % rt->periods;
	const u16 *w = (const u16 *)(rt->dma_area + frames_to_bytes(rt, period * rt->period_size));
	u32 *i2s = s->i2s + slot * s->frame_units * UNIT;
	u8 *frame = s->bsframe;
	unsigned int bytes, units;
	u16 *hdr = (u16 *)frame;

	memset(i2s, 0, 2 * UNIT);
	i2s[0] = s->frame_units;
	ali_next_period(s, rt, ready);
	wr16(s, I2S_LAST, (s->filled % RING_FRAMES) * s->frame_units);
	if (!ready)
		return;				/* no burst: the receiver hears a pause */

	/* IEC 61937 burst preamble: Pa F872, Pb 4E1F, Pc (b4..0: 1 = AC-3), Pd (length in bits) */
	if (w[0] != 0xF872 || w[1] != 0x4E1F || (w[2] & 0x1F) != 1) {
		s->bad_bursts++;
		return;
	}
	bytes = w[3] / 8;
	if (!bytes || bytes > 3840 || bytes + 8 > BS_PERIOD * 4) {
		s->bad_bursts++;
		return;
	}
	units = 2 + DIV_ROUND_UP(bytes, UNIT);
	memset(frame, 0, units * UNIT);
	hdr[0] = units;
	hdr[1] = w[3];			/* Pd */
	hdr[2] = 0x053E;		/* (constant in the firmware's frames) */
	hdr[3] = BS_PERIOD;		/* samples the frame lasts */
	memcpy(frame + 2 * UNIT, &w[4], bytes);	/* the payload stays in 16-bit words, as on the wire */
	ali_spo_put(s, s->spo, frame, units);
	ali_spo_put(s, s->ddp, frame, units);
	s->spo_wr = (s->spo_wr + units) % s->spo_units;
	wr16(s, SPO_PC, w[2] & 0x1F);
	wr16(s, SPO_PC + DDP, w[2] & 0x1F);
	wr16(s, SPO_LAST, s->spo_wr);
	wr16(s, SPO_LAST + DDP, s->spo_wr);
}

static void ali_fill(struct ali_snd *s, struct snd_pcm_runtime *rt, bool ready)
{
	if (s->kind == DEV_BS)
		ali_fill_bs(s, rt, ready);
	else
		ali_fill_pcm(s, rt, ready);
}

/* written periods into the ring, up to FILL_AHEAD queued (the frame playing included); keep_fed (interrupt, start):
 * the engine must have the frame after the playing one, so it gets silence when that period is not written */
static void ali_top_up(struct ali_snd *s, struct snd_pcm_runtime *rt, bool keep_fed)
{
	unsigned int ahead = min_t(unsigned int, FILL_AHEAD, rt->periods);

	while (s->filled - s->played < ahead && ali_period_ready(s, rt))
		ali_fill(s, rt, true);
	while (keep_fed && s->filled - s->played < 2) {
		ali_fill(s, rt, false);
		s->silent++;
	}
}

/* ---- engine set-up (the firmware's order) ---------------------------------------------------------------- */
static void ali_hw_setup(struct ali_snd *s, unsigned int rate, bool bs)
{
	u32 cs = (rate == 44100 ? 0x00000000 : rate == 32000 ? 0x03000000 : 0x02000000) | 0x2;	/* non-PCM */
	unsigned int i;

	ali_sys_modify(SYS_CLKGATE, 32, 0x20, 0);
	ali_sys_modify(SYS_RESET, 32, 0, 0x20);
	udelay(10);
	ali_sys_modify(SYS_RESET, 32, 0x20, 0);
	ali_sys_modify(SYS_APLL, 32, 0xC00, rate == 44100 ? 0x400 : rate == 32000 ? 0x800 : 0);
	for (i = 0xB0; i <= 0xBC; i += 4)
		wr(s, i, 0);
	wr(s, I2S_BASE, s->i2s_phys);
	wr16(s, I2S_CTRL, s->i2s_units);
	wr(s, SND_FADE, (ali_vol_reg(bs ? 100 : s->volume) << 16) | 0x2000);
	wr(s, 0x3C, 0x40);
	wr(s, 0x4C, 0x005A0000);
	wr(s, 0x50, 0);
	wr(s, 0x54, 0x80000000);
	wr(s, 0x50, 0x10);
	wr(s, I2S_CTRL, 0x02210000 | s->i2s_units);	/* L/R aligned, 32-bit words, stereo */
	wr(s, SND_INT_EN1, 1);				/* I2S sample count: one interrupt per frame */
	wr(s, SND_INT_EN2, 0x10001);
	wr(s, SND_INTF, 0x101);
	wr(s, 0x58, 0x10000);
	wr(s, SND_INTF, 0x707);
	wr(s, I2S_SAMP_THR, bs ? BS_PERIOD : PCM_PERIOD);
	wr16(s, I2S_LAST, 0);
	if (bs) {
		unsigned int d;

		for (d = 0; d <= DDP; d += DDP) {
			wr(s, SPO_BASE + d, d ? s->ddp_phys : s->spo_phys);
			wr16(s, SPO_LEN + d, s->spo_units);
			wr(s, SPO_FS + d, 0x10000);
			wr(s, SPO_CS_L + d, cs);
			wr(s, SPO_CS_R + d, d ? 2 : cs);
			wr(s, SPO_CTRL + d, d ? 0x1001C : 0x10014);	/* bitstream mode (the firmware's values) */
			wr(s, SPO_SAMP_THR + d, BS_PERIOD);
			wr16(s, SPO_LAST + d, 0);
		}
	}
}

static void ali_hw_stop(struct ali_snd *s)
{
	wr(s, SND_INTF, rd(s, SND_INTF) & ~0x70000);
	wr(s, SND_INTF, rd(s, SND_INTF) & ~0x7);
	wr(s, SND_INT_EN1, 0);
	wr(s, SND_INT_EN2, 0);
	writeb(0x07, s->regs + SND_INT_ST1);
	writeb(0x07, s->regs + SND_INT_UR);
	writeb(0x07, s->regs + SND_INT_RS);
}

/*
 * Where the engine reads, against frame "played": -1 .. 2 frames on (the ring is told apart that far: played is at most
 * half a frame early), *off units into that frame.
 */
static int ali_ring_at(struct ali_snd *s, unsigned int *off)
{
	unsigned int cur = readw(s->regs + I2S_CUR) % s->i2s_units, on = (cur / s->frame_units - s->played) % RING_FRAMES;

	*off = cur % s->frame_units;
	if (on == RING_FRAMES - 1 && !(*off < 2 && s->filled - s->played == on))	/* (or it has read all there is) */
		return -1;
	return on;
}

/*
 * The ring frames the engine has finished (to the nearest half), by its own read index.  Counting the sample-count
 * interrupts instead loses a frame for good whenever two of them come as one (interrupts off for longer than a
 * period): the ring was then topped up later and later, until the engine ran dry for a moment after every frame (the
 * sound 0.1 % slow) and played two frames, 43 ms, ahead of the position told to ALSA.
 */
static unsigned int ali_ring_done(struct ali_snd *s)
{
	unsigned int off;
	int on = ali_ring_at(s, &off);

	if (on < 0)
		return 0;
	return min((unsigned int)on + (off >= s->frame_units / 2), s->filled - s->played);
}

static irqreturn_t ali_snd_irq(int irq, void *data)
{
	struct ali_snd *s = data;
	struct snd_pcm_substream *sub = NULL;
	u8 st = readb(s->regs + SND_INT_ST1), ur = readb(s->regs + SND_INT_UR), rs = readb(s->regs + SND_INT_RS);
	unsigned int n;

	if (!(st | ur | rs))
		return IRQ_NONE;
	writeb(st, s->regs + SND_INT_ST1);
	writeb(ur, s->regs + SND_INT_UR);
	writeb(rs, s->regs + SND_INT_RS);
	spin_lock(&s->lock);
	if (ur && s->sub)
		s->hw_underruns++;
	if (s->sub && s->running) {
		for (n = ali_ring_done(s); n; n--) {
			/* a silent frame: hw_ptr stays, and ALSA is not told of a period (with a standing pointer it
			   would take the call for a lost buffer) */
			if (s->has_data[s->played % RING_FRAMES]) {
				s->done++;
				sub = s->sub;
			}
			s->played++;
		}
		ali_top_up(s, s->sub->runtime, true);
	}
	spin_unlock(&s->lock);
	if (sub)
		snd_pcm_period_elapsed(sub);
	return IRQ_HANDLED;
}

/* ---- PCM ops ------------------------------------------------------------------------------------------ */
static const struct snd_pcm_hardware ali_pcm_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S32_LE,
	.rates = SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000,
	.rate_min = 44100, .rate_max = 48000,
	.channels_min = 2, .channels_max = 2,
	.buffer_bytes_max = 64 * 1024,	/* = the preallocated buffer: hw_params never allocates (no-MMU fragmentation) */
	.period_bytes_min = PCM_PERIOD * 4, .period_bytes_max = PCM_PERIOD * 8,
	.periods_min = 2, .periods_max = 32,
};

static const struct snd_pcm_hardware ali_bs_hw = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = 48000, .rate_max = 48000,
	.channels_min = 2, .channels_max = 2,
	.buffer_bytes_max = 8 * BS_PERIOD * 4,	/* = the preallocated buffer (8 bursts) */
	.period_bytes_min = BS_PERIOD * 4, .period_bytes_max = BS_PERIOD * 4,
	.periods_min = 2, .periods_max = 8,
};

static void ali_vol_active(struct ali_snd *s, bool active)
{
	struct snd_kcontrol *k = s->vol_ctl;
	bool now = !(k->vd[0].access & SNDRV_CTL_ELEM_ACCESS_INACTIVE);

	if (now == active)
		return;
	if (active)
		k->vd[0].access &= ~SNDRV_CTL_ELEM_ACCESS_INACTIVE;
	else
		k->vd[0].access |= SNDRV_CTL_ELEM_ACCESS_INACTIVE;
	snd_ctl_notify(s->card, SNDRV_CTL_EVENT_MASK_INFO, &k->id);
}

static int ali_pcm_open(struct snd_pcm_substream *sub)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	int kind = sub->pcm->device;
	unsigned int period = kind == DEV_BS ? BS_PERIOD : PCM_PERIOD;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&s->lock, flags);
	if (s->sub) {
		spin_unlock_irqrestore(&s->lock, flags);
		return -EBUSY;			/* one output at a time */
	}
	s->sub = sub;
	s->kind = kind;
	spin_unlock_irqrestore(&s->lock, flags);
	sub->runtime->hw = kind == DEV_BS ? ali_bs_hw : ali_pcm_hw;
	ret = snd_pcm_hw_constraint_minmax(sub->runtime, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period, period);
	if (ret >= 0)
		ret = snd_pcm_hw_constraint_integer(sub->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0) {
		spin_lock_irqsave(&s->lock, flags);
		s->sub = NULL;
		spin_unlock_irqrestore(&s->lock, flags);
		return ret;
	}
	if (kind == DEV_BS)
		ali_vol_active(s, false);
	return 0;
}

static int ali_pcm_close(struct snd_pcm_substream *sub)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	ali_hw_stop(s);
	s->sub = NULL;
	spin_unlock_irqrestore(&s->lock, flags);
	if (s->silent || s->bad_bursts || s->hw_underruns)
		dev_info(s->dev, "%s: %lu silent periods (data not written in time), %u bursts not AC-3 "
			 "or of a bad length, %lu engine underruns\n", s->kind == DEV_BS ? "bypass" : "pcm", s->silent,
			 s->bad_bursts, s->hw_underruns);
	s->silent = s->hw_underruns = 0;
	s->bad_bursts = 0;
	if (s->kind == DEV_BS)
		ali_vol_active(s, true);
	return 0;
}

static int ali_pcm_hw_params(struct snd_pcm_substream *sub, struct snd_pcm_hw_params *p)
{
	return snd_pcm_lib_malloc_pages(sub, params_buffer_bytes(p));
}

static int ali_pcm_hw_free(struct snd_pcm_substream *sub)
{
	return snd_pcm_lib_free_pages(sub);
}

static int ali_pcm_prepare(struct snd_pcm_substream *sub)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	struct snd_pcm_runtime *rt = sub->runtime;
	struct ali_hdmi_audio a = { rt->rate, s->kind == DEV_BS, false };
	unsigned long flags;

	mutex_lock(&s->audio_lock);		/* a mute change cannot slip in between reading s->mute and the send */
	a.mute = s->mute;
	ali_display_set_audio(&a);		/* the transmitter's input, channel status, N/CTS (may sleep) */
	mutex_unlock(&s->audio_lock);
	spin_lock_irqsave(&s->lock, flags);
	ali_hw_stop(s);
	s->frame_units = 2 + rt->period_size / 2;
	s->i2s_units = RING_FRAMES * s->frame_units;
	s->spo_wr = 0;
	s->played = s->filled = 0;
	s->done = s->data = 0;
	s->fill_pos = 0;
	s->running = false;
	memset(s->i2s, 0, s->i2s_units * UNIT);
	ali_hw_setup(s, rt->rate, s->kind == DEV_BS);
	spin_unlock_irqrestore(&s->lock, flags);
	return 0;
}

static int ali_pcm_trigger(struct snd_pcm_substream *sub, int cmd)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	int ret = 0;

	spin_lock(&s->lock);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		s->running = true;
		ali_top_up(s, sub->runtime, true);
		wr(s, SND_INTF, rd(s, SND_INTF) | (s->kind == DEV_BS ? 0x70000 : 0x10000));
		break;
	case SNDRV_PCM_TRIGGER_STOP:
		s->running = false;
		wr(s, SND_INTF, rd(s, SND_INTF) & ~0x70000);
		break;
	default:
		ret = -EINVAL;
	}
	spin_unlock(&s->lock);
	return ret;
}

/* the application wrote: put what is complete into the ring at once (the interrupt may be a period away) */
static int ali_pcm_ack(struct snd_pcm_substream *sub)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (s->running && s->sub == sub)
		ali_top_up(s, sub->runtime, false);
	spin_unlock_irqrestore(&s->lock, flags);
	return 0;
}

static snd_pcm_uframes_t ali_pcm_pointer(struct snd_pcm_substream *sub)
{
	struct ali_snd *s = snd_pcm_substream_chip(sub);
	struct snd_pcm_runtime *rt = sub->runtime;
	unsigned int off;
	int on;

	/* what of the frame playing is out already: SNDRV_PCM_IOCTL_DELAY is to the sample, not to the period */
	rt->delay = 0;
	if (s->running && s->filled != s->played) {
		on = ali_ring_at(s, &off);
		off = off < 2 ? 0 : (off - 2) * 2;
		if (on < 0)
			rt->delay = rt->period_size - off;
		else if (s->has_data[s->played % RING_FRAMES])
			rt->delay = -(snd_pcm_sframes_t)min_t(unsigned int, on * rt->period_size + off,
							      (s->filled - s->played) * rt->period_size);
	}
	return (s->done % rt->periods) * rt->period_size;
}

static struct snd_pcm_ops ali_pcm_ops = {
	.open		= ali_pcm_open,
	.close		= ali_pcm_close,
	.ioctl		= snd_pcm_lib_ioctl,
	.hw_params	= ali_pcm_hw_params,
	.hw_free	= ali_pcm_hw_free,
	.prepare	= ali_pcm_prepare,
	.trigger	= ali_pcm_trigger,
	.pointer	= ali_pcm_pointer,
	.ack		= ali_pcm_ack,
};

/* ---- controls ----------------------------------------------------------------------------------------- */
static int ali_vol_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 100;
	return 0;
}

static int ali_vol_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct ali_snd *s = snd_kcontrol_chip(k);

	u->value.integer.value[0] = s->volume;
	return 0;
}

static int ali_vol_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct ali_snd *s = snd_kcontrol_chip(k);
	unsigned int v = clamp_t(long, u->value.integer.value[0], 0, 100);
	unsigned long flags;

	if (v == s->volume)
		return 0;
	spin_lock_irqsave(&s->lock, flags);
	s->volume = v;
	if (s->sub && s->kind == DEV_PCM)
		ali_set_volume_reg(s);
	spin_unlock_irqrestore(&s->lock, flags);
	return 1;
}

static int ali_mute_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct ali_snd *s = snd_kcontrol_chip(k);

	u->value.integer.value[0] = !s->mute;
	return 0;
}

static int ali_mute_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct ali_snd *s = snd_kcontrol_chip(k);
	bool mute = !u->value.integer.value[0];
	struct ali_hdmi_audio a;

	mutex_lock(&s->audio_lock);
	if (mute == s->mute) {
		mutex_unlock(&s->audio_lock);
		return 0;
	}
	s->mute = mute;
	ali_display_get_audio(&a);
	a.mute = mute;
	ali_display_set_audio(&a);		/* the HDMI transmitter's audio-only mute */
	mutex_unlock(&s->audio_lock);
	return 1;
}

static const struct snd_kcontrol_new ali_vol_ctl = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = "PCM Playback Volume",
	.info = ali_vol_info, .get = ali_vol_get, .put = ali_vol_put,
};

static const struct snd_kcontrol_new ali_mute_ctl = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = "PCM Playback Switch",
	.info = snd_ctl_boolean_mono_info, .get = ali_mute_get, .put = ali_mute_put,
};

/* ---- probe -------------------------------------------------------------------------------------------- */
static void *ali_ring(size_t size, phys_addr_t *phys)
{
	void *p = alloc_pages_exact(size, GFP_KERNEL | __GFP_ZERO);

	if (!p)
		return NULL;
	dma_cache_wback_inv((unsigned long)p, size);	/* zeros to RAM before the uncached view is used */
	*phys = virt_to_phys(p);
	return (void *)KSEG1ADDR(*phys);
}

#define I2S_RING_BYTES	(RING_FRAMES * (2 + BS_PERIOD / 2) * UNIT)
#define SPO_RING_UNITS	(RING_FRAMES * SPO_FRAME_MAX)

static int ali_snd_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct ali_snd *s;
	int ret, d;

	ret = snd_card_new(&pdev->dev, SNDRV_DEFAULT_IDX1, "ALiHDMI", THIS_MODULE, sizeof(*s), &card);
	if (ret)
		return ret;
	s = card->private_data;
	s->card = card;
	s->dev = &pdev->dev;
	s->volume = 40;				/* the firmware's default (engine 0x3C) */
	spin_lock_init(&s->lock);
	mutex_init(&s->audio_lock);
	s->regs = devm_ioremap_resource(&pdev->dev, res);
	s->irq = platform_get_irq(pdev, 0);
	if (IS_ERR(s->regs) || s->irq < 0) {
		ret = -ENODEV;
		goto free_card;
	}
	s->spo_units = SPO_RING_UNITS;
	s->i2s = ali_ring(I2S_RING_BYTES, &s->i2s_phys);
	s->spo = ali_ring(SPO_RING_UNITS * UNIT, &s->spo_phys);
	s->ddp = ali_ring(SPO_RING_UNITS * UNIT, &s->ddp_phys);
	if (!s->i2s || !s->spo || !s->ddp) {
		ret = -ENOMEM;
		goto free_rings;
	}
	ali_hw_stop(s);
	ret = devm_request_irq(&pdev->dev, s->irq, ali_snd_irq, 0, "ali-snd", s);
	if (ret)
		goto free_rings;

	strcpy(card->driver, "ali-snd");
	strcpy(card->shortname, "ALi HDMI");
	strcpy(card->longname, "ALi C3503D sound engine, HDMI output");
	for (d = DEV_PCM; d <= DEV_BS; d++) {
		ret = snd_pcm_new(card, d == DEV_BS ? "HDMI Bypass" : "HDMI PCM", d, 1, 0, &pcm);
		if (ret)
			goto free_rings;
		pcm->private_data = s;
		strcpy(pcm->name, d == DEV_BS ? "HDMI Bypass (IEC 61937 AC-3)" : "HDMI PCM");
		snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &ali_pcm_ops);
		/* the buffers are allocated here, once, at their maximum (buffer_bytes_max): hw_params then always takes
		 * the preallocated one and playback never asks a fragmented no-MMU heap for contiguous pages */
		snd_pcm_lib_preallocate_pages_for_all(pcm, SNDRV_DMA_TYPE_CONTINUOUS,
						      snd_dma_continuous_data(GFP_KERNEL),
						      d == DEV_BS ? 8 * BS_PERIOD * 4 : 64 * 1024,
						      d == DEV_BS ? 8 * BS_PERIOD * 4 : 64 * 1024);
	}
	s->vol_ctl = snd_ctl_new1(&ali_vol_ctl, s);
	ret = snd_ctl_add(card, s->vol_ctl);
	if (!ret)
		ret = snd_ctl_add(card, snd_ctl_new1(&ali_mute_ctl, s));
	if (!ret)
		ret = snd_card_register(card);
	if (ret)
		goto free_rings;
	platform_set_drvdata(pdev, card);
	dev_info(&pdev->dev, "HDMI sound card: PCM (S16/S32, 44.1/48 kHz) and AC-3 bypass, IRQ %d\n", s->irq);
	return 0;
free_rings:
	if (s->i2s)
		free_pages_exact((void *)KSEG0ADDR(s->i2s_phys), I2S_RING_BYTES);
	if (s->spo)
		free_pages_exact((void *)KSEG0ADDR(s->spo_phys), SPO_RING_UNITS * UNIT);
	if (s->ddp)
		free_pages_exact((void *)KSEG0ADDR(s->ddp_phys), SPO_RING_UNITS * UNIT);
free_card:
	snd_card_free(card);
	return ret;
}

static int ali_snd_remove(struct platform_device *pdev)
{
	struct snd_card *card = platform_get_drvdata(pdev);
	struct ali_snd *s = card->private_data;
	phys_addr_t i2s = s->i2s_phys, spo = s->spo_phys, ddp = s->ddp_phys;

	ali_hw_stop(s);
	devm_free_irq(&pdev->dev, s->irq, s);
	snd_card_free(card);
	free_pages_exact((void *)KSEG0ADDR(i2s), I2S_RING_BYTES);
	free_pages_exact((void *)KSEG0ADDR(spo), SPO_RING_UNITS * UNIT);
	free_pages_exact((void *)KSEG0ADDR(ddp), SPO_RING_UNITS * UNIT);
	return 0;
}

static struct platform_driver ali_snd_driver = {
	.probe	= ali_snd_probe,
	.remove	= ali_snd_remove,
	.driver	= { .name = "ali-snd" },
};
module_platform_driver(ali_snd_driver);

MODULE_DESCRIPTION("ALi C3503D sound engine: HDMI PCM and AC-3 bypass");
MODULE_ALIAS("platform:ali-snd");
MODULE_LICENSE("GPL");
