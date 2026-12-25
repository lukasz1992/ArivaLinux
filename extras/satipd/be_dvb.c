/*
 * be_dvb.c - the real backend: Linux DVB API v5 (frontend0, demux0 per PID, dvr0).
 * Frequencies: RF in kHz from the request; the universal LNB gives IF = |RF - LO| in kHz, which is what the
 * DVB API takes for satellite (see memory notes).  DiSEqC 1.0 committed command + tone burst; the last
 * state is cached so an unchanged position/pol/band is not sent again.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>
#include <linux/dvb/frontend.h>
#include "satipd.h"

#define DEV_DIR_FMT	"/dev/dvb/adapter%d/"

static int fe_fd = -1, dvr_fd = -1;
/* one demux fd per PID that has a filter: a small table (only the wanted PIDs are open) */
struct dmx {
	unsigned pid;
	int fd;
};
static struct dmx *dmx;
static size_t ndmx, dmx_cap;
static int have_state;				/* diseqc cache valid */
static int ring_big;				/* the DVR ring is the large one */
static int last_pos, last_pol_h, last_hi;

static void msleep(unsigned ms)
{
	usleep(ms * 1000);
}

static int dev_open(const char *name, int flags)
{
	char path[160];

	snprintf(path, sizeof(path), DEV_DIR_FMT "%s", cfg.adapter, name);
	return open(path, flags | O_CLOEXEC);
}

#define DVR_IDLE	(188UL * 1024)

/* The DVR ring of the kernel is one contiguous block (no MMU: vmalloc is kmalloc, rounded up to a power of two), so it
 * only covers the time until satipd reads: the real queue is the list of 64 KiB blocks (blk.c).  512 KiB hold 130 ms
 * at 32 Mbit/s; the 188 KiB from open() take a 256 KiB block anyway.  Only a size that fits is asked for, and one that
 * leaves MEM_RESERVE free: a failed try costs a page of kernel log.  Changing the size also empties the ring. */
static void dvr_ring(int big)
{
	unsigned long sz, block, avail;

	ring_big = big;
	if (!big) {
		ioctl(dvr_fd, DMX_SET_BUFFER_SIZE, DVR_IDLE);
		return;
	}
	avail = mem_free(&block);
	for (sz = 512 * 1024; sz >= 256 * 1024; sz /= 2) {
		if (sz > block || sz + MEM_RESERVE > avail)
			continue;
		if (ioctl(dvr_fd, DMX_SET_BUFFER_SIZE, sz) == 0) {
			LOGI("dvr buffer %lu bytes", sz);
			return;
		}
	}
	LOGI("dvr buffer stays at %lu bytes: largest free block %lu, free %lu", DVR_IDLE, block, avail);
}

static int be_open(int *epoll_fd)
{
	fe_fd = dev_open("frontend0", O_RDWR | O_NONBLOCK);
	if (fe_fd < 0) {
		LOGE("open frontend0: %s", strerror(errno));
		return -1;
	}
	dvr_fd = dev_open("dvr0", O_RDONLY | O_NONBLOCK);
	if (dvr_fd < 0) {
		LOGE("open dvr0: %s", strerror(errno));
		return -1;
	}
	*epoll_fd = dvr_fd;
	return 0;
}

/* DiSEqC 1.0 committed command + tone burst, then the 22 kHz tone on high band.
 * Order and delays as in minisatip: voltage, 15 ms, command, 54 ms, burst, 15 ms, tone, 15 ms. */
static int diseqc_set(int pos, int pol_h, int hi)
{
	struct dvb_diseqc_master_cmd cmd = { { 0xe0, 0x10, 0x38, 0xf0, 0, 0 }, 4 };

	if (have_state && last_pos == pos && last_pol_h == pol_h && last_hi == hi)
		return 0;				/* unchanged: no commands, no delays */
	if (cfg.diseqc) {
		cmd.msg[3] = 0xf0 | ((pos << 2) & 0x0c) | (hi ? 1 : 0) | (pol_h ? 2 : 0);
		if (ioctl(fe_fd, FE_SET_VOLTAGE, pol_h ? SEC_VOLTAGE_18 : SEC_VOLTAGE_13) < 0)
			return -1;
		/* the 22 kHz tone must be off while the command and the burst go out (the switch decodes them on a
		   clean line); be_tune turns it on again for the high band afterwards */
		if (ioctl(fe_fd, FE_SET_TONE, SEC_TONE_OFF) < 0)
			LOGW("tone off: %s", strerror(errno));
		msleep(15);
		if (ioctl(fe_fd, FE_DISEQC_SEND_MASTER_CMD, &cmd) < 0)
			LOGW("diseqc command failed: %s", strerror(errno));
		msleep(54);
		if (ioctl(fe_fd, FE_DISEQC_SEND_BURST, (pos & 1) ? SEC_MINI_B : SEC_MINI_A) < 0)
			LOGW("tone burst failed: %s", strerror(errno));
		msleep(15);
	}
	have_state = 1;
	last_pos = pos;
	last_pol_h = pol_h;
	last_hi = hi;
	return 0;
}

