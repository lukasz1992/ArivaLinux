/*
 * session.c - who holds the tuner (one owner for now), the SAT>IP parameters applied to a connection,
 * and the liveness check: every CHECK_PERIOD_MS a session without activity counts one miss; after
 * CHECK_MISSES_MAX misses the session is dropped (pids off, tuner released, connection closed).
 */
#include <string.h>
#include "conn.h"

struct conn *conn_tab[NCONN_MAX];
struct conn *session_owner;

int session_busy_for(struct conn *c)
{
	return session_owner && session_owner != c;
}

/* query -> tuning and PIDs.  Only the owner may change the tuner; a new owner claims it here. */
int session_apply(struct conn *c, const char *query, int is_setup)
{
	struct qparams q;
	int have_pids_param, new_owner = !session_owner;

	if (params_parse(query, &q) < 0)
		return 400;
	if (session_busy_for(c))
		return 503;
	if (q.have_tune) {
		struct tune_req r = q.tr;

		if (!q.have_src)
			r.src = 1;
		if (!q.have_sr)
			r.sr_ksps = 27500;
		if (tuner_tune(&r) < 0)
			return 503;
	} else if (!tuner_is_tuned())
		return 404;				/* no tuning parameters and nothing tuned */
	if (!session_owner) {
		session_owner = c;
		c->owns = 1;
	}
	have_pids_param = q.pids_all || q.pids_none || q.pids_set || q.have_addpids || q.have_delpids;
	if (!have_pids_param && q.have_tune && c->str.nwant == 0)
		stream_all(&c->str, 1);			/* no pids= at all: the whole transponder */
	else if (stream_set_pids(&c->str, &q) < 0) {
		LOGW("client %s: more than %d PIDs: refused", c->peer_ip, MAX_PIDS);
		if (new_owner)
			session_close(c);
		return 503;
	}
	(void)is_setup;
	return 0;
}

/* the connection gives its session back: its PIDs go, the tuner is released when it was the owner */
void session_close(struct conn *c)
{
	if (c->str.active)
		stream_stop(&c->str);
	stream_all(&c->str, 0);
	if (c->have_rtp) {
		rtp_close(&c->rtp);
		c->have_rtp = 0;
	}
	c->playing = 0;
	if (session_owner == c) {
		session_owner = NULL;
		tuner_release();
		rx_reset();
		LOGI("session closed, tuner released");
	}
	c->owns = 0;
	rx_consumers_changed();
}

void session_tick(uint64_t now_ms)
{
	unsigned i;

	(void)now_ms;
	for (i = 0; i < NCONN_MAX; i++) {
		struct conn *c = conn_tab[i];

		if (!c || !c->owns || c->kind == CK_HTTP)	/* HTTP: TCP keepalive (main.c), the socket error closes it */
			continue;
		if (c->alive) {
			c->alive = 0;
			c->misses = 0;
			continue;
		}
		if (++c->misses < CHECK_MISSES_MAX)
			continue;
		LOGW("client %s: no activity for %d checks, session dropped", c->peer_ip, CHECK_MISSES_MAX);
		session_close(c);
		c->misses = 0;
		c->alive = 0;
		c->owns = 0;
		c->playing = 0;
		c->kill = 1;				/* main.c closes the connection */
	}
}
