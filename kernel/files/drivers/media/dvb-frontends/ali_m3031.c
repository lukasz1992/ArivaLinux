/*
 * ALi M3031 DVB-S/S2 silicon tuner (Ferguson Ariva 54, C3503D).
 *
 * Register map, init tables and the PLL/LPF computation come from the vendor
 * reference driver for this part.
 * A54 traces reproduce the same I2C traffic on SCB1 (0xB8018700), 7-bit 0x20.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_data/ali-dvb.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>

#include "dvb_frontend.h"

#define M3031_ID	0x02
#define M3031_XTAL	27		/* MHz */
#define M3031_PLL_D	(M3031_XTAL >> 1)

struct m3031_state {
	struct i2c_client *client;
	struct dvb_frontend *fe;
	u32 frequency;			/* kHz, as passed by dvb_frontend */
	u32 symbol_rate;		/* kBaud */
	u8 id, reg_b, init20[16];
	u16 rc_freq;			/* 10 kHz units from 0x74/0x75 */
	int freq_err;			/* real LO - requested, 1/256 MHz */
	u8 rf_vrms;
	bool standby;
	bool awake;			/* initialised and not put to sleep since: init and sleep run once each */
};

#define FAST_RFAGC_SPEED	0
#define FAST_RFAGC_WAIT_MS	100

static int m3031_wr(struct i2c_client *c, u8 reg, const u8 *buf, int len)
{
	u8 data[16];			/* register byte + 15 data bytes */
	int done = 0, ret;

	while (done < len) {
		int n = min_t(int, len - done, 15);

		data[0] = reg + done;
		memcpy(data + 1, buf + done, n);
		ret = i2c_master_send(c, data, n + 1);
		if (ret != n + 1)
			return ret < 0 ? ret : -EIO;
		done += n;
	}
	return 0;
}

static int m3031_rd(struct i2c_client *c, u8 reg, u8 *buf, int len)
{
	int done = 0, ret;

	while (done < len) {
		u8 addr = reg + done;
		int n = min_t(int, len - done, 15);
		struct i2c_msg msg[2] = {
			{ .addr = c->addr, .flags = 0, .buf = &addr, .len = 1 },
			{ .addr = c->addr, .flags = I2C_M_RD, .buf = buf + done, .len = n },
		};

		ret = i2c_transfer(c->adapter, msg, 2);
		if (ret != 2)
			return ret < 0 ? ret : -EIO;
		done += n;
	}
	return 0;
}

static int m3031_wr1(struct i2c_client *c, u8 reg, u8 v)
{
	return m3031_wr(c, reg, &v, 1);
}

/* fast RF AGC with the current RF_VRMS, then back to the working speed */
static int fast_settle_rf_agc(struct m3031_state *m, u8 slow_speed)
{
	int ret = m3031_wr1(m->client, 0x5A, FAST_RFAGC_SPEED);

	if (ret)
		return ret;
	msleep(FAST_RFAGC_WAIT_MS);
	return m3031_wr1(m->client, 0x5A, slow_speed);
}

/* use RF_VRMS 0 or 1 only, chosen from the coarse/fine RF gain index */
static int decide_rf_vrms(struct m3031_state *m)
{
	u8 gain[2];
	int level, ret = m3031_rd(m->client, 0x58, gain, 2);

	if (ret)
		return ret;
	level = gain[0] * 2 + ((gain[1] + 2) >> 2) + m->rf_vrms * 3;
	m->rf_vrms = level < 21 ? 1 : 0;
	return m3031_wr1(m->client, 0x30, m->rf_vrms);
}

