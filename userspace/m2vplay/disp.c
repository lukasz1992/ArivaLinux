/*
 * disp.c: see disp.h.
 */
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "ali-vpo.h"
#include "disp.h"

int disp_on, disp_sync, disp_audio_master;
volatile int disp_clock_held;
unsigned int disp_held;
uint32_t disp_frame_ticks = 3600;	/* 25 frames a second until the stream says otherwise */

static int vpo = -1;
static uint64_t last_pts;
static int have_last, have_first;

int disp_set_clock(int64_t stc, int hold)
{
	struct ali_vpo_stc c = { .stc = stc & 0x1FFFFFFFFLL, .flags = hold ? ALI_VPO_STC_HOLD : 0 };

	if (vpo < 0 || ioctl(vpo, ALI_VPO_IOCSTC, &c) < 0)
		return -1;
	disp_clock_held = hold;
	return 0;
}

/* Where the chroma of a slot is.  ali-ve's MPEG-2 slot table puts it after the luma of the allocation (1920 x 1088:
 * ALI_VE_IOCALLOC, aligned to 32 x 16), whatever the picture size; the H.264 frame stores (avc.c) put it after the luma
 * of the picture, which is the VPO default (c_off 0).  With the default for an MPEG-2 picture smaller than 1920 x 1088
 * the VPO read the zeroed memory after the picture's luma as chroma: Cb = Cr = 0, an all-green picture. */
#define M2V_CHROMA_OFF	(1920u * 1088u)
static uint32_t chroma_off;

int disp_open(unsigned int width, unsigned int height, unsigned int codec)
{
	struct ali_vpo_config c;
	unsigned int on = 1;

	if (vpo >= 0)
		return 0;
	vpo = open("/dev/alivpo", O_RDWR | O_NONBLOCK);
	if (vpo < 0) {
		perror("/dev/alivpo");
		disp_on = 0;
		return -1;
	}
	chroma_off = codec == ALI_VPO_CODEC_MPEG2 ? M2V_CHROMA_OFF : 0;
	memset(&c, 0, sizeof(c));
	c.width = (uint16_t)width;
	c.height = (uint16_t)height;
	c.codec = (uint8_t)codec;
	c.deint = ALI_VPO_DEINT_MAF;
	c.alpha = 255;
	c.background = 0x108080;
	c.order = 0x0213;		/* MP video above the GMA layers */
	if (ioctl(vpo, ALI_VPO_IOCCONFIG, &c) < 0 || ioctl(vpo, ALI_VPO_IOCENABLE, &on) < 0) {
		perror("VPO CONFIG/ENABLE");
		close(vpo);
		vpo = -1;
		disp_on = 0;
		return -1;
	}
	if (disp_sync) {
		struct ali_vpo_clock k = { ALI_VPO_CLOCK_FREE, 0, 0, 0 };

		if (ioctl(vpo, ALI_VPO_IOCCLOCK, &k) < 0) {
			perror("VPO CLOCK (pictures shown by field count)");
			disp_sync = 0;
		}
	}
	printf("disp: %ux%u on /dev/alivpo (%s, MAF)%s\n", width, height, codec == ALI_VPO_CODEC_H264 ? "H.264" : "MPEG-2",
	       disp_sync ? ", pts against the free-running clock" : "");
	return 0;
}

void disp_reap(int ms)
{
	uint32_t rel[16];
	ssize_t n;

	if (vpo < 0)
		return;
	if (ms > 0) {
		struct pollfd p = { vpo, POLLIN, 0 };

		poll(&p, 1, ms);
	}
	while ((n = read(vpo, rel, sizeof(rel))) > 0)
		for (ssize_t i = 0; i < n / 4; i++)
			if (rel[i] < 32)
				disp_held &= ~(1u << rel[i]);
}

int disp_wait_free(unsigned int n, unsigned int busy)
{
	unsigned int all = n >= 32 ? ~0u : (1u << n) - 1;

	for (;;) {
		unsigned int free;

		disp_reap(0);
		free = all & ~busy & ~disp_held;
		if (free)
			return __builtin_ctz(free);
		if (vpo < 0)
			return -1;
		disp_reap(100);
	}
}


