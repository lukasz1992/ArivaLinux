/*
 * fetch: the box's HTTP(S) client.  Not a daemon: whoever wants something starts it and reads its stdout.
 *   fetch URL                       the body
 *   fetch ntp://HOST                sets the clock
 *   fetch -d JSON URL               the same after a POST
 *   fetch -s [-m HEIGHT] URL        a stream (TS, MP3 or AAC, as it comes), read ahead; HLS playlists are followed (the
 *                                   variant of at most HEIGHT lines, 720 by default), ICY metadata is taken out
 * URL "@FILE": the address is in FILE (too long or too private for a command line).
 * stderr, one line each: "type ts|mp3|aac" before the first byte of a stream, "title TEXT" when the station names
 * what it plays, "buffer 0" / "buffer 1" when the network stalls and comes back, "err TEXT".  Exit status 0: the stream or body ended, 1: error, 2: the reader went away.
 * A stream is handed to the player as the read end of the pipe stdout writes to (aliplayerd: "open -").
 * HLS: MPEG-TS segments or fragmented MP4 with the sound apart, in the clear or AES-128 with the key the server hands
 * out; protected (DRM) streams are refused.
 * An MP4 file is not sent from end to end: "file N" names a socket the player reads it through (remote.h), and stdout
 * stays empty.  In a thread of the application only.
 */
#include <stdint.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netdb.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#include <bearssl.h>
#include "http.h"
#include "alicrypto.h"
#include "fetchlib.h"
#include "remote.h"

#define BLOCK		65536
#define NETBUF		(11 * 1460)	/* what is read at once: whole TCP segments of a 1500 byte MTU */
#define BLOCKS		32			/* read ahead: 2 MiB */
/* a source in two parts takes its two rings from the application's reserved pool (mem.h: 16 blocks) and nothing from
 * the kernel: growing them as far as the memory went left no block large enough to start a program with */
#define PICTURE_BLOCKS	8
#define SOUND_BLOCKS	5
#define LIST_MAX	(256 * 1024 - 64)	/* a playlist; with malloc's header not over a block of 256 KiB */
/* Threads' stacks: no MMU, a mapping is a power of two of contiguous pages, and a guard page guards nothing there.
 * With musl's thread data these fill 24 and 8 KiB (worst case by the call graph: 18 KiB of a request, under 1 of the
 * sender). */
#ifdef __mips__
#define STACK		(24 * 1024 - 2048)	/* of a request's thread; the deepest is musl's DNS lookup, some 15 KB */
#define SEND_STACK	(8 * 1024 - 2048)
#else
#define STACK		(256 * 1024)		/* glibc's lookups, and the sanitizers, need far more */
#define SEND_STACK	(64 * 1024)
#endif
#define GET_MAX		(1 << 20)	/* a reply kept in a file: /tmp is RAM */

/* one request: its thread and its owner hold it, the last one frees it */
struct fetch_job {
	int out, out2, err;			/* ours to close; out2: -1 none */
	char *url, *post;
	int streaming, max_height, start_s;
	struct http_cancel net, net2;		/* net2: the second connection of an MP4 file */
	int refs;
};

static __thread struct fetch_job *job;		/* of the calling thread */

static int cancelled(void)
{
	return __atomic_load_n(&job->net.cancelled, __ATOMIC_RELAXED);
}

static int out_all(int fd, const void *p, size_t n)
{
	while (n) {
		ssize_t r = write(fd, p, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno == EAGAIN && !cancelled()) {
			struct pollfd w = { .fd = fd, .events = POLLOUT };

			poll(&w, 1, 100);
			continue;
		}
		if (r <= 0)
			return -1;
		p = (const char *)p + r;
		n -= r;
	}
	return 0;
}

static void say(const char *what, const char *text)
{
	char line[320];

	snprintf(line, sizeof(line), "%s %s\n", what, text);
	out_all(job->err, line, strlen(line));
}

/* nobody wants the rest */
static int reader_gone(void)
{
	struct pollfd p = { .fd = job->out };

	return cancelled() || (poll(&p, 1, 0) > 0 && p.revents & (POLLERR | POLLHUP));
}

/* ---- the ring between the downloader and the player ----------------------------------------------------------- */
/* the pool of the application this is compiled into (application/app/mem.h); the program on its own has none */
void *mem_block(size_t n) __attribute__((weak));
void mem_release(void *p, size_t n) __attribute__((weak));

static void *block_get(void)
{
	void *m;

	if (mem_block)
		return mem_block(BLOCK);
	m = mmap(NULL, BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return m == MAP_FAILED ? NULL : m;
}

static void block_put(void *m)
{
	if (mem_release)
		mem_release(m, BLOCK);
	else
		munmap(m, BLOCK);
}

/* a playlist's buffer, LIST_MAX bytes: from the application's pool */
static char *list_get(void)
{
	return mem_block ? mem_block(LIST_MAX) : malloc(LIST_MAX);
}

static void list_put(char *p)
{
	if (mem_release)
		mem_release(p, LIST_MAX);
	else
		free(p);
}

struct stream {
	pthread_mutex_t lock;
	pthread_cond_t change;
	uint8_t *block[BLOCKS];
	size_t head, tail;			/* bytes put and taken since the start */
	int eof;				/* the source ended */
	size_t limit, want;			/* of the ring; what is gathered before playing (again) */
	int blocks;				/* of the ring: fewer than BLOCKS when memory is short */
	struct http *http;
	char url[FETCH_URL_MAX];
	int max_height;
	int start_s;				/* a film in two parts: from this second on (0: the start) */
	int said;				/* "type" or "err" has been written */
	int failed;
	int dead;				/* the reader has gone or the request was cancelled */
	char title[256];			/* the last one said */
	struct fetch_job *job;
	int refused;				/* the last segment lost: the server said no */
	int out;				/* where the sender writes */
	int quiet;				/* the sound's ring: it says nothing about buffering */
};

static int stopped(struct stream *s)
{
	return s->dead || cancelled();
}

static void wait_ms(struct stream *s, int ms)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	t.tv_nsec += ms % 1000 * 1000000L;
	t.tv_sec += ms / 1000 + t.tv_nsec / 1000000000L;
	t.tv_nsec %= 1000000000L;
	pthread_cond_timedwait(&s->change, &s->lock, &t);
}

