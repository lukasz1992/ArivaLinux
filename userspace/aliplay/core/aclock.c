/* aclock.c: the audio master clock of tsplay: the first picture holds the video clock, the sound starts and steers
   it by the speaker's position; holds and releases follow the feeder (moved from tsplay.c). */
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include "state.h"
#include "ring.h"
#include "disp.h"
#include "alsa.h"
#include "aclock.h"

int64_t pts_diff(uint64_t a, uint64_t b)
{
	return (int64_t)(((a - b) & 0x1FFFFFFFFULL) << 31) >> 31;
}

void pcm_silence(int pcm, int64_t ticks, int iec, struct aclock *c)
{
	int16_t *zero = c->zero;

	if (iec || ticks <= 0)
		return;			/* an IEC 61937 stream takes no PCM silence; the receiver mutes by itself */
	c->silence_ms += (unsigned long)(ticks / 90);
	for (int64_t n = ticks * 48000 / 90000; n > 0 && !stop_req && !video_done; n -= 1024)
		pcm_write(pcm, zero, n > 1024 ? 1024 : (unsigned int)n);
}

void aclock_run(struct aclock *c, int64_t stc)
{
	disp_set_clock(stc, 0);
	c->state = 1;
	c->err_sum = c->err_n = 0;
}

void aclock_jump(struct aclock *c, int pcm, uint64_t pts)
{
	c->end_pts = pts;
	c->have_end = 1;
	if (c->sync && c->state == 1)
		aclock_run(c, (int64_t)((pts - (uint64_t)pcm_delay(pcm)) & 0x1FFFFFFFFULL));
}

void aclock_idle(struct aclock *c, int pcm)
{
	if (!c->sync)
		return;
	if (c->state == 0) {
		/* the first picture holds the video clock for the sound, but the sound of its time is behind more video
		   than the VBV ring holds (decoding began at a late IDR, or the audio demux delivers late): the feeder
		   stops, no more sound comes.  After 0.5 s of that the video runs from its first picture and the sound
		   joins it (state 0 keeps dropping what is earlier than the running clock). */
		struct timespec t;
		uint64_t now;

		if (!feed_blocked || !disp_clock_held || disp_clock() < 0) {
			c->stall_ns = 0;
			return;
		}
		clock_gettime(CLOCK_MONOTONIC, &t);
		now = (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
		if (!c->stall_ns) {
			c->stall_ns = now;
		} else if (now - c->stall_ns > 500000000ULL) {
			if (adbg)
				fprintf(stderr, "tsplay: audio not there yet with the feeder blocked: the video runs from %lld\n",
					(long long)disp_clock());
			disp_set_clock(disp_clock(), 0);
			c->stall_ns = 0;
			c->releases++;
		}
		return;
	}
	if (c->state == 1 && c->have_end && !feed_blocked && !ring_input_done && pcm_delay(pcm) < 1800) {
		disp_set_clock((int64_t)c->end_pts, 1);
		c->state = 2;
		c->holds++;
		if (adbg)
			fprintf(stderr, "tsplay: audio clock held at %llu (input): pcm delay %lld, ring free %zu KiB, "
				"video clock %lld\n", (unsigned long long)c->end_pts, (long long)pcm_delay(pcm),
				(size_t)(ring_free() >> 10), (long long)disp_clock());
	} else if (c->state == 2 && (feed_blocked || ring_input_done)) {
		if (adbg)
			fprintf(stderr, "tsplay: audio clock released (feeder blocked), ring free %zu KiB\n", (size_t)(ring_free() >> 10));
		aclock_run(c, (int64_t)c->end_pts);	/* the video is ahead: let it go */
	}
}

int aclock_before(struct aclock *c, int pcm, uint64_t pts, unsigned int ticks, int iec)
{
	int64_t d;

	if (!c->sync)
		return 0;
	if (c->state == 0) {
		int64_t clk;
		int waited = 0;

		while ((clk = disp_clock()) < 0) {	/* the first picture holds the clock at its pts */
			if (video_done || waited++ > 1000) {
				c->sync = 0;			/* no video clock: just play */
				return 0;
			}
			usleep(10000);
		}
		d = pts_diff(pts, (uint64_t)clk);
		if (d + ticks <= 0) {
			c->dropped++;			/* sound from before the first picture: skipped at once */
			return -1;
		}
		if (c->have_end)
			return 0;			/* the frames after the first one, before the clock runs: as they come */
		if (d > (int64_t)ticks + 1800 && d < 2 * 90000) {
			/* the sound starts after the picture: rather than silence until the video gets there, the video
			   clock jumps to the sound and is held there until the sound is buffered (state 0 -> aclock_after
			   runs it from the speaker).  The pictures before it are late: the decoder skips the
			   non-reference ones undecoded (picture_late), the display drops the rest, so the picture catches
			   up quickly and the sound plays from its first frame.  (A gap within a frame and 20 ms: silence.) */
			disp_set_clock((int64_t)pts, 1);
			c->skipped_ms += (unsigned long)(d / 90);
			c->end_pts = pts;
			c->have_end = 1;
			return 0;
		}
		/* a gap within a frame, or a long start of pictures alone; more is a broken stamp */
		if (d > 0 && d < 30 * 90000)
			pcm_silence(pcm, d, iec, c);
		c->end_pts = (uint64_t)clk;
		c->have_end = 1;
		return 0;
	}
	if (c->state == 1 && c->have_end && !feed_blocked && !ring_input_done && pcm_delay(pcm) < 1800) {
		disp_set_clock((int64_t)c->end_pts, 1);	/* ran dry: hold the video until this frame is heard */
		c->state = 2;
		c->holds++;
	}
	d = pts_diff(pts, c->end_pts);
	if (d < -9000 && d > -5 * 90000) {
		c->dropped++;				/* overlaps what was played (a repeated PES) */
		return -1;
	}
	if (d > 9000 && d < 2 * 90000) {
		c->gaps++;
		pcm_silence(pcm, d, iec, c);		/* lost frames: keep the timeline */
	} else if (d >= 2 * 90000 || d <= -5 * 90000) {
		c->gaps++;
		c->state = 2;				/* a new timeline: restart the clock from it */
	}
	return 0;
}

void aclock_after(struct aclock *c, int pcm, uint64_t pts, unsigned int ticks)
{
	int64_t q, now, clk;

	c->end_pts = (pts + ticks) & 0x1FFFFFFFFULL;
	c->have_end = 1;
	q = pcm_delay(pcm);
	now = (int64_t)((c->end_pts - (uint64_t)q) & 0x1FFFFFFFFULL);
	audio_clock_pts = now;			/* (the position of a file without picture, play_pos_ms) */
	if (!c->sync)
		return;
	if (c->state != 1) {
		if (q >= c->start_ticks || feed_blocked || ring_input_done)
			aclock_run(c, now);
		return;
	}
	clk = disp_clock();
	if (clk < 0)
		return;
	c->err_sum += pts_diff((uint64_t)now, (uint64_t)clk);
	if (++c->err_n == 16) {
		int64_t avg = c->err_sum / 16;

		if (adbg)
			fprintf(stderr, "tsplay: audio clock: speaker %lld video %lld avg error %lld ticks, delay %lld\n",
				(long long)now, (long long)clk, (long long)avg, (long long)q);
		if (avg > 1800 || avg < -1800) {	/* 20 ms */
			disp_set_clock(clk + avg, 0);
			c->steers++;
		}
		c->err_sum = c->err_n = 0;
	}
}
