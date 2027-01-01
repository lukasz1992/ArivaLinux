/*
 * rec.c - the recording engine.  Data path: dvr0 (or the test file) -> reader thread -> chunks in RAM -> writer
 * thread -> file.  The reader never waits for the disk: it moves whole packets into chunks of 188 KiB (1024 packets).
 * When the cache is at its limit, the chunk the reader has just filled is dropped (the newest data goes, the drop is
 * counted) and reading goes on, so the driver's dvr buffer (188 KiB) is always emptied in time.  A dropped chunk
 * shows in the file as a continuity gap.
 *
 * Threads: the main thread (rec_start, rec_tick, rec_second, rec_status, ... are called from the control loop), the
 * reader and the writer.  The state they share is under mu; the writer sleeps on cv.  Chunks are malloc()ed one by one
 * (no MMU: a big block may not be there, a 188 KiB one usually is); at most POOL_KEEP empty ones are kept.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dvb/dmx.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "../common/tskey.h"
#include "ctl.h"
#include "fmt.h"
#include "pvrd.h"
#include "rec.h"
#include "ts.h"

#define DVB_DVR		"/dev/dvb/adapter0/dvr0"
#define DVB_DEMUX	"/dev/dvb/adapter0/demux0"
#define CHUNK_BYTES	(TS_PKT * 1024)		/* 188 KiB, whole packets: the size of the driver's dvr buffer */
#define QMAX		64			/* queued chunks at most (the cache limit allows 44) */
#define POOL_KEEP	2			/* empty chunks kept between recordings */
#define POOL_MAX	48			/* during one: REC_CACHE_MAX_KB in chunks, and some over */
#define TAKE_MAX	(4u << 20)		/* the most a recording takes for its cache ... */
#define HINT_SPAN	(4u << 20)		/* see writer_main(): how far back the pages are dropped */
#define MEM_LEFT	(3u << 20)		/* ... and what it leaves to the rest of the system */
#define BIG_LEFT	4u			/* free 512 KiB blocks below which it takes no more: a program
						 * to be started needs one in one piece (no MMU) */
#define LEARN_MAX	32			/* PIDs learned from PAT/PMT, not yet given a filter */
#define PMT_MAX		8			/* programs taken from the PAT */
#define GATE_NS		5000000000ULL		/* no PAT/PMT within 5 s: record from the first packet anyway */
#define READ_MS		100			/* poll slice: the reader looks at the stop request this often */
#define MIN_CACHE	(2u * CHUNK_BYTES)
#define STACK_BYTES	(16u * 1024u)		/* no MMU: small stacks; the threads need a few hundred bytes */

struct chunk {
	uint32_t len;				/* bytes to write */
	uint32_t done;				/* bytes written (a write that failed midway) */
	uint8_t data[CHUNK_BYTES];
};

struct flt {
	unsigned pid;
	int fd;					/* the demux0 filter; -1 in test mode */
	int pinned;				/* PAT, PMT or PCR: cannot be removed */
};

struct rd {				/* the reader's own state, one recording */
	int src;
	int test;
	unsigned rate_kbps;
	struct chunk *cur;			/* the chunk being filled */
	uint32_t fill;
	uint64_t in;				/* bytes kept, for the limit */
	uint64_t src_total;			/* bytes read from the source, for -R */
	uint64_t t0;
	int gate, pat_seen, lvl_armed[3];
	struct tskey key;			/* the file begins with a key frame */
	unsigned npat;
	uint16_t pat_pmt[PMT_MAX];
	uint16_t pmt_user;
	uint8_t pmt_seen[TS_PIDS / 8];
	uint8_t keep[TS_PIDS / 8];		/* copy of keep[] taken at each loop */
	uint8_t cc[TS_PIDS];
};

struct cnt {				/* per read, added to the shared counters */
	uint64_t sync, ccerr, cclost;
};

/* shared with the threads: under mu */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static struct chunk *queue[QMAX];
static unsigned qhead, qlen;
static struct chunk *pool[POOL_MAX];
static unsigned npool;
static uint64_t cache_bytes, cache_max;		/* bytes queued or being written; the limit (take_cache) */
static int stop_req, stop_reason, reader_done, writer_done, ioerr;
static uint64_t c_in, c_written, c_drop, c_cc_err, c_cc_lost, c_overflow, c_sync;
static uint8_t keep[TS_PIDS / 8];		/* the PIDs the test source passes (and the PIDs of the filters) */
static uint16_t learn[LEARN_MAX];
static unsigned nlearn;
static uint64_t limit_bytes;			/* set before the threads start */