static void fail(struct stream *s, const char *why);

static int put(struct stream *s, const uint8_t *p, size_t n)
{
	while (n) {
		size_t at, room, k;

		pthread_mutex_lock(&s->lock);
		while (s->head - s->tail >= s->limit && !stopped(s))
			wait_ms(s, 100);
		if (stopped(s)) {
			pthread_mutex_unlock(&s->lock);
			return -1;
		}
		at = s->head % ((size_t)BLOCK * s->blocks);
		room = s->limit - (s->head - s->tail);
		pthread_mutex_unlock(&s->lock);
		if (!s->block[at / BLOCK]) {
			void *m = block_get();

			if (!m) {
				int got = (int)(at / BLOCK);

				if (got < 2) {
					fail(s, "out of memory");
					return -1;
				}
				/* the ring stays as large as it has become: nothing has wrapped yet, so what is in it keeps
				 * its place */
				pthread_mutex_lock(&s->lock);
				s->blocks = got;
				if (s->limit > (size_t)BLOCK * got)
					s->limit = (size_t)BLOCK * got;
				if (s->want > s->limit / 2)
					s->want = s->limit / 2;
				pthread_cond_broadcast(&s->change);
				pthread_mutex_unlock(&s->lock);
				continue;
			}
			s->block[at / BLOCK] = m;
		}
		k = BLOCK - at % BLOCK;
		k = k > room ? room : k;
		k = k > n ? n : k;
		memcpy(s->block[at / BLOCK] + at % BLOCK, p, k);
		p += k;
		n -= k;
		pthread_mutex_lock(&s->lock);
		s->head += k;
		pthread_cond_broadcast(&s->change);
		pthread_mutex_unlock(&s->lock);
	}
	return 0;
}

/* the ring to the reader; it stops when the reader goes away.  It starts when `want` bytes are there (or after
 * a few seconds); when the source then gives nothing for a second, it gathers them again ("buffer 0" ... "buffer 1") */
static long ms_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void *sender(void *arg)
{
	struct stream *s = arg;
	int filling = 1, again = 0;
	long since = ms_now();		/* from when the wait counts */

	job = s->job;
	for (;;) {
		size_t at, have;

		pthread_mutex_lock(&s->lock);
		while (!s->eof && !cancelled() && (filling ? s->head - s->tail < s->want : s->head == s->tail)) {
			size_t before = s->head;

			wait_ms(s, 100);
			if (!filling && s->head != before)
				since = ms_now();
			if (filling && ms_now() - since >= 4000 && s->head != s->tail)
				break;			/* a slow source: what is there */
			if (!filling && ms_now() - since >= 1000 && s->head == s->tail) {
				filling = again = 1;
				since = ms_now();
				if (!s->quiet)
					say("buffer", "0");
			}
		}
		have = s->head - s->tail;
		at = s->tail % ((size_t)BLOCK * s->blocks);
		pthread_mutex_unlock(&s->lock);
		if (!have || cancelled())
			return NULL;
		if (again && !s->quiet)
			say("buffer", "1");
		filling = again = 0;
		since = ms_now();
		if (have > BLOCK - at % BLOCK)
			have = BLOCK - at % BLOCK;
		if (have > 16384)
			have = 16384;
		if (out_all(s->out, s->block[at / BLOCK] + at % BLOCK, have)) {
			pthread_mutex_lock(&s->lock);
			s->dead = 1;
			pthread_cond_broadcast(&s->change);
			pthread_mutex_unlock(&s->lock);
			return NULL;
		}
		pthread_mutex_lock(&s->lock);
		s->tail += have;
		pthread_cond_broadcast(&s->change);
		pthread_mutex_unlock(&s->lock);
	}
}

static void say_type(struct stream *s, const char *type)
{
	if (!s->said) {
		pthread_mutex_lock(&s->lock);
		if (strcmp(type, "ts") && strcmp(type, "fmp4a")) {	/* radio: a few seconds are enough */
			s->blocks = s->blocks > 4 ? 4 : s->blocks;	/* (nothing has been put yet) */
			s->limit = 4 * BLOCK;
			s->want = 48 * 1024;
		} else {
			s->want = 384 * 1024;
		}
		if (s->limit > (size_t)BLOCK * s->blocks)
			s->limit = (size_t)BLOCK * s->blocks;
		if (s->want > s->limit / 2)
			s->want = s->limit / 2;
		pthread_mutex_unlock(&s->lock);
		say("type", type);
		s->said = 1;
	}
}

static void fail(struct stream *s, const char *why)
{
	say("err", why);
	s->said = 1;
	s->failed = 1;
}

/* ---- plain streams: TS or audio, ICY metadata taken out -------------------------------------------------------- */
static void set_title(struct stream *s, const char *meta)
{
	const char *p = strstr(meta, "StreamTitle='"), *e;
	char out[sizeof(s->title)];
	size_t n = 0;
	int utf8 = 1;
	const unsigned char *u;

	if (!p)
		return;
	p += 13;
	e = strstr(p, "';");
	if (!e)
		e = p + strlen(p);
	for (u = (const unsigned char *)p; u < (const unsigned char *)e; u++)
		if (*u >= 0x80) {
			int more = *u >= 0xF0 ? 3 : *u >= 0xE0 ? 2 : *u >= 0xC2 ? 1 : -1;

			while (more > 0 && u + 1 < (const unsigned char *)e && (u[1] & 0xC0) == 0x80)
				u++, more--;
			if (more)
				utf8 = 0;
		}
	for (; p < e && n + 2 < sizeof(out); p++) {
		unsigned char c = *p;

		if (c >= 0x80 && !utf8) {	/* a station that sends Latin-1 */
			out[n++] = 0xC0 | c >> 6;
			out[n++] = 0x80 | (c & 63);
		} else {
			out[n++] = c < 32 ? ' ' : c;
		}
	}
	out[n] = 0;
	if (strcmp(s->title, out)) {	/* stations repeat it with every block */
		strcpy(s->title, out);
		say("title", s->title);
	}
}