/* picture rate against the output refresh: a ratio that is not a whole number (15 fps on 50 Hz, 24 on 60) makes
   some pictures last longer than others, which is seen as judder */
static unsigned int rate_n, rate_vs0, rate_drop0, rate_rep0;
static uint64_t rate_pts0, rate_pts1, rate_ns0;
static int rate_warned;
static unsigned int trace_drop;
static int disp_trace = -1;
static uint64_t trace_prev;

static uint64_t mono_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static void rate_check(int final)
{
	struct ali_vpo_status s;
	uint64_t dpts, dns, fps100, hz100, ratio100, r;
	int judder;

	if (rate_n < 16 || vpo < 0 || ioctl(vpo, ALI_VPO_IOCSTATUS, &s) < 0)
		return;
	dpts = (rate_pts1 - rate_pts0) & 0x1FFFFFFFFULL;
	dns = mono_ns() - rate_ns0;
	if (!dpts || dns < 1000000000ULL)
		return;
	fps100 = (uint64_t)(rate_n - 1) * 9000000ULL / dpts;		/* integers: no soft float on this CPU */
	hz100 = (uint64_t)(s.vsyncs - rate_vs0) * 100000000000ULL / dns;
	if (!fps100)
		return;
	ratio100 = hz100 * 100 / fps100;
	r = ratio100 % 100;
	judder = (r > 3 && r < 97);
	if (judder && !rate_warned) {
		rate_warned = 1;
		printf("disp: WARNING picture rate %u.%02u fps on a %u.%02u Hz output (ratio %u.%02u, not a whole number): "
		       "pictures last unevenly, expect judder; the output mode would have to follow the material\n",
		       (unsigned)(fps100 / 100), (unsigned)(fps100 % 100), (unsigned)(hz100 / 100), (unsigned)(hz100 % 100),
		       (unsigned)(ratio100 / 100), (unsigned)(ratio100 % 100));
	} else if (final)
		printf("disp: picture rate %u.%02u fps, output %u.%02u Hz (ratio %u.%02u)%s\n", (unsigned)(fps100 / 100),
		       (unsigned)(fps100 % 100), (unsigned)(hz100 / 100), (unsigned)(hz100 % 100),
		       (unsigned)(ratio100 / 100), (unsigned)(ratio100 % 100), judder ? ", judder" : "");
}

