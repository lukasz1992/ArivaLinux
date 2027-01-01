/* aliplayerd: the TS player as a daemon.  One process: a poll() loop on the UNIX socket (ALIPLAY_SOCK, proto.h),
   a self-pipe for the events of the playback threads (the end of a source; the source info of core/info.c), and the
   playback itself (play_run, core/play.c) on a worker thread.  One source at a time.  The protocol is in proto.h;
   the IR remote is a separate client, not here. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "../../common/arena_use.h"
#include "play.h"
#include "info.h"
#include "state.h"
#include "proto.h"
#include "fault.h"
#include "alsa.h"
#include "pages.h"

#define MAX_CLIENTS 8
#define WORKER_STACK	(32u << 10)	/* the playback thread (avc_play's chain ~13 KB, -fcallgraph-info=su); no-MMU:
					   one contiguous block, musl's default is 128 KiB */

enum state { ST_IDLE, ST_OPEN, ST_PLAYING, ST_STOPPING, ST_PAUSED };
static const char *state_name[] = { "idle", "open", "playing", "stopping", "paused" };

struct client {
	int fd;
	int skip;			/* the rest of a too long line is dropped, up to its newline */
	int more;			/* buf holds more after the line being carried out */
	size_t len;
	char buf[ALIPLAY_LINE_MAX];
	int passed, passed2;		/* 1 + the descriptors the client sent along (SCM_RIGHTS), for "open -": the stream,
					   and the sound of a fragmented MP4 stream in two pipes; 0: none */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static enum state st = ST_IDLE;		/* under lock */
static int stream_owner = -1;		/* the client whose "open -" waits for "play" */
static char path[256];			/* the open file, under lock */
static char event[ALIPLAY_LINE_MAX];	/* the last event text, under lock; sent to every client */
static int event_new;			/* under lock: event not sent yet */
static int event_pipe[2];		/* the playback thread (and SIGUSR1) write a byte here: poll() sends the event */
static volatile sig_atomic_t dump_req;	/* SIGUSR1: print the playback state (from the poll loop) */
static struct client *clients;	/* MAX_CLIENTS, allocated by main() */

/* no-MMU: a bad pointer is a SIGSEGV with no core; say where (tsplay's on_fault) */
static void on_fault(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	char msg[160];

	(void)uc;			/* the registers are for the target (fault.h) */
	int n = snprintf(msg, sizeof(msg), "aliplayerd: signal %d at pc %#lx ra %#lx addr %p (thread %#lx)\n", sig,
			 FAULT_PC(uc), FAULT_RA(uc), si->si_addr,
			 (unsigned long)pthread_self());

	write(2, msg, (size_t)n);
	_exit(128 + sig);
}

/* SIGUSR1: nothing but a flag and a byte to the self-pipe (async-signal-safe); the loop prints */
static void on_usr1(int sig)
{
	char one = 1;

	(void)sig;
	dump_req = 1;
	if (write(event_pipe[1], &one, 1) < 0) {
		/* the pipe is full: a wakeup is pending anyway */
	}
}

static void stream_abandon(int c);

static void passed_close(int c)
{
	if (clients[c].passed)
		close(clients[c].passed - 1);
	if (clients[c].passed2)
		close(clients[c].passed2 - 1);
	clients[c].passed = clients[c].passed2 = 0;
}

static void client_drop(int c)
{
	if (clients[c].fd >= 0)
		close(clients[c].fd);
	passed_close(c);
	clients[c].fd = -1;
	stream_abandon(c);
}

/* a line to client c, never blocking: a client that does not read (its socket buffer full) is dropped */
static void client_send(int c, const char *line, size_t n)
{
	ssize_t r = send(clients[c].fd, line, n, MSG_DONTWAIT | MSG_NOSIGNAL);

	if (r != (ssize_t)n) {
		if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EPIPE && errno != ECONNRESET)
			perror("aliplayerd: send");
		client_drop(c);
	}
}

static void reply(int c, const char *fmt, ...)
{
	char line[ALIPLAY_LINE_MAX];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	client_send(c, line, (size_t)n);
}

