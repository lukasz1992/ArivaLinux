/*
 * ALi C3503D display output and HDMI transmitter (Ferguson Ariva 54)
 *
 * Only the digital path is driven: display engine (DE: VOU 0xB8006000, VP 0xB8006100), its clocks, the HDMI PHY/PLL
 * (0xB8000608, 0xB8000630..634) and the transmitter (0xB802A000).  The analogue outputs (TV encoder, SCART) are left
 * alone.  Nothing here is a replayed register recording: every step follows the vendor firmware's HDMI
 * library ("family 5" = C3503) or the vendor display code it shares, noted at each step.
 *
 * Display engine (vendor reference display code, as the vendor firmware uses it on the C3503):
 *   VP init = sdhd_VPOInitRegs (+0x90 control: b0 register mask, b8 progressive output, b23 enhance off; +0x4C
 *   enhance coefficients; +0x88 background; +0x94/+0x98 line-buffer latency), VOU timing = mini_vou_hal_config_para
 *   computed from the CEA-861 timing (all horizontal values in half-pixel units), +0x04 interrupt mask
 *   (VBLANK|LM1[|LM2]), +0x30 line marks, +0x64..+0x6C YCbCr->RGB matrix (BT.709).  The C3503 has the timing set
 *   twice (+0x0C..+0x2C, +0x40..+0x5C), the HD select in VOU +0x00 b4 and the output-path registers +0x7C..+0x84.
 *   Pixel clock: 0xB8000078 b12..11 (2 = 74.25 MHz, 3 = 148.5 MHz), b10..8 TMDS class (written by the PHY code), b16
 *   HDMI clock on.
 *
 * HDMI PHY (vendor firmware sequence and helpers): TMDS class t (firmware hdmi_tmds_clk: 0 = 27 MHz, 5 =
 *   74.25, 8 = 148.5), PLL dividers in 0x608/0x630..0x634, calibration from OTP byte 0x384 bits 28..22, PLL lock
 *   0x633 b7, drive levels +0x0B..+0x0D, +0x9B.  PHY power: 0x634 b7..6 (1 = down).
 *
 * Transmitter (vendor firmware: hdmi_init_hw_config, hdmi_start_transmit, ISR):
 *   +05 interrupt source (write back to clear), +06 mask (1 = masked; firmware 0x6C: MDI, HDCP, IFM error, control
 *   packet on), +07 control (b0 SRST, b1 PHY power-down, b2..6 packet enables), +08 status (b0 hot plug), +09 CFG0
 *   (b7 NOTICE_HIGH, b1..0 I2S mode), +0A CFG1 (b1 S/PDIF in, b2 DVI), +0E CFG5 (b2/b3 audio input forced 0, b4 CTS
 *   update, b6 mute type), +0F CFG6 (b1/b2 PHY sync pulses, b3 receiver-sense (PORD) mask, b7..6 packing), +0D b7 CMU
 *   ready flag (write 1 to clear), +27..+2A BIST, +55 b6 black screen, +58 CTS by hardware, +61 N/CTS port,
 *   packets: +68 type, +67 version, +69 length, +62 payload, +FF commit.  HDCP is not supported.
 *   The MDI (hot plug) and control-packet latches and the PORD latch only drop when their mask bit is toggled: the
 *   firmware's interrupt handler toggles +06 b0 and +0F b3 on every interrupt and leaves +0F b3 set.
 *   CEC: +6E logical address (b3..0), b5 interrupt mask; +6F b2 reset; +71 status (write back to clear: b0 no
 *   acknowledge, 0x20 TX done, 0x40 RX end of message); +74 TX index | 0x10, +75 TX data, +76 control (0x08 RX clear,
 *   0x40 EOM, 0x80 TX enable); +77 RX count-1 / index, +78 RX data; +79 bus clock in MHz (from 0x78 b10..8),
 *   +7A divider (b7 broadcast), +7B low count.
 *
 * Interfaces (on the platform device, /sys/devices/platform/ali-hdmi/):
 *   mode       rw  720p50 720p60 1080i50 1080i60 1080p50 1080p60 1080p5994, or "auto" (best mode the TV lists, 50 Hz first);
 *                  a DVI sink gets no interlaced mode (refused here, replaced by the progressive one at plug-in)
 *   modes      ro  the modes, '*' = listed by the TV's EDID
 *   connected  ro  0/1 (hot plug)
 *   sink       ro  none / dvi / hdmi
 *   edid       ro  binary, the EDID read at the last plug-in (128 or 256 bytes)
 *   irq_stats  ro  interrupt counters (total, per source, without a source, throttled)
 *   cec_phys_addr ro  a.b.c.d from the EDID;  cec_logical_addr ro (15 = unregistered)
 *   /dev/cec0  write(): send one CEC frame (1..16 bytes, header first), returns the length or -EIO when not
 *              acknowledged; read(): one received frame per call (blocks unless O_NONBLOCK); poll().
 *              The driver claims a Tuner logical address (3, 6, 7, 10) after a plug-in and answers Give Physical
 *              Address and Get CEC Version itself; every frame received is also queued for read().
 */
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_data/ali-sys.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define WIN_BASE	0x18000000UL
#define WIN_SIZE	0x2B000UL

/* system block (window offsets) */
#define SYS_CHIP	0x000		/* b31..16 chip id (0x3503) */
#define SYS_028		0x028		/* b1 set when the output starts (firmware VPO) */
#define SYS_CLKGATE	0x060		/* b3..2 display clocks, pulsed at VPO open */
#define SYS_CLK		0x078		/* b16 HDMI clock on, b12..11 pixel clock, b10..8 TMDS class */
#define SYS_RST		0x080		/* b3..1 display resets (pulsed) */
#define PLL_608		0x608		/* b7..5 TMDS range, b4 */
#define PLL_630		0x630
#define PLL_631		0x631		/* b0 PLL reset pulse, b7..4 OTP calibration */
#define PLL_632		0x632		/* b0 "no calibration", b7..4 divider */
#define PLL_633		0x633		/* b7 lock (read-only) */
#define PLL_634		0x634		/* b7..6 PHY power-down */

/* display engine */
#define VOU		0x6000
#define VP		0x6100
#define VOU_CTRL	0x00		/* b0 play, b2 register mask off (1 = take new values), b4 HD */
#define VOU_ISR		0x04
#define VOU_LM		0x30
#define VOU_Y2R0	0x64
#define VOU_OUT_7C	0x7C
#define VOU_OUT_80	0x80
#define VOU_OUT_84	0x84
#define VP_ENH		0x4C
#define VP_BG		0x88
#define VP_ERRISR	0x8C
#define VP_CTRL		0x90
#define VP_LAT0		0x94
#define VP_LAT1		0x98
#define VP_9C		0x9C
#define VP_WIDTH	0xB8
#define VP_DC		0xDC
#define VP_EC		0xEC

/* transmitter, in the window */
#define TX		0x2A000
#define TX_INT		0x05
#define TX_INT_MASK	0x06
#define TX_CTRL		0x07
#define TX_STATUS	0x08
#define TX_CFG0		0x09
#define TX_CFG1		0x0A
#define TX_CFG2		0x0B
#define TX_CFG3		0x0C
#define TX_CFG4		0x0D
#define TX_CFG5		0x0E
#define TX_CFG6		0x0F
#define TX_HBR		0x26
#define TX_BIST		0x27
#define TX_HDCP_ST	0x2E
#define TX_HDCP_CTL	0x2F
#define TX_I2S_UV	0x55
#define TX_CTS_CTRL	0x58
#define TX_NCTS		0x61
#define TX_PKT_DATA	0x62
#define TX_PKT_VER	0x67
#define TX_PKT_TYPE	0x68
#define TX_PKT_LEN	0x69
#define TX_OPT		0x6D
#define TX_BLACK	0x90		/* +90..+95: Y, Cb, Cr of the blank picture */
#define TX_9B		0x9B
#define TX_PKT_COMMIT	0xFF
#define CEC_OPT1	0x6E
#define CEC_OPT2	0x6F
#define CEC_STATUS	0x71
#define CEC_TX_ADDR	0x74
#define CEC_TX_DATA	0x75
#define CEC_CTRL	0x76
#define CEC_RX_ADDR	0x77
#define CEC_RX_DATA	0x78
#define CEC_BIU		0x79
#define CEC_DIV		0x7A
#define CEC_LOW		0x7B

#define CTRL_SRST	0x01
#define CTRL_PDB	0x02		/* 1 = PHY powered down */
#define CTRL_PKTS	0x7C		/* generic, SPD, MPEG, audio, AVI packets on */
#define ST_HTPLG	0x01
#define INT_MDI		0x01
#define INT_HDCP	0x02
#define INT_IFM_ERR	0x10
#define INT_CTRL_PKT	0x80
#define INT_MASK_FW	0x6C		/* firmware: FIFO over/underrun, InfoFrame done, N/CTS done masked */
#define CFG6_PORD_MASK	0x08
#define CFG4_CMU_RDY	0x80
#define CEC_ST_NACK	0x01
#define CEC_ST_TXDONE	0x20
#define CEC_ST_RXEOM	0x40