/* main thread only */
static const char *test_src;
static unsigned test_rate;
#ifdef PVRD_TEST
static unsigned disk_kbps;			/* -D: a slow disk, test builds only */
#endif
static unsigned cache_cfg_kb = REC_CACHE_DEF_KB;
static int running, have_rd, have_wr;
static char cur_file[200];
static int file_fd = -1;
static pthread_t th_rd, th_wr;
static struct rd *rdp;
static struct flt flts[REC_PIDS_MAX];
static unsigned nflt;
static uint64_t t_start, t_end;
static unsigned limit_sec;
static struct rec_sum last;
static uint64_t mon_in, mon_wr;
static unsigned in_kbps, wr_kbps, mem_avail_kb, slow_secs;
static uint64_t slow_ev_ns;

static const unsigned lvl_on[3] = { 50, 75, 90 }, lvl_off[3] = { 40, 65, 80 };
static const char *const reason_name[] = { "?", "stop", "limit", "eof", "error" };

static void lock(void) { pthread_mutex_lock(&mu); }
static void unlock(void) { pthread_mutex_unlock(&mu); }

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static void sleep_ns(uint64_t ns)
{
	struct timespec t;

	t.tv_sec = (time_t)(ns / 1000000000ULL);
	t.tv_nsec = (long)(ns % 1000000000ULL);
	nanosleep(&t, NULL);
}

static int bit_get(const uint8_t *b, unsigned pid)
{
	return (b[pid >> 3] >> (pid & 7)) & 1;
}

static void bit_set(uint8_t *b, unsigned pid, int on)
{
	if (on)
		b[pid >> 3] |= (uint8_t)(1u << (pid & 7));
	else
		b[pid >> 3] &= (uint8_t)~(1u << (pid & 7));
}

/* ---- chunks ---------------------------------------------------------------- */

/* at the start: the chunks a recording cannot do without, while memory is in one piece (they stay) */
void rec_reserve(void)
{
	while (npool < POOL_KEEP && (pool[npool] = malloc(sizeof(*pool[0]))))
		npool++;
}

static struct chunk *take_chunk(void)
{
	struct chunk *c = NULL;

	lock();
	if (npool)
		c = pool[--npool];
	unlock();
	if (!c)
		c = malloc(sizeof(*c));
	return c;
}

static void put_chunk(struct chunk *c)
{
	if (!c)
		return;
	lock();
	if (npool < POOL_MAX) {
		pool[npool++] = c;
		c = NULL;
	}
	unlock();
	free(c);
}

/* after a recording: back to the ones that stay */
static void trim_pool(void)
{
	while (npool > POOL_KEEP)
		free(pool[--npool]);
}

/* a disk failure ends the recording at once, by itself: the writer drops the cache, the reader stops, and the
   recording finishes with reason=error (the main thread joins both) */
static void fail_stop(void)
{
	if (!stop_req) {
		stop_req = 1;
		stop_reason = REC_STOP_ERROR;
	}
	pthread_cond_broadcast(&cv);
}

/* the disk failed: what is in the cache is lost (counted as drops).  Called with the lock held. */
static void drop_queue(void)
{
	while (qlen) {
		struct chunk *x = queue[qhead];

		queue[qhead] = NULL;
		qhead = (qhead + 1) % QMAX;
		qlen--;
		cache_bytes -= x->len;
		c_drop += (x->len + TS_PKT - 1) / TS_PKT;
		free(x);
	}
}

/* the first error of a kind is an event */
static void set_ioerr(int e, const char *what, const char *name)
{
	int first;

	lock();
	first = !ioerr;
	ioerr = e;
	fail_stop();
	unlock();
	if (first)
		ev_post("error %s %s: %s", what, name, strerror(e));
}

/* ---- the reader: source -> packets -> chunks ----------------------------------- */

static void learn_pid(struct rd *r, unsigned pid)
{
	if (pid == TS_PAT_PID || pid >= TS_NULL_PID || bit_get(r->keep, pid))
		return;
	bit_set(r->keep, pid, 1);
	lock();
	bit_set(keep, pid, 1);
	if (nlearn < LEARN_MAX)
		learn[nlearn++] = (uint16_t)pid;
	unlock();
}

static void learn_pat(struct rd *r, const uint8_t *p)
{
	uint16_t pmt[PMT_MAX];
	int i, n = ts_pat(p, pmt, PMT_MAX);

	if (n < 0)
		return;
	r->pat_seen = 1;
	r->npat = (unsigned)n;
	for (i = 0; i < n; i++) {
		r->pat_pmt[i] = pmt[i];
		learn_pid(r, pmt[i]);
	}
}

static void learn_pmt(struct rd *r, const uint8_t *p, unsigned pid)
{
	uint16_t pcr = TS_NULL_PID;

	if (!ts_pmt(p, &pcr))
		return;
	bit_set(r->pmt_seen, pid, 1);
	if (pcr != TS_NULL_PID && pcr != TS_PAT_PID)
		learn_pid(r, pcr);
}

static int is_pmt(const struct rd *r, unsigned pid)
{
	unsigned i;

	if (pid == r->pmt_user)
		return 1;
	for (i = 0; i < r->npat; i++)
		if (r->pat_pmt[i] == pid)
			return 1;
	return 0;
}

