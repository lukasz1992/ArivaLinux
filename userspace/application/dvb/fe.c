/* fe.c: the receiver's tuner: DVB API v5 on frontend0, section filters on demux0.  Universal LNB, DiSEqC 1.0 (as in
 * extras/satipd/be_dvb.c). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>
#include <linux/dvb/frontend.h>
#include "dvb.h"
#include "fe_net.h"
#include "../app/mem.h"

static int fe_fd = -1;
static int last = -1;		/* port, polarisation and band the switch was told */

static int fe(void)
{
	if (fe_fd < 0)
		fe_fd = open("/dev/dvb/adapter0/frontend0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	return fe_fd;
}

static void diseqc(int port, int pol_h, int hi)
{
	struct dvb_diseqc_master_cmd cmd = { { 0xE0, 0x10, 0x38, 0xF0 }, 4 };
	int state = (port + 1) * 4 + pol_h * 2 + hi;

	ioctl(fe_fd, FE_SET_VOLTAGE, pol_h ? SEC_VOLTAGE_18 : SEC_VOLTAGE_13);
	if (port >= 0 && state != last) {
		cmd.msg[3] = 0xF0 | ((port << 2) & 0x0C) | (pol_h ? 2 : 0) | (hi ? 1 : 0);
		/* the tone off while the command goes out */
		ioctl(fe_fd, FE_SET_TONE, SEC_TONE_OFF);
		usleep(15000);
		last = state;
		if (ioctl(fe_fd, FE_DISEQC_SEND_MASTER_CMD, &cmd)) {
			perror("DiSEqC");
			last = -1;		/* not told: again at the next tuning */
		}
		usleep(54000);
		ioctl(fe_fd, FE_DISEQC_SEND_BURST, (port & 1) ? SEC_MINI_B : SEC_MINI_A);
		usleep(15000);
	}
	ioctl(fe_fd, FE_SET_TONE, hi ? SEC_TONE_ON : SEC_TONE_OFF);
	usleep(15000);
}

void dvb_switch_again(void)
{
	last = -1;
}

int dvb_tune(const struct tp *tp, int port)
{
	static const __u32 fec[8] = { FEC_AUTO, FEC_1_2, FEC_2_3, FEC_3_4, FEC_5_6, FEC_7_8, FEC_8_9, FEC_9_10 };
	static const __u32 mod[3] = { QPSK, PSK_8, APSK_16 };
	struct dtv_property p[10];
	struct dtv_properties ps = { 0, p };
	int hi = tp->khz >= LNB_SWITCH;
	long ifk = labs((long)tp->khz - (hi ? LNB_HIGH : LNB_LOW));

	if (net_tuner())
		return net_tuner_tune(tp, port);
#define PROP(c, v) (p[ps.num].cmd = (c), p[ps.num].u.data = (v), ps.num++)
	if (fe() < 0 || ifk < 950000 || ifk > 2150000)
		return -1;
	diseqc(port, tp->pol_h, hi);
	memset(p, 0, sizeof(p));
	PROP(DTV_DELIVERY_SYSTEM, tp->s2 ? SYS_DVBS2 : SYS_DVBS);
	PROP(DTV_FREQUENCY, ifk);
	PROP(DTV_MODULATION, tp->s2 ? mod[tp->mod % 3] : QPSK);
	PROP(DTV_INVERSION, INVERSION_AUTO);
	PROP(DTV_SYMBOL_RATE, tp->ksym * 1000);
	PROP(DTV_INNER_FEC, fec[tp->fec & 7]);
	PROP(DTV_PILOT, PILOT_AUTO);
	PROP(DTV_ROLLOFF, ROLLOFF_AUTO);
	PROP(DTV_TUNE, 0);
	if (ioctl(fe_fd, FE_SET_PROPERTY, &ps)) {
		perror("tune");
		return -1;
	}
	return 0;
}

int dvb_status(struct dvb_signal *st)
{
	struct dtv_property p[2];
	struct dtv_properties ps = { 2, p };
	fe_status_t s = 0;
	uint16_t v16;
	uint32_t v32;

	memset(st, 0, sizeof(*st));
	if (net_tuner()) {
		st->lock = net_tuner_lock();
		st->lock_only = 1;
		return 0;
	}
	if (fe() < 0 || ioctl(fe_fd, FE_READ_STATUS, &s))
		return -1;
	st->lock = !!(s & FE_HAS_LOCK);
	memset(p, 0, sizeof(p));
	p[0].cmd = DTV_STAT_SIGNAL_STRENGTH;
	p[1].cmd = DTV_STAT_CNR;
	if (!ioctl(fe_fd, FE_GET_PROPERTY, &ps)) {
		if (p[0].u.st.len && p[0].u.st.stat[0].scale == FE_SCALE_DECIBEL)
			st->dbm10 = p[0].u.st.stat[0].svalue / 100;
		else if (p[0].u.st.len && p[0].u.st.stat[0].scale == FE_SCALE_RELATIVE)
			st->strength = p[0].u.st.stat[0].uvalue * 1000 / 65535;
		if (p[1].u.st.len && p[1].u.st.stat[0].scale == FE_SCALE_DECIBEL)
			st->cnr10 = p[1].u.st.stat[0].svalue / 100;
	}
	if (!st->strength && !ioctl(fe_fd, FE_READ_SIGNAL_STRENGTH, &v16))
		st->strength = v16 * 1000 / 65535;
	if (!ioctl(fe_fd, FE_READ_SNR, &v16))
		st->quality = v16 * 1000 / 65535;
	if (!ioctl(fe_fd, FE_READ_UNCORRECTED_BLOCKS, &v32))
		st->errors = v32;
	return 0;
}

void dvb_power_off(void)
{
	net_tuner_stop();
	if (fe_fd >= 0) {
		ioctl(fe_fd, FE_SET_TONE, SEC_TONE_OFF);
		ioctl(fe_fd, FE_SET_VOLTAGE, SEC_VOLTAGE_OFF);
		close(fe_fd);
		fe_fd = -1;
		last = -1;
	}
}

struct dvb_filter { int fd; struct pes_cut cut; };

/* the buffers of the PES filters (teletext and subtitles), taken once and lent */
static struct { uint8_t *buf; int used; } pes_spare[2];

void dvb_reserve(void)
{
	int i;

	for (i = 0; i < 2; i++)
		if (!pes_spare[i].buf)
			pes_spare[i].buf = mem_keep(PES_MAX);
}

struct dvb_filter *dvb_filter_open(uint16_t pid, uint8_t table, uint8_t mask)
{
	struct dmx_sct_filter_params f;
	struct dvb_filter *x = calloc(1, sizeof(*x));

	if (!x)
		return NULL;
	net_tuner_pid(pid);
	x->fd = open("/dev/dvb/adapter0/demux0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	memset(&f, 0, sizeof(f));
	f.pid = pid;
	f.filter.filter[0] = table;
	f.filter.mask[0] = mask;
	f.flags = DMX_IMMEDIATE_START | DMX_CHECK_CRC;
	if (x->fd < 0 || ioctl(x->fd, DMX_SET_FILTER, &f)) {
		dvb_filter_close(x);
		return NULL;
	}
	return x;
}

int dvb_filter_read(struct dvb_filter *f, uint8_t *buf)
{
	ssize_t n = f ? read(f->fd, buf, DVB_SECTION_MAX) : 0;

	return n > 0 ? (int)n : 0;
}

void dvb_filter_buffer(struct dvb_filter *f, int size)
{
	if (f)
		ioctl(f->fd, DMX_SET_BUFFER_SIZE, size);
}

int dvb_stc(struct dvb_filter *f, uint64_t *stc)
{
	struct dmx_stc s = { 0 };

	if (!f || ioctl(f->fd, DMX_GET_STC, &s) || !s.base)
		return -1;
	*stc = s.stc / s.base;
	return 0;
}

struct dvb_filter *dvb_pes_open(uint16_t pid)
{
	struct dmx_pes_filter_params f;
	struct dvb_filter *x = calloc(1, sizeof(*x));

	if (!x)
		return NULL;
	for (int i = 0; i < 2 && !x->cut.buf; i++)
		if (pes_spare[i].buf && !pes_spare[i].used) {
			pes_spare[i].used = 1;
			x->cut.buf = pes_spare[i].buf;
		}
	if (!x->cut.buf)
		x->cut.buf = mem_keep(PES_MAX);
	net_tuner_pid(pid);
	x->fd = open("/dev/dvb/adapter0/demux0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	memset(&f, 0, sizeof(f));
	f.pid = pid;
	f.input = DMX_IN_FRONTEND;
	f.output = DMX_OUT_TAP;
	f.pes_type = DMX_PES_OTHER;
	f.flags = DMX_IMMEDIATE_START;
	if (!x->cut.buf || x->fd < 0 || ioctl(x->fd, DMX_SET_PES_FILTER, &f)) {
		dvb_filter_close(x);
		return NULL;
	}
	return x;
}

int dvb_pes_read(struct dvb_filter *f, const uint8_t **pes)
{
	uint8_t in[4096];
	int n, len;

	if (!f)
		return 0;
	while (!(len = pes_next(&f->cut, pes))) {
		n = pes_room(&f->cut);
		if (!n) {		/* nothing whole in a full buffer */
			f->cut.len = f->cut.done = 0;
			continue;
		}
		n = read(f->fd, in, n < (int)sizeof(in) ? n : (int)sizeof(in));
		if (n <= 0)
			return 0;
		pes_put(&f->cut, in, n);
	}
	return len;
}

void dvb_filter_close(struct dvb_filter *f)
{
	if (!f)
		return;
	if (f->cut.buf) {
		int i;

		for (i = 0; i < 2 && pes_spare[i].buf != f->cut.buf; i++)
			;
		if (i < 2)
			pes_spare[i].used = 0;
		else
			munmap(f->cut.buf, PES_MAX);
	}
	if (f->fd >= 0)
		close(f->fd);
	free(f);
}
