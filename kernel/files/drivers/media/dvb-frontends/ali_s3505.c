/*
 * ALi S3505 internal DVB-S/S2 demodulator (Ferguson Ariva 54, C3503D).
 *
 * The block is at physical 0x1804C000, has 8-bit registers 0x00..0x1BF and
 * no interrupt line: status is polled.
 *
 * The register sequences follow the vendor firmware (C3503D branch, chip type
 * 0x350101F2, qpsk_config 0xF9, tuner M3031).
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <linux/platform_data/ali-dvb.h>
#include "dvb_frontend.h"
#include "dvbdev.h"

#include "ali_s3505_tables.h"

#define R00_CTRL		0x00
#define R04_STATUS		0x04
#define R44_ADAPT		0x44
#define R5B_ACQ_WORK		0x5B
#define R5C_ACQ_CARRIER		0x5C
#define R5F_ACQ_SYM		0x5F
#define R63_FC_RANGE		0x63
#define R68_WORK_MODE		0x68
#define R69_RPT_CARRIER		0x69
#define R6C_RPT_SYM		0x6C
#define R76_BER			0x76
#define R7C_DISEQC		0x7C
#define R7D_DISEQC_STAT		0x7D
#define R7E_DISEQC_DATA		0x7E
#define RAF_TSOUT_PAD		0xAF
#define RBA_AGC1_REPORT		0xBA
#define RE0_PPLL		0xE0
#define RF1_DSP_CLK		0xF1
#define RF8_MODCOD		0xF8
#define RFC_TSO_CLK		0xFC
#define R0B_AGC			0x0B
#define R6B_MODCOD		0x6B	/* [7:5] modulation, [4:1] code rate */
#define R6E_RPT_MISC		0x6E	/* [6:5] roll-off, [0] symbol rate bit 16 */
#define RA8_SNR			0xA8	/* 12-bit signed, 1/32 dB; RA9 bit 4 latches */

#define HOLD			0x91
#define START			0x51

#define LOCKED			0x3F	/* R04[5:0] all set */
#define STATS_MS		100	/* also the pass interval of s3505_tune() once locked */
#define LOW_SYM			6500	/* kBaud: tuner +3 MHz shift and low-rate tables */

struct s3505_state {
	struct dvb_frontend fe;
	struct dvb_adapter adapter;
	struct i2c_adapter *i2c;
	void __iomem *regs;
	int hw_timeout;		/* cached R05/R06 value, -1 = unknown */
	int delfreq;		/* kHz, tuner LO error compensated in R5C */
	bool adapt_done;	/* post-lock adaptation done: TS output may run */
	u8 lock_cnt, unlock_cnt;
	u8 last_status;
	bool cr_unlock_fix;
	/* signal statistics, refreshed every STATS_MS */
	unsigned long next_stats;
	unsigned long ucb_until;	/* the quality stays capped until then: uncorrected blocks in the last second */
	int cnr_cdb;		/* C/N, 0.01 dB */
	int level_dbm;
	int margin_cdb;		/* C/N above the MODCOD's QEF threshold, 0.01 dB */
	int quality;		/* 0..100 */
	u32 ucb, ucb_last;	/* uncorrected blocks: total, last interval */
	u32 ber;		/* last completed BER window, firmware scale */
	bool stats_valid;
};

DVB_DEFINE_MOD_OPT_ADAPTER_NR(adapter_nums);

/*
 * The adapter lives in our state: ali-dmx registers demux0/dvr0/ca0 on it.
 * Users hold a count; the driver cannot be unbound through sysfs, and the
 * symbol dependency keeps this module loaded while ali-dmx is.
 */
static struct dvb_adapter *ali_adapter;
static DEFINE_MUTEX(adapter_lock);
static unsigned int adapter_users;

struct dvb_adapter *ali_s3505_adapter_get(void)
{
	struct dvb_adapter *a;

	mutex_lock(&adapter_lock);
	a = ali_adapter;
	if (a)
		adapter_users++;
	mutex_unlock(&adapter_lock);
	return a;
}
EXPORT_SYMBOL(ali_s3505_adapter_get);

void ali_s3505_adapter_put(struct dvb_adapter *a)
{
	mutex_lock(&adapter_lock);
	if (!WARN_ON(!adapter_users))
		adapter_users--;
	mutex_unlock(&adapter_lock);
}
EXPORT_SYMBOL(ali_s3505_adapter_put);

static u8 rd(struct s3505_state *s, unsigned int reg)
{
	return readb(s->regs + reg);
}

static void wr(struct s3505_state *s, unsigned int reg, u8 val)
{
	writeb(val, s->regs + reg);
}

static void rmw(struct s3505_state *s, unsigned int reg, u8 keep, u8 set)
{
	wr(s, reg, (rd(s, reg) & keep) | set);
}

/* 3-byte little-endian field; the firmware writes multi-byte values byte by byte */
static void wr3(struct s3505_state *s, unsigned int reg, u32 v)
{
	wr(s, reg, v & 0xFF);
	wr(s, reg + 1, (v >> 8) & 0xFF);
	wr(s, reg + 2, (v >> 16) & 0xFF);
}

/* DSP clock in kHz selected by RF1[1:0] */
static u32 dsp_khz(struct s3505_state *s)
{
	static const u32 khz[4] = { 135000, 96430, 112500, 27000 };

	return khz[rd(s, RF1_DSP_CLK) & 3];
}

static void set_hw_timeout(struct s3505_state *s, u16 t)
{
	if (s->hw_timeout == t)
		return;
	wr(s, 0x05, t & 0xFF);
	rmw(s, 0x06, 0xFC, (t >> 8) & 3);
	s->hw_timeout = t;
}