static int m3031_init(struct dvb_frontend *fe)
{
	static const u8 init10[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 4, 2, 3, 1, 1 };
	static const u8 init30[4] = { 2, 0, 1, 0 };
	static const u8 init50[16] = { 0, 0, 0, 0, 0, 0, 21, 7, 0, 0, 0, 0, 0, 0, 0, 0 };
	static const u8 init60[5] = { 0, 0, 0, 0, 11 };
	static const u8 init78[8] = { 0, 0, 0, 0, 0, 0, 4, 0 };
	static const u8 init80[5] = { 6, 18, 6, 12, 32 };
	static const u8 lna_gain[22][3] = {
		{ 0, 126, 0 }, { 10, 56, 0 }, { 16, 46, 0 }, { 24, 46, 0 },
		{ 30, 28, 0 }, { 37, 20, 0 }, { 47, 20, 0 }, { 43, 14, 2 },
		{ 47, 10, 2 }, { 54, 10, 3 }, { 51, 7, 3 }, { 49, 5, 4 },
		{ 59, 4, 4 }, { 34, 3, 5 }, { 39, 3, 6 }, { 42, 3, 8 },
		{ 53, 3, 8 }, { 53, 3, 11 }, { 51, 3, 15 }, { 107, 1, 15 },
		{ 117, 1, 15 }, { 127, 1, 15 },
	};
	struct m3031_state *m = fe->tuner_priv;
	u8 v, table[3], i;
	int ret;

	/* the demodulator's init calls this first (the order the firmware uses), then dvb-core calls it again: the
	   second call would only repeat ~200 ms of settling */
	if (m->awake)
		return 0;
	ret = m3031_rd(m->client, 0x00, &m->id, 1);
	if (ret)
		return ret;
	if (m->id != M3031_ID) {
		dev_warn(&m->client->dev, "M3031: unexpected ID 0x%02x\n", m->id);
		return -ENODEV;
	}
	/* the vendor reference sets init_20 first to avoid the LPF problem */
	memcpy(m->init20, (u8[]){ 0, 6, 0, 0, 2, 2, 1, 2, 3, 1, 0, 0, 0, 6, 0, 1 }, 16);
	ret = m3031_wr(m->client, 0x20, m->init20, 16);
	if (ret)
		return ret;
	for (i = 0; i < 22; i++) {
		table[0] = (lna_gain[i][2] & 0x0F) | ((lna_gain[i][1] & 0x0F) << 4);
		table[1] = ((lna_gain[i][1] >> 4) & 0x07) | ((lna_gain[i][0] & 0x1F) << 3);
		table[2] = (lna_gain[i][0] >> 5) & 0x03;
		ret = m3031_wr(m->client, 0x5C, table, 3);
		if (ret)
			return ret;
		v = 192 + i;			/* the selector is written AFTER the data */
		ret = m3031_wr(m->client, 0x5B, &v, 1);
		if (ret)
			return ret;
	}
	if ((ret = m3031_wr(m->client, 0x10, init10, 16)) ||
	    (ret = m3031_wr(m->client, 0x30, init30, 4)) ||
	    (ret = m3031_wr(m->client, 0x50, init50, 16)) ||
	    (ret = m3031_wr(m->client, 0x60, init60, 5)) ||
	    (ret = m3031_wr(m->client, 0x78, init78, 8)) ||
	    (ret = m3031_wr(m->client, 0x80, init80, 5)))
		return ret;
	m->reg_b = m->init20[13];
	v = 1 + 128;			/* run only the RC-frequency FSM */
	ret = m3031_wr(m->client, 0x50, &v, 1);
	if (ret)
		return ret;
	msleep(100);
	ret = m3031_rd(m->client, 0x74, table, 2);
	if (ret)
		return ret;
	m->rc_freq = table[0] | table[1] << 8;
	m->standby = false;
	m->rf_vrms = init30[0];
	m->freq_err = 0;
	if ((ret = decide_rf_vrms(m)) || (ret = fast_settle_rf_agc(m, 0)))
		return ret;
	/* no loop-through output on the A54: LT gain off, LT_EN = 0 */
	m->reg_b &= 0xF8;
	if ((ret = m3031_wr1(m->client, 0x2D, m->reg_b)) ||
	    (ret = m3031_wr1(m->client, 0x15, 0)))
		return ret;
	m->awake = true;
	return 0;
}

/*
 * nim_m3031_control(): tune to freq MHz for a sym kBaud channel. *freq_err
 * returns the LO error (1/256 MHz) for the demodulator to compensate; like
 * the firmware, every tune starts from a zero error.
 */