/* the gate: the recording starts with the packet that completes the first PAT and the PMTs it lists, so the file
 * begins with tables; without them after GATE_NS it starts anyway */
static int gate_open(struct rd *r)
{
	unsigned i;
	int all = r->pat_seen;

	for (i = 0; all && i < r->npat; i++)
		all = bit_get(r->pmt_seen, r->pat_pmt[i]);
	if (!all && now_ns() - r->t0 < GATE_NS)
		return 0;
	r->gate = 1;
	if (!all)
		ev_post("error no PAT/PMT within 5 s: recording from the first packet");
	return 1;
}

/* the packets of b[0..n): the test filter, the tables, the gate, the CC check; the kept ones are moved to the front.
 * Returns the bytes kept. */
static uint32_t process(struct rd *r, uint8_t *b, uint32_t n, struct cnt *c)
{
	uint32_t i, o = 0;

	for (i = 0; i + TS_PKT <= n; i += TS_PKT) {
		uint8_t *p = b + i;
		unsigned pid, lost;

		if (p[0] != 0x47) {			/* out of step: the packet is not ours */
			c->sync++;
			continue;
		}
		pid = ts_pid(p);
		if (r->test && !bit_get(r->keep, pid))
			continue;
		if (pid == TS_PAT_PID) {
			if (ts_pusi(p))
				learn_pat(r, p);
		} else if (ts_pusi(p) && is_pmt(r, pid)) {
			learn_pmt(r, p, pid);
		}
		if (!r->gate && !gate_open(r)) {
			if (pid == TS_PAT_PID || is_pmt(r, pid))
				tskey_pass(&r->key, p);	/* the tables only: nothing of the file yet */
			continue;
		}
		if (!tskey_pass(&r->key, p))
			continue;
		lost = ts_cc_check(r->cc, p);
		if (lost) {
			c->ccerr++;
			c->cclost += lost;
		}
		if (o != i)
			memmove(b + o, p, TS_PKT);
		o += TS_PKT;
	}
	return o;
}

/* one read of whole packets: the count, 0 at the end of the source, -1 with errno */
static ssize_t rd_read(int fd, uint8_t *dst, size_t want)
{
	size_t got = 0;

	for (;;) {
		ssize_t n = read(fd, dst + got, want - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN && got) {	/* a FIFO ended in the middle of a packet: wait for the rest */
			struct pollfd p = { fd, POLLIN, 0 };

			poll(&p, 1, READ_MS);
			continue;
		}
		if (n < 0)
			return got ? (ssize_t)got : -1;
		if (n == 0)
			return (ssize_t)got;
		got += (size_t)n;
		if (got % TS_PKT == 0)
			return (ssize_t)got;
	}
}

/* the chunk is full (final: the end of the recording, the rest goes in whatever the limit) */
static void chunk_push(struct rd *r, int final)
{
	struct chunk *nb = NULL;
	uint32_t n = r->fill;
	unsigned pct = 0, i;

	if (!final) {
		int full;

		lock();
		full = cache_bytes + n > cache_max;
		if (full)
			c_drop += n / TS_PKT;
		unlock();
		if (full) {			/* at the limit: the newest chunk goes, the reader keeps its buffer */
			r->fill = 0;
			return;
		}
		nb = take_chunk();
		if (!nb) {
			lock();
			c_drop += n / TS_PKT;
			unlock();
			ev_post("error out of memory: %u KB of TS dropped", (unsigned)(n / 1024));
			r->fill = 0;
			return;
		}
	}
	lock();
	r->cur->len = n;
	r->cur->done = 0;
	queue[(qhead + qlen) % QMAX] = r->cur;
	qlen++;
	cache_bytes += n;
	pct = (unsigned)(cache_bytes * 100 / cache_max);
	pthread_cond_broadcast(&cv);
	unlock();
	for (i = 0; i < 3; i++) {
		if (pct >= lvl_on[i] && r->lvl_armed[i]) {
			r->lvl_armed[i] = 0;
			ev_post("cache level=%u", pct);
		} else if (pct < lvl_off[i]) {
			r->lvl_armed[i] = 1;
		}
	}
	r->cur = nb;
	r->fill = 0;
}

/* -R: the source is read at about rate_kbps; waits in slices of 50 ms, so that a stop request is seen at once */
static void throttle(struct rd *r)
{
	uint64_t due = r->src_total * 8000000ULL / r->rate_kbps;	/* bytes * 8 bits / (kbps * 1000) s */

	for (;;) {
		uint64_t el = now_ns() - r->t0, d;
		int stopping;

		if (due <= el)
			return;
		d = due - el;
		sleep_ns(d > 50000000ULL ? 50000000ULL : d);
		lock();
		stopping = stop_req;
		unlock();
		if (stopping)
			return;
	}
}

