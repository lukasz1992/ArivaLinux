/*
 * remote.c: a file on a web server, read by the player here and there (remote.h): an MP4 file has tables of some MB,
 * which are read along with the pictures and the sound and are never held whole.
 *
 * Two connections.  The first one reads ahead of what is played into a ring; a piece of what lies behind stays, as
 * the sound may be stored a little before the pictures it belongs to.  Everything else, the tables above all, comes
 * through the second one in windows of 8 KiB; the next window is fetched before it is needed.  The thread of the
 * request reads ahead (and fetches the windows to come), a second one answers the player.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "http.h"
#include "remote.h"

#define BLOCK		65536
#define RING_MAX	13			/* blocks; with those of the windows the application's whole pool */
#define RING_MIN	6
#define WIN		8192
#define WIN_BLOCKS	3
#define WINS		(WIN_BLOCKS * BLOCK / WIN)
#define PIECE		(8 << 20)		/* one request of the first connection */
#define NO_PARTS	"the server does not give parts of files"
#define NEAR		(512 * 1024)		/* this far past what is there: it is waited for */
#ifdef __mips__
#define STACK		(24 * 1024 - 2048)	/* as for a request (fetch.c) */
#else
#define STACK		(256 * 1024)
#endif

struct win { int64_t at; int more; unsigned used; uint8_t *p; };	/* at -1: empty; more: the next one is wanted */

struct remote {
	struct remote_job *j;
	pthread_mutex_t lock, second;		/* second: the second connection */
	pthread_cond_t change;
	uint8_t *ring[RING_MAX], *wins[WIN_BLOCKS];
	size_t len, behind, enough;		/* of the ring; what stays of it behind; what is gathered after a jump */
	int64_t lo, hi, front, jump;		/* the ring has [lo, hi); the furthest read; go there: -1 no */
	struct win win[WINS];
	unsigned tick;
	struct http *http2;
	struct http_reply *reply, *reply2;
	int gather;				/* after a jump or a stall: nothing until `enough` is there */
	int misses;				/* of what is played, one after the other, outside the ring */
	long jumped;
	const char *why;			/* it cannot go on */
	int gone;				/* the player has */
	uint8_t out[REMOTE_MAX];
};

static long ms_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int over(struct remote *m)
{
	return m->gone || m->why || __atomic_load_n(&m->j->net->cancelled, __ATOMIC_RELAXED);
}

/* lock held */
static void wait_ms(struct remote *m, int ms)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	t.tv_nsec += ms * 1000000L;
	t.tv_sec += t.tv_nsec / 1000000000L;
	t.tv_nsec %= 1000000000L;
	pthread_cond_timedwait(&m->change, &m->lock, &t);
}

/* ---- the windows ------------------------------------------------------------------------------------------------- */
static struct win *win_at(struct remote *m, int64_t at)
{
	int i;

	for (i = 0; i < WINS; i++)
		if (m->win[i].at == at)
			return &m->win[i];
	return NULL;
}

/* the window at `at` from the server; 0: it is there.  Either thread, without the lock */
static int win_load(struct remote *m, int64_t at)
{
	int64_t left = m->j->size - at;
	int want = left > WIN ? WIN : (int)left, n = 0, i, try;
	struct win *w = NULL;

	pthread_mutex_lock(&m->second);
	pthread_mutex_lock(&m->lock);
	if (win_at(m, at)) {			/* the other thread was faster */
		pthread_mutex_unlock(&m->lock);
		pthread_mutex_unlock(&m->second);
		return 0;
	}
	for (i = 0; i < WINS; i++)
		if (!w || (int)(m->win[i].used - w->used) < 0)
			w = &m->win[i];
	w->at = -1;
	w->more = 0;
	pthread_mutex_unlock(&m->lock);
	for (try = 0; try < 4 && n < want && !over(m); try++) {
		ssize_t k = 1;

		if (try > 1)
			usleep(500000);
		n = 0;
		http_range(m->http2, at, want);
		if (http_get(m->http2, try & 1 ? m->j->first : m->j->url, NULL, 0, m->reply2) || m->reply2->status != 206) {
			if (m->reply2->status == 200 && try)
				m->why = NO_PARTS;
			continue;
		}
		while (n < want && (k = http_read(m->http2, w->p + n, want - n)) > 0)
			n += k;
		if (n == want) {		/* the end of the body is seen: the connection can be used again */
			uint8_t none;

			http_read(m->http2, &none, 1);
		}
	}
	pthread_mutex_lock(&m->lock);
	if (n == want) {
		w->at = at;
		w->used = ++m->tick;
	}
	pthread_mutex_unlock(&m->lock);
	pthread_mutex_unlock(&m->second);
	return n == want ? 0 : -1;
}

