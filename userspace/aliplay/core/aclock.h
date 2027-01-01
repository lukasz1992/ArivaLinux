#ifndef ALIPLAY_CORE_ACLOCK_H
#define ALIPLAY_CORE_ACLOCK_H

#include <stdint.h>

struct aclock {
	int state;			/* 0 = before the first frame, 1 = running, 2 = held for input */
	int sync;
	uint64_t end_pts;		/* pts after the last sample written */
	int have_end;
	int64_t err_sum;
	int err_n;
	unsigned long dropped, holds, steers, gaps, silence_ms, releases;
	unsigned long skipped_ms;		/* video skipped at the start to meet the sound */
	int64_t start_ticks;		/* queued before the clock starts: the PCM start threshold (3 periods) */
	uint64_t stall_ns;		/* state 0: since when the feeder has been blocked with the video waiting */
	int16_t *zero;			/* 2 x 1536 zero values (pcm_silence, the pause), from the heap (audio.c) */
};

int64_t pts_diff(uint64_t a, uint64_t b);
void pcm_silence(int pcm, int64_t ticks, int iec, struct aclock *c);
void aclock_run(struct aclock *c, int64_t stc);
void aclock_idle(struct aclock *c, int pcm);
/* sound was left out up to pts: the clock goes there with it */
void aclock_jump(struct aclock *c, int pcm, uint64_t pts);
int aclock_before(struct aclock *c, int pcm, uint64_t pts, unsigned int ticks, int iec);
void aclock_after(struct aclock *c, int pcm, uint64_t pts, unsigned int ticks);

#endif
