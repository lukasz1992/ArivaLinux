/*
 * stream.c - the PID set of one client and the RX pipeline (dvr0 -> 64 KiB block -> consumers).
 *
 * RX: dvr0 is read straight into a block.  The new bytes are queued as a (block, offset, length) chunk
 * for each HTTP client (no copy); RTP clients take 7x188 packets directly out of the block (iovecs, see
 * rtp.c).  A block is rotated when it is full; only the RTP remainder (< 1316 bytes) is copied into the
 * next block, so that RTP packets stay whole.  Blocks are freed when the last chunk referencing them is sent.
 */
#include <stdio.h>
#include <string.h>
#include "conn.h"

static struct {
	struct blk *cur;
	uint32_t used;			/* bytes of cur holding TS */
	uint32_t rtp_off;		/* first byte of cur not yet sent as RTP */
} rx;
static uint64_t rx_bytes;
uint64_t dvr_overflows, rx_nomem_bytes;
static uint8_t sink[64 * TS_PKT];	/* where TS goes that nobody can keep */

void stream_init(struct stream *s)
{
	memset(s, 0, sizeof(*s));
}

/* the tuner needs PID_ALL alone when it is wanted (otherwise every packet would arrive twice) */
void stream_apply(struct stream *s)
{
	unsigned p;

	for (p = 0; p < PID_COUNT; p++) {
		int want = s->active && (s->want[PID_ALL] ? p == PID_ALL : (p != PID_ALL && s->want[p]));
		int have = s->ref[p];

		if (want != have) {
			if (tuner_pid_ref(p, want) == 0) {
				s->ref[p] = want;
			} else {
				LOGW("no demux filter for PID %u", p);
				s->ref[p] = 0;
			}
		}
	}
}

static void want_set(struct stream *s, unsigned p, int on)
{
	on = !!on;
	if (s->want[p] == on)
		return;
	s->want[p] = on;
	s->nwant += on ? 1 : -1;
}

int stream_set_pids(struct stream *s, const struct qparams *q)
{
	static uint8_t old[PID_COUNT];
	int oldn = s->nwant;
	unsigned p;

	memcpy(old, s->want, sizeof(old));

	if (q->pids_all) {
		for (p = 0; p < PID_COUNT; p++)
			want_set(s, p, 0);
		want_set(s, PID_ALL, 1);
	} else if (q->pids_none) {
		for (p = 0; p < PID_COUNT; p++)
			want_set(s, p, 0);
	} else if (q->pids_set) {
		for (p = 0; p < PID_COUNT; p++)
			want_set(s, p, PM_GET(q->pids_list, p));
	}
	if (q->have_addpids)
		for (p = 0; p < PID_COUNT; p++)
			if (PM_GET(q->addpids, p))
				want_set(s, p, 1);
	if (q->have_delpids)
		for (p = 0; p < PID_COUNT; p++)
			if (PM_GET(q->delpids, p))
				want_set(s, p, 0);
	if (!s->want[PID_ALL] && s->nwant > MAX_PIDS) {
		memcpy(s->want, old, sizeof(old));
		s->nwant = oldn;
		return -1;
	}
	stream_apply(s);
	return 0;
}

void stream_all(struct stream *s, int on)
{
	unsigned p;

	for (p = 0; p < PID_COUNT; p++)
		want_set(s, p, 0);
	if (on)
		want_set(s, PID_ALL, 1);
	stream_apply(s);
}

void stream_start(struct stream *s)
{
	s->active = 1;
	stream_apply(s);
}

void stream_stop(struct stream *s)
{
	s->active = 0;
	stream_apply(s);
}

/* "all", "none" or the list "17,18,..." (never longer than len-1: "all" then) */
int stream_pidstr(const struct stream *s, char *buf, size_t len)
{
	unsigned p, n = 0;
	size_t used = 0;

	if (s->want[PID_ALL] || s->nwant == 0)
		return snprintf(buf, len, "%s", s->want[PID_ALL] ? "all" : "none");
	for (p = 0; p < PID_ALL; p++) {
		int k;

		if (!s->want[p])
			continue;
		k = snprintf(buf + used, len - used, "%s%u", n ? "," : "", p);
		if (k < 0 || (size_t)k >= len - used)
			return snprintf(buf, len, "all");
		used += k;
		n++;
	}
	return (int)used;
}

