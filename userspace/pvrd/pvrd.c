/*
 * pvrd.c - the DVB recorder daemon: the control socket, the commands, the event queue and the main loop.  It records
 * the PIDs asked for from dvr0 to a file and buffers them in RAM (rec.c).  It does not tune (the frontend is set up
 * by the application) and it decodes nothing.  Protocol: proto.h.
 *
 * Usage: pvrd [-S SOCKET] [-T FILE [-R KBPS]]           (-T: read FILE instead of dvr0, -R: at KBPS kilobits/s)
 *        pvrd -DPVRD_TEST build adds: [-D KBPS]          (-D: a slow disk, about KBPS kilobits/s; host tests only)
 * Single thread for the control, plus the reader and writer threads of the recording.  No fork: the program runs
 * in the foreground (initd or the shell starts it).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "ctl.h"
#include "fmt.h"
#include "pvrd.h"
#include "rec.h"
#include "ts.h"
#include "../common/arena_use.h"

#define EV_SLOTS	16
#define EV_TEXT		320			/* longest event text, with the NUL */

static const char *sock_path = PVRD_SOCK;
static volatile sig_atomic_t quit_req;
static unsigned stop_uid;			/* the connection whose "stop" waits for the end (0: none) */

/* ---- events: posted by any thread, sent by the main loop ------------------- */

static pthread_mutex_t evmu = PTHREAD_MUTEX_INITIALIZER;
static char evq[EV_SLOTS][EV_TEXT];
static unsigned evn, ev_lost;
static int evpipe[2] = { -1, -1 };

void ev_init(void)
{
	if (pipe2(evpipe, O_NONBLOCK | O_CLOEXEC))
		evpipe[0] = evpipe[1] = -1;
}

int ev_fd(void)
{
	return evpipe[0];
}

void ev_wake(void)
{
	char c = 'e';

	if (evpipe[1] >= 0 && write(evpipe[1], &c, 1) < 0)
		return;				/* full: the loop wakes up anyway */
}

void ev_post(const char *fmt, ...)
{
	char t[EV_TEXT];
	va_list ap;

	va_start(ap, fmt);
	vfmt(t, sizeof(t), fmt, ap);
	va_end(ap);
	pthread_mutex_lock(&evmu);
	if (evn < EV_SLOTS)
		memcpy(evq[evn++], t, sizeof(t));
	else
		ev_lost++;
	pthread_mutex_unlock(&evmu);
	ev_wake();
}

void ev_flush(void)
{
	char c[32], t[EV_TEXT];
	unsigned lost;

	if (evpipe[0] >= 0)
		while (read(evpipe[0], c, sizeof(c)) > 0)
			;
	for (;;) {
		pthread_mutex_lock(&evmu);
		if (!evn) {
			pthread_mutex_unlock(&evmu);
			break;
		}
		memcpy(t, evq[0], sizeof(t));
		memmove(evq[0], evq[1], (evn - 1) * sizeof(evq[0]));
		evn--;
		lost = ev_lost;
		ev_lost = 0;
		pthread_mutex_unlock(&evmu);
		if (lost)
			ctl_event("error events lost (queue full)");
		ctl_event("%s", t);
	}
}

/* ---- parsing ---------------------------------------------------------------- */

/* words separated by spaces, in place; returns the count, -1 when there are more than max */
static int split(char *s, char **argv, int max)
{
	int n = 0;

	while (*s) {
		if (*s == ' ') {
			*s++ = 0;
			continue;
		}
		if (n == max)
			return -1;
		if (*s == '"') {		/* a word with blanks in it (a file name) */
			argv[n++] = ++s;
			while (*s && *s != '"')
				s++;
			if (!*s)
				return -2;
			*s++ = 0;
			if (*s && *s != ' ')	/* the closing quote ends the word */
				return -2;
			continue;
		}
		argv[n++] = s;
		while (*s && *s != ' ')
			s++;
	}
	return n;
}

/* decimal or 0x hex, no sign, no octal */
static int parse_num(const char *s, unsigned long *v)
{
	int hex = s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
	const char *d = hex ? s + 2 : s;
	char *e;

	if (!*d || (!hex && (*d < '0' || *d > '9')))
		return -1;
	errno = 0;
	*v = strtoul(d, &e, hex ? 16 : 10);
	if (*e || errno || *v > 0x7FFFFFFFUL)
		return -1;
	return 0;
}