void disp_show(unsigned int slot, unsigned int flags, unsigned int fields, int has_pts, uint64_t pts)
{
	struct ali_vpo_frame f;

	if (!disp_on || vpo < 0)
		return;
	if (!has_pts)
		pts = have_last ? (last_pts + disp_frame_ticks) & 0x1FFFFFFFFULL : 0;
	last_pts = pts;
	have_last = 1;
	if (disp_sync) {
		if (!rate_n) {
			struct ali_vpo_status s0;

			if (ioctl(vpo, ALI_VPO_IOCSTATUS, &s0) == 0) {
				rate_vs0 = s0.vsyncs;
				rate_drop0 = s0.dropped;
				trace_drop = s0.dropped;
				rate_rep0 = s0.repeated;
				rate_ns0 = mono_ns();
				rate_pts0 = pts;
			} else
				rate_n = ~0u / 2;	/* no status: no check */
		}
		rate_pts1 = pts;
		rate_n++;
		if (disp_trace < 0)
			disp_trace = getenv("M2V_DISP_TRACE") != NULL;
		if (disp_trace && rate_n <= 120) {	/* per picture: how late it reaches the VPO (negative = after its time) */
			struct ali_vpo_status st;
			uint64_t now = mono_ns();

			if (ioctl(vpo, ALI_VPO_IOCSTATUS, &st) == 0)
				printf("disp: #%u t+%llums +%llums pts-stc %lld queued %u shown %d flags %#x fields %u\n", rate_n,
				       (unsigned long long)((now - rate_ns0) / 1000000),
				       (unsigned long long)((now - trace_prev) / 1000000),
				       (long long)((int64_t)((pts - (uint64_t)st.stc) << 31) >> 31), st.queued, st.shown, flags,
				       fields);
			trace_prev = now;
		}
		if (rate_n == 96)
			rate_check(0);
		if (rate_n % 25 == 0) {		/* where the pictures get lost: one line when the VPO dropped some meanwhile */
			struct ali_vpo_status st;

			if (ioctl(vpo, ALI_VPO_IOCSTATUS, &st) == 0 && st.dropped != trace_drop) {
				printf("disp: picture %u: pts-stc %lld ticks, queued %u, dropped +%u (total %u), stc %lld\n", rate_n,
				       (long long)((int64_t)((pts - (uint64_t)st.stc) << 31) >> 31), st.queued,
				       st.dropped - trace_drop, st.dropped - rate_drop0, (long long)st.stc);
				trace_drop = st.dropped;
			}
		}
	}
	memset(&f, 0, sizeof(f));
	f.slot = slot;
	f.c_off = chroma_off;
	f.flags = flags | (disp_sync ? ALI_VPO_SYNC : 0);
	f.fields = fields;
	f.pts = pts;
	if (disp_sync && disp_audio_master && !have_first) {
		have_first = 1;
		disp_set_clock((int64_t)pts, 1);	/* the sound starts the clock */
	}
	for (unsigned int w = 0;; w++) {
		if (ioctl(vpo, ALI_VPO_IOCQUEUE, &f) == 0) {
			disp_held |= 1u << slot;
			return;
		}
		if (errno != EAGAIN && errno != EBUSY) {
			perror("VPO QUEUE");
			return;
		}
		if (w == 30) {		/* ~3 s and the queue has not moved: say why */
			struct ali_vpo_status s;

			if (ioctl(vpo, ALI_VPO_IOCSTATUS, &s) == 0)
				printf("disp: slot %u pts %llu not taken (%s): queued %u shown %d pts %llu stc %lld "
				       "vsyncs %u held %#x\n", slot, (unsigned long long)pts, strerror(errno), s.queued,
				       s.shown, (unsigned long long)s.shown_pts, (long long)s.stc, s.vsyncs, disp_held);
			fflush(stdout);
		}
		disp_reap(100);		/* the queue is full: one goes on screen within a field */
	}
}

int64_t disp_clock(void)
{
	struct ali_vpo_status s;
	struct timespec t;
	uint64_t now;

	if (vpo < 0 || ioctl(vpo, ALI_VPO_IOCSTATUS, &s) < 0 || s.stc < 0)
		return -1;
	clock_gettime(CLOCK_MONOTONIC, &t);
	now = (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
	if (!disp_clock_held && now > s.vsync_ns && now - s.vsync_ns < 100000000ULL)
		return (s.stc + (int64_t)((now - s.vsync_ns) * 9 / 100000)) & 0x1FFFFFFFFLL;
	return s.stc;
}

void disp_print_status(void)
{
	struct ali_vpo_status s;

	if (vpo < 0 || ioctl(vpo, ALI_VPO_IOCSTATUS, &s) < 0)
		return;
	rate_check(1);
	printf("stats: vpo vsyncs %u queued %u shown %d shown_pts %llu dropped %u repeated %u (this run: %u / %u of %u pictures) stc %lld\n",
	       s.vsyncs, s.queued, s.shown, (unsigned long long)s.shown_pts, s.dropped, s.repeated, s.dropped - rate_drop0,
	       s.repeated - rate_rep0, rate_n, (long long)s.stc);
}

void disp_drain(void)
{
	struct ali_vpo_status s;

	for (int i = 0; vpo >= 0 && i < 300; i++) {
		if (ioctl(vpo, ALI_VPO_IOCSTATUS, &s) < 0 || !s.queued)
			break;
		disp_reap(20);
	}
}