static int from_windows(struct remote *m, int64_t off, uint8_t *out, int n)
{
	while (n) {
		int64_t at = off - off % WIN;
		int in = (int)(off - at), k = WIN - in < n ? WIN - in : n;
		struct win *w;

		pthread_mutex_lock(&m->lock);
		w = win_at(m, at);
		if (w) {
			memcpy(out, w->p + in, k);
			w->used = ++m->tick;
			if (in + k > WIN / 2 && at + WIN < m->j->size && !win_at(m, at + WIN)) {
				w->more = 1;
				pthread_cond_broadcast(&m->change);
			}
		}
		pthread_mutex_unlock(&m->lock);
		if (!w) {
			if (win_load(m, at))
				return -1;
			continue;
		}
		out += k;
		off += k;
		n -= k;
	}
	return 0;
}

/* ---- the player's requests --------------------------------------------------------------------------------------- */
static int from_ring(struct remote *m, int64_t off, uint8_t *out, int n)	/* lock held */
{
	if (m->jump >= 0 || off < m->lo || off + n > m->hi)
		return 0;
	while (n) {
		size_t at = (size_t)(off % (int64_t)m->len);
		int k = BLOCK - at % BLOCK < (size_t)n ? (int)(BLOCK - at % BLOCK) : n;

		memcpy(out, m->ring[at / BLOCK] + at % BLOCK, k);
		out += k;
		off += k;
		n -= k;
	}
	return 1;
}

static int played(struct remote *m, int64_t off, int n)
{
	long since = ms_now();
	int said = 0, rc = -1;

	pthread_mutex_lock(&m->lock);
	for (;;) {
		int64_t end = off + (int64_t)m->enough;

		if (over(m))
			break;
		if (m->jump < 0 && off >= m->lo && off < m->hi + NEAR) {
			if (off > m->front) {
				m->front = off;
				pthread_cond_broadcast(&m->change);
			}
			if (end > m->j->size)
				end = m->j->size;
			if (m->gather && (m->hi >= end || ms_now() - since > 8000))
				m->gather = 0;
			if (!m->gather && from_ring(m, off, m->out, n)) {
				m->misses = 0;
				rc = 0;
				break;
			}
			if (!m->gather && ms_now() - since > 700)
				m->gather = 1;
		} else if (m->jump < 0) {
			/* far from it: go there, unless that has just been done (a file whose sound is stored apart:
			 * then one of the two comes through the windows) */
			int far = off < m->lo - 2 * NEAR || off >= m->hi + NEAR;

			if (far ? ms_now() - m->jumped > 1500 : ++m->misses > 4) {
				m->jump = off;
				m->jumped = ms_now();
				m->misses = 0;
				m->gather = 1;
				pthread_cond_broadcast(&m->change);
			} else {
				pthread_mutex_unlock(&m->lock);
				return from_windows(m, off, m->out, n);
			}
		}
		if (!said && ms_now() - since > 1000) {
			said = 1;
			m->j->tell(m->j->of, "buffer", "0");
		}
		wait_ms(m, 100);
	}
	pthread_mutex_unlock(&m->lock);
	if (said)
		m->j->tell(m->j->of, "buffer", "1");
	return rc;
}

static void *answer(void *arg)
{
	struct remote *m = arg;
	struct remote_ask q;

	while (!over(m)) {
		struct pollfd p = { .fd = m->j->sock, .events = POLLIN };
		struct remote_reply a = { 0 };
		struct iovec v[2] = { { &a, sizeof(a) }, { m->out, 0 } };
		struct msghdr h = { .msg_iov = v, .msg_iovlen = 2 };
		ssize_t r;
		int ok;

		if (poll(&p, 1, 200) <= 0)
			continue;
		r = recv(m->j->sock, &q, sizeof(q), 0);
		if (r < 0 && errno == EINTR)
			continue;
		if (r != sizeof(q))
			break;
		ok = q.n <= REMOTE_MAX && q.off >= 0 && q.off <= m->j->size && q.n <= m->j->size - q.off;
		if (ok && q.kind == REMOTE_DATA) {
			ok = !played(m, q.off, (int)q.n);
		} else if (ok && q.kind == REMOTE_INDEX) {
			pthread_mutex_lock(&m->lock);
			ok = from_ring(m, q.off, m->out, (int)q.n);
			pthread_mutex_unlock(&m->lock);
			ok = ok || !from_windows(m, q.off, m->out, (int)q.n);
		} else if (q.kind != REMOTE_SIZE) {
			ok = 0;
		}
		a.off = q.off;
		a.asked = q.n;
		a.kind = q.kind;
		a.size = m->j->size;
		a.n = ok ? (int)q.n : -1;
		v[1].iov_len = ok ? q.n : 0;
		if (sendmsg(m->j->sock, &h, MSG_NOSIGNAL) < 0)
			break;
	}
	pthread_mutex_lock(&m->lock);
	m->gone = 1;
	pthread_cond_broadcast(&m->change);
	pthread_mutex_unlock(&m->lock);
	return NULL;
}