static int parse_pid(const char *s, unsigned *pid)
{
	unsigned long v;

	if (parse_num(s, &v) || v >= TS_NULL_PID)
		return -1;
	*pid = (unsigned)v;
	return 0;
}

/* limit=Ns: seconds.  limit=N[K|M|G] or limit=N: bytes, rounded down to whole packets */
static int parse_limit(const char *s, uint64_t *bytes, unsigned *secs)
{
	size_t n = strlen(s);
	char t[24];
	unsigned long v, mul = 1;

	if (!n || n >= sizeof(t))
		return -1;
	if (s[n - 1] == 's' || s[n - 1] == 'S') {
		memcpy(t, s, n - 1);
		t[n - 1] = 0;
		if (parse_num(t, &v) || !v || v > 7UL * 86400UL)
			return -1;
		*secs = (unsigned)v;
		return 0;
	}
	switch (s[n - 1]) {
	case 'k': case 'K': mul = 1UL << 10; break;
	case 'm': case 'M': mul = 1UL << 20; break;
	case 'g': case 'G': mul = 1UL << 30; break;
	default: break;
	}
	memcpy(t, s, n);
	if (mul != 1)
		t[n - 1] = 0;
	if (parse_num(t, &v) || !v || v > 0x7FFFFFFFUL)
		return -1;
	*bytes = (uint64_t)v * mul / TS_PKT * TS_PKT;
	return *bytes ? 0 : -1;
}

/* FILE: an absolute path without control characters or " (UTF-8 and blanks are fine: it is shown in events) */
static int valid_file(const char *s)
{
	size_t i, n = strlen(s);

	if (s[0] != '/' || n < 2 || n > 199 || s[n - 1] == '/')
		return 0;
	for (i = 0; i < n; i++)
		if ((unsigned char)s[i] < 0x20 || s[i] == 0x7F || s[i] == '"')
			return 0;
	for (i = 0; i + 2 < n; i++)	/* no ".." on the way */
		if (s[i] == '/' && s[i + 1] == '.' && s[i + 2] == '.' && (i + 3 == n || s[i + 3] == '/'))
			return 0;
	return 1;
}

/* ---- commands ----------------------------------------------------------------- */

static void cmd_record(struct ctl_client *k, int argc, char **argv)
{
	struct rec_req rq;
	char err[160], *p;
#ifdef PVRD_TEST
	unsigned long v;
#endif
	int i;

	if (argc < 3) {
		ctl_end(k, "err record: usage: record FILE PID[,PID...] [cache=KB] [limit=N[s|K|M|G]] [pmt=PID]");
		return;
	}
	if (rec_running()) {
		ctl_end(k, "err busy: a recording is running (stop it first)");
		return;
	}
	if (!valid_file(argv[1])) {
		ctl_end(k, "err record: FILE must be an absolute path of at most 199 bytes, no control characters");
		return;
	}
	memset(&rq, 0, sizeof(rq));
	rq.file = argv[1];
	for (p = argv[2];;) {			/* PID list: a comma separated copy of the word, cut in place */
		char *c = strchr(p, ',');
		unsigned pid, j;

		if (c)
			*c = 0;
		if (parse_pid(p, &pid) || !pid) {
			ctl_end(k, "err record: bad PID \"%s\" (0x0001..0x1FFE; PAT is added by pvrd)", p);
			return;
		}
		for (j = 0; j < rq.npids; j++)
			if (rq.pids[j] == pid)
				break;
		if (j == rq.npids) {
			if (rq.npids == REC_PIDS_USER) {
				ctl_end(k, "err record: too many PIDs (max %d)", REC_PIDS_USER);
				return;
			}
			rq.pids[rq.npids++] = (uint16_t)pid;
		}
		if (!c)
			break;
		p = c + 1;
	}
	for (i = 3; i < argc; i++) {
#ifdef PVRD_TEST
		if (!strncmp(argv[i], "cache=", 6)) {
			if (parse_num(argv[i] + 6, &v) || v < REC_CACHE_MIN_KB || v > REC_CACHE_MAX_KB) {
				ctl_end(k, "err record: cache=KB must be %d..%d", REC_CACHE_MIN_KB, REC_CACHE_MAX_KB);
				return;
			}
			rq.cache_kb = (unsigned)v;
		} else
#endif
		if (!strncmp(argv[i], "limit=", 6)) {
			if (parse_limit(argv[i] + 6, &rq.limit_bytes, &rq.limit_sec)) {
				ctl_end(k, "err record: bad limit (Ns, or N[K|M|G] bytes)");
				return;
			}
		} else if (!strncmp(argv[i], "pmt=", 4)) {
			unsigned pid;

			if (parse_pid(argv[i] + 4, &pid) || !pid) {
				ctl_end(k, "err record: bad pmt=PID");
				return;
			}
			rq.pmt = (uint16_t)pid;
		} else {
			ctl_end(k, "err record: unknown option %s", argv[i]);
			return;
		}
	}
	if (rec_start(&rq, err, sizeof(err))) {
		ctl_end(k, "err record: %s", err);
		return;
	}
	ctl_end(k, "ok record %s", rq.file);
}