static struct play_opts opts;		/* of the open source (open and live set the PIDs and the audio mode) */

/* the stream that was open is done with (its sender sees the pipe close).  Under lock */

static void stream_drop(void)
{
	if (opts.stream)
		close(opts.stream - 1);
	if (opts.stream2)
		close(opts.stream2 - 1);
	opts.stream = opts.stream2 = 0;
}

/* client c has gone before "play": nobody would read what it passed, and the writer would hang */
static void stream_abandon(int c)
{
	pthread_mutex_lock(&lock);
	if (stream_owner == c && st == ST_OPEN && opts.stream) {
		stream_drop();
		st = ST_IDLE;
	}
	if (stream_owner == c)
		stream_owner = -1;
	pthread_mutex_unlock(&lock);
}

static void *worker(void *arg)
{
	struct play_opts *o = arg;
	char file[sizeof(path)];
	int rc, one = 1;

	pthread_mutex_lock(&lock);
	strcpy(file, path);
	pthread_mutex_unlock(&lock);
	rc = play_run(file, o);
	arena_report();
	info_clear();		/* "info" knows nothing now; the info events still queued go out before the end */
	pthread_mutex_lock(&lock);
	st = ST_OPEN;
	if (o->stream) {		/* read once: there is nothing left to play again */
		stream_drop();
		st = ST_IDLE;
	}
	if (play_err)
		snprintf(event, sizeof(event), "event end %s rc=%d err %s", file, rc, play_err);
	else
		snprintf(event, sizeof(event), "event end %s rc=%d", file, rc);
	event_new = 1;
	pthread_mutex_unlock(&lock);
	if (write(event_pipe[1], &one, 1) < 0)
		perror("aliplayerd: event pipe");
	return NULL;
}



/* a PID as "open" replies it: "auto" or the number */
static const char *pid_str(uint16_t pid, char *buf)
{
	if (pid == PLAY_PID_AUTO)
		return "auto";
	snprintf(buf, 8, "%u", (unsigned)pid);
	return buf;
}

/* a PID argument: "auto" (PLAY_PID_AUTO), 0 (no stream) or 1..0x1ffe, decimal or 0x hex; -1 if it is none of these */
static int parse_pid(const char *v)
{
	char *end;
	unsigned long n;

	if (!strcmp(v, "auto"))
		return PLAY_PID_AUTO;
	if (!*v)
		return -1;
	n = strtoul(v, &end, 0);
	return *end || n > 0x1ffe ? -1 : (int)n;
}

/* "open PATH [vpid=P] [apid=P] [audio=pcm|raw]": the arguments are taken from the end of the line (the path may hold
   spaces) */
static int open_args(char *arg, struct play_opts *o, const char **bad)
{
	o->vpid = o->apid = o->pmt = 0;
	o->raw = o->reserve = 0;
	for (;;) {
		char *sp = strrchr(arg, ' '), *w = sp ? sp + 1 : NULL;
		uint16_t *dst;
		int pid;

		if (!w)
			return 0;
		if (!strncmp(w, "audio=", 6)) {
			if (!strcmp(w + 6, "raw"))
				o->raw = 1;
			else if (strcmp(w + 6, "pcm")) {
				*bad = w;
				return -1;
			}
			*sp = 0;
			continue;
		}
		if (!strncmp(w, "reserve=", 8)) {
			int v = parse_pid(w + 8);	/* ms: the same range of numbers will do */

			if (v < 0 || v > 3000) {
				*bad = w;
				return -1;
			}
			o->reserve = v;
			*sp = 0;
			continue;
		}
		if (!strncmp(w, "vpid=", 5))
			dst = &o->vpid;
		else if (!strncmp(w, "apid=", 5))
			dst = &o->apid;
		else if (!strncmp(w, "pmt=", 4))
			dst = &o->pmt;
		else
			return 0;
		pid = parse_pid(strchr(w, '=') + 1);
		if (pid < 0) {
			*bad = w;
			return -1;
		}
		*dst = (uint16_t)pid;
		*sp = 0;
	}
}