static void set_work_mode(struct s3505_state *s, u8 mode)
{
	rmw(s, R5B_ACQ_WORK, 0xFC, mode & 3);
}

static void set_freq_offset(struct s3505_state *s, int khz)
{
	u32 v = (u32)div_u64((u64)abs(khz) * 92160, dsp_khz(s));

	if (v > 0xFFFF)
		v = 0xFFFF;
	if (khz < 0)
		v = (v ^ 0xFFFF) | 0x10000;
	wr3(s, R5C_ACQ_CARRIER, v);
}

/* CR table word: R9D selects the entry, R11/R12 take bits 14:0, R130/R131 bits 30:15 */
static void cr_write(struct s3505_state *s, u8 sel, u32 w)
{
	u32 hi = (w >> 15) & 0xFFFF;

	wr(s, 0x9D, sel);
	wr(s, 0x11, w & 0xFF);
	wr(s, 0x12, (w >> 8) & 0x7F);
	wr(s, 0x130, hi & 0xFF);
	wr(s, 0x131, (hi >> 8) | 0x80);
}

static u32 cr_field(u32 w, unsigned int shift, u32 mask, u32 v)
{
	return (w & ~(mask << shift)) | ((v & mask) << shift);
}

#define CR_W(w, v)	cr_field(w, 21, 0x7FF, v)
#define CR_A(w, v)	cr_field(w, 17, 7, v)
#define CR_B(w, v)	cr_field(w, 14, 7, v)
#define CR_C(w, v)	cr_field(w, 11, 7, v)
#define CR_D(w, v)	cr_field(w, 8, 7, v)
#define CR_F(w, v)	cr_field(w, 2, 7, v)
#define CR_G(w, v)	cr_field(w, 1, 1, v)

/* cr_new_tab_init */
static void cr_tab_init(struct s3505_state *s)
{
	int i;

	for (i = 0; i < 28; i++)
		cr_write(s, i, cr_g0_lo[i]);
	for (i = 0; i < 8; i++)
		cr_write(s, 0x20 | i, cr_g1_lo[i]);
	for (i = 0; i < 8; i++)
		cr_write(s, 0x40 | i, cr_g2[i]);
	for (i = 0; i < 8; i++)
		cr_write(s, 0x60 | i, cr_g3[i]);
	for (i = 0; i < 8; i++)
		cr_write(s, 0x80 | i, cr_g4[i]);
	for (i = 0; i < 6; i++)
		cr_write(s, 0xA0 | i, cr_g5[i]);
	rmw(s, 0x113, 0xFF, 0x70);
}

/* cr_new_modcod_table_init, depends on the symbol rate */
static void cr_modcod_init(struct s3505_state *s, u32 sym)
{
	bool low = sym <= LOW_SYM, mid = sym < 16000;
	u32 w;
	int i;

	for (i = 0; i < 28; i++) {
		if (low) {
			w = cr_g0_lo[i];
			if (i == 11 && sym < 4000)
				w = CR_C(CR_B(w, 6), 6);
			if (i == 3)
				w = CR_A(CR_W(w, 0x1ED), 1);
		} else {
			w = cr_g0_hi[i];
			if (i == 13 && mid)
				w = CR_G(CR_A(CR_D(w, 0), 7), 1);
			if (i == 11 && mid)
				w = CR_B(CR_C(CR_G(CR_F(CR_A(w, 6), 6), 1), 0), 0);
			if (i == 12 && mid)
				w = CR_G(CR_D(CR_A(w, 6), 5), 1);
			if (i == 14 && mid)
				w = CR_D(CR_A(w, 7), 6);
			if (i == 3 && sym < 12000)
				w = CR_W(CR_B(CR_C(CR_A(w, 1), 7), 7), 0x1C9);
		}
		cr_write(s, i, w);
	}
	for (i = 0; i < 8; i++)
		cr_write(s, 0x20 | i, low ? cr_g1_lo[i] : cr_g1_hi[i]);
}

/* acm_set(1) */
static void acm_set(struct s3505_state *s)
{
	wr(s, R5B_ACQ_WORK, 0x57);
	rmw(s, 0x10B, 0xF7, 0);
	rmw(s, 0x106, 0xFF, 0x18);
	wr(s, 0xB4, 0x1F);
	wr(s, RFC_TSO_CLK, 0x00);
	wr(s, 0x1BF, 0x0F);
	wr(s, 0x97, 0x04);
	wr(s, 0x98, 0x20);
	rmw(s, 0x21, 0x1F, 0x20);
	/* C3503D */
	wr(s, 0x21, 0xAE);
	wr(s, 0xB4, 0x5F);
}