static const char *kind_of(const char *type, const uint8_t *p, size_t n)
{
	if (n > 188 && p[0] == 0x47 && p[188] == 0x47)
		return "ts";
	if (strcasestr(type, "aac") || (n > 2 && p[0] == 0xFF && (p[1] & 0xF6) == 0xF0))
		return "aac";
	if (strcasestr(type, "mpeg") || (n > 3 && (!memcmp(p, "ID3", 3) || (p[0] == 0xFF && (p[1] & 0xE0) == 0xE0))))
		return "mp3";
	if (strcasestr(type, "mp2t") || (n && p[0] == 0x47))
		return "ts";
	return NULL;
}

static void plain(struct stream *s, const struct http_reply *r, uint8_t *buf, size_t have)
{
	static const size_t chunk = 8192;
	char meta[4081];
	int until = r->metaint, meta_left = 0, meta_n = 0;
	const char *kind = kind_of(r->type, buf, have);
	ssize_t n = have;

	if (!kind) {
		fail(s, "unknown kind of stream");
		return;
	}
	say_type(s, kind);
	while (n > 0 && !stopped(s)) {
		size_t at = 0;

		while (at < (size_t)n) {
			if (meta_left) {
				size_t k = (size_t)n - at < (size_t)meta_left ? (size_t)n - at : (size_t)meta_left;

				memcpy(meta + meta_n, buf + at, k);
				meta_n += k;
				meta_left -= k;
				at += k;
				if (!meta_left) {
					meta[meta_n] = 0;
					set_title(s, meta);
					until = r->metaint;
				}
			} else if (r->metaint && !until) {
				meta_left = buf[at++] * 16;
				meta_n = 0;
				if (!meta_left)
					until = r->metaint;
			} else {
				size_t k = (size_t)n - at;

				if (r->metaint && k > (size_t)until)
					k = until;
				if (put(s, buf + at, k))
					return;
				at += k;
				until -= r->metaint ? k : 0;
			}
		}
		n = http_read(s->http, buf, chunk);
	}
	if (n < 0 && !stopped(s))	/* not an end: the connection broke */
		fail(s, "network error");
}

/* ---- HLS ------------------------------------------------------------------------------------------------------- */
static ssize_t fetch_all(struct stream *s, const char *url, char *out, size_t max, struct http_reply *r)
{
	size_t n = 0;
	ssize_t k = 0;

	if (http_get(s->http, url, NULL, 0, r) || r->status != 200)
		return -1;
	while (n < max - 1 && (k = http_read(s->http, out + n, max - 1 - n)) > 0)
		n += k;
	out[n] = 0;
	return k < 0 ? -1 : (ssize_t)n;
}

/* the next line of a playlist in place; NULL at the end */
static char *next_line(char **p)
{
	char *line = *p, *e;

	if (!line || !*line)
		return NULL;
	e = line + strcspn(line, "\r\n");
	*p = *e ? e + 1 + (e[0] == '\r' && e[1] == '\n') : e;
	*e = 0;
	return line;
}

/* the variant of a master playlist: the richest one of at most max_height lines, else the smallest */
static int variant(char *list, const char *base, int max_height, char *url)
{
	char *p = list, *line, *best = NULL, *low = NULL;
	long best_bw = -1, low_bw = 0x7FFFFFFF;

	while ((line = next_line(&p))) {
		const char *a;
		long bw;
		int height = 0;
		char *uri;

		if (strncmp(line, "#EXT-X-STREAM-INF:", 18))
			continue;
		a = strstr(line, ":BANDWIDTH=");
		if (!a)
			a = strstr(line, ",BANDWIDTH=");
		bw = a ? atol(a + 11) : 0;
		a = strstr(line, "CODECS=\"");		/* the decoder knows H.264 only */
		if (a && strstr(a, "avc") == NULL && (strstr(a, "hev1") || strstr(a, "hvc1") || strstr(a, "dvh") || strstr(a, "av01")))
			bw = -1;
		a = strstr(line, "RESOLUTION=");
		if (a && (a = strchr(a, 'x')))
			height = atoi(a + 1);
		do
			uri = next_line(&p);
		while (uri && (!*uri || *uri == '#'));
		if (!uri)
			break;
		if (bw < 0)
			continue;
		if (height <= max_height && bw > best_bw)
			best = uri, best_bw = bw;
		if (bw < low_bw)
			low = uri, low_bw = bw;
	}
	if (!best)
		best = low;
	if (!best)
		return -1;
	url_resolve(url, FETCH_URL_MAX, base, best);
	return 0;
}

struct key {
	int on;
	char url[FETCH_URL_MAX];
	uint8_t key[16], iv[16];
	int has_iv;
};

static int key_line(struct stream *s, const char *line, const char *base, struct key *k, char *scratch)
{
	const char *p, *e;
	struct http_reply *r;
	int rc = 0;

	if (strstr(line, "METHOD=NONE")) {
		k->on = 0;
		return 0;
	}
	if (!strstr(line, "METHOD=AES-128") || strstr(line, "KEYFORMAT="))
		return -1;		/* protected content: not played */
	p = strstr(line, "URI=\"");
	if (!p || !(e = strchr(p + 5, '"')))
		return -1;
	snprintf(scratch, FETCH_URL_MAX, "%.*s", (int)(e - p - 5), p + 5);
	p = strstr(line, "IV=0x");
	k->has_iv = p && strlen(p) >= 5 + 32;
	if (!k->has_iv)
		p = NULL;
	if (p) {
		int i;

		for (i = 0; i < 16; i++) {
			const char hex[3] = { p[5 + 2 * i], p[6 + 2 * i], 0 };

			k->iv[i] = strtoul(hex, NULL, 16);
		}
	}
	{
		char *url = scratch + FETCH_URL_MAX;

		url_resolve(url, FETCH_URL_MAX, base, scratch);
		if (!strcmp(url, k->url)) {
			k->on = 1;
			return 0;
		}
		r = calloc(1, sizeof(*r));
		if (!r)
			return -1;
		int tries = 0;

		while (fetch_all(s, url, scratch, 64, r) != 16) {
			if (++tries == 3 || reader_gone() || stopped(s)) {
				rc = -2;	/* the network, not the protection */
				break;
			}
			usleep(500000);
		}
		if (!rc) {
			memcpy(k->key, scratch, 16);
			strcpy(k->url, url);
			k->on = 1;
		}
		free(r);
	}
	return rc;
}