/* "[+|-]N[.fff]" seconds into ms (*rel: a sign was given, the value is then signed); 0 ok, -1 not a number */
static int parse_secs(const char *s, int *rel, int64_t *ms)
{
	int neg = 0;
	int64_t v = 0, frac = 0, scale = 100;
	int digits = 0;

	*rel = 0;
	if (*s == '+' || *s == '-') {
		*rel = 1;
		neg = *s++ == '-';
	}
	for (; isdigit((unsigned char)*s); s++, digits++) {
		v = v * 10 + (*s - '0');
		if (v > 4000000)		/* (over 1000 hours) */
			return -1;
	}
	if (*s == '.') {
		for (s++; isdigit((unsigned char)*s); s++, digits++, scale /= 10)
			if (scale)
				frac += scale * (*s - '0');
	}
	if (!digits || *s)
		return -1;
	v = v * 1000 + frac;
	*ms = neg ? -v : v;
	return 0;
}

/* open / live while a source plays (a file or the tuner): it is stopped first and the new one replaces it.  1: the
   old one is gone (or there was none), 0: it did not stop in time.  The lock is not held. */
static int release_source(void)
{
	int playing = 0;

	pthread_mutex_lock(&lock);
	if (st == ST_PLAYING || st == ST_PAUSED) {
		st = ST_STOPPING;
		playing = 1;
	}
	pthread_mutex_unlock(&lock);
	if (playing)
		play_stop();
	for (int i = 0; i < 500; i++) {		/* the worker sets ST_OPEN when the source is closed: up to 5 s */
		int busy;

		pthread_mutex_lock(&lock);
		busy = st == ST_PLAYING || st == ST_STOPPING || st == ST_PAUSED;
		pthread_mutex_unlock(&lock);
		if (!busy)
			return 1;
		usleep(10000);
	}
	return 0;
}