static void *reader_main(void *arg)
{
	struct rd *r = arg;
	int reason = 0;

	for (;;) {
		struct pollfd pf;
		struct cnt c;
		uint64_t want;
		ssize_t got;
		uint32_t kept;
		int k, stopping;

		lock();
		stopping = stop_req;
		memcpy(r->keep, keep, sizeof(r->keep));
		unlock();
		if (stopping)
			break;
		if (limit_bytes && r->in >= limit_bytes) {
			reason = REC_STOP_LIMIT;
			break;
		}
		want = CHUNK_BYTES - r->fill;
		if (limit_bytes && limit_bytes - r->in < want)
			want = limit_bytes - r->in;
		if (r->rate_kbps && want > 64 * TS_PKT)	/* -R: small reads, so the rate is kept packet by packet */
			want = 64 * TS_PKT;
		pf.fd = r->src;
		pf.events = POLLIN;
		pf.revents = 0;
		k = poll(&pf, 1, READ_MS);
		if (k < 0 && errno != EINTR) {
			set_ioerr(errno, "poll", r->test ? "test source" : DVB_DVR);
			reason = REC_STOP_ERROR;
			break;
		}
		if (k <= 0)
			continue;
		got = rd_read(r->src, r->cur->data + r->fill, (size_t)want);
		if (got < 0) {
			if (errno == EAGAIN)
				continue;
			if (errno == EOVERFLOW) {	/* the demux buffer was full: the driver dropped it all */
				lock();
				c_overflow++;
				unlock();
				ev_post("error dvr0 overflow: TS data lost (the reader was late)");
				continue;
			}
			set_ioerr(errno, "read", r->test ? "test source" : DVB_DVR);
			reason = REC_STOP_ERROR;
			break;
		}
		if (got == 0) {
			reason = REC_STOP_EOF;
			break;
		}
		r->src_total += (uint64_t)got;
		memset(&c, 0, sizeof(c));
		kept = process(r, r->cur->data + r->fill, (uint32_t)got, &c);
		r->fill += kept;
		r->in += kept;
		lock();
		c_in += kept;
		c_sync += c.sync;
		c_cc_err += c.ccerr;
		c_cc_lost += c.cclost;
		unlock();
		if (r->fill == CHUNK_BYTES)
			chunk_push(r, 0);
		if (r->rate_kbps)
			throttle(r);
	}
	lock();
	if (reason && !stop_req) {
		stop_req = 1;
		stop_reason = reason;
	}
	unlock();
	if (r->fill)
		chunk_push(r, 1);
	else
		put_chunk(r->cur);
	r->cur = NULL;
	close(r->src);
	lock();
	reader_done = 1;
	pthread_cond_broadcast(&cv);
	unlock();
	return NULL;
}

/* ---- the writer: chunks -> file ----------------------------------------------- */

static int write_all(int fd, const uint8_t *p, size_t n, size_t *put)
{
	*put = 0;
	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (w == 0)
			return EIO;
		p += w;
		n -= (size_t)w;
		*put += (size_t)w;
	}
	return 0;
}

static void *writer_main(void *arg)
{
	uint64_t pos = 0;

	(void)arg;
	for (;;) {
		struct chunk *c;
		uint32_t len;
		size_t put = 0;
		int e;

		lock();
		while (!qlen && !reader_done)
			pthread_cond_wait(&cv, &mu);
		if (!qlen) {
			unlock();
			break;
		}
		c = queue[qhead];
		queue[qhead] = NULL;
		qhead = (qhead + 1) % QMAX;
		qlen--;
		unlock();

		e = write_all(file_fd, c->data + c->done, c->len - c->done, &put);
		len = c->len;
		lock();
		c->done += (uint32_t)put;
		c_written += put;
		if (!e) {
			cache_bytes -= len;
			pthread_cond_broadcast(&cv);
			unlock();
		} else {				/* the disk failed (or is gone): the recording ends now, the cache is lost */
			int first = !ioerr;

			ioerr = e;
			cache_bytes -= c->len;
			c_drop += (c->len - c->done + TS_PKT - 1) / TS_PKT;
			drop_queue();
			fail_stop();
			unlock();
			put_chunk(c);
			if (first)
				ev_post("error write %s: %s", cur_file, strerror(e));
			break;
		}
#ifdef PVRD_TEST
		if (disk_kbps)				/* a slow disk: about disk_kbps kilobits per second */
			sleep_ns((uint64_t)len * 8000000ULL / disk_kbps);
#endif
		/* "write this out soon, and forget it": starts the writeback without waiting (skipped by the kernel while the
		 * disk's queue is full), and frees what has reached the disk by now */
		pos += put;
		posix_fadvise(file_fd, (off_t)(pos > HINT_SPAN ? pos - HINT_SPAN : 0),
			      (off_t)(pos > HINT_SPAN ? HINT_SPAN : pos), POSIX_FADV_DONTNEED);
		put_chunk(c);
	}
	/* when the data goes to the disk is the kernel's business (forcing it every few MB only made a slow disk, a
	 * spinning one most of all, be waited for); once, at the end, so that a failure is not missed */
	if (!ioerr && fdatasync(file_fd))		/* (after an error there is nothing more to save) */
		set_ioerr(errno, "sync", cur_file);
	lock();
	writer_done = 1;
	pthread_cond_broadcast(&cv);
	unlock();
	ev_wake();
	return NULL;
}

