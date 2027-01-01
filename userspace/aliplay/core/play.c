/* play.c: one TS playback, the body of tsplay's main() moved as is: the feeder thread (sources/dvr_pump.c),
   the audio thread (core/audio.c) and the video decoder (sinks/video) on this thread.  Only the option
   parsing is gone (the daemon passes struct play_opts) and the per-process setup (signal handlers, the
   stdout buffering) stays in the daemon. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>
#include "state.h"
#include "ts.h"
#include "dmx.h"
#include "dvr_pump.h"
#include "es_feed.h"
#include "tsrc.h"
#include "audio.h"
#include "play.h"
#include "mp2.h"
#include "ali-ve.h"
#include "disp.h"
#include "ring.h"
#include "vmem.h"
#include "audio_dec.h"
#include "info.h"
#include "remote.h"


/* m2vplay (built as a library) */
int avc_open(void);
void avc_close(void);
int avc_play(int fd);
int m2v_play(int fd);

/* PSI: the PAT and PMT are looked for in this many packets from the start of the file (DVB repeats them every
   0.1 .. 0.5 s; 9 MB is seconds of even a whole multiplex), not to the end of an endless source */
#define PSI_MAX_PKTS	50000

/* debug: kill -USR1 prints why the player waits (the daemon calls this from its loop, not the signal handler) */
void play_dump_state(void)
{
	fprintf(stderr, "tsplay: state: input_done %d video_done %d clock_held %d disp_held %#x\n", (int)ring_input_done,
		(int)video_done, (int)disp_clock_held, disp_held);
	disp_print_status();
	fflush(stdout);
}

/* thread stacks (no-MMU: each one is a contiguous block, musl's default is 128 KiB).  Measured with
   -fcallgraph-info=su (the target build's flags, libc calls estimated): audio ~6 KB (AAC SBR + PS), feeder ~1.5 KB */
#define AUDIO_STACK	(32u << 10)
#define FEED_STACK	(16u << 10)

static int start_thread(pthread_t *t, void *(*fn)(void *), void *arg, size_t stack)
{
	pthread_attr_t a;
	int r;

	if (pthread_attr_init(&a))
		return -1;
	/* no-MMU: a thread is one mapping of guard + stack + TLS.  musl's 8 KiB guard (which protects nothing here) would
	   push it into the next power of two: without it, and 2 KiB left for the TLS, "stack" is the whole mapping */
	pthread_attr_setguardsize(&a, 0);
	pthread_attr_setstacksize(&a, stack - 2048);
	r = pthread_create(t, &a, fn, arg);
	pthread_attr_destroy(&a);
	return r;
}

static int64_t paused_clk = -1;	/* no sound steering the clock: where play_pause() held it */
static volatile int src_seekable;	/* a file (not the tuner) is playing */
static volatile int src_timed;		/* a film that comes as a stream: it has a position all the same */
static volatile int64_t seek_to_ms;	/* the target of the seek in progress */
static volatile int64_t seek_base_ms;	/* where the source (re)started: the position until the clock runs */
static volatile int64_t seek_shown = -1;	/* a seek under way: its target is the position until the new clock runs */
#define MASK33	0x1FFFFFFFFULL

void play_reset(void)
{
	stop_req = 0;
	pause_req = 0;
	seek_req = 0;
	user_stop = 0;
	src_seekable = src_timed = 0;
	src_dur_ms = -1;
	play_vpid = play_apid = -1;
	seek_base_ms = 0;
	seek_shown = -1;
	audio_clock_pts = -1;
	paused_clk = -1;
	disp_audio_master = 0;		/* (set again once the new source's audio thread runs) */
}

void play_pause(int on)
{
	if (on == pause_req)
		return;
	pause_req = on;
	if (disp_audio_master)
		return;			/* the audio thread holds and restarts the clock (audio.c) */
	if (on) {
		paused_clk = disp_clock();
		if (paused_clk >= 0)
			disp_set_clock(paused_clk, 1);
	} else if (paused_clk >= 0) {
		disp_set_clock(paused_clk, 0);
		paused_clk = -1;
	}
}