/* hw_init */
static void hw_init(struct s3505_state *s)
{
	static const u8 r48[8] = { 0x92, 0xC9, 0x44, 0xBC, 0x02, 0x19, 0x2C, 0x01 };
	int i;

	wr(s, 0xA2, 0x03);
	wr(s, 0x1B, 0x1F);
	wr(s, 0x29, 0x84);
	set_hw_timeout(s, 0xFF);
	wr(s, 0x25, 0x20);
	wr(s, 0x2C, 0x6C);
	wr(s, 0xFA, 0xB1);
	wr(s, 0x01, 0x0A);			/* set_adc */
	wr(s, 0xF0, 0x42);			/* tso_initial: 8-bit TS output */
	wr(s, 0xD8, 0x27);
	rmw(s, 0x15D, 0xFF, 0x01);		/* diseqc_init */
	wr(s, 0x114, 0x02);
	wr(s, 0x8F, 0xFF);
	rmw(s, RF1_DSP_CLK, 0xFB, 0x18);
	cr_tab_init(s);
	rmw(s, 0x13A, 0xFF, 0x10);		/* cr_adaptive_method_choice(0) */
	rmw(s, 0x113, 0xFF, 0x02);
	rmw(s, 0x137, 0xFF, 0x20);
	rmw(s, 0xB4, 0x8F, 0x10);
	wr(s, 0xC2, 0xFF);
	rmw(s, 0xC1, 0xF0, 0);
	acm_set(s);
	wr(s, 0x97, 0x01);
	rmw(s, 0x122, 0xFF, 0x80);
	wr(s, 0x2E, 0x3C);			/* pl_sync_cfg(1) */
	wr(s, 0x1A8, 0xC4);
	wr(s, 0x1A9, 0x89);
	wr(s, 0x1AA, 0xBB);
	wr(s, 0x1AC, 0x4B);
	wr(s, 0x1B4, 0xFF);
	wr(s, 0x1B7, 0xC8);
	wr(s, 0x1B9, 0x82);
	wr(s, 0x2A, 0x4F);
	wr(s, 0x2B, 0x2D);
	wr(s, 0xD3, 0x06);
	for (i = 0; i < 8; i++)
		wr(s, 0x48 + i, r48[i]);
	wr(s, 0x39, 0x64);
	rmw(s, 0x106, 0xFF, 0x24);
	rmw(s, 0x10E, 0xFB, 0);
	rmw(s, 0x1C4, 0xFF, 0x03);
	wr(s, 0xA2, 0x00);
}

/* after_reset */
static void after_reset(struct s3505_state *s)
{
	int i;

	wr(s, R00_CTRL, HOLD);
	wr(s, 0x02, 0x00);
	wr(s, 0x03, 0xFF);
	wr(s, 0x0A, 0x50);
	wr(s, 0x90, dsp_khz(s) / 1000 + 1);
	wr(s, RBA_AGC1_REPORT, 0x40);
	wr(s, 0x8E, 0x88);
	wr(s, 0x8F, 0xFF);
	wr(s, 0xF0, 0x42);
	rmw(s, 0xF5, 0xEF, 0);
	wr(s, 0xF2, 0x08);
	for (i = 0; i < 32; i++) {		/* map_beta(i, 1) */
		wr(s, 0x9E, i);
		wr(s, 0x9C, beta_idx_n[i]);
		wr(s, 0x9F, 4);
		wr(s, 0x9C, beta_val_n[i]);
		wr(s, 0x9F, 3);
	}
	for (i = 0; i < 32; i++) {		/* map_beta(i, 0) */
		wr(s, 0x9E, i);
		wr(s, 0x9C, beta_idx_s[i]);
		wr(s, 0x9F, 8);
		wr(s, 0x9C, beta_val_s[i]);
		wr(s, 0x9F, 7);
	}
	wr(s, 0xAE, 0x10);
	wr(s, 0xAD, 0x02);
	rmw(s, 0x12D, 0xFF, 0x02);
	rmw(s, 0xED, 0xFE, 0);
}

/* TS gate helpers */
static void tso_pad(struct s3505_state *s, bool on)
{
	if (on)
		rmw(s, RAF_TSOUT_PAD, 0xEF, 0);
	else
		rmw(s, RAF_TSOUT_PAD, 0xFF, 0x10);
}

/*
 * TS output gate. force: 1 = switch off, 0 = follow the lock.
 * Output is switched on only once the post-lock adaptation is done.
 */
static void tso_gate(struct s3505_state *s, int force)
{
	u8 st = rd(s, R04_STATUS) & 0x3F;
	u8 fc = rd(s, RFC_TSO_CLK);

	if ((st != LOCKED && force == 0) || force == 1) {
		rmw(s, 0x124, 0x88, 0x21);
		rmw(s, 0x125, 0x88, 0x32);
		tso_pad(s, false);
		fc |= 0x08;
		wr(s, RFC_TSO_CLK, fc);
	}
	if (st == LOCKED && (fc & 0x08) && s->adapt_done) {
		rmw(s, 0x124, 0x88, 0x74);
		rmw(s, 0x125, 0x88, 0x70);
		tso_pad(s, true);
		wr(s, RFC_TSO_CLK, fc & 0xF7);
	}
}

/* cr_new_adaptive_unlock_monitor */
static void cr_unlock_monitor(struct s3505_state *s)
{
	u16 v13b = (rd(s, 0x13B) | rd(s, 0x13C) << 8) >> 4;
	u8 st = rd(s, R04_STATUS) & 0x3F;
	u8 m13a = (rd(s, 0x13A) >> 4) & 3;
	u8 f113 = rd(s, 0x113) & 2;

	if (v13b == 0x1FF && st != LOCKED && m13a != 2 &&
	    (f113 == 2 || s->cr_unlock_fix)) {
		rmw(s, 0xB5, 0x0F, 0x70);
		rmw(s, 0x37, 0x83, 0x40);
		rmw(s, RE0_PPLL, 0xF7, 0x20);
		rmw(s, 0x127, 0x8F, 0);
		rmw(s, 0x137, 0xEE, 0);
		rmw(s, 0x113, 0xFD, 0);
		s->cr_unlock_fix = true;
	}
	if (s->last_status != LOCKED && st == LOCKED && s->cr_unlock_fix) {
		rmw(s, 0x113, 0xFF, 0x02);
		s->cr_unlock_fix = false;
	}
	s->last_status = st;
}

/* wait for the MODCOD report, then close the PPLL for DVB-S2 */
static void lock_ppll(struct s3505_state *s)
{
	int i;
	u8 v;

	if (rd(s, R5B_ACQ_WORK) & 0x0C)
		return;
	for (i = 0; i < 51; i++) {
		v = rd(s, RF8_MODCOD);
		if (!(v & 0x80)) {
			if (!(v & 1))
				rmw(s, RE0_PPLL, 0xFD, 0);
			return;
		}
		usleep_range(1000, 1500);
	}
}