/* ---- the main thread: filters, start, stop, finish ---------------------------- */

static int flt_index(unsigned pid)
{
	unsigned i;

	for (i = 0; i < nflt; i++)
		if (flts[i].pid == pid)
			return (int)i;
	return -1;
}

static int add_flt(unsigned pid, int pinned, char *err, size_t errlen)
{
	int fd = -1;

	if (nflt >= REC_PIDS_MAX) {
		fmt(err, errlen, "too many PIDs (max %d)", REC_PIDS_MAX);
		return -1;
	}
	if (!test_src) {
		struct dmx_pes_filter_params pf;
		int e;

		fd = open(DVB_DEMUX, O_RDWR | O_CLOEXEC);
		if (fd < 0) {
			fmt(err, errlen, "%s: %s", DVB_DEMUX, strerror(errno));
			return -1;
		}
		memset(&pf, 0, sizeof(pf));
		pf.pid = (uint16_t)pid;
		pf.input = DMX_IN_FRONTEND;
		pf.output = DMX_OUT_TS_TAP;		/* the packets of this PID go to dvr0, in order */
		pf.pes_type = DMX_PES_OTHER;		/* not a decoder PES: plain TS */
		pf.flags = DMX_IMMEDIATE_START;
		if (ioctl(fd, DMX_SET_PES_FILTER, &pf) < 0) {
			e = errno;
			close(fd);
			fmt(err, errlen, "PID 0x%04x: %s", pid, strerror(e));
			return -1;
		}
	}
	lock();
	bit_set(keep, pid, 1);
	unlock();
	flts[nflt].pid = pid;
	flts[nflt].fd = fd;
	flts[nflt].pinned = pinned;
	nflt++;
	return 0;
}

/* stops and closes every filter; nothing is added afterwards (nflt = 0) */
static void close_filters(void)
{
	unsigned i;

	for (i = 0; i < nflt; i++)
		if (flts[i].fd >= 0) {
			ioctl(flts[i].fd, DMX_STOP);
			close(flts[i].fd);
			flts[i].fd = -1;
		}
	nflt = 0;
}

static void learned_add(unsigned pid)
{
	char err[120];

	if (flt_index(pid) >= 0)
		return;
	if (add_flt(pid, 1, err, sizeof(err)) < 0)
		ev_post("error PID 0x%04x not recorded: %s", pid, err);
}

/* what the kernel can give now, KiB (0: unknown); also kept for the status */
static void mem_update(void)
{
	unsigned long ma = 0, mf = 0;
	char buf[1024], *p;
	int fd = open("/proc/meminfo", O_RDONLY);

	if (fd >= 0) {				/* "MemAvailable:   123 kB": the first 1 KiB holds both lines */
		ssize_t n = read(fd, buf, sizeof(buf) - 1);

		close(fd);
		for (p = buf; n > 0 && p < buf + n; ) {
			char *nl = memchr(p, '\n', (size_t)(buf + n - p));

			if (nl)
				*nl = 0;
			else
				buf[n] = 0;
			if (!strncmp(p, "MemAvailable:", 13))
				ma = strtoul(p + 13, NULL, 10);
			else if (!strncmp(p, "MemFree:", 8))
				mf = strtoul(p + 8, NULL, 10);
			if (!nl)
				break;
			p = nl + 1;
		}
	}
	mem_avail_kb = (unsigned)(ma ? ma : mf);
}

/* the free memory in pieces of 512 KiB and more, counted in 512 KiB (/proc/buddyinfo: free blocks of 2^0 .. 2^10
 * pages for each zone); unknown: plenty */