/* one segment (s: the request and its connection) into the ring `to`; `type` is said before its first byte.  0: done,
 * 1: lost, -1: the end of it all */
struct range { long long from, len; };		/* a part of a file; len 0: all of it */

static int segment(struct stream *s, struct stream *to, const char *type, const char *url, const struct range *part,
		   const struct key *k, unsigned long long seq, uint8_t *buf, size_t size)
{
	struct http_reply *r = calloc(1, sizeof(*r));
	uint8_t iv[16] = { 0 };
	size_t have = 0;
	ssize_t n;
	int i, bad;

	/* (a server that ignores the range answers 200 with the whole file: not what was asked for) */
	i = part && part->len ? 206 : 200;
	if (r && i == 206)
		http_range(s->http, part->from, part->len);
	bad = !r || http_get(s->http, url, NULL, 0, r) || r->status != i;
	if (bad)
		s->refused = r && r->status && r->status != i;
	free(r);
	if (bad)
		return 1;		/* one segment lost: go on, unless they all are */
	if (k->on && k->has_iv)
		memcpy(iv, k->iv, 16);
	else
		for (i = 0; i < 8; i++)
			iv[15 - i] = seq >> (8 * i);
	say_type(s, type);
	while ((n = http_read(s->http, buf + have, size - have)) > 0) {
		size_t whole;

		have += n;
		if (!k->on) {
			if (put(to, buf, have))
				return -1;
			have = 0;
			continue;
		}
		/* AES-CBC, the last block kept back: it holds the padding */
		whole = have > 16 ? (have - 1) / 16 * 16 : 0;
		if (whole) {
			if (ali_aes(ALI_CBC, 1, k->key, 16, iv, buf, whole) || put(to, buf, whole))
				return -1;
			have -= whole;
			memmove(buf, buf + whole, have);
		}
	}
	if (n < 0)
		return 1;	/* the connection broke in the middle: a lost one */
	if (k->on && have == 16) {
		if (ali_aes(ALI_CBC, 1, k->key, 16, iv, buf, 16))
			return -1;
		if (buf[15] >= 1 && buf[15] <= 16 && put(to, buf, 16 - buf[15]))
			return -1;
	}
	return 0;
}

static int audio_rendition(const char *master, const char *base, char *url);
/* list: a buffer of LIST_MAX nobody needs any more */
static void hls_split(struct stream *s, const char *video_url, const char *audio_url, uint8_t *buf, size_t size,
		      char *list);

static void hls(struct stream *s, char *list, const char *first_url, uint8_t *buf, size_t size)
{
	struct key *k = calloc(1, sizeof(*k));
	struct http_reply *r = calloc(1, sizeof(*r));
	char *urls = malloc(FETCH_URL_MAX * 4), *media, *seg, *scratch;
	unsigned long long next = 0;
	int started = 0, fails = 0, lost = 0;
	const char *why = NULL;

	if (!k || !r || !urls) {
		why = "out of memory";
		goto out;
	}
	media = urls;
	seg = urls + FETCH_URL_MAX;
	scratch = urls + 2 * FETCH_URL_MAX;	/* two */
	snprintf(media, FETCH_URL_MAX, "%s", first_url);
	if (strstr(list, "#EXT-X-STREAM-INF")) {
		int split = strstr(list, "TYPE=AUDIO") && strstr(list, "AUDIO=\"") && strstr(list, ",URI=\"");

		if (split && audio_rendition(list, first_url, scratch)) {
			why = "no usable sound";
			goto out;
		}
		if (variant(list, first_url, s->max_height, media)) {
			why = "no usable variant";
			goto out;
		}
		if (split) {
			hls_split(s, media, scratch, buf, size, list);
			goto out;
		}
		if (fetch_all(s, media, list, LIST_MAX, r) <= 0) {
			why = "the playlist cannot be read";
			goto out;
		}
		snprintf(media, FETCH_URL_MAX, "%s", r->url);
	}
	for (;;) {
		unsigned long long seq = 0, count = 0, got = 0;
		int target = 6, end = strstr(list, "#EXT-X-ENDLIST") != NULL;
		char *p, *line, *m;

		if (strstr(list, "#EXT-X-MAP:") || strstr(list, "#EXT-X-BYTERANGE")) {
			why = "this kind of HLS is not supported (fragmented MP4)";
			goto out;
		}
		if ((m = strstr(list, "#EXT-X-MEDIA-SEQUENCE:")))
			seq = strtoull(m + 22, NULL, 10);
		if ((m = strstr(list, "#EXT-X-TARGETDURATION:")))
			target = atoi(m + 22);
		if (target < 1 || target > 60)
			target = target < 1 ? 6 : 60;
		for (m = list; (m = strstr(m, "#EXTINF:")); m += 8)
			count++;
		if (!started) {		/* live: three segments before its edge */
			next = !end && count > 3 ? seq + count - 3 : seq;
			started = 1;
		} else if (count && (next > seq + count + 8 || seq > next + 32)) {
			next = seq;	/* the numbering started over */
		}
		p = list;
		while ((line = next_line(&p))) {
			if (!strncmp(line, "#EXT-X-KEY:", 11)) {
				int rc = key_line(s, line, media, k, scratch);

				if (rc) {
					why = rc == -2 ? "the key cannot be read" : "protected stream (DRM): not played";
					goto out;
				}
			} else if (*line && *line != '#') {
				if (seq >= next) {
					url_resolve(seg, FETCH_URL_MAX, media, line);
					int rc = segment(s, s, "ts", seg, NULL, k, seq, buf, size);

					if (rc < 0)
						goto out;
					lost = rc ? lost + 1 : 0;
					if (lost >= 4) {	/* say why instead of trying for ever */
						why = s->refused ? "refused by the server" : http_error(s->http);
						goto out;
					}
					next = seq + 1;
					got++;
				}
				seq++;
			}
		}
		if (end)
			break;
		if (!got) {
			int i;

			for (i = 0; i < (target > 2 ? target : 2) * 5; i++) {
				if (reader_gone())
					goto out;
				usleep(100000);
			}
		}
		if (reader_gone() || stopped(s))
			goto out;
		if (fetch_all(s, media, list, LIST_MAX, r) <= 0) {
			if (++fails > 5) {
				why = "the playlist cannot be read";
				goto out;
			}
			for (int i = 0; i < 10 && !reader_gone() && !stopped(s); i++)
				usleep(100000);
			list[0] = 0;
		} else {
			fails = 0;
		}
	}
out:
	if (why && !stopped(s))
		fail(s, why);
	free(k);
	free(r);
	free(urls);
}

