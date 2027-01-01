/* play.h: one TS playback (the body of tsplay's main, see play.c).  The daemon runs it on a worker thread; only
   one playback at a time.  play_stop() asks it to end (the feeder stops, the decoders drain). */
#ifndef ALIPLAY_CORE_PLAY_H
#define ALIPLAY_CORE_PLAY_H

#include <stdint.h>

#define PLAY_PID_AUTO 0xffff		/* the first MPEG-2 / H.264 video or the first audio PID of the programme */

struct play_opts {
	uint16_t vpid, apid;		/* 0: no such stream, PLAY_PID_AUTO, or a PID (1..0x1ffe); at least one of them */
	uint16_t pmt;			/* live: where the programme is described; 0: look for it */
	int live;			/* the tuner's stream instead of a file */
	int adapter;			/* live: N of /dev/dvb/adapterN (0..) */
	int reserve;			/* live from the network: ms of the stream to have before it runs (0: a dish) */
	int stream;			/* not a file: 1 + the descriptor the stream is read from ("open -"); 0: none */
	int stream2;			/* 1 + the descriptor of the sound of a fragmented MP4 stream in two pipes; 0: none */
	int raw;			/* audio=raw: AC-3 and DTS go to the HDMI receiver as they are (IEC 61937), not decoded */
};

/* returns 0 when the file played to its end (or was stopped), 1 on an error (message on stderr/stdout) */
int play_run(const char *file, const struct play_opts *o);	/* file: ignored for a live source */
/* before the playback thread is started: no stop pending (a play_stop() from then on is not lost) */
void play_reset(void);
void play_stop(void);
/* seek to ms from the start of the file (a file source only): the playback goes on from there (also from a pause).  0, or -1:
   no file, or it is ending.  The position reached is the key frame / sound frame at or after the target (play_pos_ms) */
int play_seek(int64_t ms);
/* where the playback is, and how long the file is (ms); -1: not known / not a file */
int64_t play_pos_ms(void);
int64_t play_dur_ms(void);
/* pause (1) or resume (0) the playback: the feeder stops, the picture stays, the sound plays out what the card holds
   and holds the video clock at its last sample (no sound: the clock is held where it is); resume goes on from there */
void play_pause(int on);
/* debug (SIGUSR1 in the daemon): print what the playback waits for; not from a signal handler */
void play_dump_state(void);

#endif
