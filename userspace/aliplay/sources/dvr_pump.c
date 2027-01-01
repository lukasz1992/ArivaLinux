/* dvr_pump.c: the dvr0 pump, the feeder thread of tsplay (FILE -> dvr0 -> TSG -> TSI -> DMX0), paced by the
   free space of the VBV ring.  Moved from tsplay.c; the only change is the stop request, checked in the loop. */
#define _GNU_SOURCE
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "state.h"
#include "ts.h"
#include "ring.h"
#include "dvr_pump.h"
#include "disp.h"
#include "pages.h"

#define FEED_CHUNK	(348 * TS)	/* bytes per read and dvr0 write: big reads keep a USB stick at its speed */
#define CACHE_DROP	(512u << 10)	/* drop the file's page cache this often (file bytes read) */
#define FEED_ROOM	(768u << 10)	/* write only while the VBV ring has this much free: the TSG queue and the DMX
					   ring hold up to ~150 KB more that is on its way */

void end_pes(uint8_t *pkt, uint16_t pid, unsigned int cc, int h264)
{
	static const uint8_t pes[] = { 0, 0, 1, 0xE0, 0, 0, 0x80, 0, 0 };
	uint8_t code = h264 ? 0x0B : 0xB7;
	unsigned int payload = sizeof(pes) + 4, stuff = TS - 4 - payload;

	memset(pkt, 0xFF, TS);
	pkt[0] = 0x47;
	pkt[1] = 0x40 | (pid >> 8);
	pkt[2] = pid & 0xFF;
	pkt[3] = 0x30 | (cc & 15);		/* adaptation field + payload */
	pkt[4] = (uint8_t)(stuff - 1);
	pkt[5] = 0;
	memcpy(pkt + 4 + stuff, pes, sizeof(pes));
	pkt[4 + stuff + sizeof(pes)] = 0;
	pkt[4 + stuff + sizeof(pes) + 1] = 0;
	pkt[4 + stuff + sizeof(pes) + 2] = 1;
	pkt[4 + stuff + sizeof(pes) + 3] = code;
}

#define WRITE_TRIES	100		/* EIO / nothing written this many times in a row (10 ms apart): give up */