/* post-lock adaptation and re-acquisition after a lost lock */
static void lock_adaptive(struct s3505_state *s)
{
	u8 r63, mode;

	if ((rd(s, R04_STATUS) & 0x3F) == LOCKED) {
		r63 = rd(s, R63_FC_RANGE);
		if (!(r63 & 0x80)) {
			s->unlock_cnt = 0;
			return;
		}
		if (++s->lock_cnt < 2) {
			s->unlock_cnt = 0;
			return;
		}
		s->lock_cnt = 0;
		wr(s, R63_FC_RANGE, r63 & 0x7F);
		/* continue from the measured carrier offset */
		wr(s, R5C_ACQ_CARRIER, rd(s, R69_RPT_CARRIER));
		wr(s, R5C_ACQ_CARRIER + 1, rd(s, R69_RPT_CARRIER + 1));
		wr(s, R5C_ACQ_CARRIER + 2, rd(s, R69_RPT_CARRIER + 2) & 1);
		mode = rd(s, R68_WORK_MODE) & 3;
		if (mode < 2)
			set_work_mode(s, mode);
		wr(s, R44_ADAPT, 0x00);
		lock_ppll(s);
		s->adapt_done = true;
		s->unlock_cnt = 0;
	} else {
		r63 = rd(s, R63_FC_RANGE);
		if ((r63 & 0x80) || ++s->unlock_cnt <= 12)
			return;
		s->unlock_cnt = 0;
		set_freq_offset(s, s->delfreq);
		wr(s, R63_FC_RANGE, r63 | 0x80);
		set_work_mode(s, 3);
		wr(s, R44_ADAPT, 0x70);
		rmw(s, RE0_PPLL, 0xFF, 0x02);
		s->adapt_done = false;
	}
}

/* one pass of the firmware NIM task */
static void monitor(struct s3505_state *s)
{
	lock_adaptive(s);
	cr_unlock_monitor(s);
	tso_gate(s, 0);
}

static void set_dsp_clk(struct s3505_state *s, unsigned int sel)
{
	wr(s, 0x90, adc_sample_mhz[sel]);
	rmw(s, RF1_DSP_CLK, 0xFC, sel);
}

/* set_agc1(low_sym, 0, 1), qpsk_config bit 0x20, M3031 polarity */
static void set_agc1(struct s3505_state *s, bool low_sym)
{
	wr(s, 0x07, ((low_sym ? 0xAF : 0xB5) ^ 0x80) | 0x80);
	wr(s, 0x08, 0x58);
	rmw(s, 0x0A, 0xFF, 0x80);
}

static void set_rs(struct s3505_state *s, u32 sym)
{
	u32 v = (u32)div_u64((u64)sym * 184320, dsp_khz(s));

	if (v > 0x16800)
		v = 0x16800;
	wr3(s, R5F_ACQ_SYM, v & 0x1FFFF);
	wr(s, 0x1B, sym >= 3000 ? 0x1F : sym >= 2000 ? 0x0A : 0x08);
}

/* fc_range(0) */
static void set_fc_range(struct s3505_state *s, u32 sym)
{
	u32 clk = (dsp_khz(s) + 500) / 1000, base, v;

	rmw(s, 0x59, 0xFF, 0x01);
	base = sym > 18000 ? 0x50 : sym > 15000 ? 0x40 : sym > 4000 ? 0x30 : 0x20;
	v = (base * 90 + clk / 2) / clk;
	wr(s, 0x62, v & 0xFF);
	rmw(s, R63_FC_RANGE, 0xFC, ((v >> 8) & 3) | 0xB0);
}

/*
 * tune the M3031 and return the residual LO error in kHz. Low
 * symbol rates are received 3 MHz off the tuner centre (qpsk_config 0x01).
 */
static int tune_tuner(struct s3505_state *s, u32 freq_khz, u32 sym, int *delfreq)
{
	u32 f1024 = (u32)div_u64((u64)freq_khz << 10, 1000), mhz;
	int frac, err = 0, d, ret;
	bool shift = sym < LOW_SYM;

	if (shift)
		f1024 += 0xC00;
	mhz = f1024 >> 10;
	frac = f1024 & 0x3FF;
	if (frac > 0x200) {
		frac -= 0x400;
		mhz++;
	}
	ret = ali_m3031_tune(&s->fe, mhz, sym + (shift ? 0x1800 : 0), &err);
	if (ret)
		return ret;
	msleep(500);
	d = frac - err * 4;
	if (shift)
		d -= 0xC00;
	*delfreq = d * 1000 / 1024;
	return 0;
}

/*
 * Testing without a dish (tools/satfeed): test_feed=1 reports lock whatever the antenna does, test_tuned tells
 * what was asked for, and the program gets that transport stream elsewhere and writes it to dvr0.
 */
static bool test_feed;
module_param(test_feed, bool, 0644);
static unsigned int tune_seq, tune_khz, tune_ksym, tune_s2, tune_18v, tune_tone;

static int test_tuned_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%u %u %u %u %u %u\n", tune_seq, tune_khz, tune_ksym, tune_s2, tune_18v, tune_tone);
}
static const struct kernel_param_ops test_tuned_ops = { .get = test_tuned_get };
module_param_cb(test_tuned, &test_tuned_ops, NULL, 0444);

#define TEST_LOCK	(FE_HAS_SIGNAL | FE_HAS_CARRIER | FE_HAS_VITERBI | FE_HAS_SYNC | FE_HAS_LOCK)