void play_stop(void)
{
	user_stop = 1;
	stop_req = 1;
	play_pause(0);			/* a paused source drains and ends like a playing one */
}

/* a seek: the pipeline is stopped and started again at ms (play_run).  -1: not a file, or it is ending */
int play_seek(int64_t ms)
{
	int64_t d = src_dur_ms;

	/* (one more seek while the pipeline still stops for the last: the newer target is taken) */
	if (!src_seekable || (stop_req && !seek_req) || user_stop)
		return -1;
	if (ms < 0)
		ms = 0;
	if (d > 0 && ms > d)
		ms = d;
	seek_to_ms = ms;
	seek_shown = ms;
	seek_req = 1;
	stop_req = 1;			/* the threads end; play_run() begins again with seek_to_ms */
	play_pause(0);			/* (a seek goes on playing) */
	return 0;
}

/* where the playback is, ms from the start of the file; -1 for a source with no position */
int64_t play_pos_ms(void)
{
	int64_t c = disp_clock(), d;

	if (!src_seekable && !src_timed)
		return -1;
	if (seek_shown >= 0) {
		if (seek_req || (c < 0 && audio_clock_pts < 0))	/* (sound alone has only the latter) */
			return seek_shown;
		seek_shown = -1;
	}
	if (c < 0)
		c = audio_clock_pts;
	if (c < 0)
		return seek_base_ms;
	d = (int64_t)((((uint64_t)c - src_origin) & MASK33) << 31) >> 31;
	if (d < 0)
		return seek_base_ms;
	return d / 90;
}

int64_t play_dur_ms(void)
{
	return src_seekable ? src_dur_ms : -1;
}

static int open_dvr(void)
{
	char dev[40];

	dvb_path(dev, sizeof(dev), "dvr0");
	return open(dev, O_WRONLY);
}

static void src_close(struct tsrc *s)
{
	if (s)
		s->ops->close(s);
}

/* a stream type the audio thread decodes */
static int pick_audio_type(uint8_t t)
{
	return t == 0x03 || t == 0x04 || t == 0x81 || t == 0x87 || t == 0x0f || t == 0x11 || t == 0x80 ||
	       (t == 0x82 && audio_raw);
}

/* sound only (vpid=0): no decoder, no picture; the feeder paces the file by its PCR and the sound plays as it comes
   (no video clock to follow).  src NULL: the tuner's stream, until stopped.  Closes src. */
static int audio_only(struct tsrc *src, uint16_t apid, int reserve)
{
	struct feeder fd_feed;
	struct audio au = { .dmx = -1, .type = type_of(apid), .reserve = src ? 0 : reserve, .live = !src };
	pthread_t feed_th, audio_th;
	int have_audio = 0, rc = 1;
	const uint16_t keep[] = { 0, pmt_pid, pcr_pid, apid };

	memset(&fd_feed, 0, sizeof(fd_feed));
	disp_on = disp_sync = disp_audio_master = 0;
	printf("tsplay: no video, audio PID 0x%04x (0x%02x)\n", apid, au.type);
	fd_feed.dvr = -1;
	if (src && (fd_feed.dvr = open_dvr()) < 0) { perror("dvr0"); goto out; }
	au.dmx = pes_filter(apid, 0);
	if (au.dmx < 0) goto out;
	if (start_thread(&audio_th, audio_main, &au, AUDIO_STACK)) {
		perror("tsplay: audio thread");
		goto out;
	}
	have_audio = 1;
	if (!src) {
		while (!stop_req)		/* live: the sound comes until the source is stopped */
			usleep(20000);
		rc = 0;
		goto out;
	}
	fd_feed.src = src;
	for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++)
		if (keep[i] < 0x1fff)
			fd_feed.keep[keep[i] >> 3] |= (uint8_t)(1 << (keep[i] & 7));
	if (start_thread(&feed_th, feeder_main, &fd_feed, FEED_STACK)) {
		perror("tsplay: feeder thread");
		goto out;
	}
	pthread_join(feed_th, NULL);	/* the feeder closes dvr0 */
	fd_feed.dvr = -1;
	usleep(300000);			/* the demux passes the last packets on */
	rc = 0;