static void cmd_stop(struct ctl_client *k)
{
	if (!rec_running()) {
		ctl_end(k, "err stop: not recording");
		return;
	}
	if (stop_uid) {
		ctl_end(k, "err stop: a stop is already waiting");
		return;
	}
	rec_request_stop(REC_STOP_USER);
	stop_uid = k->uid;
	k->wait = 1;				/* the final line comes when the file is complete */
}

static void cmd_pid(struct ctl_client *k, int argc, char **argv, int add)
{
	unsigned pid;
	char err[120];

	if (argc != 2 || parse_pid(argv[1], &pid)) {
		ctl_end(k, "err %s: usage: %s PID (0x0000..0x1FFE)", argv[0], argv[0]);
		return;
	}
	if (add ? rec_add_pid(pid, err, sizeof(err)) : rec_del_pid(pid, err, sizeof(err))) {
		ctl_end(k, "err %s: %s", argv[0], err);
		return;
	}
	ctl_end(k, "ok %s 0x%04x", argv[0], pid);
}

static void cmd_events(struct ctl_client *k, int argc, char **argv)
{
	if (argc == 1 || (argc == 2 && !strcmp(argv[1], "on"))) {
		k->events = 1;
		ctl_end(k, "ok stream events");
	} else if (argc == 2 && !strcmp(argv[1], "off")) {
		k->events = 0;
		ctl_end(k, "ok events off");
	} else {
		ctl_end(k, "err events: usage: events [on|off]");
	}
}

static void cmd_help(struct ctl_client *k)
{
	static const char *const text[] = {
		"record FILE PID[,PID...] [cache=KB] [limit=N[s|K|M|G]] [pmt=PID]   start a recording",
		"stop                 end the recording (the cache is written first)",
		"status               state, bytes, cache, drops, rates",
		"add_pid PID          record one more PID   |   del_pid PID   (PAT, PMT, PCR stay)",
		"events [on|off]      asynchronous events on this connection",
		"help",
	};
	unsigned i;

	for (i = 0; i < sizeof(text) / sizeof(text[0]); i++)
		ctl_line(k, "%s", text[i]);
	ctl_end(k, "ok help");
}

void ctl_command(struct ctl_client *k, char *line)
{
	char *argv[16];
	int argc = split(line, argv, 16);

	if (argc < 0) {
		ctl_end(k, argc == -2 ? "err unterminated \"" : "err too many arguments");
		return;
	}
	if (argc == 0) {
		ctl_end(k, "err empty");
		return;
	}
	if (!strcmp(argv[0], "record")) {
		cmd_record(k, argc, argv);
	} else if (!strcmp(argv[0], "stop") || !strcmp(argv[0], "status") || !strcmp(argv[0], "help")) {
		if (argc != 1) {
			ctl_end(k, "err %s: no arguments", argv[0]);
			return;
		}
		if (!strcmp(argv[0], "stop"))
			cmd_stop(k);
		else if (!strcmp(argv[0], "status"))
			rec_status(k);
		else
			cmd_help(k);
	} else if (!strcmp(argv[0], "add_pid") || !strcmp(argv[0], "del_pid")) {
		cmd_pid(k, argc, argv, argv[0][0] == 'a');
	} else if (!strcmp(argv[0], "events")) {
		cmd_events(k, argc, argv);
	} else {
		ctl_end(k, "err unknown command: %s", argv[0]);
	}
}