static int s3505_set_frontend(struct dvb_frontend *fe)
{
	struct s3505_state *s = fe->demodulator_priv;
	struct dtv_frontend_properties *p = &fe->dtv_property_cache;
	u32 sym = p->symbol_rate / 1000;
	int i, ret, delfreq;

	if (!p->frequency || !sym)
		return -EINVAL;
	tune_khz = p->frequency;
	tune_ksym = sym;
	tune_s2 = p->delivery_system == SYS_DVBS2;
	tune_seq++;
	/* a new channel: the error counts and the BER of the last one do not carry over */
	s->ucb = s->ucb_last = 0;
	s->ber = 0;
	s->stats_valid = false;
	s->ucb_until = jiffies;

	wr(s, 0x159, 0x01);			/* PLS gold code 0 */
	wr(s, 0x15A, 0x00);
	wr(s, 0x15B, 0x80);
	for (i = 0; i < 32; i++) {
		if (!beta_adapt_n[i])
			continue;
		wr(s, 0x9E, i);
		wr(s, 0x9C, beta_idx_n[i]);
		wr(s, 0x9F, 4);
		wr(s, 0x9C, beta_extra[i * 3]);
		wr(s, 0x9F, 3);
	}
	s->adapt_done = false;
	s->lock_cnt = 0;
	s->unlock_cnt = 0;
	wr(s, R00_CTRL, HOLD);
	set_dsp_clk(s, sym < 1500 ? 3 : sym < 44000 ? 1 : 2);
	set_work_mode(s, 3);
	rmw(s, RE0_PPLL, 0xFF, 0x02);		/* open_ppll */
	ret = tune_tuner(s, p->frequency, sym, &delfreq);
	if (ret)
		return ret;
	wr(s, 0x01, 0x0A);			/* set_adc */
	wr(s, 0x02, 0x00);
	wr(s, 0x03, 0xFF);
	set_hw_timeout(s, 0xFF);
	wr(s, 0x6F, 0x87);
	set_agc1(s, sym < LOW_SYM);
	set_rs(s, sym);
	s->delfreq = delfreq;
	set_freq_offset(s, delfreq);
	rmw(s, RE0_PPLL, 0xF7, 0);		/* cr_setting(0) */
	wr(s, 0x36, 0x0F);
	wr(s, 0x37, 0x42);
	wr(s, 0x38, 0x86);
	wr(s, 0xB5, 0x88);
	set_fc_range(s, sym);
	wr(s, 0xC1, 0x00);			/* LDPC */
	rmw(s, 0xF0, 0xFF, 0x02);		/* tso_dummy_on */
	rmw(s, 0xF0, 0xBF, 0);
	rmw(s, 0xF4, 0x7F, 0);			/* soft_cbr_off */
	wr(s, R00_CTRL, START);
	cr_modcod_init(s, sym);
	cr_unlock_monitor(s);
	tso_gate(s, 1);
	wr(s, R44_ADAPT, 0x70);
	cr_unlock_monitor(s);
	tso_gate(s, 0);
	return 0;
}

/* R6B[7:5] */
enum { MOD_BPSK = 1, MOD_QPSK, MOD_8PSK, MOD_16APSK, MOD_32APSK };

/* DVB-S code rates R6B[4:1] = 0..5 */
static const u8 dvbs_fec[6] = { FEC_1_2, FEC_2_3, FEC_3_4, FEC_5_6, FEC_6_7, FEC_7_8 };
/* QEF C/N (Es/N0, 0.01 dB): EN 300 421 Eb/N0 4.5/5.0/5.5/6.0/(6.2)/6.4 dB + 10log(2R*188/204) */
static const s16 dvbs_cn[6] = { 415, 590, 690, 786, 819, 848 };

/* DVB-S2 code rates R6B[4:1] = 0..10 (1/4, 1/3 have no DVB API value) */
static const u8 dvbs2_fec[11] = {
	FEC_AUTO, FEC_AUTO, FEC_2_5, FEC_1_2, FEC_3_5, FEC_2_3,
	FEC_3_4, FEC_4_5, FEC_5_6, FEC_8_9, FEC_9_10,
};
/* EN 302 307 table 13, ideal Es/N0 for QEF (normal frames), 0.01 dB; 0x7FFF = not defined */
#define NA 0x7FFF
static const s16 dvbs2_cn[4][11] = {
	/* 1/4   1/3   2/5   1/2   3/5   2/3   3/4   4/5   5/6   8/9  9/10 */
	{ -235, -124,  -30,  100,  223,  310,  403,  468,  518,  620,  642 },	/* QPSK */
	{   NA,   NA,   NA,   NA,  550,  662,  791,   NA,  935, 1069, 1098 },	/* 8PSK */
	{   NA,   NA,   NA,   NA,   NA,  897, 1021, 1103, 1161, 1289, 1313 },	/* 16APSK */
	{   NA,   NA,   NA,   NA,   NA,   NA, 1273, 1364, 1428, 1569, 1605 },	/* 32APSK */
};

/* QEF threshold of the current MODCOD in 0.01 dB, NA if unknown */
static int qef_cn(struct s3505_state *s)
{
	u8 mode = rd(s, R68_WORK_MODE) & 3, m = rd(s, R6B_MODCOD);
	unsigned int cr = (m >> 1) & 0xF, mod = (m >> 5) & 7;

	if (mode == 0)
		return cr < 6 ? dvbs_cn[cr] : NA;
	if (mod < MOD_QPSK || mod > MOD_32APSK || cr > 10)
		return NA;
	return dvbs2_cn[mod - MOD_QPSK][cr];
}