out:
	video_done = 1;			/* the audio thread ends when its input runs dry */
	if (have_audio)
		pthread_join(audio_th, NULL);
	if (au.dmx >= 0)
		close(au.dmx);
	if (fd_feed.dvr >= 0)
		close(fd_feed.dvr);
	src_close(src);
	if (!rc)
		printf("tsplay: done\n");
	return rc;
}

/* PSI of the tuner's stream: the PAT, then the PMT of each programme until one holds the PIDs asked for (auto: the
   first programme with a stream of that kind; a PID must be in the PMT, it gives the stream type).  0: found, with
   streams[], pmt_pid and pcr_pid set; buf: the PMT section, for the audio language */
static int live_psi(uint16_t pmt, uint16_t vpid, uint16_t apid, uint8_t *buf, size_t size, int *pmt_len)
{
	uint8_t pat[1024];
	int n = -1, len;

	for (int t = 0; t < 3 && n < 0 && !stop_req; t++)	/* PAT: every 100 ms at most; 3 x 1 s */
		n = sct_read(0, 0x00, pat, sizeof(pat), 1000);
	if (n < 12) {
		fprintf(stderr, "tsplay: live: no PAT (tuned? signal?)\n");
		return -1;
	}
	len = ((pat[1] & 0x0f) << 8 | pat[2]) + 3;
	if (len > n)
		return -1;
	/* the PMT the caller names first: each one that does not come costs 1.5 s, and a network stream may hold only that */
	for (int i = pmt ? 4 : 8; i + 4 <= len - 4 && !stop_req; i += 4) {
		uint16_t prog = i < 8 ? 1 : (uint16_t)(pat[i] << 8 | pat[i + 1]);
		uint16_t pid = i < 8 ? pmt : (uint16_t)((pat[i + 2] & 0x1f) << 8 | pat[i + 3]);
		int m;

		if (!prog)
			continue;			/* the NIT */
		m = sct_read(pid, 0x02, buf, size, 1500);	/* PMT: every 100 ms at most */
		if (m < 0)
			continue;
		nstreams = 0;
		pmt_pid = 0xffff;
		parse_pmt(buf, (unsigned int)m);
		if (!nstreams)
			continue;
		if ((vpid == PLAY_PID_AUTO ? !pick(0) : vpid && !type_of(vpid)) ||
		    (apid == PLAY_PID_AUTO ? !pick(1) : apid && !type_of(apid)))
			continue;			/* not this programme */
		pmt_pid = pid;
		*pmt_len = m;
		printf("tsplay: live: program %u, PMT PID 0x%04x\n", buf[3] << 8 | buf[4], pid);
		return 0;
	}
	fprintf(stderr, "tsplay: live: no programme with these PIDs\n");
	return -1;
}

