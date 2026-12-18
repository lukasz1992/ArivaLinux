/*
 * vpotest: video layer (/dev/alivpo) tester.  The pictures are whatever the decoder left in the frame slots
 * (e.g. after m2vplay FILE.m2v); the timing tests do not need any picture.
 *
 *   vpotest info                                   output and queue state
 *   vpotest show SLOT W H [-c h264] [-w X,Y,W,H] [-a ALPHA] [-s CS] [-t SEC]
 *                                                  one picture (W x H coded) for SEC seconds (default 10)
 *   vpotest flip W H [-n SLOTS] [-f FIELDS] [-t SEC] [-i] [-d DEINT]
 *                                                  queue slots 0..SLOTS-1 round robin, FIELDS output fields each,
 *                                                  check the order and the spacing of the released slots
 *                                                  (-i: pictures flagged interlaced TFF, alternating BFF with -I)
 *   vpotest move SLOT W H [-t SEC]                 a quarter-size window circling and leaving the screen
 *   -w and -a (and move) go through /sys/devices/platform/ali-vpo/{window,alpha}; set back to auto / 255 at the end
 *   DEINT: 0 weave, 1 bob, 2 MAF (motion adaptive; needs interlaced pictures: -i, progressive output)
 *   CS: 0 auto, 1 BT.709, 2 BT.601, 3 BT.601 625 (A54), 4 BT.601 525 (A54)
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "ali-vpo.h"

static int fd;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void xioctl(unsigned long req, void *arg, const char *name)
{
	if (ioctl(fd, req, arg) < 0) {
		fprintf(stderr, "vpotest: %s: %s\n", name, strerror(errno));
		exit(1);
	}
}

static struct ali_vpo_status status(void)
{
	struct ali_vpo_status s;

	xioctl(ALI_VPO_IOCSTATUS, &s, "STATUS");
	return s;
}

static void enable(unsigned int on)
{
	xioctl(ALI_VPO_IOCENABLE, &on, "ENABLE");
}

static int queue(unsigned int slot, unsigned int flags, unsigned int fields, uint64_t pts)
{
	struct ali_vpo_frame f = { .slot = slot, .flags = flags, .fields = fields, .pts = pts };

	return ioctl(fd, ALI_VPO_IOCQUEUE, &f);
}

/* a layer attribute of the VPO (window, alpha) */
static void attr(const char *name, const char *fmt, ...)
{
	char path[64], val[64];
	va_list ap;
	int f, n;

	snprintf(path, sizeof(path), "/sys/devices/platform/ali-vpo/%s", name);
	va_start(ap, fmt);
	n = vsnprintf(val, sizeof(val), fmt, ap);
	va_end(ap);
	f = open(path, O_WRONLY);
	if (f < 0 || write(f, val, n) != n) {
		fprintf(stderr, "vpotest: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	close(f);
}

/* released slots, waiting up to ms */
static int released(uint32_t *out, int max, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int n;

	if (poll(&p, 1, ms) <= 0)
		return 0;
	n = read(fd, out, max * sizeof(*out));
	return n > 0 ? n / 4 : 0;
}

int main(int argc, char **argv)
{
	struct ali_vpo_config c = { .background = 0x108080 };
	const char *cmd = argc > 1 ? argv[1] : "info";
	int slot = 0, nslots = 4, fields = 2, secs = 10, inter = 0, inter_alt = 0, opt, pos = 0;
	int win[4], set_win = 0, alpha = -1;
	char *arg[4] = { 0 };
	struct ali_vpo_status s;

	fd = open("/dev/alivpo", O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("/dev/alivpo");
		return 1;
	}
	optind = 2;
	while (optind < argc) {
		if ((opt = getopt(argc, argv, "c:w:a:s:t:n:f:d:iI")) == -1) {
			if (pos < 4)
				arg[pos++] = argv[optind];
			optind++;
			continue;
		}
		switch (opt) {
		case 'c': c.codec = !strcmp(optarg, "h264"); break;
		case 'w': {
			if (sscanf(optarg, "%d,%d,%d,%d", &win[0], &win[1], &win[2], &win[3]) != 4)
				return 2;
			set_win = 1;
			break;
		}
		case 'a': alpha = atoi(optarg); break;
		case 's': c.colorspace = atoi(optarg); break;
		case 'd': c.deint = atoi(optarg); break;
		case 't': secs = atoi(optarg); break;
		case 'n': nslots = atoi(optarg); break;
		case 'f': fields = atoi(optarg); break;
		case 'i': inter = 1; break;
		case 'I': inter = inter_alt = 1; break;
		default: return 2;
		}
	}
	s = status();
	printf("output %ux%u%c, vsyncs %u, queued %u, shown %d\n", s.width, s.height, s.interlaced ? 'i' : 'p',
	       s.vsyncs, s.queued, s.shown);
	if (!strcmp(cmd, "info"))
		return 0;

	if (!strcmp(cmd, "show") || !strcmp(cmd, "move")) {
		if (pos < 3)
			return 2;
		slot = atoi(arg[0]);
		c.width = atoi(arg[1]);
		c.height = atoi(arg[2]);
	} else if (!strcmp(cmd, "flip")) {
		if (pos < 2)
			return 2;
		c.width = atoi(arg[0]);
		c.height = atoi(arg[1]);
	} else {
		return 2;
	}
	if (set_win)
		attr("window", "%d %d %d %d", win[0], win[1], win[2], win[3]);
	if (alpha >= 0)
		attr("alpha", "%d", alpha);
	xioctl(ALI_VPO_IOCCONFIG, &c, "CONFIG");
	enable(1);

	if (!strcmp(cmd, "show")) {
		if (queue(slot, ALI_VPO_PROGRESSIVE, 1, 0) < 0)
			perror("QUEUE");
		sleep(secs);
	} else if (!strcmp(cmd, "move")) {
		double t0 = now(), t;
		unsigned int moves = 0, v0 = status().vsyncs;
		int w = s.width / 2, h = s.height / 2;

		queue(slot, ALI_VPO_PROGRESSIVE, 1, 0);
		while ((t = now() - t0) < secs) {
			/* a circle of radius 0.6 x screen: the window leaves the screen on every side */
			attr("window", "%d %d %d %d", (int)s.width / 2 - w / 2 + (int)(0.6 * s.width * cos(t)),
			     (int)s.height / 2 - h / 2 + (int)(0.6 * s.height * sin(t)), w, h);
			moves++;
			usleep(15000);
		}
		printf("%u moves in %u vsyncs (%.1f ms per window write)\n", moves, status().vsyncs - v0,
		       1000.0 * secs / moves - 15);
		set_win = 1;
	} else {
		/* flip: keep the queue 3 deep, check order and spacing of the releases */
		uint32_t rel[16];
		unsigned int next = 0, expect = 0, nrel = 0, bad_order = 0, busy = 0, hist[8] = { 0 };
		unsigned int last_v = 0, v;
		double t0 = now(), lt = 0, dt, dmin = 1e9, dmax = 0;
		int i, n;

		while (now() - t0 < secs) {
			while (status().queued < 3) {
				unsigned int fl = inter ? (inter_alt && (next & 1) ? ALI_VPO_BFF : 0) : ALI_VPO_PROGRESSIVE;

				if (queue(next % nslots, fl, fields, next) < 0) {
					busy++;
					break;
				}
				next++;
			}
			n = released(rel, 16, 200);
			for (i = 0; i < n; i++) {
				double t = now();

				v = status().vsyncs;
				if (rel[i] != expect % nslots)
					bad_order++;
				expect++;
				if (nrel++) {
					dt = t - lt;
					if (dt < dmin) dmin = dt;
					if (dt > dmax) dmax = dt;
					if (v - last_v < 8)
						hist[v - last_v]++;
				}
				lt = t;
				last_v = v;
			}
		}
		s = status();
		printf("queued %u, released %u, out of order %u, queue full/busy %u\n", next, nrel, bad_order, busy);
		printf("release spacing %.1f .. %.1f ms; vsync counter steps between releases:", dmin * 1e3, dmax * 1e3);
		for (i = 0; i < 8; i++)
			if (hist[i])
				printf(" %d:%u", i, hist[i]);
		printf("\nexpected %d per picture (the counter counts line-meet interrupts: one per output field/frame)\n",
		       fields);
	}
	enable(0);
	if (set_win)
		attr("window", "auto");
	if (alpha >= 0)
		attr("alpha", "255");
	return 0;
}