/* C/N estimate in 0.01 dB (RA9 bit 4 latches RA8/RA9) */
static int read_cnr_cdb(struct s3505_state *s)
{
	int raw;

	wr(s, RA8_SNR + 1, rd(s, RA8_SNR + 1) | 0x10);
	raw = rd(s, RA8_SNR) | (rd(s, RA8_SNR + 1) & 0x0F) << 8;
	if (raw & 0x800)
		raw -= 0x1000;
	return DIV_ROUND_CLOSEST(raw * 125, 40);
}

/* uncorrected-block counter, restarted on every read */
static u32 read_ucb(struct s3505_state *s)
{
	u32 v;

	if (!(rd(s, R04_STATUS) & 0x20))
		return 0;
	v = (rd(s, 0x7A) & 0x7F) << 8 | rd(s, 0x79);
	wr(s, 0x71, rd(s, 0x71) & 0x7F);
	udelay(10);
	wr(s, 0x71, (rd(s, 0x71) & 0x3F) | 0x80);
	return v;
}

/* BER window; a new one starts after each completed read */
static void read_ber_window(struct s3505_state *s)
{
	if (rd(s, R76_BER + 2) & 0x80)
		return;			/* window still running */
	s->ber = ((u32)rd(s, R76_BER + 2) << 16 | (u32)rd(s, R76_BER + 1) << 8 |
		  rd(s, R76_BER)) * 100 / 1632;
	wr(s, R76_BER + 2, 0x80);
}

/*
 * Quality is our own measure, not the firmware's bar mapping: the C/N margin
 * over the MODCOD's QEF threshold, -1 dB -> 0 %, +9 dB -> 100 %, capped at
 * 10 % when uncorrected blocks were seen in the last second.
 */
static void update_stats(struct s3505_state *s)
{
	struct dtv_frontend_properties *c = &s->fe.dtv_property_cache;
	bool locked = s->adapt_done;
	int qef, dbm;

	if (!ali_m3031_level(&s->fe, rd(s, R0B_AGC), &dbm))
		s->level_dbm = dbm;
	c->strength.len = 1;
	c->strength.stat[0].scale = FE_SCALE_DECIBEL;
	c->strength.stat[0].svalue = s->level_dbm * 1000;
	c->cnr.len = 1;
	c->block_error.len = 1;
	if (!locked) {
		s->quality = 0;
		s->stats_valid = false;
		c->cnr.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
		c->block_error.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
		return;
	}
	s->cnr_cdb = read_cnr_cdb(s);
	s->ucb_last = read_ucb(s);
	if (!s->stats_valid)
		s->ucb_last = 0;	/* the first count after a lock is from the acquisition */
	s->ucb += s->ucb_last;
	if (s->ucb_last)
		s->ucb_until = jiffies + HZ;
	read_ber_window(s);
	qef = qef_cn(s);
	s->margin_cdb = qef == NA ? 0 : s->cnr_cdb - qef;
	s->quality = qef == NA ? 0 : clamp((s->margin_cdb + 100) / 10, 0, 100);
	if (time_before(jiffies, s->ucb_until))
		s->quality = min(s->quality, 10);
	s->stats_valid = true;
	c->cnr.stat[0].scale = FE_SCALE_DECIBEL;
	c->cnr.stat[0].svalue = s->cnr_cdb * 10;
	c->block_error.stat[0].scale = FE_SCALE_COUNTER;
	c->block_error.stat[0].uvalue = s->ucb;
}

static int s3505_read_status(struct dvb_frontend *fe, enum fe_status *status)
{
	struct s3505_state *s = fe->demodulator_priv;
	u8 st = rd(s, R04_STATUS) & 0x3F;

	*status = 0;
	if (test_feed) {
		*status = TEST_LOCK;
		return 0;
	}
	if (st)
		*status |= FE_HAS_SIGNAL;
	if (st == LOCKED) {
		*status |= FE_HAS_CARRIER | FE_HAS_VITERBI | FE_HAS_SYNC;
		if (s->adapt_done)
			*status |= FE_HAS_LOCK;
	}
	return 0;
}

/*
 * dvb-core's software zigzag retunes every 50 ms, far below the 0.3..0.7 s
 * the demodulator needs, so tuning and lock tracking are driven from here:
 * every call runs one pass of the firmware monitor task, at 5 ms while
 * acquiring and 100 ms once locked.
 */
static int s3505_tune(struct dvb_frontend *fe, bool re_tune,
		      unsigned int mode_flags, unsigned int *delay,
		      enum fe_status *status)
{
	struct s3505_state *s = fe->demodulator_priv;
	int ret;

	if (re_tune) {
		ret = s3505_set_frontend(fe);
		if (ret) {
			/* dvb-core drops the return value: without this a dead tuner looks like "no signal" */
			pr_warn_ratelimited("ali-s3505: tuning failed: %d\n", ret);
			return ret;
		}
	}
	monitor(s);
	if (re_tune || time_after_eq(jiffies, s->next_stats)) {
		update_stats(s);
		s->next_stats = jiffies + msecs_to_jiffies(STATS_MS);
	}
	s3505_read_status(fe, status);
	*delay = (*status & FE_HAS_LOCK) ? msecs_to_jiffies(STATS_MS) :
					   msecs_to_jiffies(5);
	return 0;
}

static enum dvbfe_algo s3505_get_algo(struct dvb_frontend *fe)
{
	return DVBFE_ALGO_HW;
}

static int s3505_init(struct dvb_frontend *fe)
{
	struct s3505_state *s = fe->demodulator_priv;
	int ret = fe->ops.tuner_ops.init ? fe->ops.tuner_ops.init(fe) : 0;

	if (ret)
		return ret;
	s->hw_timeout = -1;
	s->adapt_done = false;
	s->cr_unlock_fix = false;
	s->last_status = 0;
	hw_init(s);
	after_reset(s);
	tso_gate(s, 0);
	return 0;
}

