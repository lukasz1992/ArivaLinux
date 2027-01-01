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
#include "state.h"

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

static unsigned int cfg_w, cfg_h, cfg_codec, cfg_dar;
static struct disp_crop cfg_crop;
static int blanked;		/* after disp_blank(): the next disp_open enables the layer again */
static int clock_fresh;		/* after disp_restart(): the next disp_open starts the clock again */	/* what the layer was configured for */

/* the nearest of the layer's display aspects (ALI_VPO_DAR_*) to num:den, 0 = unknown */
static unsigned int dar_code(unsigned int num, unsigned int den)
{
	static const unsigned int cand[4] = { 0, 1333, 1778, 2210 };	/* 4:3, 16:9, 2.21:1 in 1/1000 */
	unsigned int i, best = 0, bd = 0xffffffff, r;

	if (!num || !den)
		return 0;
	r = (unsigned int)((uint64_t)num * 1000 / den);
	for (i = 1; i < 4; i++) {
		unsigned int df = r > cand[i] ? r - cand[i] : cand[i] - r;

		if (df < bd) {
			best = i;
			bd = df;
		}
	}
	return best;
}

int disp_open(unsigned int width, unsigned int height, unsigned int codec, unsigned int dar_num, unsigned int dar_den,
	      const struct disp_crop *crop)
{
	unsigned int dar = dar_code(dar_num, dar_den);
	struct disp_crop part = { 0, 0, 0, 0 };

	struct ali_vpo_config c;
	unsigned int on = 1;

	if (crop && (crop->w != width || crop->h != height))
		part = *crop;
	if (vpo >= 0 && width == cfg_w && height == cfg_h && codec == cfg_codec && dar == cfg_dar &&
	    !memcmp(&part, &cfg_crop, sizeof(part)))
		return 0;
	if (vpo < 0)
		vpo = open("/dev/alivpo", O_RDWR | O_NONBLOCK);
	else if (!blanked)
		on = 0;			/* open and enabled: only the geometry changes (a new SPS / sequence) */
	if (vpo < 0) {
		perror("/dev/alivpo");
		disp_on = 0;
		return -1;
	}
	cfg_w = width;
	cfg_h = height;
	cfg_codec = codec;
	cfg_dar = dar;
	cfg_crop = part;
	memset(&c, 0, sizeof(c));
	c.width = (uint16_t)width;
	c.height = (uint16_t)height;
	c.crop_x = part.x;
	c.crop_y = part.y;
	c.crop_w = part.w;
	c.crop_h = part.h;
	c.codec = (uint8_t)codec;
	c.dar = (uint8_t)dar;		/* what the layer's sysfs aspect (letterbox, panscan) fits into the window */
	/* deinterlacer (sysfs deint, auto: MAF, BOB for H.264 wider than SD), window, alpha, layer order,
	 * background, aspect, lip-sync delay: the layer's sysfs attributes */
	if (ioctl(vpo, ALI_VPO_IOCCONFIG, &c) < 0 || (on && ioctl(vpo, ALI_VPO_IOCENABLE, &on) < 0)) {
		perror("VPO CONFIG/ENABLE");
		close(vpo);
		vpo = -1;
		disp_on = 0;
		return -1;
	}
	if (!on && !clock_fresh) {
		printf("disp: now %ux%u\n", width, height);
		return 0;
	}
	clock_fresh = blanked = 0;
	if (disp_sync) {
		struct ali_vpo_clock k = { ALI_VPO_CLOCK_FREE, 0, 0, 0 };

		if (ioctl(vpo, ALI_VPO_IOCCLOCK, &k) < 0) {
			perror("VPO CLOCK (pictures shown by field count)");
			disp_sync = 0;
		}
	}
	printf("disp: %ux%u on /dev/alivpo (%s)%s\n", width, height, codec == ALI_VPO_CODEC_H264 ? "H.264" : "MPEG-2",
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
		if (vpo < 0 || stop_req)	/* (a stop or a seek: the wait ends, the picture is dropped) */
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

/* how far ahead of its time each picture reaches the VPO, in steps of 1 ms from -LEAD_LATE (the first one counts all
 * the later ones, the last one all the earlier ones), and how many pictures waited in the queue then */
#define LEAD_LATE	64
#define LEAD_N		320
#define QUEUED_N	16
static unsigned int lead_hist[LEAD_N], queued_hist[QUEUED_N];

static void lead_add(uint64_t pts)
{
	struct ali_vpo_status s;
	uint64_t now, clk;
	int64_t ms;

	if (ioctl(vpo, ALI_VPO_IOCSTATUS, &s) < 0 || s.stc < 0)
		return;
	now = mono_ns();
	clk = (uint64_t)s.stc;
	if (!disp_clock_held && now > s.vsync_ns && now - s.vsync_ns < 100000000ULL)
		clk += (now - s.vsync_ns) * 9 / 100000;
	ms = ((int64_t)((pts - clk) << 31) >> 31) / 90 + LEAD_LATE;
	lead_hist[ms < 0 ? 0 : ms >= LEAD_N ? LEAD_N - 1 : ms]++;
	queued_hist[s.queued < QUEUED_N ? s.queued : QUEUED_N - 1]++;
}

static void hist_line(const char *name, const unsigned int *h, int n, int first)
{
	int k = 0;

	for (int i = 0; i < n; i++) {
		if (!h[i])
			continue;
		if (!k)
			printf("stats: %s:", name);
		printf(" %d:%u", i + first, h[i]);
		if (++k == 10) {	/* (short lines: the log cuts long ones) */
			printf("\n");
			k = 0;
		}
	}
	if (k)
		printf("\n");
}

/* the application matches the HDMI rate to the picture: told after the first few, from their time stamps, so that the
 * television changes over as the programme begins and not seconds into it */
static void rate_tell(void)
{
	uint64_t dpts = (rate_pts1 - rate_pts0) & 0x1FFFFFFFFULL;
	FILE *f;

	if (rate_n < 3 || !dpts || dpts > (uint64_t)(rate_n - 1) * 9000)	/* below 10 fps: a gap, not a rate */
		return;
	f = fopen("/tmp/video.fps", "w");
	if (f) {
		fprintf(f, "%u\n", (unsigned)((uint64_t)(rate_n - 1) * 9000000ULL / dpts));
		fclose(f);
	}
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
		lead_add(pts);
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
		if (rate_n == 3 && access("/tmp/video.fps", F_OK))	/* the headers did not say */
			rate_tell();
		if (rate_n == 96)
			rate_check(0);
		if (disp_trace && rate_n % 25 == 0) {		/* where the pictures get lost: one line when the VPO dropped some meanwhile */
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
	f.flags = flags | (disp_sync ? ALI_VPO_SYNC : 0);
	f.fields = fields;
	f.pts = pts;
	if (disp_sync && disp_audio_master && !audio_gone && !have_first) {
		have_first = 1;
		disp_set_clock((int64_t)pts, 1);	/* the sound starts the clock */
	}
	for (unsigned int w = 0;; w++) {
		if (audio_gone && disp_clock_held && disp_audio_master)
			disp_set_clock(disp_clock(), 0);	/* held for a sound that ended or never came */
		if (stop_req)
			return;			/* the source is being stopped: this picture is not shown */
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
	hist_line("lead ms:pictures", lead_hist, LEAD_N, -LEAD_LATE);
	hist_line("queued:pictures", queued_hist, QUEUED_N, 0);
}

static void disp_forget(void)
{
	cfg_w = cfg_h = cfg_codec = cfg_dar = 0;
	disp_held = 0;
	disp_clock_held = 0;
	disp_frame_ticks = 3600;
	have_last = have_first = 0;
	last_pts = 0;
	rate_n = rate_vs0 = rate_drop0 = rate_rep0 = 0;
	memset(lead_hist, 0, sizeof(lead_hist));
	memset(queued_hist, 0, sizeof(queued_hist));
	rate_pts0 = rate_pts1 = rate_ns0 = 0;
	rate_warned = 0;
	trace_drop = 0;
}

void disp_close(void)
{
	if (vpo >= 0)
		close(vpo);		/* the driver disables the layer, stops its clock and lets go of the slots */
	vpo = -1;
	clock_fresh = blanked = 0;
	disp_forget();
}

/* a seek: the layer stays on and keeps the picture it shows (no black flash); the queue is dropped, the clock starts again
   with the first picture of the new position (disp_open does it) */
void disp_restart(void)
{
	unsigned int held = disp_held;

	if (vpo >= 0)
		ioctl(vpo, ALI_VPO_IOCFLUSH);
	disp_forget();
	/* the slots the layer still holds stay held: the flushed ones come back through read() (disp_reap), the shown
	   one when a later picture retires it.  Forgetting them would let the decoder write into the picture on screen. */
	disp_held = vpo >= 0 ? held : 0;
	clock_fresh = vpo >= 0;
	disp_reap(0);
}

void disp_blank(void)
{
	unsigned int off = 0;

	if (vpo < 0)
		return;
	if (ioctl(vpo, ALI_VPO_IOCENABLE, &off) < 0) {
		perror("VPO DISABLE");
		return;
	}
	disp_reap(0);
	disp_held = 0;
	if (disp_clock_held)
		have_first = 0;		/* the driver forgot the hold (a pause): the next picture holds the clock again */
	cfg_w = 0;			/* (disp_open: not "nothing changed") */
	blanked = 1;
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