#define OTP_PHY_CAL	0x384		/* firmware PHY calibration: OTP byte 900, bits 28..22 */

/* the firmware's TMDS clock classes (hdmi_tmds_clk at 24 bit colour) */
enum { TMDS_27 = 0, TMDS_74 = 5, TMDS_148 = 8 };

/*
 * CEA-861 timing.  vbp is per field for interlaced modes; va is the frame height.  The VOU registers are computed
 * from it (mini_vou_hal_config_para's values for 720p/1080i come out of the same formulas).  voff/voff20 are the
 * "unused field" values: the vendor reference's for 720p, the firmware's for 1080p.
 */
struct ali_mode {
	const char *name;
	u16 width, height;
	u8 interlaced, hz, vic;
	u8 tmds;			/* TMDS_74 / TMDS_148 */
	u8 declk;			/* 0x78 b12..11 */
	u16 htotal, hsync, hbp;
	u16 vtotal, vsync, vbp;
	u16 voff, voff20;
};

#define MODE(n, w, h, i, hz, vic, t, c, ht, hs, hb, vt, vs, vb, o, o2) \
	{ #n, w, h, i, hz, vic, t, c, ht, hs, hb, vt, vs, vb, o, o2 }
static const struct ali_mode ali_modes[] = {
	MODE(720p50,  1280, 720,  0, 50, 19, TMDS_74,  2, 1980, 40, 220, 750,  5, 20, 0x07FF, 0x1FFF),
	MODE(720p60,  1280, 720,  0, 60, 4,  TMDS_74,  2, 1650, 40, 220, 750,  5, 20, 0x07FF, 0x1FFF),
	MODE(1080i50, 1920, 1080, 1, 50, 20, TMDS_74,  2, 2640, 44, 148, 1125, 5, 15, 0x7FFF, 0x7FFF),
	MODE(1080i60, 1920, 1080, 1, 60, 5,  TMDS_74,  2, 2200, 44, 148, 1125, 5, 15, 0x7FFF, 0x7FFF),
	MODE(1080p50, 1920, 1080, 0, 50, 31, TMDS_148, 3, 2640, 44, 148, 1125, 5, 36, 0x7FFF, 0x7FFF),
	MODE(1080p60, 1920, 1080, 0, 60, 16, TMDS_148, 3, 2200, 44, 148, 1125, 5, 36, 0x7FFF, 0x7FFF),
	/* 59.946 Hz for 29.97 material, the line 2 pixels longer at the same clock (no fractional PLL known) */
	MODE(1080p5994, 1920, 1080, 0, 60, 16, TMDS_148, 3, 2202, 44, 148, 1125, 5, 36, 0x7FFF, 0x7FFF),
};
/* "auto": the first of these the TV lists (50 Hz first, progressive before interlaced) */
static const char * const ali_auto_order[] = {
	"1080p50", "720p50", "1080i50", "1080p60", "720p60", "1080i60",
};

#define CEC_RXQ		16
struct cec_frame {
	u8 len;
	u8 data[16];
};

struct ali_irq_stats {
	unsigned int total, mdi, hdcp, ifm_err, ctrl_pkt, cmu, cec, empty, throttled;
};

struct ali_hdmi {
	struct device *dev;
	void __iomem *win;
	struct i2c_adapter *ddc;
	int irq;
	struct mutex lock;		/* mode, link state, EDID */
	spinlock_t reg_lock;		/* read-modify-write of transmitter registers (the IRQ toggles mask bits) */
	struct work_struct hpd_work;
	struct delayed_work watch;	/* 1 s: hot-plug poll, re-enables a throttled IRQ */
	struct ali_irq_stats st;
	unsigned int irq_burst;
	unsigned long irq_burst_start;
	bool irq_off;
	const struct ali_mode *mode;
	u8 phy_cal;			/* OTP PHY calibration (0: none) */
	bool auto_mode, connected, transmitting;
	bool off;			/* sysfs "output": no picture and sound out, CEC stays */
	struct ali_hdmi_audio audio;	/* from the sound driver (ali_display_set_audio) */
	enum { SINK_NONE, SINK_DVI, SINK_HDMI } sink;
	u8 edid[256];
	unsigned int edid_len;
	u8 tv_vics[64];
	unsigned int n_vics;
	u16 phys_addr;
	/* CEC */
	struct mutex cec_tx_lock;
	wait_queue_head_t cec_txq, cec_rxq;
	spinlock_t cec_lock;
	u8 cec_txstat;
	struct cec_frame rxq[CEC_RXQ];
	unsigned int rx_head, rx_tail;
	u8 cec_la;
	struct work_struct cec_work;	/* automatic answers */
	struct cec_frame cec_pending;
	struct miscdevice misc;
};

static char *mode_param;
module_param_named(mode, mode_param, charp, 0444);
MODULE_PARM_DESC(mode, "output mode at start (720p50 ... 1080p60, auto); default: the board's");

static inline u8 tx_r(struct ali_hdmi *h, unsigned int o) { return readb(h->win + TX + o); }
static inline void tx_w(struct ali_hdmi *h, unsigned int o, u8 v) { writeb(v, h->win + TX + o); }
static inline void tx_m(struct ali_hdmi *h, unsigned int o, u8 clr, u8 set)
{
	unsigned long flags;

	spin_lock_irqsave(&h->reg_lock, flags);
	tx_w(h, o, (tx_r(h, o) & ~clr) | set);
	spin_unlock_irqrestore(&h->reg_lock, flags);
}
/* the SYS block is shared with other drivers (sound, video engine, RTC): its changes go through the common lock */
static inline void sys_m8(struct ali_hdmi *h, unsigned int o, u8 clr, u8 set)
{
	ali_sys_modify(o, 8, clr, set);
}
static inline void sys_m32(struct ali_hdmi *h, unsigned int o, u32 clr, u32 set)
{
	ali_sys_modify(o, 32, clr, set);
}
static inline void vou_w(struct ali_hdmi *h, unsigned int o, u32 v) { writel(v, h->win + VOU + o); }
static inline void vou_m(struct ali_hdmi *h, unsigned int o, u32 clr, u32 set)
{
	writel((readl(h->win + VOU + o) & ~clr) | set, h->win + VOU + o);
}
static inline void vp_w(struct ali_hdmi *h, unsigned int o, u32 v) { writel(v, h->win + VP + o); }
static inline void vp_m(struct ali_hdmi *h, unsigned int o, u32 clr, u32 set)
{
	writel((readl(h->win + VP + o) & ~clr) | set, h->win + VP + o);
}

/* the MDI and PORD latches only drop when their mask bit is toggled (see the interrupt handler) */
static void ali_drop_latches(struct ali_hdmi *h)
{
	tx_m(h, TX_INT_MASK, 0, INT_MDI);
	tx_m(h, TX_CFG6, 0, CFG6_PORD_MASK);
	tx_m(h, TX_INT_MASK, INT_MDI, 0);
	tx_m(h, TX_CFG6, CFG6_PORD_MASK, 0);
}

/* TMDS class in 0x78 b10..8 and the PLL range in 0x608 b7..5 */
static u8 ali_tmds_class(unsigned int t)
{
	return t == TMDS_148 ? 3 : t == TMDS_74 ? 2 : 0;
}

static u8 ali_tmds_range(unsigned int t)
{
	return t == TMDS_148 ? 4 : t == TMDS_74 ? 3 : 0;
}

/* ---- display engine (vendor reference display code) ------------------------------------------------------ */
/*
 * VPO open: display clocks and resets, as the firmware does before the first mode.  SYS_RST bit 1 is also what
 * drivers/media/ali-ve.c pulses as the video decoder reset; whether it is one reset or two is to be checked on the
 * hardware.
 */
static void ali_de_open(struct ali_hdmi *h)
{
	sys_m8(h, SYS_RST, 0x0E, 0x0C);
	sys_m8(h, SYS_RST, 0x0E, 0);
	sys_m8(h, SYS_CLKGATE, 0x0C, 0x0C);
	sys_m8(h, SYS_CLKGATE, 0x0C, 0);
	sys_m8(h, SYS_RST, 0x0E, 0x02);
	sys_m8(h, SYS_RST, 0x0E, 0);
	sys_m8(h, SYS_028, 0, 0x02);
}

/* sdhd_VPOInitRegs, the part the C3503 firmware runs */
static void ali_vp_init(struct ali_hdmi *h)
{
	static const u16 enh[10] = { 0, 0x100, 0, 0, 0, 0x100, 0, 0x100, 0, 0x100 };
	unsigned int i;

	vp_w(h, VP_CTRL, 0x00000001);			/* register mask */
	vp_m(h, VP_CTRL, 0, BIT(23));			/* enhance off */
	vp_w(h, VP_9C, 0);				/* no FBC, no global k */
	for (i = 0; i < ARRAY_SIZE(enh); i++)		/* mini_sdhd_enhance_write */
		vp_w(h, VP_ENH, enh[i] << 16 | BIT(4) | i);
	vp_w(h, VP_BG, 0x00108080);			/* background: black (Y 0x10, Cb/Cr 0x80) */
	vp_w(h, VP_ERRISR, 0);
	for (i = 0; i < 8; i++) {			/* mini_hal_sdhd_lat */
		vp_w(h, VP_LAT0, (0x8 + i) << 8);
		vp_w(h, VP_LAT1, 0x0000000F);
	}
	vp_w(h, VP_LAT0, 0);				/* field based */
	vp_w(h, VP_LAT0, 0x00010000);
	vp_w(h, VP_DC, 0);
	vp_m(h, VP_CTRL, BIT(0), 0);			/* mask off */
	vp_w(h, VP_EC, 0x00040000);
	/* VOU output path: the firmware brings the enables up one at a time */
	vou_w(h, VOU_CTRL, 0);
	vou_m(h, VOU_OUT_84, 0, 0x00000100);
	vou_m(h, VOU_OUT_84, 0, 0x00004000);
	vou_w(h, VOU_OUT_7C, 0x00010000);
	vou_m(h, VOU_OUT_80, 0, 0x00010000);
	vou_m(h, VOU_OUT_84, 0, 0x00010000);
	vou_m(h, VOU_OUT_80, 0, 0x00020000);
	vou_m(h, VOU_OUT_84, 0, 0x00020000);
}

/* mini_vou_hal_config_para, generalised: both register banks */
static void ali_vou_timing(struct ali_hdmi *h, const struct ali_mode *m)
{
	u32 ht2 = 2 * m->htotal, hs2 = 2 * m->hsync, hstart = 2 * (m->hsync + m->hbp);
	u32 hend = hstart + 2 * m->width, va = m->interlaced ? m->height / 2 : m->height;
	u32 v1 = m->vsync + m->vbp, top = v1 + 11, lm2, isr, r[8];
	unsigned int i;

	r[0] = hs2 << 16 | ht2;					/* +10 hsync | 2 x htotal */
	r[1] = hend << 16 | (hstart - 4);			/* +14 active end | start */
	r[2] = m->vsync << 16 | m->vtotal;			/* +18 vsync | vtotal */
	r[4] = 0;
	if (m->interlaced) {
		u32 v2 = (m->vtotal + 1) / 2;			/* first line of field 2 */

		r[3] = (0x8000 | (v2 + m->vsync)) << 16 | 0x8000 | v2;	/* +1C field-2 vsync (half line) */
		r[4] = m->htotal;				/* +20 half line */
		r[5] = (v1 + va) << 16 | v1;			/* +24 field-1 active */
		r[6] = (v2 + v1 + va) << 16 | (v2 + v1);	/* +28 field-2 active */
		r[7] = m->vtotal << 16 | v2;			/* +2C */
		lm2 = v2 + top;
		isr = 0x34;					/* VBLANK | LM1 | LM2 */
	} else {
		r[3] = m->voff << 16 | m->voff;
		r[4] = m->voff20;
		r[5] = (v1 + va) << 16 | v1;
		r[6] = m->voff << 16 | m->voff;
		r[7] = m->vtotal << 16 | m->voff;
		lm2 = 0x07FF;
		isr = 0x14;					/* VBLANK | LM1 */
	}
	vou_w(h, 0x0C, m->vtotal << 16 | ht2);
	for (i = 0; i < 8; i++) {
		vou_w(h, 0x10 + 4 * i, r[i]);
		vou_w(h, 0x40 + 4 * i, r[i]);
	}
	vou_m(h, VOU_LM, 0xFFFF, top);				/* mini_vou_hal_set_lm_position */
	vou_m(h, VOU_LM, 0xFFFF0000, lm2 << 16);
	vou_w(h, VOU_ISR, isr);
}

/* the firmware's VPO tv-system change, HD output, RGB to the transmitter */
static void ali_de_set_mode(struct ali_hdmi *h, const struct ali_mode *m)
{
	vou_w(h, VOU_CTRL, 0x04);				/* stop */
	vp_m(h, VP_LAT1, 0, BIT(16));
	vp_m(h, VP_CTRL, 0, BIT(0));				/* register mask */
	vp_m(h, VP_CTRL, BIT(8), m->interlaced ? 0 : BIT(8));	/* mini_sdhd_output_mode: progressive */
	vp_w(h, VP_WIDTH, m->width);
	vou_w(h, VOU_CTRL, 0);
	sys_m32(h, SYS_CLK, 0x1FF00, 0);			/* pixel clock and HDMI clock off */
	vou_m(h, VOU_OUT_84, 0, 0x200);				/* HD path */
	vou_m(h, VOU_OUT_84, 0, 0x400);
	vou_m(h, VOU_OUT_80, 0, 0x200);
	vou_m(h, VOU_OUT_80, 0, 0x400);
	vou_w(h, VOU_Y2R0, 0x0037012A);				/* mini_vou_hal_set_ycbcr2rgb_coef(HD) */
	vou_w(h, VOU_Y2R0 + 4, 0x021D0089);
	vou_w(h, VOU_Y2R0 + 8, 0x000001CB);
	vou_w(h, VOU_CTRL, 0x10);				/* HD */
	sys_m32(h, SYS_CLK, 0x1FF00, m->declk << 11 | ali_tmds_class(m->tmds) << 8);
	ali_vou_timing(h, m);
	vou_w(h, VOU_CTRL, 0x14);				/* take the new values */
	vp_m(h, VP_CTRL, BIT(0), 0);
	vou_w(h, VOU_CTRL, 0x15);				/* play */
}

/* after the PHY: the output path enables (firmware, 20 ms after the PHY set-up) */
static void ali_de_out_on(struct ali_hdmi *h)
{
	msleep(20);
	vou_w(h, VOU_CTRL, 0x11);
	vou_m(h, VOU_OUT_80, 0, 0x2);
	vou_m(h, VOU_OUT_84, 0, 0x2);
	vou_m(h, VOU_OUT_80, 0, 0x100000);
	vou_m(h, VOU_OUT_84, 0, 0x100000);
	vou_w(h, VOU_CTRL, 0x15);
}

/* ---- HDMI PHY -------------------------------------------------------- */
static void ali_phy_power(struct ali_hdmi *h, bool on)		/* PHY power up/down */
{
	sys_m8(h, PLL_634, 0x40, on ? 0 : 0x40);
	sys_m8(h, PLL_634, 0x80, on ? 0 : 0x80);
	udelay(5);
}

/* PLL dividers */
static void ali_phy_div(struct ali_hdmi *h, u8 p1, u8 p2, u8 p3, u8 p4, u8 p5, u8 p6, u8 p7)
{
	sys_m8(h, PLL_632, 0xF0, p1 << 4);
	sys_m8(h, PLL_630, 0x10, (p2 & 1) << 4);
	sys_m8(h, PLL_634, 0x18, (p3 & 3) << 3);
	sys_m8(h, PLL_633, 0x03, p7 & 3);
	sys_m8(h, PLL_633, 0x04, (p5 & 1) << 2);
	sys_m8(h, PLL_633, 0x08, (p4 & 1) << 3);
	sys_m8(h, PLL_630, 0x08, 0);
	sys_m8(h, PLL_633, 0x30, (p6 & 3) << 4);
}

static void ali_phy_config(struct ali_hdmi *h, unsigned int t)
{
	int i;

	sys_m8(h, SYS_CLK + 1, 0x07, ali_tmds_class(t));	/* 0x78 b10..8 */
	sys_m8(h, PLL_608, 0x10, 0);
	sys_m8(h, PLL_608, 0xE0, ali_tmds_range(t) << 5);
	sys_m8(h, PLL_632, 0x0C, 0);
	sys_m8(h, PLL_630, 0x20, 0);
	sys_m8(h, PLL_630, 0, 0x80);
	sys_m8(h, PLL_634, 0, 0x40);
	sys_m8(h, PLL_634, 0, 0x80);
	sys_m8(h, PLL_630, 0, 0x40);
	if (!h->phy_cal) {
		sys_m8(h, PLL_632, 0, 0x01);
	} else {
		sys_m8(h, PLL_632, 0x01, 0);
		sys_m8(h, PLL_631, 0xF0, (h->phy_cal & 0xF) << 4);
	}
	if (t == TMDS_74)
		ali_phy_div(h, 4, 1, 1, 0, 0, 1, 2);
	else if (t == TMDS_148)
		ali_phy_div(h, 4, 1, 0, 1, 1, 0, 2);
	else
		ali_phy_div(h, 10, 1, 2, 1, 0, 2, 1);
	sys_m8(h, PLL_631, 0, 0x01);				/* PLL reset pulse */
	udelay(100);
	sys_m8(h, PLL_631, 0x01, 0);
	sys_m8(h, PLL_630, 0x80, 0);
	for (i = 0; !(readb(h->win + PLL_633) & 0x80); i++) {	/* the firmware waits without a limit */
		if (i == 2000) {
			dev_warn(h->dev, "HDMI PLL not locked (0x633 = %02x)\n", readb(h->win + PLL_633));
			break;
		}
		usleep_range(100, 200);		/* h->lock is a mutex: up to 0.2 s must not stall the box */
	}
	udelay(100);
	tx_m(h, TX_CFG6, 0, 0x02);
	tx_m(h, TX_CFG6, 0x02, 0);
	tx_m(h, TX_CFG6, 0, 0x04);
	tx_m(h, TX_CFG6, 0x04, 0);
	/* drive levels */
	if (t == TMDS_148) {
		tx_m(h, TX_CFG2, 0x70, 0x10);
		tx_m(h, TX_CFG2, 0x07, 0);
		tx_m(h, TX_CFG3, 0x70, 0x10);
		tx_m(h, TX_CFG4, 0x70, 0x50);
		tx_m(h, TX_CFG4, 0x0C, 0x04);
		tx_m(h, TX_CFG4, 0x03, 0);
		tx_m(h, TX_9B, 0x1F, 0x06);
	} else {
		tx_m(h, TX_CFG2, 0x70, 0);
		tx_m(h, TX_CFG2, 0x07, 0);
		tx_m(h, TX_CFG3, 0x70, 0x50);
		tx_m(h, TX_CFG4, 0x70, 0x30);
		tx_m(h, TX_CFG4, 0x0C, 0x04);
		tx_m(h, TX_CFG4, 0x03, 0);
		tx_m(h, TX_9B, 0x1F, 0x04);
	}
	sys_m8(h, PLL_634, 0x40, 0);				/* PHY on */
	sys_m8(h, PLL_634, 0x80, 0);
}

/* firmware: a word that reads back as the chip id twice is "no data" */
static u8 ali_phy_read_cal(struct ali_hdmi *h)
{
	u32 id = readl(h->win + SYS_CHIP) >> 16, w;

	if (ali_otp_read_word(OTP_PHY_CAL, &w) || w == (id << 16 | id))
		return 0;
	return (w >> 22) & 0x7F;
}

/* CEC bus clock from the pixel clock selection (family 5) */
static void ali_cec_biu(struct ali_hdmi *h)
{
	unsigned int c = (readl(h->win + SYS_CLK) >> 8) & 7;

	tx_w(h, CEC_BIU, c < 2 ? 0x1A : c == 2 ? 0x4A : 0x94);
}

/* ---- packets ---------------------------------------------------------------------------------------- */
static void ali_packet(struct ali_hdmi *h, u8 type, u8 ver, u8 len, const u8 *payload, unsigned int n)
{
	unsigned int i;

	tx_w(h, TX_PKT_TYPE, type);
	tx_w(h, TX_PKT_VER, ver);
	tx_w(h, TX_PKT_LEN, len);
	for (i = 0; i < n; i++)
		tx_w(h, TX_PKT_DATA, payload[i]);
	tx_w(h, TX_PKT_COMMIT, 0);
}

/* InfoFrame: payload[0] is filled with the checksum */
static void ali_infoframe(struct ali_hdmi *h, u8 type, u8 ver, u8 *pb, u8 len)
{
	unsigned int i;
	u8 sum = type + ver + len;

	for (i = 1; i <= len; i++)
		sum += pb[i];
	pb[0] = -sum;
	ali_packet(h, type, ver, len, pb, len + 1);
}

/* General Control Packet: SB0 0x01 = Set_AVMUTE, 0x10 = Clear_AVMUTE (the firmware's type-3 packets, 7 bytes) */
static void ali_gcp(struct ali_hdmi *h, bool mute)
{
	u8 sb[7] = { mute ? 0x01 : 0x10 };

	ali_packet(h, 0x03, 0, 0, sb, sizeof(sb));
}

/* AV mute through the GCP, the black screen (+55 b6) dropped first on unmute */
static void ali_avmute(struct ali_hdmi *h, bool mute)
{
	if (!mute) {
		tx_m(h, TX_I2S_UV, 0x40, 0);
		msleep(50);
	}
	ali_gcp(h, mute);
	msleep(50);
}

/* RGB, active format present, overscan; BT.709, 16:9, AFD = picture; VIC */
static void ali_send_avi(struct ali_hdmi *h)
{
	u8 pb[14] = { 0 };

	tx_m(h, TX_CFG6, 0, 0x02);
	tx_m(h, TX_CFG6, 0xC0, 0x40);
	pb[1] = 0x11;
	pb[2] = 0xA8;
	pb[4] = h->mode->vic;
	ali_infoframe(h, 0x82, 2, pb, 13);
}

static void ali_send_audio_if(struct ali_hdmi *h)
{
	u8 pb[11] = { 0 };		/* everything "refer to stream header" (as the firmware) */

	ali_infoframe(h, 0x84, 1, pb, 10);
}

static void ali_send_spd(struct ali_hdmi *h)
{
	u8 pb[26] = { 0 };

	memcpy(&pb[1], "ALi", 3);		/* vendor, 8 bytes */
	memcpy(&pb[9], "Ariva 54 Linux", 14);	/* product, 16 bytes */
	pb[25] = 0x01;				/* source: digital STB */
	ali_infoframe(h, 0x83, 1, pb, 25);
}

/* N for the audio clock regeneration (HDMI 1.4 table 7-1/2/3 for these TMDS clocks) */
static u32 ali_audio_n(unsigned int rate)
{
	return rate == 44100 ? 6272 : rate == 32000 ? 4096 : 6144;
}

/* 00, CTS[3], N[3], 5 us apart */
static void ali_ncts(struct ali_hdmi *h, u32 cts, u32 n)
{
	const u8 b[7] = { 0, cts >> 16, cts >> 8, cts, n >> 16, n >> 8, n };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(b); i++) {
		tx_w(h, TX_NCTS, b[i]);
		udelay(5);
	}
}