/* qpsk_config 0x10 inverts the vendor reference mapping, H (18 V) sets bit 6 */
static int s3505_set_voltage(struct dvb_frontend *fe, enum fe_sec_voltage v)
{
	struct s3505_state *s = fe->demodulator_priv;

	rmw(s, R7C_DISEQC, 0xBF, v == SEC_VOLTAGE_18 ? 0x40 : 0);
	tune_18v = v == SEC_VOLTAGE_18;
	return 0;
}

/* modes 0/1 */
static int s3505_set_tone(struct dvb_frontend *fe, enum fe_sec_tone_mode t)
{
	struct s3505_state *s = fe->demodulator_priv;

	rmw(s, R7C_DISEQC, 0xF8, t == SEC_TONE_ON ? 1 : 0);
	tune_tone = t == SEC_TONE_ON;
	return 0;
}

/* modes 2/3 */
static int s3505_send_burst(struct dvb_frontend *fe, enum fe_sec_mini_cmd burst)
{
	struct s3505_state *s = fe->demodulator_priv;
	u8 v = rd(s, R7C_DISEQC);

	wr(s, R7C_DISEQC, (v & 0xF8) | (burst == SEC_MINI_A ? 2 : 3));
	msleep(40);
	wr(s, R7C_DISEQC, v & 0xF9);
	return 0;
}

/* mode 4: done when R7D[2:0] == 1 */
static int s3505_send_cmd(struct dvb_frontend *fe, struct dvb_diseqc_master_cmd *cmd)
{
	struct s3505_state *s = fe->demodulator_priv;
	unsigned int n = cmd->msg_len, i, t;
	u8 v, saved, stat = 0;

	if (n < 1 || n > 6)
		return -EINVAL;
	msleep(60);
	v = rd(s, R7C_DISEQC);
	saved = v & 0x41;
	v = (v & 0xC0) | (n - 1) << 3;
	wr(s, R7C_DISEQC, v);
	for (i = 0; i < n; i++)
		wr(s, R7E_DISEQC_DATA + i, cmd->msg[i]);
	wr(s, R7C_DISEQC, (v & 0xF8) | 4);
	msleep(1);
	for (t = 0; t < n * 13 + 75; t += 10) {
		stat = rd(s, R7D_DISEQC_STAT) & 7;
		if (stat && t > 50)
			break;
		msleep(10);
	}
	/* idle, voltage as it was; the 22 kHz tone (if it was on) only after the 15 ms quiet time the DiSEqC bus
	   wants after a message */
	rmw(s, R7C_DISEQC, 0xB8, saved & 0x40);
	if (saved & 0x01) {
		msleep(15);
		rmw(s, R7C_DISEQC, 0xF8, 0x01);
	}
	return stat == 1 ? 0 : -EIO;
}

static int s3505_get_frontend(struct dvb_frontend *fe)
{
	static const u8 rolloff[4] = { ROLLOFF_35, ROLLOFF_25, ROLLOFF_20, ROLLOFF_AUTO };
	static const u8 mods[6] = { QPSK, QPSK, QPSK, PSK_8, APSK_16, APSK_32 };
	struct s3505_state *s = fe->demodulator_priv;
	struct dtv_frontend_properties *p = &fe->dtv_property_cache;
	u8 mode = rd(s, R68_WORK_MODE) & 3, m = rd(s, R6B_MODCOD), r6e = rd(s, R6E_RPT_MISC);
	unsigned int cr = (m >> 1) & 0xF, mod = (m >> 5) & 7;
	u32 raw = rd(s, R6C_RPT_SYM) | rd(s, R6C_RPT_SYM + 1) << 8 | (r6e & 1) << 16;

	if (!s->adapt_done)
		return 0;
	/* R6C..R6E[0] = Rs * 92160 / (dsp/2), Rs in kBaud */
	p->symbol_rate = (u32)div_u64((u64)raw * (dsp_khz(s) / 2), 92160) * 1000;
	if (mode == 0) {
		p->delivery_system = SYS_DVBS;
		p->modulation = QPSK;
		p->fec_inner = cr < 6 ? dvbs_fec[cr] : FEC_AUTO;
		p->rolloff = ROLLOFF_35;
	} else {
		p->delivery_system = SYS_DVBS2;
		p->modulation = mod < 6 ? mods[mod] : QPSK;
		p->fec_inner = cr < 11 ? dvbs2_fec[cr] : FEC_AUTO;
		p->rolloff = rolloff[(r6e >> 5) & 3];
		p->pilot = rd(s, RF8_MODCOD) & 1 ? PILOT_ON : PILOT_OFF;
	}
	return 0;
}

/* legacy v3 calls: strength 0..65535 for -100..0 dBm, SNR in 0.1 dB */
static int s3505_read_strength(struct dvb_frontend *fe, u16 *strength)
{
	struct s3505_state *s = fe->demodulator_priv;

	*strength = clamp(s->level_dbm + 100, 0, 100) * 65535 / 100;
	return 0;
}

static int s3505_read_snr(struct dvb_frontend *fe, u16 *snr)
{
	struct s3505_state *s = fe->demodulator_priv;

	*snr = s->stats_valid ? clamp(s->cnr_cdb / 10, 0, 0xFFFF) : 0;
	return 0;
}

static int s3505_read_ber(struct dvb_frontend *fe, u32 *ber)
{
	struct s3505_state *s = fe->demodulator_priv;

	*ber = s->ber;
	return 0;
}

static int s3505_read_ucb(struct dvb_frontend *fe, u32 *ucb)
{
	struct s3505_state *s = fe->demodulator_priv;

	*ucb = s->ucb;
	return 0;
}