static void ring_init(struct stream *s, int out)
{
	pthread_condattr_t c;		/* the wall clock jumps when it is set from the satellite */

	s->job = job;
	s->out = out;
	s->blocks = BLOCKS;
	s->limit = (size_t)BLOCK * BLOCKS;
	s->want = 48 * 1024;
	pthread_mutex_init(&s->lock, NULL);
	pthread_condattr_init(&c);
	pthread_condattr_setclock(&c, CLOCK_MONOTONIC);
	pthread_cond_init(&s->change, &c);
	pthread_condattr_destroy(&c);
}

static int ring_start(struct stream *s, pthread_t *th)
{
	pthread_attr_t a;
	int rc;

	pthread_attr_init(&a);
	pthread_attr_setguardsize(&a, 0);
	pthread_attr_setstacksize(&a, SEND_STACK);
	rc = pthread_create(th, &a, sender, s);
	pthread_attr_destroy(&a);
	return rc;
}

/* what is in the ring still goes out; then the sender ends */
static void ring_drain(struct stream *s, pthread_t th)
{
	pthread_mutex_lock(&s->lock);
	s->eof = 1;
	pthread_cond_broadcast(&s->change);
	pthread_mutex_unlock(&s->lock);
	pthread_join(th, NULL);
}

static void ring_free(struct stream *s)
{
	int i;

	for (i = 0; i < BLOCKS; i++)
		if (s->block[i])
			block_put(s->block[i]);
	pthread_cond_destroy(&s->change);
	pthread_mutex_destroy(&s->lock);
}

/* ---- HLS with the sound of its own (fragmented MP4) ----------------------------------------------------------- */
/* one of the two playlists, walked segment by segment */
struct track {
	char *list, *next;			/* the text; where the walk is */
	char url[FETCH_URL_MAX];		/* of the playlist */
	struct key key;
	unsigned long long seq, want;		/* the number of the next address; of the next to be taken */
	long at, len;				/* ms taken; of the segment whose address comes next */
	char map[FETCH_URL_MAX];		/* the initialisation segment the player has */
	struct stream *to;
	struct range part;			/* of the segment whose address comes next */
	long long part_end;			/* where the one before it ended: a range without a place follows it */
};

/* "LEN@FROM" or "LEN" */
static void range_of(struct track *t, const char *p, struct range *r)
{
	char *e;

	r->len = strtoll(p, &e, 10);
	r->from = *e == '@' ? strtoll(e + 1, NULL, 10) : t->part_end;
	if (r->len < 0 || r->from < 0)
		r->len = r->from = 0;
	t->part_end = r->from + r->len;
}

/* the address in URI="..." of a tag, made whole; 0: done */
static int tag_uri(const char *line, const char *base, char *out, char *scratch)
{
	const char *p = strstr(line, "URI=\""), *e;

	if (!p || !(e = strchr(p + 5, '"')))
		return -1;
	snprintf(scratch, FETCH_URL_MAX, "%.*s", (int)(e - p - 5), p + 5);
	url_resolve(out, FETCH_URL_MAX, base, scratch);
	return 0;
}

/* the sound of its own: the default rendition, else the first; 0: url has its playlist */
static int audio_rendition(const char *master, const char *base, char *url)
{
	const char *p, *e, *best = NULL;
	char *line = malloc(2 * FETCH_URL_MAX);
	int rc = -1;

	for (p = master; line && (p = strstr(p, "#EXT-X-MEDIA:")); p = e) {
		e = p + strcspn(p, "\r\n");
		snprintf(line, FETCH_URL_MAX, "%.*s", (int)(e - p), p);
		if (!strstr(line, "TYPE=AUDIO") || !strstr(line, "URI=\""))
			continue;
		if (!best || strstr(line, "DEFAULT=YES")) {
			best = p;
			if (strstr(line, "DEFAULT=YES"))
				break;
		}
	}
	if (line && best) {
		snprintf(line, FETCH_URL_MAX, "%.*s", (int)strcspn(best, "\r\n"), best);
		rc = tag_uri(line, base, url, line + FETCH_URL_MAX);
	}
	free(line);
	return rc;
}

/* "SECONDS.FRACTION" in ms.  To the ms: the two lists are kept together by the sums of these, thousands of them */
static long extinf_ms(const char *p)
{
	char *e;
	long ms = strtol(p, &e, 10) * 1000L, unit = 100;

	if (*e == '.')
		for (e++; unit && *e >= '0' && *e <= '9'; e++, unit /= 10)
			ms += (*e - '0') * unit;
	return ms;
}

/* the walk to the next segment: its address into seg.  Keys and the initialisation segment on the way are taken up.
 * 1: there is one, 0: the list has ended, -1: cannot be played (said) */