static int prop_set(struct dtv_properties *ps, __u32 cmd, __u32 val)
{
	ps->props[ps->num].cmd = cmd;
	ps->props[ps->num].u.data = val;
	ps->num++;
	return 0;
}

static __u32 map_fec(int f)
{
	static const __u32 m[] = { FEC_AUTO, FEC_1_2, FEC_2_3, FEC_3_4, FEC_5_6, FEC_7_8, FEC_3_5, FEC_4_5, FEC_8_9, FEC_9_10, FEC_NONE };
	return m[f < 0 || f > FC_NONE ? 0 : f];
}

static __u32 map_mtype(int m)
{
	static const __u32 t[] = { QPSK, PSK_8, APSK_16, APSK_32 };
	return t[m < 0 || m > MT_32APSK ? MT_QPSK : m];
}

static __u32 map_ro(int r)
{
	static const __u32 t[] = { ROLLOFF_35, ROLLOFF_25, ROLLOFF_20, ROLLOFF_AUTO };
	return t[r < 0 || r > RO_AUTO ? RO_AUTO : r];
}

static int be_tune(const struct tune_req *r)
{
	struct dtv_properties ps;
	struct dtv_property p[12];
	uint32_t lo, ifk;
	int hi = 0;

	if (r->src < 1 || r->src > SRC_MAX) {
		LOGE("src %d out of range 1..%d", r->src, SRC_MAX);
		return -1;
	}
	if (cfg.src_map[r->src - 1] == SRC_NONE) {
		LOGE("src %d has no switch port (-A)", r->src);
		return -1;
	}
	if (cfg.lnb_high && r->rf_khz >= (uint32_t)cfg.lnb_switch * 1000) {
		hi = 1;
		lo = (uint32_t)cfg.lnb_high * 1000;
	} else
		lo = (uint32_t)cfg.lnb_low * 1000;
	if (r->rf_khz < lo) {
		LOGE("rf %u kHz below LNB LO %u kHz", r->rf_khz, lo);
		return -1;
	}
	ifk = r->rf_khz - lo;
	if (ifk < 950000 || ifk > 2150000) {	/* the L band the tuner takes: e.g. 10000 MHz with a 9750 LO is not */
		LOGE("rf %u kHz -> IF %u kHz outside 950..2150 MHz (LNB LO %u kHz)", r->rf_khz, ifk, lo);
		return -1;
	}
	if (!ring_big)
		dvr_ring(1);
	if (diseqc_set(cfg.src_map[r->src - 1], r->pol_h, hi) < 0)
		return -1;
	if (ioctl(fe_fd, FE_SET_TONE, hi ? SEC_TONE_ON : SEC_TONE_OFF) < 0) {
		LOGE("set tone: %s", strerror(errno));
		return -1;
	}
	if (ioctl(fe_fd, FE_SET_VOLTAGE, r->pol_h ? SEC_VOLTAGE_18 : SEC_VOLTAGE_13) < 0) {
		LOGE("set voltage: %s", strerror(errno));
		return -1;
	}
	msleep(15);

	memset(&ps, 0, sizeof(ps));
	ps.props = p;
	prop_set(&ps, DTV_CLEAR, 0);
	prop_set(&ps, DTV_DELIVERY_SYSTEM, r->sys == SY_DVBS2 ? SYS_DVBS2 : SYS_DVBS);
	prop_set(&ps, DTV_FREQUENCY, ifk);
	prop_set(&ps, DTV_MODULATION, r->sys == SY_DVBS2 ? map_mtype(r->mtype) : QPSK);
	prop_set(&ps, DTV_INVERSION, INVERSION_AUTO);
	prop_set(&ps, DTV_SYMBOL_RATE, r->sr_ksps * 1000u);
	prop_set(&ps, DTV_INNER_FEC, map_fec(r->fec));
	prop_set(&ps, DTV_PILOT, r->plts == PL_ON ? PILOT_ON : r->plts == PL_OFF ? PILOT_OFF : PILOT_AUTO);
	prop_set(&ps, DTV_ROLLOFF, r->sys == SY_DVBS2 ? map_ro(r->ro) : ROLLOFF_35);
	prop_set(&ps, DTV_TUNE, 0);
	if (ioctl(fe_fd, FE_SET_PROPERTY, &ps) < 0) {
		LOGE("FE_SET_PROPERTY: %s", strerror(errno));
		return -1;
	}
	LOGI("tune: rf %u kHz -> IF %u kHz, lnb %s, %s %u ksym",
	     r->rf_khz, ifk, hi ? "high" : "low", r->sys == SY_DVBS2 ? "dvbs2" : "dvbs", r->sr_ksps);
	return 0;
}