/*
 * The transmitter's audio side as the sound driver wants it (config_audio_interface): CFG0 b1..0 = 2 (I2S),
 * input select CFG1 b1, I2S channel status (+50..+54, byte 3 = sample frequency: 0 44.1 kHz, 2 48 kHz, 3 32 kHz;
 * byte 0 b1 = non-PCM), channel enables (+55: 0x04 = I2S channel 0, 0x3C = all, as the firmware for S/PDIF), no
 * high bit rate (+26 b7..5), N/CTS for the rate and TMDS clock, and the audio-only mute (CFG5 b2 I2S input forced
 * to 0, b3 S/PDIF input forced to 0; picture unaffected).
 */
static void ali_audio_regs(struct ali_hdmi *h)
{
	const struct ali_hdmi_audio *a = &h->audio;
	u8 fs = a->rate == 44100 ? 0x00 : a->rate == 32000 ? 0x03 : 0x02;
	u32 n = ali_audio_n(a->rate);
	/* CTS = f_TMDS * N / (128 * fs) */
	u32 cts = (u32)div_u64((h->mode->tmds == TMDS_148 ? 148500000ULL : 74250000ULL) * n, 128U * a->rate);

	tx_m(h, TX_CFG0, 0x03, 0x02);
	tx_m(h, TX_CFG1, 0x02, a->bitstream ? 0x02 : 0);
	tx_w(h, 0x50, a->bitstream ? 0x02 : 0);
	tx_w(h, 0x51, 0);
	tx_w(h, 0x52, 0);
	tx_w(h, 0x53, fs);
	tx_w(h, 0x54, 0);
	tx_m(h, TX_I2S_UV, 0x3C, a->bitstream ? 0x3C : 0x04);
	tx_m(h, TX_HBR, 0xE0, 0);
	tx_m(h, TX_CFG5, 0x0C, a->mute ? 0x0C : 0);
	ali_ncts(h, cts, n);
}