static int track_next(struct stream *s, struct track *t, char *seg, uint8_t *buf, size_t size, char *scratch)
{
	char *line;

	while ((line = next_line(&t->next))) {
		if (!strncmp(line, "#EXT-X-KEY:", 11)) {
			int rc = key_line(s, line, t->url, &t->key, scratch);

			if (rc) {
				fail(s, rc == -2 ? "the key cannot be read" : "protected stream (DRM): not played");
				return -1;
			}
		} else if (!strncmp(line, "#EXT-X-MAP:", 11)) {
			const char *b = strstr(line, "BYTERANGE=\"");
			struct range part = { 0, 0 };

			if (b)
				range_of(t, b + 11, &part);
			if (tag_uri(line, t->url, seg, scratch) ||
			    (strcmp(seg, t->map) && segment(s, t->to, "fmp4a", seg, &part, &t->key, t->seq, buf, size))) {
				if (!stopped(s) && !stopped(t->to))
					fail(s, "the stream cannot be read");
				return -1;
			}
			snprintf(t->map, sizeof(t->map), "%s", seg);
		} else if (!strncmp(line, "#EXTINF:", 8)) {
			t->len = extinf_ms(line + 8);
		} else if (!strncmp(line, "#EXT-X-BYTERANGE:", 17)) {
			range_of(t, line + 17, &t->part);
		} else if (*line && *line != '#') {
			if (t->seq < t->want) {		/* taken already, or before where it began */
				t->seq++;
				t->part.len = 0;
				continue;
			}
			url_resolve(seg, FETCH_URL_MAX, t->url, line);
			return 1;
		}
	}
	return 0;
}

/* read the playlist (again); 1: it goes on (live), 0: it is complete, -1: it cannot be */
static int track_load(struct stream *s, struct track *t, const char *url, struct http_reply *r)
{
	char *m;

	if (fetch_all(s, url, t->list, LIST_MAX, r) <= 0 || !strstr(t->list, "#EXT-X-MAP:"))
		return -1;
	m = strstr(t->list, "#EXT-X-MEDIA-SEQUENCE:");
	t->seq = m ? strtoull(m + 22, NULL, 10) : 0;
	t->next = t->list;
	return !strstr(t->list, "#EXT-X-ENDLIST");
}

/* ms of the segment to be taken next; 0: the list has no more */
static long next_len(const struct track *t)
{
	const char *m = t->next;
	unsigned long long n;

	for (n = t->seq; m && (m = strstr(m, "#EXTINF:")) && n < t->want; n++)
		m += 8;
	return m ? extinf_ms(m + 8) : 0;
}

/* a film from the segment that holds `ms`: the list's segments before it are skipped (track_next; the init segment still
 * goes out first).  Returns the ms where the segment begins, which the owner is told ("start MS") */
static long long start_at(struct track *t, long ms)
{
	const char *m = t->list;
	long long at = 0;
	unsigned long long idx = 0;

	for (; (m = strstr(m, "#EXTINF:")); m += 8) {
		long len = extinf_ms(m + 8);

		if (at + len > ms || !strstr(m + 8, "#EXTINF:"))	/* (past the end: the last segment) */
			break;
		at += len;
		idx++;
	}
	t->want = t->seq + idx;
	t->at = at;
	return at;
}

static int room_for(struct stream *s, size_t n)
{
	int fits;

	pthread_mutex_lock(&s->lock);
	fits = s->head - s->tail + n + n / 4 <= s->limit;
	pthread_mutex_unlock(&s->lock);
	return fits;
}

/* two lists, complete (a film) or growing (a live channel).  The sound is taken first and stays up to a segment ahead: the player reads both at
 * once, and what it waits for must never be behind a full ring */
