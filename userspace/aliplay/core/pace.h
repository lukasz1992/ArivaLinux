#ifndef ALIPLAY_CORE_PACE_H
#define ALIPLAY_CORE_PACE_H

#include <stdint.h>

/* A live stream runs on the broadcaster's clock, the sound card on its own, and the picture
   follows the sound.  With a card that is a little slow what is waiting to be played would grow without end, until the
   VBV ring overflows and pictures are lost for good (0.1 %: after 45 minutes on one channel).  So the sound is made a little shorter, as much as
   keeps the waiting part what it was at the start.  What stalls have added is worked off the same way. */
struct pace {
	int64_t lag, low, base;		/* 90 kHz ticks: now, the least of this window, what is kept */
	int seen, windows;		/* a lag in this window; whole windows so far */
	uint64_t since;			/* ms: when the window began */
	unsigned int rate;		/* frames to take out of 65536 */
	unsigned int acc;		/* the part of a frame not taken out yet, / 65536 */
	unsigned long cut;		/* frames taken out */
	int64_t over;			/* so much too late that it is jumped over at once; 0: it is not */
	uint64_t full;			/* ms: since when the ring has been full (0: it is not) */
};

void pace_again(struct pace *p, uint64_t now);	/* what is kept is measured anew */
void pace_look(struct pace *p, int64_t lag, uint64_t now, int64_t most);
/* the ring is (nearly) full: the ticks to jump over, 0: none */
int64_t pace_jump(struct pace *p, int full, uint64_t now);
/* takes what is due out of n stereo frames, in place; returns how many are left */
unsigned int pace_cut(struct pace *p, int16_t *pcm, unsigned int n);

#endif