/* one request line (no newline) from client c */
static void command(int c, char *line)
{
	char *arg = line;
	char *word;
	size_t n = strlen(line);
	pthread_t th;

	while (n && (line[n - 1] == ' ' || line[n - 1] == '\r'))	/* trailing blanks are not an argument */
		line[--n] = 0;
	word = strsep(&arg, " ");

	if (!word || !*word) {
		reply(c, "err empty request");
		return;
	}
	if (!strcmp(word, "open")) {
		struct stat sb;
		struct play_opts po = opts;
		const char *bad = NULL;
		char vbuf[8], abuf[8];
		int f;

		if (!arg || !*arg) { reply(c, "err open: no file"); return; }
		if (open_args(arg, &po, &bad)) { reply(c, "err open: %s: vpid= / apid= take auto, 0 or a PID; audio= pcm or raw", bad); return; }
		if (!po.vpid && !po.apid) {
			reply(c, "err open: no stream: give vpid=auto|PID and/or apid=auto|PID");
			return;
		}
		if (!strcmp(arg, "-")) {	/* a stream: the descriptor that came with the line */
			if (!clients[c].passed) { reply(c, "err open: -: no descriptor came with it"); return; }
			if (!release_source()) { reply(c, "err open: the source playing does not stop"); return; }
			pthread_mutex_lock(&lock);
			stream_drop();
			po.live = 0;
			po.stream = clients[c].passed;
			po.stream2 = clients[c].passed2;
			clients[c].passed = clients[c].passed2 = 0;
			stream_owner = c;
			strcpy(path, "-");
			opts = po;
			st = ST_OPEN;
			pthread_mutex_unlock(&lock);
			reply(c, "ok open - vpid=%s apid=%s audio=%s", pid_str(po.vpid, vbuf), pid_str(po.apid, abuf),
				po.raw ? "raw" : "pcm");
			return;
		}
		if (strlen(arg) >= sizeof(path)) { reply(c, "err open: path too long"); return; }
		/* the file itself, not a symlink (play opens it the same way); O_NONBLOCK: a FIFO does not hang us */
		f = open(arg, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
		if (f < 0 || fstat(f, &sb) < 0 || !S_ISREG(sb.st_mode)) {
			reply(c, "err open: %s: %s", arg, f < 0 && errno == ELOOP ? "a symlink" : "not a file");
			if (f >= 0)
				close(f);
			return;
		}
		close(f);
		if (!release_source()) { reply(c, "err open: the source playing does not stop"); return; }
		pthread_mutex_lock(&lock);
		memcpy(path, arg, strlen(arg) + 1);
		stream_drop();
		po.live = 0;
		po.stream = po.stream2 = 0;
		opts = po;
		st = ST_OPEN;
		pthread_mutex_unlock(&lock);
		reply(c, "ok open %s vpid=%s apid=%s audio=%s", arg, pid_str(po.vpid, vbuf), pid_str(po.apid, abuf),
			po.raw ? "raw" : "pcm");
	} else if (!strcmp(word, "live")) {
		/* "live N [vpid=P] [apid=P]": the stream of tuner N (/dev/dvb/adapterN), tuned by someone else; the PIDs as in
		   open (0 or left out: no such stream, auto: the first of the programme); "play" starts it */
		struct play_opts po = opts;
		const char *bad = NULL;
		char vbuf[8], abuf[8];

		if (!arg || !*arg) { reply(c, "err live: usage: live N [vpid=auto|PID] [apid=auto|PID]"); return; }
		if (open_args(arg, &po, &bad)) { reply(c, "err live: %s: vpid= / apid= take auto, 0 or a PID; audio= pcm or raw", bad); return; }
		{
			char *e, dev[40];
			unsigned long n = strtoul(arg, &e, 10);

			if (!*arg || *e || n > 7) { reply(c, "err live: usage: live N (the tuner, 0..7)"); return; }
			snprintf(dev, sizeof(dev), "/dev/dvb/adapter%lu/demux0", n);
			if (access(dev, F_OK)) { reply(c, "err live: no tuner %lu (%s)", n, dev); return; }
			po.adapter = (int)n;
		}
		if (!po.vpid && !po.apid) {
			reply(c, "err live: no stream: give vpid=auto|PID and/or apid=auto|PID");
			return;
		}
		if (!release_source()) { reply(c, "err live: the source playing does not stop"); return; }
		pthread_mutex_lock(&lock);
		snprintf(path, sizeof(path), "live %d", po.adapter);
		stream_drop();
		po.live = 1;
		po.stream = po.stream2 = 0;
		opts = po;
		st = ST_OPEN;
		pthread_mutex_unlock(&lock);
		reply(c, "ok live %d vpid=%s apid=%s audio=%s", po.adapter, pid_str(po.vpid, vbuf), pid_str(po.apid, abuf),
			po.raw ? "raw" : "pcm");
	} else if (!strcmp(word, "play")) {
		int ok = 0;

		pthread_mutex_lock(&lock);
		if (st == ST_PAUSED) {		/* resume */
			play_pause(0);
			st = ST_PLAYING;
			pthread_mutex_unlock(&lock);
			reply(c, "ok play (resumed)");
			return;
		}
		if (st == ST_OPEN) {
			st = ST_PLAYING;
			ok = 1;
		}
		pthread_mutex_unlock(&lock);
		if (!ok) { reply(c, "err play: no file open (open PATH first) or already playing"); return; }
		play_reset();		/* before the thread: a stop right after this play is not lost */
		info_reset();		/* nothing known of the new source yet */
		{
			pthread_attr_t a;

			ok = !pthread_attr_init(&a);
			if (ok) {
				pthread_attr_setguardsize(&a, 0);	/* the mapping is WORKER_STACK: see start_thread() */
				pthread_attr_setstacksize(&a, WORKER_STACK - 2048);
				pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
				ok = !pthread_create(&th, &a, worker, &opts);
				pthread_attr_destroy(&a);
			}
		}
		if (!ok) {
			pthread_mutex_lock(&lock);
			st = ST_OPEN;
			pthread_mutex_unlock(&lock);
			reply(c, "err play: no thread");
			return;
		}
		/* the PIDs "auto" came to: known once the programme was found (a live PAT can take a few seconds).  Not when
		   the client has asked for something else already: zapping fast, every channel passed would take its seconds */
		for (int i = 0; i < 300 && (play_vpid < 0 || play_apid < 0); i++) {
			struct pollfd more = { .fd = clients[c].fd, .events = POLLIN };
			int going;

			if (clients[c].more || poll(&more, 1, 0) > 0)
				break;

			pthread_mutex_lock(&lock);
			going = st == ST_PLAYING;
			pthread_mutex_unlock(&lock);
			if (!going)
				break;
			usleep(10000);
		}
		if (play_vpid >= 0 && play_apid >= 0)
			reply(c, "ok play vpid=%d apid=%d", play_vpid, play_apid);
		else
			reply(c, "ok play");
	} else if (!strcmp(word, "pause")) {
		/* the picture stays, the sound stops with it; "play" goes on from there, "stop" ends the source */
		int was;

		pthread_mutex_lock(&lock);
		was = st;
		if (st == ST_PLAYING && opts.live) {
			pthread_mutex_unlock(&lock);
			reply(c, "err pause: not on a live source");
			return;
		}
		if (st == ST_PLAYING) {
			play_pause(1);
			st = ST_PAUSED;
		}
		pthread_mutex_unlock(&lock);
		if (was == ST_PLAYING)
			reply(c, "ok pause");
		else if (was == ST_PAUSED)
			reply(c, "ok pause (already paused)");
		else
			reply(c, "err pause: nothing playing");
	} else if (!strcmp(word, "seek")) {
		/* seek [+|-]SECONDS: a file only; the playback goes on from there (from a pause too) */
		int rel, can;
		int64_t ms, pos, target, dur;

		if (!arg || !*arg || parse_secs(arg, &rel, &ms)) {
			reply(c, "err seek: usage: seek SECONDS | seek +SECONDS | seek -SECONDS (e.g. seek 90, seek -10.5)");
			return;
		}
		pthread_mutex_lock(&lock);
		can = (st == ST_PLAYING || st == ST_PAUSED) && !opts.live;
		pthread_mutex_unlock(&lock);
		if (!can) {
			reply(c, "err seek: no file is playing");
			return;
		}
		pos = play_pos_ms();
		if (rel && pos < 0) {
			reply(c, "err seek: the position is not known yet");
			return;
		}
		target = rel ? pos + ms : ms;
		if (target < 0)
			target = 0;
		dur = play_dur_ms();
		if (dur > 0 && target > dur)
			target = dur;
		if (play_seek(target)) {
			reply(c, "err seek: not possible now");
			return;
		}
		pthread_mutex_lock(&lock);
		if (st == ST_PAUSED)
			st = ST_PLAYING;
		pthread_mutex_unlock(&lock);
		reply(c, "ok seek %lld.%03lld", (long long)(target / 1000), (long long)(target % 1000));
	} else if (!strcmp(word, "stop")) {
		int playing = 0;

		pthread_mutex_lock(&lock);
		if (st == ST_PLAYING || st == ST_PAUSED) {
			st = ST_STOPPING;
			playing = 1;
		} else if (st == ST_OPEN && opts.stream) {
			stream_drop();
			st = ST_IDLE;
		}
		pthread_mutex_unlock(&lock);
		if (playing) {
			play_stop();
			reply(c, "ok stop");
		} else {
			reply(c, "ok stop (nothing playing)");
		}
	} else if (!strcmp(word, "help")) {
		static const char *const text[] = {
			"open PATH [vpid=P] [apid=P] [audio=pcm|raw]   a file (TS, M2TS, MP4/MOV, MPEG-PS, MP3, WAV: found by content); -: a stream (TS, MP3, AAC, fMP4) from the descriptor sent with the line (fMP4: a second one for the sound); P: 0 (none), auto, or a PID (decimal or 0x hex)",
			"live N [pmt=P] [vpid=P] [apid=P] [audio=pcm|raw] [reserve=MS]      the stream of tuner N (0..); raw: AC-3 and DTS undecoded to HDMI",
			"play | pause | stop           start or resume, hold the picture, end the source",
			"seek SECONDS | +SECONDS | -SECONDS    go to a time in the file (or step from here), fractions allowed",
			"status | info                 state and file; the video, audio and kernel info of the source",
			"mute [on|off] | volume [N|+[N]|-[N]]   the sound card's switch and level",
		};

		if (arg && *arg) {
			reply(c, "err help: no arguments");
			return;
		}
		for (unsigned i = 0; i < sizeof(text) / sizeof(text[0]) && clients[c].fd >= 0; i++)
			reply(c, "+ %s", text[i]);
		if (clients[c].fd >= 0)
			reply(c, "ok help");
	} else if (!strcmp(word, "info")) {
		/* what is known of the source being played: one "+ info KIND ..." line each, then the ok */
		char l[INFO_LINE];
		int any = 0;

		if (arg && *arg) {
			reply(c, "err info: no arguments");
			return;
		}
		for (int k = 0; k < INFO_KINDS && clients[c].fd >= 0; k++)
			if (info_get(k, l, sizeof(l))) {
				reply(c, "+ info %s", l);
				any = 1;
			}
		if (clients[c].fd >= 0)
			reply(c, "%s", any ? "ok info" : "ok info (none)");
	} else if (!strcmp(word, "mute")) {
		/* mute [on|off]: the sound card's switch (kept across sources and stop); no argument: the state */
		long sw;

		if (arg && *arg && strcmp(arg, "on") && strcmp(arg, "off")) {
			reply(c, "err mute: on or off");
			return;
		}
		if ((arg && *arg && mixer_set("PCM Playback Switch", !strcmp(arg, "off"))) ||
		    mixer_get("PCM Playback Switch", &sw)) {
			reply(c, "err mute: %s", strerror(errno));
			return;
		}
		reply(c, "ok mute %s", sw ? "off" : "on");
	} else if (!strcmp(word, "volume")) {
		/* volume [N | +[N] | -[N]]: the sound card's level 0..100, set or stepped (default step 5, clamped);
		   no argument: the level */
		long v = -1, cur;
		char *end = NULL;

		if (arg && *arg) {
			int rel = *arg == '+' || *arg == '-';

			v = rel && !arg[1] ? 5 : strtol(rel ? arg + 1 : arg, &end, 10);
			if ((end && *end) || v < 0 || v > 100 || (rel && arg[1] && !isdigit((unsigned char)arg[1]))) {
				reply(c, "err volume: 0..100, +N or -N");
				return;
			}
			if (rel) {
				if (mixer_get("PCM Playback Volume", &cur)) {
					reply(c, "err volume: %s", strerror(errno));
					return;
				}
				v = *arg == '+' ? cur + v : cur - v;
				v = v < 0 ? 0 : v > 100 ? 100 : v;
			}
		}
		if ((v >= 0 && mixer_set("PCM Playback Volume", v)) || mixer_get("PCM Playback Volume", &v)) {
			reply(c, "err volume: %s", strerror(errno));
			return;
		}
		reply(c, "ok volume %ld", v);
	} else if (!strcmp(word, "status")) {
		/* ok state=X [pos=S.mmm [dur=S.mmm]] [vpid=N apid=N] file=PATH  (file last: the path may hold spaces) */
		int64_t pos = -1, dur = -1;
		char pids[40] = "", tm[64] = "";

		pthread_mutex_lock(&lock);
		if (st == ST_PLAYING || st == ST_PAUSED) {
			pos = play_pos_ms();
			dur = play_dur_ms();
			if (play_vpid >= 0 && play_apid >= 0)
				snprintf(pids, sizeof(pids), " vpid=%d apid=%d", play_vpid, play_apid);
		}
		if (pos >= 0 && dur > 0)
			snprintf(tm, sizeof(tm), " pos=%lld.%03lld dur=%lld.%03lld", (long long)(pos / 1000),
				 (long long)(pos % 1000), (long long)(dur / 1000), (long long)(dur % 1000));
		else if (pos >= 0)
			snprintf(tm, sizeof(tm), " pos=%lld.%03lld", (long long)(pos / 1000), (long long)(pos % 1000));
		{
			char out[ALIPLAY_LINE_MAX];

			snprintf(out, sizeof(out), "ok state=%s%s%s file=%s", state_name[st], tm, pids,
				 st == ST_IDLE ? "-" : path);
			pthread_mutex_unlock(&lock);	/* before: a failed send drops the client, which takes it */
			reply(c, "%s", out);
		}
	} else {
		reply(c, "err unknown command: %s", word);
	}
}

/* bytes from client c: every complete line is a command */
static void client_data(int c)
{
	struct client *k = &clients[c];
	ssize_t r;

	if (k->fd < 0)
		return;			/* (dropped by send_event() in this round) */
	{
		union { struct cmsghdr h; char space[CMSG_SPACE(2 * sizeof(int))]; } ctl;
		struct iovec io = { k->buf + k->len, sizeof(k->buf) - 1 - k->len };
		struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = &ctl, .msg_controllen = sizeof(ctl) };
		struct cmsghdr *h;

		r = recvmsg(k->fd, &m, MSG_CMSG_CLOEXEC);
		h = r >= 0 ? CMSG_FIRSTHDR(&m) : NULL;
		if (r >= 0 && m.msg_flags & MSG_CTRUNC) {
			/* more than two descriptors: not our protocol, the client goes; those that came are closed */
			if (h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS)
				for (size_t i = 0; CMSG_LEN((i + 1) * sizeof(int)) <= h->cmsg_len; i++) {
					int fd;

					memcpy(&fd, (char *)CMSG_DATA(h) + i * sizeof(int), sizeof(fd));
					close(fd);
				}
			r = 0;
			h = NULL;
		}
		if (h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS &&
		    (h->cmsg_len == CMSG_LEN(sizeof(int)) || h->cmsg_len == CMSG_LEN(2 * sizeof(int)))) {
			int fd[2] = { -1, -1 };

			memcpy(fd, CMSG_DATA(h), h->cmsg_len - CMSG_LEN(0));
			passed_close(c);
			k->passed = fd[0] + 1;
			k->passed2 = fd[1] + 1;
		}
	}

	if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
		return;			/* poll() comes back */
	if (r <= 0) {
		client_drop(c);
		return;
	}
	k->len += (size_t)r;
	while (k->fd >= 0) {		/* (a reply that cannot go drops the client) */
		char *nl = memchr(k->buf, '\n', k->len);
		size_t n;

		if (k->skip) {		/* the tail of a too long line */
			if (!nl) {
				k->len = 0;
				return;
			}
			memmove(k->buf, nl + 1, k->len - (size_t)(nl - k->buf) - 1);
			k->len -= (size_t)(nl - k->buf) + 1;
			k->skip = 0;
			continue;
		}
		if (!nl) {
			if (k->len == sizeof(k->buf) - 1) {	/* no newline in a whole buffer: not our protocol */
				reply(c, "err line too long");
				k->len = 0;
				k->skip = 1;
			}
			return;
		}
		n = (size_t)(nl - k->buf);
		*nl = 0;
		if (n && k->buf[n - 1] == '\r')
			k->buf[n - 1] = 0;
		k->more = k->len > n + 1;
		command(c, k->buf);
		passed_close(c);	/* not taken: they came with another command */
		memmove(k->buf, nl + 1, k->len - n - 1);
		k->len -= n + 1;
	}
}