int ali_m3031_tune(struct dvb_frontend *fe, u32 freq, u32 sym, int *freq_err)
{
	struct m3031_state *m = fe->tuner_priv;
	u8 speed = sym < 4000 ? 7 : 8, old_vrms;
	u32 hp, pll_m, real_fvco, real_freq;
	u32 pll = M3031_PLL_D, div_freq = (pll << 16) / M3031_XTAL;
	u32 p_div, pll_p, fvco, icp, pll_cp, pll_fltr;
	u32 cut, lpf, lpf_tune, mix_cap;
	u8 reg[6], lpf_reg[3], v;
	int ret;

	if (freq < 625 || freq > 2550 || !sym)
		return -EINVAL;
	m->freq_err = 0;
	if ((ret = m3031_wr1(m->client, 0x78, 0)) ||
	    (ret = m3031_wr1(m->client, 0x5A, speed)))
		return ret;
	if (m->standby) {
		static const u8 en[10] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };

		/* leave deep sleep: PLL_D, STANDBY_LDO, enables (LT_EN untouched), RF AGC */
		if ((ret = m3031_wr1(m->client, 0x27, M3031_PLL_D)) ||
		    (ret = m3031_wr1(m->client, 0x2C, 0)) ||
		    (ret = m3031_wr(m->client, 0x10, en, 5)) ||
		    (ret = m3031_wr(m->client, 0x16, en + 6, 4)) ||
		    (ret = m3031_wr1(m->client, 0x54, 0)) ||
		    (ret = fast_settle_rf_agc(m, speed)))
			return ret;
	}
	old_vrms = m->rf_vrms;
	ret = decide_rf_vrms(m);
	if (!ret && old_vrms != m->rf_vrms)
		ret = fast_settle_rf_agc(m, speed);
	if (ret || (ret = m3031_wr1(m->client, 0x78, speed)))
		return ret;
	pll_p = freq < 1250 ? 1 : 0;
	p_div = 2 << pll_p;			/* /2, /4 */
	fvco = freq * p_div;

	hp = (freq << 5) + (u32)((m->freq_err >> 2) + 1) / 2;
	pll_m = (hp * div_freq) >> (pll_p ? 19 : 20);	/* 16.x * 15.x bits fits */
	if (pll_p == 1)
		pll_m = (pll_m + 2) & ~3U;
	else
		pll_m = (pll_m + 1) & ~1U;
	real_fvco = ((pll_m * M3031_XTAL) << 8) / pll;
	real_freq = real_fvco / p_div;
	m->freq_err = (int)real_freq - (int)((freq << 8) + m->freq_err);

	icp = 2 * (fvco - 2500) + 9000;
	pll_cp = (icp - 3000 + 1500) / 3000;
	pll_fltr = fvco > 4000 ? 3 : 4;

	cut = (sym * 1585) / 2000 + 1000;
	lpf = 7;
	if (cut > 9890) lpf = 6;
	if (cut > 12670) lpf = 5;
	if (cut > 15890) lpf = 4;
	if (cut > 19800) lpf = 3;
	if (cut > 24210) lpf = 2;
	if (cut > 31170) lpf = 1;
	if (cut > 38470) lpf = 0;
	if (lpf < 1)
		lpf = 1;			/* M3031B_NEW and later */
	lpf_tune = m->rc_freq >= 490 ? (29 * (m->rc_freq - 490) + 500) / 1000 : 0;
	mix_cap = sym > 60000 ? 0 : sym > 32000 ? 1 : sym > 16000 ? 2 : 3;

	reg[0] = pll_cp;
	reg[1] = pll;
	reg[2] = ((pll_fltr & 7) << 1) | (m->init20[8] & 0xF1);
	reg[3] = pll_m >> 8;
	reg[4] = pll_m & 0xFF;
	reg[5] = pll_p;
	lpf_reg[0] = lpf;
	lpf_reg[1] = min_t(u32, lpf_tune, 255);
	lpf_reg[2] = mix_cap;

	m->reg_b = (m->reg_b & 0xCF) | (freq < 1260 ? 2 : 0) << 4;
	if ((ret = m3031_wr(m->client, 0x2D, &m->reg_b, 1)) ||
	    (ret = m3031_wr(m->client, 0x26, reg, 6)) ||
	    (ret = m3031_wr(m->client, 0x21, lpf_reg, 3)))
		return ret;
	v = 32;
	ret = m3031_wr(m->client, 0x84, &v, 1);
	if (ret)
		return ret;
	v = 0x18;
	ret = m3031_wr(m->client, 0x50, &v, 1);
	if (ret)
		return ret;
	v = 2 + 4 + 8 + 16 + 128;	/* RFAGC + BBAGC + PLLINIT + DCINIT */
	ret = m3031_wr(m->client, 0x50, &v, 1);
	if (ret)
		return ret;
	m->frequency = freq * 1000;
	m->symbol_rate = sym * 1000;
	m->standby = false;
	*freq_err = m->freq_err;
	return 0;
}
EXPORT_SYMBOL(ali_m3031_tune);

static int m3031_set_params(struct dvb_frontend *fe)
{
	struct dtv_frontend_properties *p = &fe->dtv_property_cache;
	int err;

	return ali_m3031_tune(fe, p->frequency / 1000, p->symbol_rate / 1000, &err);
}

