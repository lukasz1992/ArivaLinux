#ifndef ALIPLAY_CORE_STATE_H
#define ALIPLAY_CORE_STATE_H

#include <stdint.h>

#define TS 188
#define MAXP 64

struct stream { uint16_t pid; uint8_t type; };
extern struct stream streams[MAXP];
extern int nstreams;
extern uint16_t pmt_pid;
extern uint16_t pcr_pid;
extern int audio_raw;			/* audio=raw: AC-3 and DTS to the HDMI receiver as IEC 61937 instead of decoding */
extern volatile int video_done;
extern volatile int feed_blocked;	/* the feeder waits for VBV ring room */
extern volatile int stop_req;		/* set by play_stop(): the feeder stops, the decoder drains and ends */
extern volatile int audio_gone;		/* the audio thread has ended (or never got going): nothing will steer the clock */
extern volatile int seek_req;		/* play_seek(): the pipeline is torn down and started again at seek_to_ms (stop_req is set with it) */
extern volatile int user_stop;		/* play_stop(): the end is for good, a pending seek is dropped */
extern volatile int pause_req;		/* set by play_pause(): the feeder waits, the sound plays out and holds the clock */
extern volatile int64_t audio_clock_pts;	/* the sound at the speaker (90 kHz pts), -1 before the first frame: the position of a file without picture */
extern volatile int play_vpid, play_apid;	/* the PIDs the source plays (auto resolved), -1 until known, 0 none */
extern volatile int64_t src_dur_ms;	/* the file's duration (tsrc.h), -1 unknown; the feeder keeps it current */
extern volatile uint64_t src_origin;	/* the pts of media time 0 of the file */
extern int adbg;			/* TSPLAY_ADBG: print the audio clock */
extern const char *play_err;	/* why the last play failed (NULL: no such error), e.g. "out of memory" */

#endif