static void hls_split(struct stream *s, const char *video_url, const char *audio_url, uint8_t *buf, size_t size, char *list)
{
	struct track *t = calloc(2, sizeof(*t));	/* 0: sound, 1: picture */
	struct stream *sound = calloc(1, sizeof(*sound));
	struct http_reply *r = calloc(1, sizeof(*r));
	char *seg = malloc(3 * FETCH_URL_MAX);
	int i, lost = 0, fails = 0, have_sender = 0, live[2], done[2] = { 0, 0 };
	const char *why = NULL;
	size_t part = 0, before;		/* bytes of the last piece of sound */
	pthread_t th;

	if (!t || !sound || !r || !seg || job->out2 < 0) {
		why = job->out2 < 0 ? "sound in a separate stream is not supported" : "out of memory";
		goto out;
	}
	fcntl(job->out2, F_SETFL, fcntl(job->out2, F_GETFL) | O_NONBLOCK);
	ring_init(sound, job->out2);
	sound->quiet = 1;
	sound->blocks = SOUND_BLOCKS;		/* holds two segments of sound */
	sound->limit = SOUND_BLOCKS * BLOCK;
	s->blocks = PICTURE_BLOCKS;		/* (nothing has been put in it yet) */
	sound->want = 16 * 1024;
	if (ring_start(sound, &th)) {
		why = "out of memory";
		goto freed;
	}
	have_sender = 1;
	t[0].to = sound;
	t[1].to = s;
	for (i = 0; i < 2; i++) {
		t[i].list = i ? list_get() : list;	/* (the master list has been read) */
		if (!t[i].list) {
			why = "out of memory";
			goto out;
		}
		snprintf(t[i].url, sizeof(t[i].url), "%s", i ? video_url : audio_url);
		live[i] = track_load(s, &t[i], t[i].url, r);
		if (live[i] < 0) {
			why = "the playlist cannot be read";
			goto out;
		}
		snprintf(t[i].url, sizeof(t[i].url), "%s", r->url);
		if (live[i]) {			/* from three segments before its edge */
			unsigned long long count = 0;
			char *m;

			for (m = t[i].list; (m = strstr(m, "#EXTINF:")); m += 8)
				count++;
			t[i].want = t[i].seq + (count > 3 ? count - 3 : 0);
		}
	}
	if (!live[0] && !live[1]) {		/* a complete film: it can be started anywhere ("seek 1") */
		say("seek", "1");
		if (s->start_s > 0) {
			/* the picture from the segment that holds the second, the sound from the one that holds the
			 * picture's start: further back, it would fill its ring while the player waits for a picture.
			 * (One that begins a moment after the picture will do: not a whole segment more for it) */
			long long v = start_at(&t[1], s->start_s * 1000L), a = start_at(&t[0], (long)v + 100);
			char text[24];

			snprintf(text, sizeof(text), "%lld", v < a ? v : a);	/* the player counts from the earlier one */
			say("start", text);
		}
	}
	while (!stopped(s) && !stopped(sound) && !reader_gone()) {
		struct track *c;
		int rc;

		/* the sound that goes with the whole of the next piece of picture comes before it (as far as the ring
		 * holds it): while that piece comes in, nothing else does */
		i = done[0] || (!done[1] && t[1].at < t[0].at &&
				(t[1].at + next_len(&t[1]) <= t[0].at || !room_for(sound, part)));
		if (done[i])
			break;
		c = &t[i];
		rc = track_next(s, c, seg, buf, size, seg + FETCH_URL_MAX);
		if (rc < 0)
			goto out;
		if (!rc) {
			if (!live[i]) {
				done[i] = 1;
				continue;
			}
			/* nothing new yet: a while, then the list again */
			for (rc = 0; rc < 15 && !reader_gone() && !stopped(s); rc++)
				usleep(100000);
			live[i] = track_load(s, c, c->url, r);
			if (live[i] < 0) {
				if (++fails > 5) {
					why = "the playlist cannot be read";
					goto out;
				}
				live[i] = 1;
				c->next = NULL;
			} else {
				fails = 0;
			}
			continue;
		}
		before = sound->head;		/* (only this thread moves it) */
		rc = segment(s, c->to, "fmp4a", seg, &c->part, &c->key, c->seq, buf, size);
		c->part.len = 0;
		if (rc < 0)
			goto out;
		lost = rc ? lost + 1 : 0;
		if (lost >= 4) {
			why = s->refused ? "refused by the server" : http_error(s->http);
			goto out;
		}
		if (!i)
			part = sound->head - before;
		c->at += c->len;
		c->want = ++c->seq;
	}
out:
	if (why && !stopped(s))
		fail(s, why);
	if (have_sender) {
		if (sound->dead)
			s->dead = 1;
		ring_drain(sound, th);
	}
	/* (the sound's end is seen by the player while the picture still goes out) */
	close(job->out2);
	job->out2 = -1;
freed:
	if (sound && sound->job) {
		ring_free(sound);
	}
	free(sound);
	if (t) {
		list_put(t[1].list);	/* (t[0].list is the caller's) */
	}
	free(t);
	free(r);
	free(seg);
	return;
}

/* ---- an MP4 file ------------------------------------------------------------------------------------------------- */
/* from either thread of remote.c */
static void tell(void *of, const char *what, const char *text)
{
	job = of;
	say(what, text);
}

static void file(struct stream *s, const struct http_reply *r, uint8_t *buf, size_t size, size_t have)
{
	struct remote_job j = {
		.http = s->http, .net = &job->net, .net2 = &job->net2, .url = r->url, .first = s->url, .size = r->size,
		.tell = tell, .of = job, .block_get = block_get, .block_put = block_put,
	};
	const char *why;
	char n[12];
	int sv[2];

	if (r->size <= 0) {
		fail(s, "the server does not say how long the file is");
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
		fail(s, "out of memory");
		return;
	}
	j.sock = sv[0];
	snprintf(n, sizeof(n), "%d", sv[1]);
	say("file", n);				/* the owner's from here on */
	say("type", "mp4");
	s->said = 1;
	why = remote_run(&j, buf, size, have);
	close(sv[0]);
	if (why && !cancelled())
		fail(s, why);
}

/* ---- -s ---------------------------------------------------------------------------------------------------------- */
static int stream(const char *url, int max_height, int start_s)
{
	struct stream *s = calloc(1, sizeof(*s));
	struct http_reply *r = calloc(1, sizeof(*r));
	size_t size = NETBUF, have = 0;
	uint8_t *buf = malloc(size);
	char *list = NULL, *p;
	pthread_t th;
	ssize_t n;
	int i, rc = 1;

	if (!s || !r || !buf) {
		say("err", "out of memory");
		free(s);
		free(r);
		free(buf);
		return 1;
	}
	ring_init(s, job->out);
	s->max_height = max_height;
	s->start_s = start_s;
	snprintf(s->url, sizeof(s->url), "%s", url);
	s->http = http_new(&job->net);
	if (!s->http) {
		rc = 1;
		goto out;
	}
	/* a station's .m3u / .pls only names the stream: follow it */
	for (i = 0; i < 3; i++) {
		if (http_get(s->http, s->url, NULL, 1, r) || r->status != 200) {
			say("err", r->status && r->status != 200 ? "refused by the server" : http_error(s->http));
			goto out;
		}
		for (have = 0; have < 1024 && (n = http_read(s->http, buf + have, size - 1 - have)) > 0;)
			have += n;
		buf[have] = 0;
		if (!strstr(r->type, "scpls") && strncmp((char *)buf, "[playlist]", 10) &&
		    !(strstr(r->type, "mpegurl") && !strstr((char *)buf, "#EXT-X-")))
			break;
		p = strstr((char *)buf, "http");
		if (!p) {
			say("err", "empty station list");
			goto out;
		}
		snprintf(s->url, sizeof(s->url), "%.*s", (int)strcspn(p, "\r\n"), p);
	}
	if (ring_start(s, &th)) {
		say("err", "out of memory");
		goto out;
	}
	if (!strncmp((char *)buf, "#EXTM3U", 7)) {
		size_t len = have;

		list = list_get();
		if (!list) {
			fail(s, "out of memory");
			goto done;
		}
		memcpy(list, buf, len);
		while (len < LIST_MAX - 1 && (n = http_read(s->http, list + len, LIST_MAX - 1 - len)) > 0)
			len += n;
		list[len] = 0;
		hls(s, list, r->url, buf, size);
	} else if (have > 12 && !memcmp(buf + 4, "ftyp", 4)) {
		file(s, r, buf, size, have);
	} else {
		plain(s, r, buf, have);
	}
done:
	ring_drain(s, th);
	rc = s->dead ? 2 : s->failed;
out:
	ring_free(s);
	http_free(s->http);
	list_put(list);
	free(buf);
	free(r);
	free(s);
	return rc;
}