static unsigned big_free(void)
{
	char buf[1024], *p;
	unsigned total = 0, order = 0;
	int fd = open("/proc/buddyinfo", O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;

	if (fd >= 0)
		close(fd);
	if (n <= 0)
		return ~0u;
	buf[n] = 0;
	for (p = buf; (p = strstr(p, "zone")); ) {
		p += 4;
		p += strspn(p, " ");
		p += strcspn(p, " \n");		/* the zone's name */
		for (order = 0; order <= 10; order++) {
			char *end;
			unsigned long v = strtoul(p, &end, 10);

			if (end == p)
				break;
			p = end;
			if (order >= 7)
				total += (unsigned)v << (order - 7);
		}
	}
	return total;
}

/* at the start of a recording: its cache, all at once, so that nothing is allocated while it runs.  As much as was
 * asked for, at most TAKE_MAX, leaving MEM_LEFT to the system, and as far as there are blocks in one piece.  (The
 * reader holds one chunk already; the pool gets the ones the cache is made of.) */
static void take_cache(void)
{
	uint64_t cfg = (uint64_t)cache_cfg_kb * 1024, avail, want, got;
	unsigned n;

	mem_update();
	avail = (uint64_t)mem_avail_kb * 1024;
	want = cfg < TAKE_MAX ? cfg : TAKE_MAX;
	if (avail) {
		uint64_t spare = avail > MEM_LEFT ? avail - MEM_LEFT : 0;

		if (want > spare)
			want = spare;
	}
	if (want < MIN_CACHE)
		want = MIN_CACHE;
	n = (unsigned)((want + CHUNK_BYTES - 1) / CHUNK_BYTES);
	while (npool < n && npool < POOL_MAX && (npool < POOL_KEEP || big_free() >= BIG_LEFT) &&
	       (pool[npool] = malloc(sizeof(*pool[0]))))
		npool++;
	got = (uint64_t)npool * CHUNK_BYTES;
	if (got > want)
		got = want;
	if (got < MIN_CACHE)
		got = MIN_CACHE;
	lock();
	cache_max = got;
	unlock();
	if (got < (cfg < TAKE_MAX ? cfg : TAKE_MAX))
		ev_post("mem_low avail_kb=%u cache_kb=%u", mem_avail_kb, (unsigned)(got / 1024));
}

void rec_set_test(const char *src, unsigned rate_kbps)
{
	test_src = src;
	test_rate = rate_kbps;
}

#ifdef PVRD_TEST
void rec_set_disk(unsigned kbps)
{
	disk_kbps = kbps;
}
#endif

int rec_running(void)
{
	return running;
}

int rec_stopping(void)
{
	int s;

	lock();
	s = stop_req;
	unlock();
	return s;
}

/* Before anything is recorded: a first sector written and on the disk, so a sleeping disk has spun up and a disk
 * that cannot be written is told at once.  The file is closed again; the recording opens it empty.  May take seconds:
 * no filter is open yet, nothing is lost meanwhile.  fd is closed in any case.  The descriptor to record into, or -1
 * with errno. */
#define PROBE_BYTES	512u

static int probe_disk(int fd, const char *file)
{
	static const uint8_t zero[PROBE_BYTES];
	uint64_t t0 = now_ns();
	ssize_t n;
	int e = 0;

	errno = 0;
	n = write(fd, zero, sizeof(zero));
	if (n != (ssize_t)sizeof(zero) || fsync(fd))
		e = errno ? errno : ENOSPC;
	if (close(fd) && !e)
		e = errno ? errno : EIO;
	fd = -1;
	if (!e && (fd = open(file, O_WRONLY | O_TRUNC | O_CLOEXEC)) < 0)
		e = errno;
	say("pvrd: %s: first write %s after %u ms", file, e ? "failed" : "done", (unsigned)((now_ns() - t0) / 1000000ULL));
	errno = e;
	return fd;
}

int rec_start(const struct rec_req *rq, char *err, size_t errlen)
{
	struct rd *r;
	pthread_attr_t at;
	int fd, src, e;
	unsigned i;

	if (running) {
		fmt(err, errlen, "busy: recording %s", cur_file);
		return -1;
	}
	fd = open(rq->file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0) {
		fmt(err, errlen, "%s: %s", rq->file, strerror(errno));
		return -1;
	}
	fd = probe_disk(fd, rq->file);
	if (fd < 0) {
		e = errno;
		unlink(rq->file);
		fmt(err, errlen, "%s: %s", rq->file, strerror(e));
		return -1;
	}
	src = open(test_src ? test_src : DVB_DVR, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (src >= 0 && !test_src) {	/* more than the kernel's 188 KiB, or what there is */
		unsigned long sz;

		for (sz = 10 * 188 * 1024; sz >= 2 * 188 * 1024; sz /= 2)
			if (ioctl(src, DMX_SET_BUFFER_SIZE, sz) == 0)
				break;
	}
	if (src < 0) {
		e = errno;
		close(fd);
		unlink(rq->file);
		fmt(err, errlen, "%s: %s", test_src ? test_src : DVB_DVR, strerror(e));
		return -1;
	}
	r = calloc(1, sizeof(*r));
	lock();
	memset(keep, 0, sizeof(keep));
	nlearn = 0;
	unlock();
	nflt = 0;
	if (!r || add_flt(TS_PAT_PID, 1, err, errlen) < 0 ||
	    (rq->pmt && add_flt(rq->pmt, 1, err, errlen) < 0)) {
		if (!r)
			fmt(err, errlen, "out of memory");
		goto fail;
	}
	for (i = 0; i < rq->npids; i++)
		if (flt_index(rq->pids[i]) < 0 && add_flt(rq->pids[i], 0, err, errlen) < 0)
			goto fail;
	r->cur = take_chunk();
	if (!r->cur) {
		fmt(err, errlen, "out of memory");
		goto fail;
	}
	r->src = src;
	r->test = test_src != NULL;
	r->rate_kbps = test_rate;
	r->pmt_user = rq->pmt;
	tskey_init(&r->key, rq->pmt);
	for (i = 0; i < 3; i++)
		r->lvl_armed[i] = 1;
	memset(r->cc, 0xFF, sizeof(r->cc));
	strncpy(cur_file, rq->file, sizeof(cur_file) - 1);
	cur_file[sizeof(cur_file) - 1] = 0;
	file_fd = fd;
	cache_cfg_kb = rq->cache_kb ? rq->cache_kb : REC_CACHE_DEF_KB;
	limit_bytes = rq->limit_bytes;
	limit_sec = rq->limit_sec;
	take_cache();
	lock();
	stop_req = stop_reason = reader_done = writer_done = ioerr = 0;
	qhead = qlen = 0;
	cache_bytes = 0;
	c_in = c_written = c_drop = c_cc_err = c_cc_lost = c_overflow = c_sync = 0;
	unlock();
	memset(&last, 0, sizeof(last));
	mon_in = mon_wr = 0;
	in_kbps = wr_kbps = slow_secs = 0;
	slow_ev_ns = 0;
	t_end = 0;
	t_start = now_ns();
	r->t0 = t_start;
	have_rd = have_wr = 0;
	pthread_attr_init(&at);
	pthread_attr_setguardsize(&at, 0);	/* no-MMU: guard + stack + TLS is one block */
	pthread_attr_setstacksize(&at, STACK_BYTES - 2048);
	if (pthread_create(&th_wr, &at, writer_main, NULL)) {
		pthread_attr_destroy(&at);
		fmt(err, errlen, "thread: %s", strerror(errno));
		goto fail;
	}
	have_wr = 1;
	rdp = r;
	running = 1;
	int bad = pthread_create(&th_rd, &at, reader_main, r);

	if (bad) {
		/* no reader: the writer gets the end at once and the recording finishes empty, with an error */
		lock();
		stop_req = 1;
		stop_reason = REC_STOP_ERROR;
		ioerr = bad;
		put_chunk(r->cur);	/* (only the reader would have passed it on) */
		r->cur = NULL;
		reader_done = 1;
		pthread_cond_broadcast(&cv);
		unlock();
	} else {
		have_rd = 1;
	}
	pthread_attr_destroy(&at);
	strncpy(last.file, rq->file, sizeof(last.file) - 1);
	ev_post("record_started %s", cur_file);
	return 0;

fail:
	close_filters();
	trim_pool();
	if (r) {
		put_chunk(r->cur);
		free(r);
	}
	close(src);
	close(fd);
	unlink(rq->file);
	if (!*err)
		fmt(err, errlen, "unknown error");
	return -1;
}

int rec_add_pid(unsigned pid, char *err, size_t errlen)
{
	if (!running) {
		fmt(err, errlen, "not recording");
		return -1;
	}
	if (rec_stopping()) {
		fmt(err, errlen, "stopping");
		return -1;
	}
	if (flt_index(pid) >= 0) {
		fmt(err, errlen, "PID 0x%04x is recorded already", pid);
		return -1;
	}
	return add_flt(pid, 0, err, errlen);
}

int rec_del_pid(unsigned pid, char *err, size_t errlen)
{
	int i;

	if (!running) {
		fmt(err, errlen, "not recording");
		return -1;
	}
	if (rec_stopping()) {
		fmt(err, errlen, "stopping");
		return -1;
	}
	i = flt_index(pid);
	if (i < 0) {
		fmt(err, errlen, "PID 0x%04x is not recorded", pid);
		return -1;
	}
	if (flts[i].pinned) {
		fmt(err, errlen, "PID 0x%04x is PAT, PMT or PCR: it cannot be removed", pid);
		return -1;
	}
	if (flts[i].fd >= 0) {
		ioctl(flts[i].fd, DMX_STOP);
		close(flts[i].fd);
	}
	flts[i] = flts[--nflt];
	lock();
	bit_set(keep, pid, 0);
	unlock();
	return 0;
}

int rec_request_stop(int reason)
{
	if (!running)
		return 0;
	lock();
	if (!stop_req) {
		stop_req = 1;
		stop_reason = reason;
	}
	pthread_cond_broadcast(&cv);
	unlock();
	close_filters();			/* no more packets: the rest is what is in the cache */
	return 1;
}

int rec_tick(void)
{
	uint16_t l[LEARN_MAX];
	unsigned i, nl;
	int done, stopping;

	if (!running)
		return 0;
	lock();
	nl = nlearn;
	memcpy(l, learn, nl * sizeof(l[0]));
	nlearn = 0;
	done = writer_done;
	stopping = stop_req;
	unlock();
	if (!stopping && limit_sec && now_ns() - t_start >= (uint64_t)limit_sec * 1000000000ULL)
		rec_request_stop(REC_STOP_LIMIT);
	if (!stopping)
		for (i = 0; i < nl; i++)
			learned_add(l[i]);
	if (!done)
		return 0;
	if (have_rd)
		pthread_join(th_rd, NULL);
	if (have_wr)
		pthread_join(th_wr, NULL);
	close_filters();
	lock();
	drop_queue();				/* a chunk the reader pushed after the writer had given up */
	unlock();
	if (close(file_fd) && !ioerr)
		ioerr = errno;
	file_fd = -1;
	t_end = now_ns();
	lock();
	last.bytes = c_written;
	last.drops = c_drop + c_cc_lost;
	last.cc_errors = c_cc_err;
	unlock();
	last.sec = (unsigned)((t_end - t_start) / 1000000000ULL);
	last.reason = ioerr ? REC_STOP_ERROR : (stop_reason ? stop_reason : REC_STOP_USER);
	last.err = ioerr;
	free(rdp);
	rdp = NULL;
	running = 0;
	trim_pool();
	in_kbps = wr_kbps = 0;
	return 1;
}

void rec_second(void)
{
	uint64_t in, wr, cache, max;
	int stopping;

	mem_update();
	if (!running)
		return;
	lock();
	in = c_in;
	wr = c_written;
	cache = cache_bytes;
	max = cache_max;
	stopping = stop_req;
	unlock();
	in_kbps = (unsigned)((in - mon_in) * 8 / 1000);		/* kilobits per second, over the last second */
	wr_kbps = (unsigned)((wr - mon_wr) * 8 / 1000);
	mon_in = in;
	mon_wr = wr;
	/* the disk does not keep up when the cache is at least half full in 2 seconds of this, without having run empty in
	 * between: the event then, and at most every 10 seconds.  (The cache goes by whole chunks: with a small one it
	 * drops under half each time the writer takes a chunk, though the disk is far behind.) */
	if (!stopping && cache * 2 >= max) {
		if (++slow_secs >= 2 && now_ns() - slow_ev_ns >= 10000000000ULL) {
			slow_ev_ns = now_ns();
			ev_post("disk_slow write_kbps=%u in_kbps=%u", wr_kbps, in_kbps);
		}
	} else if (stopping || !cache) {
		slow_secs = 0;
	}
}

void rec_status(struct ctl_client *k)
{
	uint64_t wr, cache, max, drop, ccerr, ov, sy;
	int stop, err;
	const char *state;
	char pids[REC_PIDS_MAX * 8] = "";
	unsigned i, sec;

	lock();
	wr = c_written;
	cache = cache_bytes;
	max = cache_max;
	drop = c_drop + c_cc_lost;
	ccerr = c_cc_err;
	ov = c_overflow;
	sy = c_sync;
	stop = stop_req;
	err = ioerr;
	unlock();
	for (i = 0; i < nflt; i++) {
		char t[12];

		fmt(t, sizeof(t), "%s0x%04x", i ? "," : "", flts[i].pid);
		strncat(pids, t, sizeof(pids) - strlen(pids) - 1);
	}
	state = !running ? "idle" : err ? "error" : stop ? "stopping" : "recording";
	sec = running ? (unsigned)((now_ns() - t_start) / 1000000000ULL) : last.sec;
	ctl_line(k, "state=%s", state);
	ctl_line(k, "file=%s", cur_file[0] ? cur_file : "none");
	ctl_line(k, "bytes_written=%llu", (unsigned long long)wr);
	ctl_line(k, "bytes_cached=%llu", (unsigned long long)cache);
	ctl_line(k, "cache_kb_used=%llu", (unsigned long long)(cache / 1024));
	ctl_line(k, "cache_kb_max=%llu", (unsigned long long)(max / 1024));
	ctl_line(k, "drops=%llu", (unsigned long long)drop);
	ctl_line(k, "cc_errors=%llu", (unsigned long long)ccerr);
	ctl_line(k, "bitrate_kbps=%u", in_kbps);
	ctl_line(k, "disk_write_kbps=%u", wr_kbps);
	ctl_line(k, "overflows=%llu", (unsigned long long)ov);
	ctl_line(k, "sync_errors=%llu", (unsigned long long)sy);
	ctl_line(k, "pids=%s", pids[0] ? pids : "none");
	ctl_line(k, "sec=%u", sec);
	ctl_line(k, "mem_avail_kb=%u", mem_avail_kb);
	if (!running && last.file[0]) {		/* how the last one ended (a disk error ends a recording by itself) */
		ctl_line(k, "last_reason=%s", rec_reason_name(last.reason));
		if (last.err)
			ctl_line(k, "last_error=%s", strerror(last.err));
	}
	ctl_end(k, "ok status");
}

const struct rec_sum *rec_last(void)
{
	return &last;
}

const char *rec_reason_name(int reason)
{
	return reason >= 1 && reason <= 4 ? reason_name[reason] : "?";
}