/* the recording has ended: its event, and the reply to the "stop" that waited for it */
static void on_finished(void)
{
	const struct rec_sum *s = rec_last();
	struct ctl_client *k;

	ev_post("record_stopped %s bytes=%llu sec=%u drops=%llu reason=%s", s->file, (unsigned long long)s->bytes,
		s->sec, (unsigned long long)s->drops, rec_reason_name(s->reason));
	if (!stop_uid)
		return;
	k = ctl_find(stop_uid);
	stop_uid = 0;
	if (k) {
		if (s->err)
			ctl_end(k, "err stop: write error: %s; bytes=%llu sec=%u drops=%llu", strerror(s->err),
				(unsigned long long)s->bytes, s->sec, (unsigned long long)s->drops);
		else
			ctl_end(k, "ok stop bytes=%llu sec=%u drops=%llu", (unsigned long long)s->bytes, s->sec,
				(unsigned long long)s->drops);
		ctl_resume(k);
	}
}

static uint64_t mono_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static void on_signal(int sig)
{
	(void)sig;
	quit_req = 1;
}

int main(int argc, char **argv)
{
	/* two chunks of the recording (rec_reserve), and the rest: stacks of 16 KiB, small things */
	static const size_t regions[] = { 192 << 10, 192 << 10, 124 << 10, 0 };

	arena_take("pvrd", regions);
	struct sigaction sa;
	uint64_t next_sec;
	int ls, opt;
#ifdef PVRD_TEST		/* the options exist for the host tests only: S socket, T test source, R its rate, D slow disk */
	const char *test_src = NULL;
	unsigned rate = 0;
	const char *opts = "S:T:R:D:h";
#endif

#ifdef PVRD_TEST
	while ((opt = getopt(argc, argv, opts)) != -1) {
		unsigned long v;

		switch (opt) {
		case 'S':
			sock_path = optarg;
			break;
		case 'T':
			test_src = optarg;
			break;
		case 'R':
			if (parse_num(optarg, &v) || !v) {
				say("pvrd: -R KBPS: bad rate");
				return 2;
			}
			rate = (unsigned)v;
			break;
		case 'D':
			if (parse_num(optarg, &v) || !v) {
				say("pvrd: -D KBPS: bad rate");
				return 2;
			}
			rec_set_disk((unsigned)v);
			break;
		default:
			say("usage: pvrd [-S SOCKET] [-T FILE [-R KBPS]] [-D KBPS]");
			return 2;
		}
	}
	if (rate && !test_src) {
		say("pvrd: -R needs -T");
		return 2;
	}
	rec_set_test(test_src, rate);
#else
	(void)argv;
	if (argc > 1) {
		say("usage: pvrd (no arguments)");
		return 2;
	}
#endif
	signal(SIGPIPE, SIG_IGN);
	signal(SIGXFSZ, SIG_IGN);		/* a full file limit is an EFBIG from write(), not a kill */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;		/* no SA_RESTART: poll() returns, the loop sees quit_req */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	ev_init();
	if (evpipe[0] < 0) {
		say("pvrd: pipe: %s", strerror(errno));
		return 1;
	}
	rec_reserve();		/* while memory is in one piece */
	ls = ctl_open(sock_path);
	if (ls < 0) {
		say("pvrd: %s: %s", sock_path, strerror(errno));
		return 1;
	}
#ifdef PVRD_TEST
	say("pvrd: %s%s%s", sock_path, test_src ? ", test source " : "", test_src ? test_src : "");
#else
	say("pvrd: %s", sock_path);
#endif
	next_sec = mono_ns() + 1000000000ULL;
	while (!(quit_req && !rec_running())) {
		struct pollfd p[2 + PVRD_CLIENTS];
		int n, k;

		if (quit_req && !rec_stopping())
			rec_request_stop(REC_STOP_USER);
		p[0].fd = ls;
		p[0].events = POLLIN;
		p[0].revents = 0;
		p[1].fd = ev_fd();
		p[1].events = POLLIN;
		p[1].revents = 0;
		n = 2 + ctl_pollfds(p + 2);
		k = poll(p, (nfds_t)n, 200);
		if (k < 0 && errno != EINTR) {
			say("pvrd: poll: %s", strerror(errno));
			break;
		}
		if (k > 0 && (p[0].revents & POLLIN))
			ctl_accept(ls);
		if (k > 0)
			ctl_input(p + 2, n - 2);
		if (rec_tick()) {
			on_finished();
			arena_report();
		}
		if (mono_ns() >= next_sec) {
			rec_second();
			next_sec = mono_ns() + 1000000000ULL;
		}
		ev_flush();
	}
	for (opt = 0; opt < PVRD_CLIENTS; opt++)
		if (ctl_cl[opt].fd >= 0)
			ctl_drop(&ctl_cl[opt]);
	close(ls);
	unlink(sock_path);
	return 0;
}