static int play_body(const char *file, const struct play_opts *o, int64_t start_ms)
{
	struct es_feed es_feed = { NULL, -1 };
	int direct = 0, feeding = 0;
	uint16_t vpid = o->vpid, apid = o->apid;
	struct feeder fd_feed;
	struct audio au = { .dmx = -1, .reserve = o->live ? o->reserve : 0, .live = o->live };
	pthread_t feed_th, audio_th;
	struct stat sb;
	struct tsrc *src = NULL;
	int ts = -1, ve = -1, vdmx = -1, have_audio = 0;
	int vtype, rc = 1;

	adbg = 0;
	mp2_dual_second = 0;		/* dual channel: the first channel */
	audio_raw = o->raw;
	nstreams = 0;
	pmt_pid = 0xffff;
	pcr_pid = 0x1fff;
	video_done = 0;
	audio_gone = 0;
	feed_blocked = 0;
	audio_clock_pts = -1;
	ring_input_done = 0;		/* (stop_req: play_reset(), before the thread started; a stop since then stays) */
	memset(&fd_feed, 0, sizeof(fd_feed));
	fd_feed.dvr = -1;

	dmx_live = o->live;
	dmx_adapter = o->live ? o->adapter : 0;	/* files go through adapter 0's TS generator */
	if (o->live) {
		struct psi *pmt = calloc(1, sizeof(*pmt));
		int pmt_len = 0;

		if (!pmt) {
			play_err = "out of memory";
			return 1;
		}
		if (live_psi(o->pmt, vpid, apid, pmt->buf, sizeof(pmt->buf), &pmt_len)) {
			free(pmt);
			if (stop_req)
				return 0;
			play_err = "no such programme on the tuner";
			return 1;
		}
		info_pmt_lang(pmt->buf, (unsigned int)pmt_len, apid == PLAY_PID_AUTO ? pick(1) : apid, au.lang);
		free(pmt);
		goto psi_done;
	}
	if (o->stream) {
		ts = dup(o->stream - 1);
		if (ts < 0) {
			src = NULL;
		} else if (o->stream2) {
			int au_fd = dup(o->stream2 - 1);

			src = au_fd < 0 ? NULL : tsrc_fmp4_open(ts, au_fd, NULL, 0);
			if (!src && au_fd >= 0)
				close(au_fd);
		} else if (remote_is(ts)) {	/* a file all the same, only somewhere else */
			remote_use(ts);
			tsrc_err = NULL;
			src = tsrc_mp4_open(ts);
			if (src)
				src->net = 1;
		} else {
			src = tsrc_stream_open(ts);
		}
	} else {
		ts = open(file, O_RDONLY | O_NOFOLLOW);
		if (ts < 0) { perror(file); return 1; }
		if (fstat(ts, &sb) < 0 || !S_ISREG(sb.st_mode)) {
			fprintf(stderr, "tsplay: %s: not a file\n", file);
			close(ts);
			return 1;
		}
		src = tsrc_open(ts);		/* (the format: TS 188 / 192 / 204, MP4, PS, MP3, WAV; the file is the source's now) */
	}
	if (!src) {
		if (stop_req) {			/* a stop while the stream's first bytes were awaited */
			close(ts);
			return 0;
		}
		fprintf(stderr, "tsplay: %s: %s\n", file, tsrc_err ? tsrc_err : "unknown file format");
		play_err = tsrc_err ? tsrc_err : "unknown file format";
		close(ts);
		return 1;
	}
	{
		struct psi_find *find = calloc(1, sizeof(*find));
		uint8_t *blk = malloc(64 * TS);
		size_t bi = 0, bn = 0;

		if (!find || !blk) {
			free(find);
			free(blk);
			play_err = "out of memory";
			src_close(src);
			return 1;
		}
		for (unsigned long n = 0; n < PSI_MAX_PKTS && !stop_req; n++) {
			const uint8_t *pkt;

			if (bi >= bn) {
				ssize_t r = src->ops->read(src, blk, 64 * TS);

				if (r <= 0)
					break;
				bn = (size_t)r;
				bi = 0;
			}
			pkt = blk + bi;
			bi += TS;
			if (pkt[0] != 0x47) continue;
			if (psi_find(find, pkt))
				break;
		}
		if (nstreams)		/* the audio PID picked below: its language, for "event info audio" */
			info_pmt_lang(find->pmt.buf, find->pmt.len, apid == PLAY_PID_AUTO ? pick(1) : apid, au.lang);
		free(find);
		free(blk);
	}
	if (!nstreams) {
		if (!stop_req)
			fprintf(stderr, "tsplay: no PMT found\n");
		src_close(src);
		return !stop_req;	/* (a stop while it was looked for is not an error) */
	}
psi_done:
	if (vpid == PLAY_PID_AUTO && !(vpid = pick(0))) {
		fprintf(stderr, "tsplay: no MPEG-2 / H.264 video in the programme\n");
		play_err = "no video stream";
		src_close(src);
		return 1;
	}
	if (apid == PLAY_PID_AUTO && !(apid = pick(1))) {
		fprintf(stderr, "tsplay: no audio in the programme\n");
		play_err = "no audio stream";
		src_close(src);
		return 1;
	}
	vtype = type_of(vpid);
	if (vpid && vtype != 0x1b && vtype != 0x02 && vtype != 0x01) {
		fprintf(stderr, "tsplay: PID 0x%04x is not MPEG-2 / H.264 video (type 0x%02x)\n", vpid, vtype);
		play_err = "not a video PID";
		src_close(src);
		return 1;
	}
	if (apid && !pick_audio_type(type_of(apid))) {
		fprintf(stderr, "tsplay: PID 0x%04x is not a supported audio stream (type 0x%02x%s)\n", apid, type_of(apid),
			type_of(apid) == 0x83 ? ": AC-4" : type_of(apid) == 0x82 ? ": DTS needs audio=raw" : "");
		play_err = "not an audio PID";
		src_close(src);
		return 1;
	}
	if (!vpid && !apid) {
		play_err = "no stream (vpid= and apid= are both 0)";
		src_close(src);
		return 1;
	}
	printf("tsplay: video PID 0x%04x (0x%02x), audio PID 0x%04x (0x%02x)\n", vpid, vtype, apid, type_of(apid));
	play_vpid = vpid;		/* what "auto" came to: play and status report it */
	play_apid = apid;
	if (vtype == 0x1b && avc_open()) {	/* the H.264 work buffers: heap, freed by play_run() */
		play_err = "out of memory";
		src_close(src);
		return 1;
	}
	if (src) {			/* where the programme is (the PCR PID: the TS source measures the duration), then the start */
		int64_t at;

		if (src->ops->programme)
			src->ops->programme(src, pcr_pid, vpid, apid);
		src_origin = src->origin;
		src_dur_ms = src->duration_ms;
		at = src->ops->seek(src, start_ms);
		if (at < 0) {			/* (a start that is not possible: from the beginning) */
			src->ops->seek(src, 0);
			at = 0;
		}
		seek_base_ms = at;
		src_seekable = (!o->stream || src->net) && !src->noseek;
		src_timed = o->stream2 != 0;
	}
	if (!vpid)
		return audio_only(src, apid, o->reserve);

	/* from here every way out goes through `out`: the threads are stopped and joined, the devices closed */
	/* decoder: the stream buffer first (ALLOC detaches a ring), then the ring; the decoder takes the frame stores when
	   it knows the picture size (vmem_frames) */
	ve = open("/dev/alive", O_RDWR);
	if (ve < 0) { perror("/dev/alive"); goto out; }
	if (vmem_open(ve))
		goto out;
	{
		int rr = ring_attach(ve);

		if (rr) {
			if (rr == -ENOMEM)
				play_err = "out of memory";
			goto out;
		}
	}

	/* a stream of two fragmented MP4 pipes: no TS in between (/tmp/ts-path: as before, to compare) */
	direct = o->stream2 && vtype == 0x1b && (!apid || type_of(apid) == 0x0f) && access("/tmp/ts-path", F_OK);
	printf("tsplay: %s\n", direct ? "fMP4 straight to the decoders" : "through the demux");
	if (!direct) {
		/* dvr0 for writing switches DMX0's input to the TS generator (live: the demod's stays) */
		if (!o->live && (fd_feed.dvr = open_dvr()) < 0) { perror("dvr0"); goto out; }
		vdmx = pes_filter(vpid, 1);
		if (vdmx < 0) goto out;
	}
	if (apid) {
		int p[2] = { -1, -1 };

		if (direct && !pipe2(p, O_CLOEXEC | O_NONBLOCK))
			es_feed.audio = p[1];
		au.dmx = direct ? p[0] : pes_filter(apid, 0);
		au.type = type_of(apid);
		au.sync = 1;
		if (au.dmx >= 0 && pick_audio_type(au.type)) {
			if (start_thread(&audio_th, audio_main, &au, AUDIO_STACK) == 0)
				have_audio = 1;
			else
				perror("tsplay: audio thread");
		} else if (au.dmx >= 0) {
			fprintf(stderr, "tsplay: audio type 0x%02x not supported, no sound\n", au.type);
		}
	}

	fd_feed.src = src;
	fd_feed.vpid = vpid;
	{
		const uint16_t keep[] = { 0, pmt_pid, pcr_pid, vpid, apid };

		for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++)
			if (keep[i] < 0x1fff)
				fd_feed.keep[keep[i] >> 3] |= (uint8_t)(1 << (keep[i] & 7));
	}
	fd_feed.h264 = vtype == 0x1b;
	es_feed.src = src;
	if (!o->live && start_thread(&feed_th, direct ? es_feeder_main : feeder_main,
				     direct ? (void *)&es_feed : (void *)&fd_feed, FEED_STACK)) {
		perror("tsplay: feeder thread");
		goto out;
	}
	feeding = direct;
	/* the feeder owns dvr0 now (it closes it) */

	disp_on = 1;
	disp_sync = 1;
	disp_audio_master = have_audio;	/* the sound starts and steers the clock */
	if (vtype == 0x1b)
		avc_play(ve);
	else
		m2v_play(ve);
	video_done = 1;

	if (!o->live)
		pthread_join(feed_th, NULL);
	fd_feed.dvr = -1;
	rc = 0;