int write_all(int fd, const uint8_t *p, size_t n)
{
	unsigned int tries = 0;

	while (n) {
		ssize_t r = write(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno != EIO)
			return -1;
		if (r <= 0) {		/* EIO: the TSG stalled and was restarted: write again, a while */
			if (stop_req || video_done || ++tries > WRITE_TRIES) {
				if (r == 0)
					errno = EIO;
				return -1;
			}
			usleep(10000);
			continue;
		}
		tries = 0;
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

/* a file is played at the rate of its own clock: the TSG takes data much faster than real time, the video ring holds
 * seconds of a low bitrate programme and the demux's audio buffer is small, so without pacing a short, slow file is
 * pushed in at once and its audio overflows.  The packets go in pieces of about 100 ms of PCR time, each one no more
 * than PACE_LEAD ahead of the wall clock. */
#define PACE_PIECE	9000u		/* 100 ms in 90 kHz ticks */
#define PACE_LEAD_NS	300000000ULL
#define PCR_MASK	0x1FFFFFFFFULL
/* a file in the network: its bytes may be late and the picture then waits, so the wall clock says nothing about how
 * much is on its way.  Fed is what lies less than this after the picture shown (the audio buffer of the demux takes it) */
#define NET_LEAD	(90000 * 3 / 2)

struct pace {
	int have;
	int net;		/* a file in the network: NET_LEAD */
	int live;		/* a network stream: after a stall the clock starts again, so that the lead builds up again */
	uint64_t pcr0, last, t0;	/* first PCR (after a jump: the one after it), the previous cut's PCR, wall time of pcr0 */
};

uint64_t mono_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

int pkt_pcr(const uint8_t *p, uint64_t *pcr)
{
	if (p[0] != 0x47 || pid_of(p) != pcr_pid || !(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10))
		return 0;
	*pcr = (uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 | (uint64_t)p[9] << 1 | p[10] >> 7;
	return 1;
}

/* paused (play_pause): nothing goes to the TSG; the pacing moves on by the time it lasted */
static void pause_wait(struct pace *s)
{
	uint64_t t;

	if (!pause_req)
		return;
	t = mono_ns();
	while (pause_req && !video_done && !stop_req)
		usleep(10000);
	s->t0 += mono_ns() - t;
}

/* wait until the data up to this PCR may go; 0, or -1 when the player is shutting down */
int pace_wait(struct pace *s, uint64_t pcr)
{
	uint64_t now, d;

	pause_wait(s);
	now = mono_ns();

	if (s->have) {
		int64_t step = (int64_t)(((pcr - s->last) & PCR_MASK) << 31) >> 31;

		if (step < 0 || step > 3 * 90000)		/* a jump of the clock (loop, splice): start over from here */
			s->have = 0;
	}
	if (!s->have) {
		s->have = 1;
		s->pcr0 = pcr;
		s->t0 = now;
	}
	s->last = pcr;
	if (s->net && disp_clock() >= 0) {
		int64_t seen = -1, clk;

		/* (the clock stands while the sound is gathered: should it need more than this, it gets it) */
		for (now = mono_ns(); !video_done && !stop_req; usleep(5000)) {
			clk = disp_clock();
			if (clk < 0 || (int64_t)(((pcr + 45000 - (uint64_t)clk) & PCR_MASK) << 31) >> 31 < NET_LEAD)
				break;
			if (clk != seen || pause_req)
				now = mono_ns();
			else if (mono_ns() - now > 1000000000ULL)
				break;
			seen = clk;
		}
		s->t0 = mono_ns() - ((pcr - s->pcr0) & PCR_MASK) * 100000ULL / 9ULL;
		return video_done || stop_req ? -1 : 0;
	}
	d = ((pcr - s->pcr0) & PCR_MASK) * 100000ULL / 9ULL;	/* ticks -> ns */
	if (s->live && now - s->t0 > d + 500000000ULL)		/* half a second late: the data did not come */
		s->t0 = now - d;
	while (!video_done && !stop_req && now - s->t0 + PACE_LEAD_NS < d) {
		usleep(5000);
		now = mono_ns();
	}
	return video_done || stop_req ? -1 : 0;
}

/* write n bytes of whole packets to the TSG, in paced pieces */
int feed_paced(struct feeder *f, struct pace *s, const uint8_t *buf, ssize_t n)
{
	ssize_t from = 0;

	for (ssize_t i = 0; i < n; i += TS) {
		uint64_t pcr;

		if (!pkt_pcr(buf + i, &pcr))
			continue;
		if (s->have && ((pcr - s->last) & PCR_MASK) < PACE_PIECE)
			continue;
		if (pace_wait(s, pcr))
			return -1;
		if (write_all(f->dvr, buf + from, (size_t)(i + TS - from)))
			return -1;
		from = i + TS;
	}
	return from < n ? write_all(f->dvr, buf + from, (size_t)(n - from)) : 0;
}

/* The end of a file that is still being written (a recording being watched) is not its end: wait for more, a
 * second and a half so that the feeder stays that far behind the writer, and pace as a live stream from then on.
 * 1: read again; 0: nothing was written for GROW_S seconds (or a stop): that was the end. */
#define GROW_S		5
#define GROW_WAIT_MS	1500

static int file_grows(struct feeder *f, struct pace *pace)
{
	struct stat sb;
	long age;

	if (!f->src->ops->update || fstat(f->src->fd, &sb) || !S_ISREG(sb.st_mode))
		return 0;
	age = (long)(time(NULL) - sb.st_mtime);
	if (age > GROW_S || age < -GROW_S)
		return 0;
	for (int ms = 0; ms < GROW_WAIT_MS; ms += 100) {
		if (stop_req || video_done)
			return 0;
		usleep(100000);
	}
	f->src->ops->update(f->src);
	src_dur_ms = f->src->duration_ms;
	pace->live = 1;
	return 1;
}

void *feeder_main(void *arg)
{
	struct feeder *f = arg;
	uint8_t *buf = pages_alloc(FEED_CHUNK);	/* (from the pool: core/pool.c) */
	unsigned int cc = 0;
	unsigned long long total = 0;
	size_t unread_cache = 0;	/* file bytes read since the page cache was last dropped */
	struct pace pace = { .net = f->src->net, .live = f->src->net || !strcmp(f->src->name, "stream") };
	ssize_t n, r = 0;
	unsigned int nread = 0;
	int pcr_warned = 0;

	if (!buf) {
		printf("tsplay: out of memory\n");
		play_err = "out of memory";
		close(f->dvr);
		ring_input_done = 1;
		return NULL;
	}
	while (!stop_req && ((r = f->src->ops->read(f->src, buf, FEED_CHUNK)) > 0 || (!r && file_grows(f, &pace)))) {
		size_t whole = (size_t)r;		/* (the source gives whole packets) */

		if (!r)
			continue;

		if ((++nread & 31) == 0 && f->src->ops->update) {	/* a recording in progress grows: its duration too */
			f->src->ops->update(f->src);
			src_dur_ms = f->src->duration_ms;
		}

		/* no-MMU: a file's page cache splits the free memory until exec cannot find a contiguous block.
		 * Dropped every 512 KiB read: every 4 MiB let it reach ~4.5 MB of the normal zone during playback. */
		unread_cache += (size_t)r;
		if (unread_cache >= CACHE_DROP) {
			posix_fadvise(f->src->fd, 0, 0, POSIX_FADV_DONTNEED);
			unread_cache = 0;
		}
		n = (ssize_t)whole;
		/* only the programme: a DVB-T/S multiplex (20-50 Mbit/s) is faster than the TSG plays it, a recorded
		 * programme (PAT, PMT, PCR, video, audio: a few Mbit/s) is what it is made for */
		{
			ssize_t o = 0;

			for (ssize_t i = 0; i < n; i += TS) {
				uint16_t pid = pid_of(buf + i);

				if (buf[i] == 0x47 && (f->keep[pid >> 3] >> (pid & 7) & 1)) {
					if (o != i)
						memcpy(buf + o, buf + i, TS);
					o += TS;
				}
			}
			n = o;
		}
		for (ssize_t i = 0; i < n; i += TS)
			if (buf[i] == 0x47 && pid_of(buf + i) == f->vpid && (buf[i + 3] & 0x10))
				cc = buf[i + 3] & 15;
		while (f->vpid && ring_free() < FEED_ROOM && !video_done && !stop_req) {
			feed_blocked = 1;
			usleep(10000);
		}
		feed_blocked = 0;
		pause_wait(&pace);
		if (video_done)
			break;			/* the decoder gave up */
		if (feed_paced(f, &pace, buf, n)) {
			if (video_done || stop_req)
				break;
			perror("tsplay: dvr0 write");
			play_err = "dvr0 write error";
			break;
		}
		total += (unsigned long long)n;
		if (!pace.have && !pcr_warned && total >= (4u << 20)) {
			pcr_warned = 1;
			fprintf(stderr, "tsplay: no PCR on PID 0x%04x in the first 4 MB: the file is fed unpaced\n", pcr_pid);
		}
	}
	if (r < 0 && !stop_req) {
		/* a read error (the disk pulled out, a bad sector) is not the end of the file: the source ends with it */
		fprintf(stderr, "tsplay: read: %s\n", strerror(errno));
		play_err = "read error";
	}
	if (f->vpid) {
		end_pes(buf, f->vpid, cc + 1, f->h264);
		end_pes(buf + TS, f->vpid, cc + 2, f->h264);
		end_pes(buf + 2 * TS, f->vpid, cc + 3, f->h264);
		write_all(f->dvr, buf, 3 * TS);
	}
	printf("tsplay: %llu bytes fed, input done\n", total);
	close(f->dvr);			/* flushes the TSG; the demux waits for the pump to pass the last packets */
	ring_input_done = 1;
	pages_free(buf, FEED_CHUNK);
	return NULL;
}