uint64_t rx_total_bytes(void)
{
	return rx_bytes;
}

static int consumers(int *http, int *rtp)
{
	unsigned i;

	*http = *rtp = 0;
	for (i = 0; i < NCONN_MAX; i++) {
		struct conn *c = conn_tab[i];

		if (!c || !c->playing)
			continue;
		if (c->kind == CK_HTTP)
			(*http)++;
		else if (c->kind == CK_RTSP && c->have_rtp)
			(*rtp)++;
	}
	return *http + *rtp;
}

static int rx_any_playing(void)
{
	int h, r;

	return consumers(&h, &r) > 0;
}

/* the leftover (< 1316 bytes) moves to a fresh block; the old one lives on for the HTTP chunks */
static void rx_rotate(void)
{
	uint32_t left = rx.used - rx.rtp_off;
	struct blk *nb = blk_alloc();

	if (!nb) {
		static int said;

		if (!said++)
			LOGW("memory low: the client is slower than the stream, TS is dropped (\"nomem_bytes\" counts)");
		rx_nomem_bytes += left;
		blk_free(rx.cur);
		rx.cur = NULL;
		rx.used = rx.rtp_off = 0;
		return;
	}
	if (left)
		memcpy(nb->mem, rx.cur->mem + rx.rtp_off, left);
	blk_free(rx.cur);
	rx.cur = nb;
	rx.used = left;
	rx.rtp_off = 0;
}

static void rx_dispatch(uint32_t old, uint32_t n)
{
	unsigned i;
	int nh, nr;

	consumers(&nh, &nr);
	for (i = 0; i < NCONN_MAX; i++) {
		struct conn *c = conn_tab[i];

		if (c && c->playing && c->kind == CK_HTTP)
			http_queue_chunk(c, rx.cur, old, n);
	}
	if (!nr) {
		rx.rtp_off = rx.used;
		return;
	}
	while (rx.used - rx.rtp_off >= RTP_PAYLOAD) {
		uint32_t nb = (rx.used - rx.rtp_off) / RTP_PAYLOAD * RTP_PAYLOAD;

		for (i = 0; i < NCONN_MAX; i++) {
			struct conn *c = conn_tab[i];

			if (c && c->playing && c->kind == CK_RTSP && c->have_rtp)
				rtp_send_block(&c->rtp, rx.cur, rx.rtp_off, nb);
		}
		rx.rtp_off += nb;
	}
}

void rx_on_readable(void)
{
	int loops;

	for (loops = 0; loops < 8; loops++) {
		uint32_t old;
		size_t room;
		int n;

		if (!rx_any_playing()) {
			/* nobody listens: keep no block, drain the driver */
			rx_reset();
			if (be->read(sink, sizeof(sink)) <= 0)
				return;
			continue;
		}
		if (!rx.cur) {
			rx.cur = blk_alloc();
			if (!rx.cur) {
				/* out of memory: drop, or the readable fd would spin the event loop */
				n = be->read(sink, sizeof(sink));
				if (n > 0)
					rx_nomem_bytes += n;
				return;
			}
			rx.used = rx.rtp_off = 0;
		}
		room = (BLK_SIZE - rx.used) / TS_PKT * TS_PKT;
		if (room == 0) {
			rx_rotate();
			continue;
		}
		n = be->read(rx.cur->mem + rx.used, room);
		if (n <= 0)
			return;
		rx_bytes += n;
		old = rx.used;
		rx.used += n;
		rx_dispatch(old, n);
		if (rx.cur && BLK_SIZE - rx.used < TS_PKT)
			rx_rotate();
	}
}

void rx_flush(void)
{
	int i;

	for (i = 0; i < 256 && be->read(sink, sizeof(sink)) > 0; i++)	/* at most 3 MB: more than the DVR buffer */
		;
	if (rx.cur)
		rx.rtp_off = rx.used;
}

void rx_consumers_changed(void)
{
	if (rx.cur)
		rx.rtp_off = rx.used;		/* a new RTP client starts with the next packet */
}

void rx_reset(void)
{
	if (rx.cur)
		blk_free(rx.cur);
	rx.cur = NULL;
	rx.used = rx.rtp_off = 0;
}
