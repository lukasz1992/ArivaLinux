/*
 * be_fake.c - fake backend for host tests (no hardware).  The "device" is a timerfd (100 Hz); every tick
 * read() produces a fixed number of TS packets for the PIDs that are currently wanted: synthetic packets
 * (PID + continuity counter + pattern) or packets taken from a TS file (looped, filtered by PID).
 * Tuning always succeeds for RF 10700..12750 MHz; stats are fixed (lock 1, level 200, quality 12).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include "satipd.h"

#ifdef WITH_FAKE

#define FAKE_PKTS_PER_TICK	32		/* 32 * 188 * 100 Hz = ~4.8 Mbit/s */

static int tfd = -1, ffd = -1;
static uint8_t want[PID_COUNT];			/* 1 = PID wanted by the tuner */
static uint8_t cc[PID_COUNT];			/* synthetic continuity counters */
static unsigned nwant;
static unsigned rr;				/* round robin over the wanted PIDs */
static int tuned;

static int fake_open(int *epoll_fd)
{
	struct itimerspec it = { { 0, 10000000 }, { 0, 10000000 } };

	tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (tfd < 0 || timerfd_settime(tfd, 0, &it, NULL) < 0) {
		LOGE("fake: timerfd: %s", strerror(errno));
		return -1;
	}
	if (cfg.fake_file) {
		ffd = open(cfg.fake_file, O_RDONLY | O_CLOEXEC);
		if (ffd < 0) {
			LOGE("fake: open %s: %s", cfg.fake_file, strerror(errno));
			return -1;
		}
	}
	*epoll_fd = tfd;
	return 0;
}

static int fake_tune(const struct tune_req *r)
{
	if (r->rf_khz < 10700000u || r->rf_khz > 12750000u) {
		LOGE("fake: rf %u kHz out of range", r->rf_khz);
		return -1;
	}
	tuned = 1;
	LOGI("fake: tune rf %u kHz pol %c sr %u", r->rf_khz, r->pol_ch, r->sr_ksps);
	return 0;
}

static int fake_stats(struct be_stats *s)
{
	s->lock = tuned;
	s->level = 200;
	s->quality = 12;
	return 0;
}

static int fake_pid_set(unsigned pid, int on)
{
	if (pid >= PID_COUNT)
		return -1;
	if (want[pid] != !!on) {
		want[pid] = !!on;
		nwant += on ? 1 : -1;
	}
	return 0;
}

static int wanted(unsigned pid)
{
	return want[PID_ALL] || want[pid];
}

/* next PID to synthesise: round robin over the wanted PIDs (pid=all -> 0x100..0x10f) */
static unsigned next_pid(void)
{
	unsigned i, p;

	if (want[PID_ALL])
		return 0x100 + (rr++ % 16);
	for (i = 0; i < PID_ALL; i++) {
		p = (rr++) % PID_ALL;
		if (want[p])
			return p;
	}
	return 0x1fff;				/* nothing wanted: null packets */
}

/* a packet from the file, looped; returns 0 when the file is empty */
static int file_packet(uint8_t *pkt)
{
	int tries;

	for (tries = 0; tries < 2; tries++) {
		ssize_t n = read(ffd, pkt, TS_PKT);

		if (n == TS_PKT)
			return 0;
		if (lseek(ffd, 0, SEEK_SET) < 0)
			return -1;
	}
	return -1;
}

static int fake_read(uint8_t *buf, size_t len)
{
	uint64_t ticks;
	size_t out = 0;
	unsigned k;

	if (read(tfd, &ticks, sizeof(ticks)) < 0 && errno == EAGAIN)
		return -1;
	if (!tuned || nwant == 0)
		return 0;
	for (k = 0; k < FAKE_PKTS_PER_TICK && out + TS_PKT <= len; k++) {
		uint8_t *p = buf + out;

		if (ffd >= 0) {
			uint32_t pid;

			if (file_packet(p) < 0)
				break;
			pid = ((p[1] & 0x1f) << 8) | p[2];
			if (p[0] != 0x47 || !wanted(pid))
				continue;
		} else {
			unsigned pid = next_pid();

			memset(p, 0xff, TS_PKT);
			p[0] = 0x47;
			p[1] = (pid >> 8) & 0x1f;
			p[2] = pid & 0xff;
			p[3] = 0x10 | (cc[pid] & 0x0f);
			cc[pid]++;
		}
		out += TS_PKT;
	}
	return (int)out;
}

static void fake_release(void)
{
	memset(want, 0, sizeof(want));
	nwant = 0;
	tuned = 0;
}

const struct be_ops be_fake_ops = {
	.name = "fake",
	.open = fake_open,
	.tune = fake_tune,
	.stats = fake_stats,
	.pid_set = fake_pid_set,
	.read = fake_read,
	.release = fake_release,
};

#endif /* WITH_FAKE */