/* ---- reading ahead ------------------------------------------------------------------------------------------------- */
static void store(struct remote *m, const uint8_t *p, size_t n)
{
	int64_t to = m->hi;

	pthread_mutex_lock(&m->lock);
	if (m->hi + (int64_t)n - (int64_t)m->len > m->lo)	/* what is about to be written over is not there any more */
		m->lo = m->hi + (int64_t)n - (int64_t)m->len;
	pthread_mutex_unlock(&m->lock);
	while (n) {
		size_t at = (size_t)(to % (int64_t)m->len), k = BLOCK - at % BLOCK;

		k = k > n ? n : k;
		memcpy(m->ring[at / BLOCK] + at % BLOCK, p, k);
		p += k;
		to += k;
		n -= k;
	}
	pthread_mutex_lock(&m->lock);
	m->hi = to;
	pthread_cond_broadcast(&m->change);
	pthread_mutex_unlock(&m->lock);
}

static void read_ahead(struct remote *m, uint8_t *buf, size_t size, size_t have)
{
	struct http *http = m->j->http;
	int open = 1, fails = 0, refused = 0, i;

	store(m, buf, have);
	while (!over(m)) {
		int64_t more = -1, left;
		ssize_t n;

		pthread_mutex_lock(&m->lock);
		if (m->jump >= 0) {
			m->lo = m->hi = m->front = m->jump;
			m->jump = -1;
			open = 0;
		}
		for (i = 0; i < WINS && more < 0; i++)
			if (m->win[i].more) {
				m->win[i].more = 0;
				more = m->win[i].at + WIN;
			}
		left = m->j->size - m->hi;
		if (more < 0 && (!left || m->hi - m->front >= (int64_t)(m->len - m->behind))) {
			wait_ms(m, 200);
			pthread_mutex_unlock(&m->lock);
			continue;
		}
		pthread_mutex_unlock(&m->lock);
		if (more >= 0) {
			win_load(m, more);
			continue;
		}
		if (!open) {
			http_range(http, m->hi, left > PIECE ? PIECE : left);
			if (http_get(http, fails & 1 ? m->j->first : m->j->url, NULL, 0, m->reply) || m->reply->status != 206) {
				refused = m->reply->status;
				if (++fails >= 8 || (refused == 200 && fails > 1)) {
					m->why = refused == 200 ? NO_PARTS :
						 refused ? "refused by the server" : "network error";
					break;
				}
				for (i = 0; i < 5 * fails && !over(m) && m->jump < 0; i++)
					usleep(100000);
				continue;
			}
			open = 1;
		}
		n = http_read(http, buf, (int64_t)size > left ? (size_t)left : size);
		if (n <= 0) {			/* the end of this piece, or of the connection: go on from here */
			open = 0;
			if (n < 0 && ++fails >= 8)
				m->why = "network error";
			continue;
		}
		fails = 0;
		store(m, buf, (size_t)n);
	}
}

const char *remote_run(struct remote_job *j, uint8_t *buf, size_t size, size_t have)
{
	struct remote *m = calloc(1, sizeof(*m));
	const char *why = "out of memory";
	pthread_condattr_t c;
	pthread_attr_t a;
	pthread_t th;
	int i;

	if (!m)
		return why;
	m->j = j;
	m->jump = -1;
	pthread_mutex_init(&m->lock, NULL);
	pthread_mutex_init(&m->second, NULL);
	pthread_condattr_init(&c);
	pthread_condattr_setclock(&c, CLOCK_MONOTONIC);
	pthread_cond_init(&m->change, &c);
	pthread_condattr_destroy(&c);
	m->http2 = http_new(j->net2);
	m->reply = calloc(1, sizeof(*m->reply));
	m->reply2 = calloc(1, sizeof(*m->reply2));
	for (i = 0; i < WIN_BLOCKS; i++) {
		m->wins[i] = j->block_get();
		if (!m->wins[i])
			goto out;
	}
	for (i = 0; i < WINS; i++) {
		m->win[i].at = -1;
		m->win[i].p = m->wins[i / (BLOCK / WIN)] + i % (BLOCK / WIN) * WIN;
	}
	for (i = 0; i < RING_MAX && (m->ring[i] = j->block_get()); i++)
		m->len += BLOCK;
	if (i < RING_MIN || !m->http2 || !m->reply || !m->reply2)
		goto out;
	m->behind = m->len / 4;
	m->enough = m->len / 3;
	pthread_attr_init(&a);
	pthread_attr_setguardsize(&a, 0);
	pthread_attr_setstacksize(&a, STACK);
	i = pthread_create(&th, &a, answer, m);
	pthread_attr_destroy(&a);
	if (i)
		goto out;
	read_ahead(m, buf, size, have);
	why = m->why;
	pthread_mutex_lock(&m->lock);
	pthread_cond_broadcast(&m->change);
	pthread_mutex_unlock(&m->lock);
	http_cancel(j->net2);			/* the other thread may be waiting for the server */
	pthread_join(th, NULL);
out:
	http_free(m->http2);
	free(m->reply);
	free(m->reply2);
	for (i = 0; i < RING_MAX; i++)
		if (m->ring[i])
			j->block_put(m->ring[i]);
	for (i = 0; i < WIN_BLOCKS; i++)
		if (m->wins[i])
			j->block_put(m->wins[i]);
	pthread_cond_destroy(&m->change);
	pthread_mutex_destroy(&m->lock);
	pthread_mutex_destroy(&m->second);
	free(m);
	return why;
}