/* a line to every client (one that cannot take it is dropped) */
static void broadcast(const char *line)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (clients[i].fd >= 0)
			client_send(i, line, strlen(line));
}

/* the events to every client: the source info queued (core/info.c), then the end the worker left */
static void send_event(void)
{
	char line[2 * ALIPLAY_LINE_MAX];
	char inf[INFO_LINE];
	unsigned char drain[16];
	int have;

	while (read(event_pipe[0], drain, sizeof(drain)) > 0)
		;
	if (dump_req) {
		dump_req = 0;
		play_dump_state();
	}
	while (info_event(inf, sizeof(inf))) {
		snprintf(line, sizeof(line), "event info %s\n", inf);
		broadcast(line);
	}
	pthread_mutex_lock(&lock);
	have = event_new;
	event_new = 0;
	snprintf(line, sizeof(line), "%s\n", event);
	pthread_mutex_unlock(&lock);
	if (have)
		broadcast(line);
}

int main(void)
{
	struct sockaddr_un a;
	struct sigaction sa;
	mode_t um;
	int ls;

	/* playback runs ahead of everything else on the box (the threads started below inherit it; Linux nice is per thread, so
	   this must come before the first pthread_create).  Needs root: as another user it fails and the daemon runs at 0. */
	if (setpriority(PRIO_PROCESS, 0, -10) < 0)
		perror("aliplayerd: nice -10");
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);		/* a client that went away: write() fails, no signal */

	if (pipe2(event_pipe, O_CLOEXEC) < 0) { perror("aliplayerd: pipe"); return 1; }
	fcntl(event_pipe[0], F_SETFL, fcntl(event_pipe[0], F_GETFL) | O_NONBLOCK);	/* drained by send_event() */
	fcntl(event_pipe[1], F_SETFL, fcntl(event_pipe[1], F_GETFL) | O_NONBLOCK);	/* (the signal handler) */
	info_set_wake(event_pipe[1]);		/* the playback threads' source info: an event */
	/* kill -USR1: the playback state (play_dump_state); before any playback, so it never ends the daemon */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	static const size_t regions[] = { 252 << 10, 252 << 10, 252 << 10, 252 << 10, 0 };	/* with its table 256 KiB each */

	arena_take("aliplayerd", regions);
	clients = calloc(MAX_CLIENTS, sizeof(*clients));
	if (!clients) { fprintf(stderr, "aliplayerd: out of memory\n"); return 1; }
	for (int i = 0; i < MAX_CLIENTS; i++)
		clients[i].fd = -1;

	ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (ls < 0) { perror("aliplayerd: socket"); return 1; }
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", ALIPLAY_SOCK);
	unlink(ALIPLAY_SOCK);
	um = umask(077);			/* the socket: root only (srwx------) */
	if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0) { perror(ALIPLAY_SOCK); return 1; }
	umask(um);
	if (listen(ls, 4) < 0) { perror("aliplayerd: listen"); return 1; }
	printf("aliplayerd: listening on %s\n", ALIPLAY_SOCK);

	for (;;) {
		struct pollfd pf[2 + MAX_CLIENTS];
		int n = 0, idx[MAX_CLIENTS];

		pf[n].fd = ls; pf[n].events = POLLIN; n++;
		pf[n].fd = event_pipe[0]; pf[n].events = POLLIN; n++;
		for (int i = 0; i < MAX_CLIENTS; i++)
			if (clients[i].fd >= 0) {
				idx[n - 2] = i;
				pf[n].fd = clients[i].fd;
				pf[n].events = POLLIN;
				n++;
			}
		if (poll(pf, (nfds_t)n, -1) < 0) {
			if (errno == EINTR)
				continue;
			perror("aliplayerd: poll");
			break;
		}
		if (pf[0].revents & POLLIN) {
			int fd = accept4(ls, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

			if (fd >= 0) {
				int slot = -1;

				for (int i = 0; i < MAX_CLIENTS; i++)
					if (clients[i].fd < 0) { slot = i; break; }
				if (slot < 0) {
					const char *m = "err too many clients\n";

					if (send(fd, m, strlen(m), MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
						/* it goes away anyway */
					}
					close(fd);
				} else {
					clients[slot].fd = fd;
					clients[slot].len = 0;
					clients[slot].skip = 0;
					clients[slot].passed = clients[slot].passed2 = 0;
				}
			}
		}
		if (pf[1].revents & POLLIN)
			send_event();
		for (int k = 2; k < n; k++)
			if (pf[k].revents & (POLLIN | POLLHUP | POLLERR))
				client_data(idx[k - 2]);
	}
	unlink(ALIPLAY_SOCK);
	return 1;
}