static void ali_audio_hook(void *priv, const struct ali_hdmi_audio *audio)
{
	struct ali_hdmi *h = priv;
	bool full;

	mutex_lock(&h->lock);
	full = audio->rate != h->audio.rate || audio->bitstream != h->audio.bitstream;
	h->audio = *audio;
	if (h->transmitting) {
		ali_audio_regs(h);
		if (full && h->sink == SINK_HDMI)
			ali_send_audio_if(h);
	} else {
		tx_m(h, TX_CFG5, 0x0C, audio->mute ? 0x0C : 0);
	}
	mutex_unlock(&h->lock);
}

/* ---- transmitter ------------------------------------------------------------------------------------ */
/* hdmi_init_hw_config (family 5) and the CEC init */
static void ali_tx_init(struct ali_hdmi *h)
{
	unsigned int i;

	for (i = 0; i < 4; i++)					/* BIST "TSM5" */
		tx_w(h, TX_BIST + i, 0x354D5354 >> (8 * i));
	tx_m(h, TX_CTRL, 0, CTRL_SRST);
	usleep_range(5000, 6000);
	tx_m(h, TX_CFG1, 0x04, 0);				/* HDMI mode */
	tx_m(h, TX_CFG0, 0, 0x80);				/* NOTICE_HIGH */
	tx_m(h, TX_CFG5, 0, 0x40);				/* asymmetric AV mute */
	for (i = 0; i < 6; i++)					/* blank picture: RGB black */
		tx_w(h, TX_BLACK + i, 0);
	tx_m(h, TX_CTRL, 0, CTRL_PKTS);
	tx_m(h, TX_OPT, 0, 0x54);
	tx_w(h, TX_CTS_CTRL, 0x02);				/* CTS from the hardware */
	tx_m(h, TX_CFG5, 0, 0x10);				/* CTS update */
	tx_w(h, TX_INT, tx_r(h, TX_INT));
	ali_drop_latches(h);
	tx_m(h, TX_HDCP_ST, 0, 0x20);
	tx_w(h, TX_INT_MASK, 0);
	tx_w(h, TX_INT_MASK, INT_MASK_FW);
	/* CEC */
	tx_m(h, CEC_OPT2, 0, 0x04);				/* reset */
	tx_m(h, CEC_OPT1, 0x0F, 0x0F);				/* unregistered */
	ali_cec_biu(h);
	tx_m(h, CEC_DIV, 0x3F, 0x31);
	tx_w(h, CEC_LOW, 0x06);
	tx_w(h, CEC_STATUS, tx_r(h, CEC_STATUS));
	tx_m(h, CEC_OPT1, 0x20, 0);				/* CEC interrupt on */
	tx_m(h, CEC_OPT2, 0x04, 0);
	h->cec_la = 15;
}