/* level 0..255 and quality 0..15 from the DTV_STAT properties, else from the legacy FE_READ_* calls */
static int be_stats(struct be_stats *s)
{
	struct dtv_properties ps;
	struct dtv_property p[2];
	__u32 st = 0;
	__u16 v16 = 0;

	memset(s, 0, sizeof(*s));
	if (ioctl(fe_fd, FE_READ_STATUS, &st) == 0)
		s->lock = (st & FE_HAS_LOCK) ? 1 : 0;
	memset(p, 0, sizeof(p));
	ps.props = p;
	ps.num = 2;
	p[0].cmd = DTV_STAT_SIGNAL_STRENGTH;
	p[1].cmd = DTV_STAT_CNR;
	if (ioctl(fe_fd, FE_GET_PROPERTY, &ps) == 0) {
		struct dtv_stats *ss = &p[0].u.st.stat[0];
		struct dtv_stats *sc = &p[1].u.st.stat[0];

		if (p[0].u.st.len > 0 && ss->scale == FE_SCALE_RELATIVE)
			s->level = (int)(ss->uvalue * 255 / 65535);
		else if (p[0].u.st.len > 0 && ss->scale == FE_SCALE_DECIBEL) {
			int dbm = (int)(ss->svalue / 1000);		/* -90 dBm -> 0, -30 dBm -> 255 */
			s->level = (dbm + 90) * 255 / 60;
		}
		if (p[1].u.st.len > 0 && sc->scale == FE_SCALE_RELATIVE)
			s->quality = (int)(sc->uvalue * 15 / 65535);
		else if (p[1].u.st.len > 0 && sc->scale == FE_SCALE_DECIBEL)
			s->quality = (int)(sc->svalue / 1000);	/* dB */
	} else {
		if (ioctl(fe_fd, FE_READ_SIGNAL_STRENGTH, &v16) == 0)
			s->level = v16 * 255 / 65535;
		v16 = 0;
		if (ioctl(fe_fd, FE_READ_SNR, &v16) == 0)
			s->quality = v16 * 15 / 65535;
	}
	if (s->level < 0) s->level = 0;
	if (s->level > 255) s->level = 255;
	if (s->quality < 0) s->quality = 0;
	if (s->quality > 15) s->quality = 15;
	return 0;
}

static int dmx_find(unsigned pid)
{
	size_t i;

	for (i = 0; i < ndmx; i++)
		if (dmx[i].pid == pid)
			return (int)i;
	return -1;
}

static int be_pid_set(unsigned pid, int on)
{
	struct dmx_pes_filter_params f;
	int fd, k;

	if (pid >= PID_COUNT)
		return -1;
	k = dmx_find(pid);
	if (!on) {
		if (k >= 0) {
			ioctl(dmx[k].fd, DMX_STOP);
			close(dmx[k].fd);
			dmx[k] = dmx[--ndmx];
		}
		return 0;
	}
	if (k >= 0)
		return 0;
	if (ndmx == dmx_cap) {
		struct dmx *n = realloc(dmx, (dmx_cap + 8) * sizeof(*dmx));

		if (!n)
			return -1;
		dmx = n;
		dmx_cap += 8;
	}
	fd = dev_open("demux0", O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		LOGE("open demux0: %s", strerror(errno));
		return -1;
	}
	memset(&f, 0, sizeof(f));
	f.pid = pid;
	f.input = DMX_IN_FRONTEND;
	f.output = DMX_OUT_TS_TAP;			/* the TS goes to dvr0 */
	f.pes_type = DMX_PES_OTHER;
	f.flags = DMX_IMMEDIATE_START;
	if (ioctl(fd, DMX_SET_PES_FILTER, &f) < 0) {
		LOGE("DMX_SET_PES_FILTER pid %u: %s", pid, strerror(errno));
		close(fd);
		return -1;
	}
	dmx[ndmx].pid = pid;
	dmx[ndmx].fd = fd;
	ndmx++;
	return 0;
}

static int be_read(uint8_t *buf, size_t len)
{
	ssize_t n = read(dvr_fd, buf, len);

	if (n < 0) {
		if (errno == EOVERFLOW) {		/* the driver dropped data: the lost packets are simply gone */
			dvr_overflows++;
			LOGD("dvr overflow");
		}
		return -1;
	}
	return (int)n;
}

static void be_release(void)
{
	while (ndmx > 0)
		be_pid_set(dmx[ndmx - 1].pid, 0);
	if (fe_fd >= 0) {
		ioctl(fe_fd, FE_SET_TONE, SEC_TONE_OFF);
		ioctl(fe_fd, FE_SET_VOLTAGE, SEC_VOLTAGE_OFF);
	}
	have_state = 0;
	if (dvr_fd >= 0 && ring_big)
		dvr_ring(0);
}

const struct be_ops be_dvb_ops = {
	.name = "dvb",
	.open = be_open,
	.tune = be_tune,
	.stats = be_stats,
	.pid_set = be_pid_set,
	.read = be_read,
	.release = be_release,
};