/* ---- a body -------------------------------------------------------------------------------------------------------- */
static int get(const char *url, const char *post)
{
	struct http *h = http_new(&job->net);
	struct http_reply *r = calloc(1, sizeof(*r));
	uint8_t *buf = malloc(NETBUF);
	ssize_t n;
	int rc = 1;

	if (!h || !r || !buf)
		say("err", "out of memory");
	else if (http_get(h, url, post, 0, r))
		say("err", http_error(h));
	else if (r->status != 200)
		say("err", "refused by the server");
	else {
		size_t total = 0;

		while ((n = http_read(h, buf, NETBUF)) > 0 && !cancelled() && (total += n) <= GET_MAX)
			if (out_all(job->out, buf, n))
				break;
		if (n < 0)
			say("err", "network error");
		rc = total > GET_MAX ? 1 : n > 0 ? 2 : n < 0;
		if (total > GET_MAX) {
			say("err", "the file is too large");
			if (ftruncate(job->out, 0)) {}	/* the memory back at once (not for /dev/null) */
		}
	}
	free(buf);
	free(r);
	http_free(h);
	return rc;
}

/* ntp://HOST: the clock set from a time server (SNTP, one question) */
static int ntp(const char *host)
{
	struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *to;
	struct timeval wait = { 3, 0 }, tv = { 0, 0 };
	unsigned char p[48] = { 0x1B };		/* version 3, client */
	unsigned char sent[8];
	struct timespec now;
	uint32_t sec;
	int s;

	clock_gettime(CLOCK_MONOTONIC, &now);	/* comes back in the answer: only an answer to this question counts */
	memcpy(p + 40, &now.tv_sec, 4);
	memcpy(p + 44, &now.tv_nsec, 4);
	memcpy(sent, p + 40, 8);

	if (getaddrinfo(host, "123", &hint, &to)) {
		say("err", "no such host");
		return 1;
	}
	s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0 || connect(s, to->ai_addr, to->ai_addrlen) ||
	    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) || send(s, p, sizeof(p), 0) != sizeof(p) ||
	    recv(s, p, sizeof(p), 0) != sizeof(p) || (p[0] & 7) != 4 || !p[1] ||
	    memcmp(p + 24, sent, 8))
		p[1] = 0;
	freeaddrinfo(to);
	if (s >= 0)
		close(s);
	if (!p[1] || (p[0] & 7) != 4) {
		say("err", "no answer");
		return 1;
	}
	sec = (uint32_t)p[40] << 24 | p[41] << 16 | p[42] << 8 | p[43];
	if (!sec || sec - 2208988800u < 1700000000u) {
		say("err", "no answer");
		return 1;
	}
	tv.tv_sec = sec - 2208988800u;		/* 1900 -> 1970, right until 2036 and beyond as 32 bits wrap */
	return settimeofday(&tv, NULL) ? 1 : 0;
}

/* ---- the request and its thread ------------------------------------------------------------------------------- */
static int run(void)
{
	const char *url = job->url;

	if (url[0] == '@') {		/* the address is in a file */
		char *line = malloc(FETCH_URL_MAX);
		int f = open(url + 1, O_RDONLY | O_CLOEXEC), rc = 1;
		ssize_t n = f < 0 || !line ? -1 : read(f, line, FETCH_URL_MAX - 1);

		if (f >= 0)
			close(f);
		if (n > 0) {
			line[n] = 0;
			line[strcspn(line, "\r\n")] = 0;
			job->url = line;
			rc = job->url[0] == '@' ? 1 : run();
			job->url = (char *)url;
		} else {
			say("err", "no address");
		}
		free(line);
		return rc;
	}
	if (!strncmp(url, "ntp://", 6))
		return ntp(url + 6);
	return job->streaming ? stream(url, job->max_height, job->start_s) : get(url, job->post);
}

static void unref(struct fetch_job *j)
{
	if (__atomic_sub_fetch(&j->refs, 1, __ATOMIC_ACQ_REL))
		return;
	free(j->url);
	free(j->post);
	free(j);
}

static void *main_of_job(void *arg)
{
	char line[16];

	job = arg;
	snprintf(line, sizeof(line), "%d", run());
	close(job->out);		/* the reader sees the end of the body first */
	if (job->out2 >= 0)
		close(job->out2);
	say("exit", line);
	close(job->err);
	unref(job);
	return NULL;
}

struct fetch_job *fetch_job_start(const char *url, const char *post, int streaming, int max_height, int start_s,
				  int out, int out2, int err)
{
	struct fetch_job *j = calloc(1, sizeof(*j));
	pthread_attr_t a;
	pthread_t th;
	int rc = -1;

	if (j) {
		j->url = strdup(url);
		j->post = post ? strdup(post) : NULL;
		j->out = out;
		j->out2 = out2;
		j->err = err;
		j->streaming = streaming;
		j->max_height = max_height;
		j->start_s = start_s;
		j->net.fd = j->net2.fd = -1;
		j->refs = 2;
	}
	if (j && j->url && (!post || j->post)) {
		fcntl(out, F_SETFL, fcntl(out, F_GETFL) | O_NONBLOCK);
		pthread_attr_init(&a);
		pthread_attr_setguardsize(&a, 0);
		pthread_attr_setstacksize(&a, STACK);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		rc = pthread_create(&th, &a, main_of_job, j);
		pthread_attr_destroy(&a);
	}
	if (!rc)
		return j;
	close(out);
	if (out2 >= 0)
		close(out2);
	close(err);
	if (j) {
		free(j->url);
		free(j->post);
		free(j);
	}
	return NULL;
}

void fetch_job_drop(struct fetch_job *j)
{
	http_cancel(&j->net);
	http_cancel(&j->net2);
	unref(j);
}