/*
 * Plug-in (hdmi_ctrl_task IDLE -> READY -> PLAY, after the EDID): HDMI clock and PHY on, HDMI/DVI, audio, N/CTS,
 * InfoFrames (hdmi_start_transmit), SRST released, AV mute cleared.
 */
static void ali_start_tx(struct ali_hdmi *h)
{
	bool dvi = h->sink == SINK_DVI;

	sys_m32(h, SYS_CLK, 0, 0x10000);
	tx_m(h, CEC_CTRL, 0xFF, 0);
	tx_m(h, CEC_OPT2, 0x04, 0);				/* CEC out of reset */
	ali_cec_biu(h);
	if (h->off)
		return;
	tx_m(h, TX_CFG1, 0x04, dvi ? 0x04 : 0);
	tx_m(h, TX_CFG6, 0, CFG6_PORD_MASK);
	tx_m(h, TX_CTRL, CTRL_PDB, 0);
	ali_phy_power(h, true);
	/*
	 * ali-ve treats SYS_RST bit 1 as the video decoder reset, so this pulse at every plug-in may reset a decoder
	 * that is running (to be checked on the hardware).
	 */
	sys_m8(h, SYS_RST, 0, 0x02);
	sys_m8(h, SYS_RST, 0x02, 0);
	sys_m8(h, SYS_028, 0, 0x02);
	msleep(100);
	tx_m(h, TX_CTRL, 0, CTRL_SRST | CTRL_PKTS);
	ali_audio_regs(h);
	if (!dvi) {
		ali_send_avi(h);
		ali_send_audio_if(h);
		ali_send_spd(h);
	}
	tx_m(h, TX_CTRL, CTRL_SRST, 0);
	usleep_range(5000, 6000);
	msleep(100);
	ali_avmute(h, false);
	h->transmitting = true;
}

/* SRST, cipher reset pulse, PHY power-down through +07 b1 */
static void ali_stop_tx(struct ali_hdmi *h)
{
	tx_m(h, TX_CTRL, 0, CTRL_SRST);
	udelay(5);
	tx_m(h, TX_HDCP_CTL, 0, 0x04);
	udelay(5);
	tx_m(h, TX_HDCP_CTL, 0x04, 0);
	udelay(5);
	tx_m(h, TX_CTRL, 0, CTRL_PDB);
	h->transmitting = false;
}

/* tv-system change (the VPO's messages 1 and 6 to the HDMI driver: PHY off, DE, PHY for the new clock) */
static void ali_set_mode(struct ali_hdmi *h, const struct ali_mode *m)
{
	struct ali_display_output out = { m->width, m->height, m->interlaced };

	if (h->transmitting) {
		ali_gcp(h, true);
		msleep(50);
		tx_m(h, TX_CTRL, 0, CTRL_SRST);
		h->transmitting = false;
	}
	ali_phy_power(h, false);
	ali_de_set_mode(h, m);
	h->mode = m;
	ali_cec_biu(h);
	ali_phy_config(h, m->tmds);
	ali_de_out_on(h);
	ali_display_set_output(&out);
	if (h->connected)
		ali_start_tx(h);
	dev_info(h->dev, "output %s (VIC %u)%s\n", m->name, m->vic, h->connected ? "" : ", no TV");
}

static const struct ali_mode *ali_find_mode(const char *name)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ali_modes); i++)
		if (sysfs_streq(name, ali_modes[i].name))
			return &ali_modes[i];
	return NULL;
}

static bool ali_tv_has(struct ali_hdmi *h, u8 vic)
{
	unsigned int i;

	for (i = 0; i < h->n_vics; i++)
		if (h->tv_vics[i] == vic)
			return true;
	return false;
}

/* DVI sinks get no interlaced mode: the progressive mode of the same size and rate instead */
static const struct ali_mode *ali_usable_mode(struct ali_hdmi *h, const struct ali_mode *m)
{
	unsigned int i;

	if (!m->interlaced || h->sink != SINK_DVI)
		return m;
	for (i = 0; i < ARRAY_SIZE(ali_modes); i++)
		if (!ali_modes[i].interlaced && ali_modes[i].height == m->height && ali_modes[i].hz == m->hz)
			return &ali_modes[i];
	return m;
}

static const struct ali_mode *ali_auto_mode(struct ali_hdmi *h)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ali_auto_order); i++) {
		const struct ali_mode *m = ali_find_mode(ali_auto_order[i]);

		if (ali_tv_has(h, m->vic) && !(m->interlaced && h->sink == SINK_DVI))
			return m;
	}
	return ali_usable_mode(h, h->mode);	/* nothing listed that we have: keep what is set */
}

/* ---- EDID ------------------------------------------------------------------------------------------- */
static int ali_ddc_block(struct ali_hdmi *h, unsigned int block, u8 *buf)
{
	u8 seg = block / 2, off = (block & 1) * 128;
	struct i2c_msg msgs[] = {
		{ .addr = 0x30, .flags = 0, .len = 1, .buf = &seg },
		{ .addr = 0x50, .flags = 0, .len = 1, .buf = &off },
		{ .addr = 0x50, .flags = I2C_M_RD, .len = 128, .buf = buf },
	};
	int ret;

	ret = seg ? i2c_transfer(h->ddc, msgs, 3) : i2c_transfer(h->ddc, msgs + 1, 2);
	if (ret != (seg ? 3 : 2))
		return ret < 0 ? ret : -EIO;
	return 0;
}

static bool ali_edid_block_ok(const u8 *b)
{
	unsigned int i;
	u8 sum = 0;

	for (i = 0; i < 128; i++)
		sum += b[i];
	return sum == 0;
}

static void ali_add_vic(struct ali_hdmi *h, u8 vic)
{
	if (!ali_tv_has(h, vic) && h->n_vics < ARRAY_SIZE(h->tv_vics))
		h->tv_vics[h->n_vics++] = vic;
}

/* Detailed timing descriptors (all a DVI monitor may have): those that are one of our progressive modes */
static void ali_parse_dtd(struct ali_hdmi *h, const u8 *d)
{
	unsigned int clk = (d[0] | d[1] << 8) * 10000, ha, hb, va, vb, hz, i;

	if (!clk || d[17] & 0x80)		/* not a timing, or interlaced */
		return;
	ha = d[2] | (d[4] & 0xF0) << 4;
	hb = d[3] | (d[4] & 0x0F) << 8;
	va = d[5] | (d[7] & 0xF0) << 4;
	vb = d[6] | (d[7] & 0x0F) << 8;
	if (!(ha + hb) || !(va + vb))
		return;
	hz = DIV_ROUND_CLOSEST(clk, (ha + hb) * (va + vb));
	for (i = 0; i < ARRAY_SIZE(ali_modes); i++) {
		const struct ali_mode *m = &ali_modes[i];

		if (!m->interlaced && m->width == ha && m->height == va && m->hz == hz)
			ali_add_vic(h, m->vic);
	}
}

