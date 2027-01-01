/* es_feed.c: the feeder of a fragmented MP4 stream: video access units straight into the decoder's ring, audio as PES
   packets into a pipe in the demux tap's place.  No transport stream, no dvr0, no demux. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "es_feed.h"
#include "ring.h"
#include "state.h"
#include "tsrc.h"

#define PES_HDR		14
#define AUDIO_MAX	(16u << 10)	/* a group of frames (mp4.c: 4000 bytes, or one frame) */

static int pipe_all(int fd, const uint8_t *p, size_t n)
{
	while (n) {
		ssize_t w = write(fd, p, n);

		if (w > 0) {
			p += w, n -= (size_t)w;
		} else if (w < 0 && (errno == EAGAIN || errno == EINTR)) {
			struct pollfd o = { fd, POLLOUT, 0 };

			if (stop_req || video_done)
				return -1;
			if (audio_gone)		/* nobody reads: the sound goes, the picture does not stop */
				return 0;
			poll(&o, 1, 50);
		} else {
			return -1;
		}
	}
	return 0;
}

void *es_feeder_main(void *arg)
{
	struct es_feed *f = arg;
	uint8_t *a = malloc(PES_HDR + AUDIO_MAX);
	struct tsrc_es u = { 0 };
	unsigned int nv = 0, na = 0;
	const char *why = "end of the stream";

	while (a && !stop_req && !video_done && tsrc_es_next(f->src, &u) > 0) {
		if (u.video) {
			uint32_t off;
			uint8_t *dst = ring_reserve(u.max, &off);
			ssize_t n = dst ? tsrc_es_read(f->src, dst) : -1;

			if (n <= 0 || ring_publish(off, (size_t)n, u.pts)) {
				why = !dst ? "no room for a picture" : n <= 0 ? "video input cut" : "ring refused a picture";
				break;
			}
			nv++;
		} else {
			uint64_t t = u.pts & 0x1FFFFFFFFULL;
			ssize_t n;
			size_t len;

			if (u.max > AUDIO_MAX || (n = tsrc_es_read(f->src, a + PES_HDR)) <= 0) {
				why = u.max > AUDIO_MAX ? "audio frame too big" : "audio input cut";
				break;
			}
			na++;
			/* the sound waits for the first picture, and what is before it is not played: seconds of it would
			   fill the pipe, with that picture behind them */
			if (f->audio < 0 || (!nv && u.ahead > 90000))
				continue;
			len = (size_t)n + 8;
			a[0] = a[1] = 0, a[2] = 1, a[3] = 0xC0;
			a[4] = (uint8_t)(len >> 8), a[5] = (uint8_t)len;
			a[6] = 0x80, a[7] = 0x80, a[8] = 5;
			a[9] = (uint8_t)(0x21 | (t >> 29 & 0x0E));
			a[10] = (uint8_t)(t >> 22);
			a[11] = (uint8_t)(1 | t >> 14);
			a[12] = (uint8_t)(t >> 7);
			a[13] = (uint8_t)(1 | t << 1);
			if (pipe_all(f->audio, a, PES_HDR + (size_t)n)) {
				why = "audio pipe";
				break;
			}
		}
	}
	printf("tsplay: feeder: %s after %u pictures, %u audio groups, at %llu ms (unit of %zu bytes)\n",
	       stop_req ? "stopped" : video_done ? "decoder ended" : why, nv, na, (unsigned long long)(u.pts / 90), u.max);
	free(a);
	ring_input_done = 1;
	if (f->audio >= 0)
		close(f->audio);
	f->audio = -1;
	return NULL;
}