out:
	video_done = 1;			/* the audio thread ends when its input runs dry */
	if (have_audio)
		pthread_join(audio_th, NULL);
	if (!feeding && es_feed.audio >= 0)
		close(es_feed.audio);
	if (au.dmx >= 0)
		close(au.dmx);
	if (fd_feed.dvr >= 0)
		close(fd_feed.dvr);
	if (vdmx >= 0)
		close(vdmx);
	if (seek_req && !user_stop)
		disp_restart();		/* a seek: the picture stays up */
	else
		disp_close();
	if (ve >= 0) {
		ioctl(ve, ALI_VE_IOCFLUSH);
		close(ve);
	}
	src_close(src);
	if (!rc)
		printf("tsplay: done\n");
	return rc;
}

/* the decoders' state lives for one source: allocated here, freed when the source is done.  A seek (play_seek) ends the
   pipeline like a stop and starts it again at the new position: the file is opened again, the picture stays on the screen */
int play_run(const char *file, const struct play_opts *o)
{
	int rc;
	int64_t start = 0;

	play_err = NULL;
	for (;;) {
		if (audio_dec_open()) {
			play_err = "out of memory";
			rc = 1;
			break;
		}
		rc = play_body(file, o, start);
		avc_close();
		ring_detach();
		audio_dec_close();
		if (!seek_req || user_stop)
			break;
		start = seek_to_ms;
		audio_clock_pts = -1;
		seek_req = 0;
		stop_req = 0;
		if (user_stop)		/* (play_stop() between the test above and the clear: its stop_req is gone, user_stop is not) */
			break;
		play_err = NULL;
		video_done = 0;
	}
	remote_use(-1);
	disp_close();			/* (a seek that ended in an error left the layer on) */
	if (!rc && play_err)
		rc = 1;			/* ended early on an error (a read error, say): not "played to its end" */
	return rc;
}