static void ali_parse_cea(struct ali_hdmi *h, const u8 *c)
{
	unsigned int i = 4, end = c[2];

	if (c[0] != 0x02 || end < 4 || end > 127)
		return;
	while (i < end) {
		unsigned int tag = c[i] >> 5, len = c[i] & 0x1F, j;

		if (i + 1 + len > end)
			break;
		if (tag == 2) {				/* video data block */
			for (j = 1; j <= len; j++)
				ali_add_vic(h, c[i + j] & 0x7F);
		} else if (tag == 3 && len >= 5 && c[i + 1] == 0x03 && c[i + 2] == 0x0C && c[i + 3] == 0x00) {
			h->sink = SINK_HDMI;		/* HDMI vendor block, IEEE OUI 00-0C-03 */
			h->phys_addr = (c[i + 4] << 8) | c[i + 5];
		}
		i += 1 + len;
	}
	for (i = end; i + 18 <= 127; i += 18)		/* the extension's own detailed timings */
		ali_parse_dtd(h, c + i);
}

static int ali_read_edid_once(struct ali_hdmi *h)
{
	static const u8 hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
	unsigned int i;
	int ret;

	h->edid_len = 0;
	h->n_vics = 0;
	h->phys_addr = 0xFFFF;
	h->sink = SINK_DVI;
	ret = ali_ddc_block(h, 0, h->edid);
	if (ret || memcmp(h->edid, hdr, 8) || !ali_edid_block_ok(h->edid))
		return ret ? ret : -EINVAL;
	h->edid_len = 128;
	for (i = 0; i < 4; i++)
		ali_parse_dtd(h, h->edid + 54 + 18 * i);
	if (h->edid[126] && !ali_ddc_block(h, 1, h->edid + 128) && ali_edid_block_ok(h->edid + 128)) {
		h->edid_len = 256;
		ali_parse_cea(h, h->edid + 128);
	}
	return 0;
}

/* up to 5 more tries 150 ms apart while the TV stays plugged */
static void ali_read_edid(struct ali_hdmi *h)
{
	int tries = 5, ret;

	while ((ret = ali_read_edid_once(h)) && tries-- && (tx_r(h, TX_STATUS) & ST_HTPLG))
		msleep(150);
	if (ret) {
		dev_warn(h->dev, "EDID unreadable (%d): DVI, mode kept\n", ret);
		return;
	}
	dev_info(h->dev, "EDID %u bytes: %s sink, %u CEA modes, physical address %x.%x.%x.%x\n", h->edid_len,
		 h->sink == SINK_HDMI ? "HDMI" : "DVI", h->n_vics, h->phys_addr >> 12, (h->phys_addr >> 8) & 15,
		 (h->phys_addr >> 4) & 15, h->phys_addr & 15);
}

/* ---- CEC -------------------------------------------------------------------------------------------- */
/* 0: acknowledged, -EIO: not acknowledged, -ETIMEDOUT */
static int ali_cec_send(struct ali_hdmi *h, const u8 *d, unsigned int len)
{
	unsigned long flags;
	unsigned int i;
	bool bcast = (d[0] & 0x0F) == 0x0F;
	u8 st;
	long t;

	mutex_lock(&h->cec_tx_lock);
	spin_lock_irqsave(&h->cec_lock, flags);
	h->cec_txstat = 0;
	spin_unlock_irqrestore(&h->cec_lock, flags);
	tx_m(h, CEC_DIV, 0x80, bcast ? 0x80 : 0);
	for (i = 0; i < len; i++) {
		tx_w(h, CEC_TX_ADDR, (i & 0x0F) | 0x10);
		tx_w(h, CEC_TX_DATA, d[i]);
		if (i != len - 1)
			tx_m(h, CEC_CTRL, 0x40, 0);
		else
			tx_m(h, CEC_CTRL, 0, 0xC0);	/* end of message, transmit */
	}
	/* 4.5 ms start + 2.4 ms/bit x 10 bits x 16 blocks, 5 tries: < 2 s */
	t = wait_event_timeout(h->cec_txq, h->cec_txstat & (CEC_ST_TXDONE | CEC_ST_NACK), msecs_to_jiffies(2000));
	spin_lock_irqsave(&h->cec_lock, flags);
	st = h->cec_txstat;
	spin_unlock_irqrestore(&h->cec_lock, flags);
	if (bcast)
		tx_m(h, CEC_DIV, 0x80, 0);
	mutex_unlock(&h->cec_tx_lock);
	if (!t && !(st & (CEC_ST_TXDONE | CEC_ST_NACK)))
		return -ETIMEDOUT;
	/* a broadcast is not acknowledged by anyone: done is success */
	return (st & CEC_ST_NACK) && !bcast ? -EIO : 0;
}

static void ali_cec_report_pa(struct ali_hdmi *h)
{
	u8 m[5] = { (h->cec_la << 4) | 0x0F, 0x84, h->phys_addr >> 8, h->phys_addr, 3 /* tuner */ };

	if (h->cec_la != 15 && h->phys_addr != 0xFFFF)
		ali_cec_send(h, m, sizeof(m));
}

/* claim a Tuner logical address: a polling message (header only) nobody acknowledges is free */
static void ali_cec_claim(struct ali_hdmi *h)
{
	static const u8 cand[] = { 3, 6, 7, 10 };
	unsigned int i;

	h->cec_la = 15;
	tx_m(h, CEC_OPT1, 0x0F, 0x0F);
	for (i = 0; i < ARRAY_SIZE(cand); i++) {
		u8 poll = (cand[i] << 4) | cand[i];
		int ret = ali_cec_send(h, &poll, 1);

		if (ret == -EIO) {
			h->cec_la = cand[i];
			break;
		}
		if (ret)
			return;			/* no bus */
	}
	tx_m(h, CEC_OPT1, 0x0F, h->cec_la);
	dev_info(h->dev, "CEC logical address %u\n", h->cec_la);
	ali_cec_report_pa(h);
}

/* automatic answers (work context: sending sleeps) */
static void ali_cec_work(struct work_struct *w)
{
	struct ali_hdmi *h = container_of(w, struct ali_hdmi, cec_work);
	struct cec_frame f;
	unsigned long flags;
	u8 src;

	spin_lock_irqsave(&h->cec_lock, flags);
	f = h->cec_pending;
	h->cec_pending.len = 0;
	spin_unlock_irqrestore(&h->cec_lock, flags);
	if (f.len < 2 || h->cec_la == 15)
		return;
	src = f.data[0] >> 4;
	switch (f.data[1]) {
	case 0x83:			/* Give Physical Address */
		ali_cec_report_pa(h);
		break;
	case 0x9F: {			/* Get CEC Version -> 1.3a */
		u8 m[3] = { (h->cec_la << 4) | src, 0x9E, 0x04 };

		ali_cec_send(h, m, sizeof(m));
		break;
	}
	}
}

static void ali_cec_irq(struct ali_hdmi *h, u8 st)
{
	unsigned long flags;

	if (st & CEC_ST_RXEOM) {
		struct cec_frame f;
		unsigned int i;

		f.len = (tx_r(h, CEC_RX_ADDR) & 0x0F) + 1;
		for (i = 0; i < f.len; i++) {
			tx_w(h, CEC_RX_ADDR, i);
			f.data[i] = tx_r(h, CEC_RX_DATA);
		}
		spin_lock_irqsave(&h->cec_lock, flags);
		if (h->rx_head - h->rx_tail < CEC_RXQ)
			h->rxq[h->rx_head++ % CEC_RXQ] = f;
		if (f.len >= 2 && (f.data[1] == 0x83 || f.data[1] == 0x9F) &&
		    ((f.data[0] & 0x0F) == h->cec_la || (f.data[0] & 0x0F) == 0x0F)) {
			h->cec_pending = f;
			schedule_work(&h->cec_work);
		}
		spin_unlock_irqrestore(&h->cec_lock, flags);
		wake_up_interruptible(&h->cec_rxq);
		tx_m(h, CEC_CTRL, 0, 0x08);	/* RX data clear */
	}
	if (st & (CEC_ST_TXDONE | CEC_ST_NACK)) {
		spin_lock_irqsave(&h->cec_lock, flags);
		h->cec_txstat |= st;
		spin_unlock_irqrestore(&h->cec_lock, flags);
		tx_m(h, CEC_CTRL, 0x80, 0);
		wake_up(&h->cec_txq);
	}
}

