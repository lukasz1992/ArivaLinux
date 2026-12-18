/* state.c: the globals the playback modules share (were file-scope statics of tsplay.c). */
#include "state.h"

struct stream streams[MAXP];
int nstreams;
uint16_t pmt_pid = 0xffff;
uint16_t pcr_pid = 0x1fff;
int audio_raw;
volatile int video_done;
volatile int feed_blocked;
volatile int stop_req;
volatile int pause_req;
volatile int seek_req;
volatile int user_stop;
volatile int audio_gone;
volatile int64_t audio_clock_pts = -1;
volatile int64_t src_dur_ms = -1;
volatile int play_vpid = -1, play_apid = -1;
volatile uint64_t src_origin;
int adbg;
const char *play_err;
