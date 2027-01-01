/*
 * disp.h: decoded pictures to /dev/alivpo.  The slots on screen or queued there are "held": a decoder must not
 * write them, so it asks disp_wait_free() for a slot first.  With sync on, pictures carry their pts and the VPO
 * shows them against its clock (ALI_VPO_IOCCLOCK, free running from the first picture), which paces the decoder.
 */
#ifndef M2V_DISP_H
#define M2V_DISP_H

#include <stdint.h>

extern int disp_on;		/* show pictures (M2V_DISPLAY=1 or tsplay) */
extern int disp_sync;		/* queue with ALI_VPO_SYNC and pts (tsplay) */
extern unsigned int disp_held;	/* slot mask on screen / queued */

/* first picture: configure and enable the layer (codec ALI_VPO_CODEC_*) */
/* crop: the part to show (NULL: the whole picture); dar_num : dar_den = its display aspect ratio (0: unknown) */
struct disp_crop { uint16_t x, y, w, h; };
int disp_open(unsigned int width, unsigned int height, unsigned int codec, unsigned int dar_num, unsigned int dar_den,
	      const struct disp_crop *crop);
/* hand back the slots the VPO released; wait up to ms for one when ms > 0 */
void disp_reap(int ms);
/* take the layer off the screen: every slot comes back; the next disp_open() starts it again */
void disp_blank(void);
/* wait until a slot outside `busy` and disp_held exists among n slots; returns it */
int disp_wait_free(unsigned int n, unsigned int busy);
/* queue a picture; has_pts 0: its pts follows the previous one by disp_frame_ticks */
void disp_show(unsigned int slot, unsigned int flags, unsigned int fields, int has_pts, uint64_t pts);
extern uint32_t disp_frame_ticks;	/* 90 kHz ticks per frame, for pictures without pts */
/* one line with the VPO counters (vsyncs, dropped, repeated, shown pts, clock) */
void disp_print_status(void);
/* the VPO clock now (90 kHz), -1 before it runs */
int64_t disp_clock(void);
/*
 * audio master (tsplay with sound): the first picture holds the clock at its pts until the sound starts it with
 * disp_set_clock(); hold = 1 stops it (the sound waits for input), the shown picture stays
 */
extern int disp_audio_master;
int disp_set_clock(int64_t stc, int hold);
extern volatile int disp_clock_held;
/* end of stream: wait until the queue is shown */
void disp_drain(void);
/* the source is done: the layer off, the per-source state (clock, pts, rate check) forgotten */
void disp_close(void);
/* a seek: the layer stays on with its picture; the queue and the per-source state are dropped */
void disp_restart(void);

#endif