static ssize_t ali_cec_read(struct file *f, char __user *buf, size_t n, loff_t *pos)
{
	struct ali_hdmi *h = container_of(f->private_data, struct ali_hdmi, misc);
	struct cec_frame fr;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&h->cec_lock, flags);
		if (h->rx_head != h->rx_tail) {
			fr = h->rxq[h->rx_tail % CEC_RXQ];
			if (n < fr.len) {		/* too small a buffer: the frame stays queued */
				spin_unlock_irqrestore(&h->cec_lock, flags);
				return -EINVAL;
			}
			h->rx_tail++;
			spin_unlock_irqrestore(&h->cec_lock, flags);
			break;
		}
		spin_unlock_irqrestore(&h->cec_lock, flags);
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(h->cec_rxq, h->rx_head != h->rx_tail);
		if (ret)
			return ret;
	}
	if (copy_to_user(buf, fr.data, fr.len))
		return -EFAULT;
	return fr.len;
}

static ssize_t ali_cec_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	struct ali_hdmi *h = container_of(f->private_data, struct ali_hdmi, misc);
	u8 d[16];
	int ret;

	if (n < 1 || n > sizeof(d))
		return -EINVAL;
	if (copy_from_user(d, buf, n))
		return -EFAULT;
	ret = ali_cec_send(h, d, n);
	return ret ? ret : n;
}

static unsigned int ali_cec_poll(struct file *f, poll_table *wait)
{
	struct ali_hdmi *h = container_of(f->private_data, struct ali_hdmi, misc);

	poll_wait(f, &h->cec_rxq, wait);
	return (h->rx_head != h->rx_tail ? POLLIN | POLLRDNORM : 0) | POLLOUT | POLLWRNORM;
}

static const struct file_operations ali_cec_fops = {
	.owner	= THIS_MODULE,
	.read	= ali_cec_read,
	.write	= ali_cec_write,
	.poll	= ali_cec_poll,
	.llseek	= no_llseek,
};

/* ---- hot plug ----------------------------------------------------------------------------------------- */
/*
 * debounce as the vendor reference (hdmi_interrupt_hotplug_work): the state must hold for 4 reads 10 ms apart; a line that keeps
 * bouncing for 1 s counts as unplugged (the 1 s poll looks again)
 */
static bool ali_hpd_stable(struct ali_hdmi *h)
{
	bool prev = tx_r(h, TX_STATUS) & ST_HTPLG, now;
	int same = 0, n = 0;

	do {
		msleep(10);
		now = tx_r(h, TX_STATUS) & ST_HTPLG;
		same = now == prev ? same + 1 : 0;
		prev = now;
		if (++n == 100)
			return false;
	} while (same < 3);
	return now;
}

static void ali_hpd_work(struct work_struct *w)
{
	struct ali_hdmi *h = container_of(w, struct ali_hdmi, hpd_work);
	bool now = ali_hpd_stable(h);
	const struct ali_mode *m;
	bool claim = false;

	mutex_lock(&h->lock);
	if (now && !h->connected) {
		h->connected = true;
		ali_read_edid(h);
		m = h->auto_mode ? ali_auto_mode(h) : ali_usable_mode(h, h->mode);
		if (m != h->mode) {
			ali_set_mode(h, m);			/* starts the transmission too */
		} else {
			ali_start_tx(h);
			dev_info(h->dev, "TV connected, %s %s\n", h->sink == SINK_HDMI ? "HDMI" : "DVI", h->mode->name);
		}
		claim = true;
	} else if (!now && h->connected) {
		h->connected = false;
		h->sink = SINK_NONE;
		tx_m(h, CEC_OPT2, 0, 0x04);			/* CEC reset */
		ali_stop_tx(h);
		h->cec_la = 15;
		tx_m(h, CEC_OPT1, 0x0F, 0x0F);
		dev_info(h->dev, "TV disconnected\n");
	}
	mutex_unlock(&h->lock);
	if (claim)
		ali_cec_claim(h);
}

/*
 * The firmware's interrupt handler (family 5), step for step: +05 written back; +06 b0 and +0F b3 (PORD mask)
 * toggled 1 -> 0; the CMU-ready flag +0D b7 cleared; PORD masked again; CEC status written back; HDCP AKSV-ready
 * cleared; the control-packet and MDI latches dropped by a mask toggle.  Everything the line can be held by is
 * cleared whether or not +05 shows it, so the firmware never has a stuck line.  As a last guard a burst of
 * interrupts without any source (more than 2000 in a second) switches the line off for a second (irq_stats).
 */
static irqreturn_t ali_hdmi_irq(int irq, void *data)
{
	struct ali_hdmi *h = data;
	u8 src, cst, cmu;

	h->st.total++;
	src = tx_r(h, TX_INT);
	tx_w(h, TX_INT, src);
	ali_drop_latches(h);
	cmu = tx_r(h, TX_CFG4) & CFG4_CMU_RDY;
	if (cmu) {
		tx_m(h, TX_CFG4, 0, CFG4_CMU_RDY);
		h->st.cmu++;
	}
	tx_m(h, TX_CFG6, 0, CFG6_PORD_MASK);
	cst = tx_r(h, CEC_STATUS);
	if (cst) {
		h->st.cec++;
		ali_cec_irq(h, cst);
		tx_w(h, CEC_STATUS, cst);
	}
	if (src & INT_HDCP) {
		h->st.hdcp++;
		tx_m(h, TX_HDCP_ST, 0, 0x20);
	}
	if (src & INT_IFM_ERR)
		h->st.ifm_err++;
	if (src & INT_CTRL_PKT) {
		h->st.ctrl_pkt++;
		tx_m(h, TX_INT_MASK, 0, INT_CTRL_PKT);
		udelay(1);
		tx_m(h, TX_INT_MASK, INT_CTRL_PKT, 0);
	}
	if (src & INT_MDI) {
		h->st.mdi++;
		tx_m(h, TX_INT_MASK, 0, INT_MDI);
		udelay(1);
		tx_m(h, TX_INT_MASK, INT_MDI, 0);
		schedule_work(&h->hpd_work);
	}
	if (src || cst || cmu) {
		h->irq_burst = 0;
		return IRQ_HANDLED;
	}
	h->st.empty++;
	if (!h->irq_burst++)
		h->irq_burst_start = jiffies;
	if (h->irq_burst > 2000) {
		if (time_before(jiffies, h->irq_burst_start + HZ)) {
			disable_irq_nosync(irq);
			h->irq_off = true;
			h->st.throttled++;
			dev_warn_ratelimited(h->dev, "interrupt without a source (int %02x mask %02x cfg6 %02x), off for 1 s\n",
					     src, tx_r(h, TX_INT_MASK), tx_r(h, TX_CFG6));
		}
		h->irq_burst = 0;
	}
	return IRQ_HANDLED;
}

/* Hot plug also by polling (+08 b0, as the firmware's control task), so a missed interrupt never loses a plug-in */
static void ali_watch(struct work_struct *w)
{
	struct ali_hdmi *h = container_of(w, struct ali_hdmi, watch.work);

	if (h->irq_off) {
		h->irq_off = false;
		enable_irq(h->irq);
	}
	if (!!(tx_r(h, TX_STATUS) & ST_HTPLG) != h->connected)
		schedule_work(&h->hpd_work);
	schedule_delayed_work(&h->watch, HZ);
}

/* ---- sysfs ------------------------------------------------------------------------------------------ */
static ssize_t mode_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);

	return sprintf(buf, "%s%s\n", h->mode->name, h->auto_mode ? " (auto)" : "");
}

static ssize_t mode_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct ali_hdmi *h = dev_get_drvdata(d);
	const struct ali_mode *m;

	mutex_lock(&h->lock);
	if (sysfs_streq(buf, "auto")) {
		h->auto_mode = true;
		m = h->connected ? ali_auto_mode(h) : h->mode;
	} else {
		m = ali_find_mode(buf);
		if (!m || (m->interlaced && h->sink == SINK_DVI)) {
			mutex_unlock(&h->lock);
			return -EINVAL;
		}
		h->auto_mode = false;
	}
	if (m != h->mode)
		ali_set_mode(h, m);
	mutex_unlock(&h->lock);
	return n;
}
static DEVICE_ATTR_RW(mode);

/* 0: the output goes dark (standby), CEC keeps working; 1: back */
static ssize_t output_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);

	return sprintf(buf, "%d\n", !h->off);
}

static ssize_t output_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct ali_hdmi *h = dev_get_drvdata(d);
	bool on;
	int ret = strtobool(buf, &on);

	if (ret)
		return ret;
	mutex_lock(&h->lock);
	if (on && h->off) {
		h->off = false;
		if (h->connected)
			ali_start_tx(h);
	} else if (!on && !h->off) {
		h->off = true;
		if (h->transmitting) {
			ali_gcp(h, true);
			msleep(50);
			ali_stop_tx(h);
		}
	}
	mutex_unlock(&h->lock);
	return n;
}
static DEVICE_ATTR_RW(output);	/* (not "power": the driver core has that directory) */

