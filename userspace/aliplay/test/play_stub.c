/* play_stub.c: a stand-in for core/play.c in the host build of aliplayerd (test only, not in the target build).
   The playback "runs" for two seconds, or until play_stop(), then returns 0.  On the way it publishes a source info
   of each kind (core/info.c) as the real playback would, the video one twice with the same values (one event) and
   then changed (a second event). */
#include <stdio.h>
#include <unistd.h>
#include "info.h"
#include "play.h"
#include "alsa.h"

static volatile int stub_stop;
static volatile int64_t stub_pos;	/* ms, moves with the "playback" (50 ms a step = 50 ms) */
static volatile int stub_seeks;
const char *play_err;	/* the real one is in core/state.c; the stub never fails */
volatile int play_vpid = -1, play_apid = -1;	/* (core/state.c has the real ones) */

int play_run(const char *file, const struct play_opts *o)
{
	struct info_kernel k = { .frames = 8, .frame_bytes = 3133440, .vbv_bytes = 0x300000, .vbv_ring_bytes = 0x2d0000,
				 .ts_ring_bytes = 8192 * 188, .au_records = 1024, .sc_records = 8192 };
	struct info_video v = { .codec = "h264", .w = 1920, .h = 1080, .coded_w = 1920, .coded_h = 1088, .fps_num = 50,
				.fps_den = 2, .fps_src = "vui", .scan = "mbaff", .sar_w = 1, .sar_h = 1, .cp = 1, .tc = 1,
				.mc = 1, .range = 0, .kbps_max = 20000, .profile = "high", .level = "4.0" };
	struct info_audio a = { .codec = "eac3", .rate = 48000, .ch = 6, .kbps = 224, .lang = "pol" };

	stub_pos = 0;
	play_vpid = o->vpid == PLAY_PID_AUTO ? 0x100 : o->vpid;	/* what auto would come to */
	play_apid = o->apid == PLAY_PID_AUTO ? 0x101 : o->apid;
	printf("stub: play %s (video PID %u, audio PID %u)\n", file, (unsigned)o->vpid, (unsigned)o->apid);
	k.pool_bytes = k.frames * k.frame_bytes + k.vbv_bytes + k.ts_ring_bytes;
	info_kernel(&k);
	for (int i = 0; i < 40 && !stub_stop; i++) {
		if (i == 2) {
			info_video(&v);
			info_video(&v);		/* the same again: no event */
		}
		if (i == 3)
			info_audio(&a);
		if (i == 10) {			/* a new SPS: 720x576 interlaced 4:3, no timing */
			v = (struct info_video){ .codec = "h264", .w = 720, .h = 576, .coded_w = 720, .coded_h = 576,
						 .fps_src = "none", .scan = "interlaced", .dar_w = 4, .dar_h = 3, .cp = -1,
						 .tc = -1, .mc = -1, .range = 0, .profile = "main", .level = "3.0" };
			info_video(&v);
		}
		usleep(50000);
		stub_pos += 50;
	}
	printf("stub: done (%s)\n", stub_stop ? "stopped" : "to the end");
	return 0;
}

void play_reset(void)
{
	play_vpid = play_apid = -1;
	stub_stop = 0;
	stub_pos = 0;
}

/* a 90 s "file" */
int play_seek(int64_t ms)
{
	if (stub_stop)
		return -1;
	stub_pos = ms > 90000 ? 90000 : ms;
	stub_seeks++;
	return 0;
}

int64_t play_pos_ms(void)
{
	return stub_pos;
}

int64_t play_dur_ms(void)
{
	return 90000;
}

void play_stop(void)
{
	stub_stop = 1;
}

void play_dump_state(void)
{
	printf("stub: state dump\n");
}

/* the daemon's other calls into the playback and the sound card (the host has neither) */
static volatile int stub_paused;
static long stub_vol = 50, stub_sw = 1;

void play_pause(int on)
{
	stub_paused = on;
}

int mixer_get(const char *name, long *v)
{
	*v = name[4] == 'P' && name[13] == 'S' ? stub_sw : stub_vol;	/* "PCM Playback Switch" / "... Volume" */
	return 0;
}

int mixer_set(const char *name, long v)
{
	if (name[13] == 'S')
		stub_sw = v;
	else
		stub_vol = v;
	return 0;
}