/* nim_m3031_standby() + enter_deep_sleep(); LT_EN (0x15) is left alone */
static int m3031_sleep(struct dvb_frontend *fe)
{
	struct m3031_state *m = fe->tuner_priv;
	static const u8 zero[5] = { 0 };
	int ret;

	if (!m->awake)
		return 0;			/* already asleep (the demodulator and dvb-core both call this) */
	m->reg_b &= 0xCF;			/* RF filter off */
	if ((ret = m3031_wr1(m->client, 0x54, 1)) ||	/* RF AGC manual */
	    (ret = m3031_wr1(m->client, 0x5F, 20)) ||	/* LNA almost minimum */
	    (ret = m3031_wr(m->client, 0x10, zero, 5)) ||
	    (ret = m3031_wr1(m->client, 0x2D, m->reg_b)) ||
	    (ret = m3031_wr(m->client, 0x16, zero, 4)) ||
	    (ret = m3031_wr1(m->client, 0x2C, 0x80)) ||	/* STANDBY_LDO */
	    (ret = m3031_wr1(m->client, 0x27, 1)))		/* PLL_D = 1 */
		return ret;
	m->standby = true;
	m->awake = false;
	return 0;
}

static int m3031_status(struct dvb_frontend *fe, u32 *status)
{
	struct m3031_state *m = fe->tuner_priv;
	u8 fsm;
	int ret = m3031_rd(m->client, 0x51, &fsm, 1);

	*status = ret ? 0 : (fsm & 0x01 ? TUNER_STATUS_LOCKED : 0);
	return ret;
}

static int m3031_strength(struct dvb_frontend *fe, u16 *strength)
{
	struct m3031_state *m = fe->tuner_priv;
	u8 gain[3];
	int ret = m3031_rd(m->client, 0x58, gain, 3);

	if (ret)
		return ret;
	*strength = (u16)(((u32)gain[0] << 8 | gain[1]) * 255 / 1024);
	return 0;
}

/*
 * Input level in dBm from the demodulator AGC word (S3505 R0B) and the tuner
 * gain state, as the vendor firmware does it:
 * coarse index 0x58, fine index 0x59, 0x7A = mixer low gain (bit 6) and
 * digital BB gain (bits 5:0).
 */
int ali_m3031_level(struct dvb_frontend *fe, u8 demod_agc, int *dbm)
{
	struct m3031_state *m = fe->tuner_priv;
	u8 g[2], b;
	int a, mix, dgb, total, v, ret;

	if ((ret = m3031_rd(m->client, 0x58, g, 2)) ||
	    (ret = m3031_rd(m->client, 0x7A, &b, 1)))
		return ret;
	mix = (b >> 6) & 1;
	dgb = b & 0x3F;
	a = demod_agc > 127 ? 256 - demod_agc : -(int)demod_agc;
	total = (1 - mix) * 2560 + 37 * a - 512 * g[0] + 64 * (7 - g[1]) +
		56 * dgb + 3463;		/* 1/256 dB */
	if (g[0])
		v = -(total + 134) / 267 - 29;
	else if (mix)
		v = -(total + 25) / 245 - 29;
	else if (total > 14000)
		v = -96;
	else if (dgb == 55)
		v = -(total + 171) / 190 - 20;
	else
		v = -(total + 208) / 259 - 29;
	*dbm = min(v, 0);
	return 0;
}
EXPORT_SYMBOL(ali_m3031_level);

static int m3031_get_frequency(struct dvb_frontend *fe, u32 *frequency)
{
	*frequency = ((struct m3031_state *)fe->tuner_priv)->frequency;
	return 0;
}

static int m3031_release(struct dvb_frontend *fe)
{
	struct m3031_state *m = fe->tuner_priv;

	if (!m)
		return 0;
	i2c_unregister_device(m->client);
	kfree(m);
	fe->tuner_priv = NULL;
	return 0;
}

static const struct dvb_tuner_ops m3031_ops = {
	.info = {
		.name = "ALi M3031",
		.frequency_min = 950000,
		.frequency_max = 2150000,
		.frequency_step = 1000,
	},
	.init = m3031_init,
	.sleep = m3031_sleep,
	.set_params = m3031_set_params,
	.get_status = m3031_status,
	.get_rf_strength = m3031_strength,
	.get_frequency = m3031_get_frequency,
	.release = m3031_release,
};

struct dvb_frontend *ali_m3031_attach(struct dvb_frontend *fe,
				      struct i2c_adapter *adapter, u8 addr)
{
	const struct i2c_board_info info = { I2C_BOARD_INFO("ali-m3031", addr) };
	struct m3031_state *m;
	struct i2c_client *client;

	if (!adapter)
		return NULL;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	client = i2c_new_device(adapter, &info);
	if (!client) {
		kfree(m);
		return NULL;
	}
	m->client = client;
	m->fe = fe;
	dev_info(&client->dev, "M3031 tuner on %s\n", adapter->name);
	fe->tuner_priv = m;
	memcpy(&fe->ops.tuner_ops, &m3031_ops, sizeof(m3031_ops));
	return fe;
}
EXPORT_SYMBOL(ali_m3031_attach);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ALi M3031 DVB-S/S2 tuner (C3503D)");