static ssize_t modes_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);
	unsigned int i;
	int n = 0;

	mutex_lock(&h->lock);
	for (i = 0; i < ARRAY_SIZE(ali_modes); i++)
		n += sprintf(buf + n, "%s%s ", ali_modes[i].name, ali_tv_has(h, ali_modes[i].vic) ? "*" : "");
	mutex_unlock(&h->lock);
	buf[n - 1] = '\n';
	return n;
}
static DEVICE_ATTR_RO(modes);

static ssize_t connected_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);

	return sprintf(buf, "%d\n", h->connected);
}
static DEVICE_ATTR_RO(connected);

static ssize_t sink_show(struct device *d, struct device_attribute *a, char *buf)
{
	static const char * const names[] = { "none", "dvi", "hdmi" };
	struct ali_hdmi *h = dev_get_drvdata(d);

	return sprintf(buf, "%s\n", names[h->sink]);
}
static DEVICE_ATTR_RO(sink);

static ssize_t irq_stats_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);
	const struct ali_irq_stats *s = &h->st;

	return sprintf(buf, "total %u mdi %u hdcp %u ifm_err %u ctrl_pkt %u cmu %u cec %u empty %u throttled %u\n"
		       "int %02x mask %02x status %02x cfg6 %02x cfg4 %02x cec %02x\n",
		       s->total, s->mdi, s->hdcp, s->ifm_err, s->ctrl_pkt, s->cmu, s->cec, s->empty, s->throttled,
		       tx_r(h, TX_INT), tx_r(h, TX_INT_MASK), tx_r(h, TX_STATUS), tx_r(h, TX_CFG6), tx_r(h, TX_CFG4),
		       tx_r(h, CEC_STATUS));
}
static DEVICE_ATTR_RO(irq_stats);

static ssize_t cec_phys_addr_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);
	u16 pa = h->phys_addr;

	return sprintf(buf, "%x.%x.%x.%x\n", pa >> 12, (pa >> 8) & 15, (pa >> 4) & 15, pa & 15);
}
static DEVICE_ATTR_RO(cec_phys_addr);

static ssize_t cec_logical_addr_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct ali_hdmi *h = dev_get_drvdata(d);

	return sprintf(buf, "%u\n", h->cec_la);
}
static DEVICE_ATTR_RO(cec_logical_addr);

static ssize_t edid_read(struct file *f, struct kobject *kobj, struct bin_attribute *a, char *buf,
			 loff_t off, size_t n)
{
	struct ali_hdmi *h = dev_get_drvdata(container_of(kobj, struct device, kobj));
	ssize_t ret = 0;

	mutex_lock(&h->lock);
	if (off < h->edid_len) {
		ret = min_t(size_t, n, h->edid_len - off);
		memcpy(buf, h->edid + off, ret);
	}
	mutex_unlock(&h->lock);
	return ret;
}
static BIN_ATTR_RO(edid, 256);

static struct attribute *ali_hdmi_attrs[] = {
	&dev_attr_mode.attr,
	&dev_attr_output.attr, &dev_attr_modes.attr, &dev_attr_connected.attr, &dev_attr_sink.attr,
	&dev_attr_irq_stats.attr, &dev_attr_cec_phys_addr.attr, &dev_attr_cec_logical_addr.attr, NULL,
};
static struct bin_attribute *ali_hdmi_bin_attrs[] = { &bin_attr_edid, NULL };
static const struct attribute_group ali_hdmi_group = {
	.attrs = ali_hdmi_attrs,
	.bin_attrs = ali_hdmi_bin_attrs,
};

/* ---- probe ------------------------------------------------------------------------------------------ */
static int ali_hdmi_probe(struct platform_device *pdev)
{
	const struct ali_hdmi_platform_data *pd = dev_get_platdata(&pdev->dev);
	const char *want = mode_param ? mode_param : (pd && pd->mode ? pd->mode : "1080p50");
	struct ali_hdmi *h;
	u32 w;
	int ret;

	if (!pd)
		return -ENODEV;
	if (ali_otp_read_word(OTP_PHY_CAL, &w) == -EPROBE_DEFER)
		return -EPROBE_DEFER;			/* the PHY calibration comes from the OTP */
	h = devm_kzalloc(&pdev->dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = &pdev->dev;
	h->ddc = i2c_get_adapter(pd->ddc_bus);
	if (!h->ddc)
		return -EPROBE_DEFER;		/* the i2c-gpio bus is not there yet */
	if (!devm_request_mem_region(&pdev->dev, WIN_BASE + TX, 0x100, "ali-hdmi")) {
		ret = -EBUSY;
		goto put;
	}
	/*
	 * Not requested: the window starts with the SYS block (clocks, resets, PLL), shared with the sound, video
	 * engine and RTC drivers through ali_sys_modify(), and holds display engine registers that the VPO and GMA
	 * drivers also use.
	 */
	h->win = devm_ioremap(&pdev->dev, WIN_BASE, WIN_SIZE);
	h->irq = platform_get_irq(pdev, 0);
	if (!h->win || h->irq < 0) {
		ret = -ENODEV;
		goto put;
	}
	mutex_init(&h->lock);
	spin_lock_init(&h->reg_lock);
	mutex_init(&h->cec_tx_lock);
	spin_lock_init(&h->cec_lock);
	init_waitqueue_head(&h->cec_txq);
	init_waitqueue_head(&h->cec_rxq);
	INIT_WORK(&h->hpd_work, ali_hpd_work);
	INIT_DELAYED_WORK(&h->watch, ali_watch);
	INIT_WORK(&h->cec_work, ali_cec_work);
	h->phys_addr = 0xFFFF;
	h->auto_mode = sysfs_streq(want, "auto");
	h->mode = h->auto_mode ? ali_find_mode(ali_auto_order[0]) : ali_find_mode(want);
	if (!h->mode) {
		dev_warn(&pdev->dev, "unknown mode %s, using 1080p50\n", want);
		h->mode = ali_find_mode("1080p50");
	}
	h->phy_cal = ali_phy_read_cal(h);
	platform_set_drvdata(pdev, h);

	ali_display_get_audio(&h->audio);
	mutex_lock(&h->lock);
	ali_de_open(h);
	ali_phy_power(h, false);
	ali_vp_init(h);
	ali_set_mode(h, h->mode);		/* DE timing, clocks, PHY */
	ali_tx_init(h);
	mutex_unlock(&h->lock);

	ret = devm_request_irq(&pdev->dev, h->irq, ali_hdmi_irq, 0, "ali-hdmi", h);
	if (ret)
		goto put;
	h->misc.minor = MISC_DYNAMIC_MINOR;
	h->misc.name = "cec0";
	h->misc.fops = &ali_cec_fops;
	h->misc.parent = &pdev->dev;
	ret = misc_register(&h->misc);
	if (ret)
		goto irq;
	ret = sysfs_create_group(&pdev->dev.kobj, &ali_hdmi_group);
	if (ret)
		goto misc;
	ali_display_set_audio_hook(ali_audio_hook, h);
	schedule_work(&h->hpd_work);		/* a TV that is already there */
	schedule_delayed_work(&h->watch, HZ);
	dev_info(&pdev->dev, "HDMI transmitter, DDC on i2c-%d, mode %s%s, PHY calibration %u\n", pd->ddc_bus,
		 h->mode->name, h->auto_mode ? " (auto)" : "", h->phy_cal);
	return 0;
misc:
	misc_deregister(&h->misc);
irq:
	/* the interrupt may have queued the hot-plug or CEC work: neither may run once devres frees h */
	if (h->irq_off)
		enable_irq(h->irq);
	devm_free_irq(&pdev->dev, h->irq, h);
	cancel_work_sync(&h->hpd_work);
	cancel_work_sync(&h->cec_work);
put:
	i2c_put_adapter(h->ddc);
	return ret;
}

static int ali_hdmi_remove(struct platform_device *pdev)
{
	struct ali_hdmi *h = platform_get_drvdata(pdev);

	ali_display_set_audio_hook(NULL, NULL);
	sysfs_remove_group(&pdev->dev.kobj, &ali_hdmi_group);
	misc_deregister(&h->misc);
	cancel_delayed_work_sync(&h->watch);
	if (h->irq_off)
		enable_irq(h->irq);
	devm_free_irq(&pdev->dev, h->irq, h);
	cancel_work_sync(&h->hpd_work);
	cancel_work_sync(&h->cec_work);
	ali_stop_tx(h);
	i2c_put_adapter(h->ddc);
	return 0;
}

static struct platform_driver ali_hdmi_driver = {
	.probe	= ali_hdmi_probe,
	.remove	= ali_hdmi_remove,
	.driver	= { .name = "ali-hdmi", .suppress_bind_attrs = true },	/* /dev/cec0 may be open */
};
module_platform_driver(ali_hdmi_driver);

MODULE_DESCRIPTION("ALi C3503D display output and HDMI transmitter (EDID, InfoFrames, CEC)");
MODULE_ALIAS("platform:ali-hdmi");
MODULE_LICENSE("GPL");