static int s3505_sleep(struct dvb_frontend *fe)
{
	struct s3505_state *s = fe->demodulator_priv;

	tso_gate(s, 1);
	wr(s, R00_CTRL, HOLD);
	s->adapt_done = false;
	return fe->ops.tuner_ops.sleep ? fe->ops.tuner_ops.sleep(fe) : 0;
}

static void s3505_release(struct dvb_frontend *fe)
{
	if (fe->ops.tuner_ops.release)
		fe->ops.tuner_ops.release(fe);
}

/*
 * /sys/devices/platform/ali-s3505/signal: one line for streamers (SAT>IP
 * level/quality) that the DVB API has no field for.
 */
static ssize_t signal_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct s3505_state *s = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE,
			 "lock=%d level_dbm=%d cnr_cdb=%d margin_cdb=%d quality=%d ucb=%u ber=%u\n",
			 s->adapt_done, s->level_dbm, s->stats_valid ? s->cnr_cdb : 0,
			 s->stats_valid ? s->margin_cdb : 0, s->quality, s->ucb, s->ber);
}
static DEVICE_ATTR_RO(signal);

static struct dvb_frontend_ops s3505_ops = {
	.delsys = { SYS_DVBS, SYS_DVBS2 },
	.info = {
		.name = "ALi S3505 DVB-S/S2",
		.frequency_min = 950000,
		.frequency_max = 2150000,
		.frequency_stepsize = 0,
		.symbol_rate_min = 200000,
		.symbol_rate_max = 45000000,
		.caps = FE_CAN_INVERSION_AUTO | FE_CAN_FEC_AUTO |
			FE_CAN_QPSK | FE_CAN_2G_MODULATION,
	},
	.init = s3505_init,
	.sleep = s3505_sleep,
	.release = s3505_release,
	.get_frontend_algo = s3505_get_algo,
	.tune = s3505_tune,
	.get_frontend = s3505_get_frontend,
	.read_status = s3505_read_status,
	.read_signal_strength = s3505_read_strength,
	.read_snr = s3505_read_snr,
	.read_ber = s3505_read_ber,
	.read_ucblocks = s3505_read_ucb,
	.set_voltage = s3505_set_voltage,
	.set_tone = s3505_set_tone,
	.diseqc_send_burst = s3505_send_burst,
	.diseqc_send_master_cmd = s3505_send_cmd,
};

static int s3505_probe(struct platform_device *pdev)
{
	const struct ali_dvb_platform_data *pd = dev_get_platdata(&pdev->dev);
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct s3505_state *s;
	void __iomem *regs;
	int ret;

	if (!pd || pd->tuner != ALI_TUNER_M3031) {
		dev_err(&pdev->dev, "no supported tuner in the board description\n");
		return -ENODEV;
	}
	regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(regs))
		return PTR_ERR(regs);
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->regs = regs;
	s->hw_timeout = -1;
	s->level_dbm = -100;
	memcpy(&s->fe.ops, &s3505_ops, sizeof(s3505_ops));
	s->fe.demodulator_priv = s;
	platform_set_drvdata(pdev, s);

	s->i2c = i2c_get_adapter(pd->tuner_bus);
	if (!s->i2c) {
		dev_err(&pdev->dev, "I2C adapter %d not ready\n", pd->tuner_bus);
		ret = -EPROBE_DEFER;
		goto free_state;
	}
	if (!ali_m3031_attach(&s->fe, s->i2c, pd->tuner_addr)) {
		ret = -ENODEV;
		goto put_i2c;
	}
	ret = dvb_register_adapter(&s->adapter, "ALi S3505", THIS_MODULE,
				   &pdev->dev, adapter_nums);
	if (ret < 0)
		goto release_tuner;
	ret = dvb_register_frontend(&s->adapter, &s->fe);
	if (ret)
		goto unreg_adapter;
	ali_adapter = &s->adapter;
	if (device_create_file(&pdev->dev, &dev_attr_signal))
		dev_warn(&pdev->dev, "no sysfs signal attribute\n");
	dev_info(&pdev->dev, "S3505 at %pR, tuner on i2c-%d, frontend registered\n",
		 res, pd->tuner_bus);
	return 0;

unreg_adapter:
	dvb_unregister_adapter(&s->adapter);
release_tuner:
	if (s->fe.ops.tuner_ops.release)
		s->fe.ops.tuner_ops.release(&s->fe);
put_i2c:
	i2c_put_adapter(s->i2c);
free_state:
	kfree(s);
	return ret;
}

static int s3505_remove(struct platform_device *pdev)
{
	struct s3505_state *s = platform_get_drvdata(pdev);

	mutex_lock(&adapter_lock);
	/* only reachable by deleting the platform device: the state cannot be freed under ali-dmx */
	if (WARN(adapter_users, "ali-s3505: adapter still used by %u driver(s), leaking it\n",
		 adapter_users)) {
		mutex_unlock(&adapter_lock);
		return 0;
	}
	ali_adapter = NULL;
	mutex_unlock(&adapter_lock);
	device_remove_file(&pdev->dev, &dev_attr_signal);
	dvb_unregister_frontend(&s->fe);
	if (s->fe.ops.tuner_ops.release)
		s->fe.ops.tuner_ops.release(&s->fe);
	dvb_unregister_adapter(&s->adapter);
	i2c_put_adapter(s->i2c);
	kfree(s);
	return 0;
}

static struct platform_driver s3505_driver = {
	.probe = s3505_probe,
	.remove = s3505_remove,
	.driver = {
		.name = "ali-s3505",
		.suppress_bind_attrs = true,	/* no sysfs unbind under ali-dmx */
	},
};

module_platform_driver(s3505_driver);

MODULE_LICENSE("GPL");
