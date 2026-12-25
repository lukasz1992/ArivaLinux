/*
 * rtsp.c - RTSP/1.0 over TCP (port cfg.rtsp_port): OPTIONS, DESCRIBE (SDP), SETUP (unicast UDP,
 * client_port), PLAY, TEARDOWN, GET_PARAMETER/SET_PARAMETER (keep-alive).  Errors: 400, 404, 454, 455,
 * 461, 501, 503 like minisatip.  Interleaved TCP, multicast, PAUSE and SRT are not implemented.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include "conn.h"

#define REQ_MAX		(RBUF_MAX + 1)

struct rq {
	char method[16];
	char url[512];
	int has_cseq;
	long cseq;
	char session[40];
	char transport[256];
};

static const char *reason(int code)
{
	switch (code) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 404: return "Not Found";
	case 454: return "Session Not Found";
	case 455: return "Method Not Valid in This State";
	case 461: return "Unsupported Transport";
	case 501: return "Not Implemented";
	case 503: return "Service Unavailable";
	default:  return "Error";
	}
}

int conn_send(struct conn *c, const char *buf, size_t len)
{
	size_t off = 0;
	uint64_t deadline = 0;

	while (off < len) {
		ssize_t n = send(c->fd, buf + off, len - off, MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0) {
			struct pollfd p = { c->fd, POLLOUT, 0 };

			if (errno == EINTR)
				continue;
			/* short replies only (RTSP, HTTP headers/JSON): a client that does not take one within 1 s in all is
			   dropped, so a slow reader cannot hold the whole server (one loop) in here */
			if (!deadline)
				deadline = mono_ms() + 1000;
			if (errno != EAGAIN || mono_ms() >= deadline || poll(&p, 1, 100) < 0)
				return -1;
			continue;
		}
		off += n;
		c->tx_bytes += n;
	}
	return 0;
}

static int reply(struct conn *c, int code, long cseq, const char *extra, const char *body)
{
	char hdr[1024];
	size_t blen = body ? strlen(body) : 0;
	int n;

	n = snprintf(hdr, sizeof(hdr),
		     "RTSP/1.0 %d %s\r\nCSeq: %ld\r\nServer: %s\r\n%sContent-Length: %zu\r\n\r\n",
		     code, reason(code), cseq, SERVER_NAME, extra ? extra : "", blen);
	if (n < 0 || (size_t)n >= sizeof(hdr))
		return -1;
	if (conn_send(c, hdr, n) < 0)
		return -1;
	if (body && blen && conn_send(c, body, blen) < 0)
		return -1;
	return 0;
}

/* "a-b" after client_port= in the Transport header */
static int parse_client_port(const char *t, int *rtp, int *rtcp)
{
	const char *p = strstr(t, "client_port=");
	char *e;
	long a, b;

	if (!p)
		return -1;
	p += 12;
	a = strtol(p, &e, 10);
	if (e == p || *e != '-')
		return -1;
	p = e + 1;
	b = strtol(p, &e, 10);
	if (e == p || a < 1 || a > 65534 || b < 1 || b > 65535)
		return -1;
	*rtp = (int)a;
	*rtcp = (int)b;
	return 0;
}

static const char *query_of(const char *url)
{
	const char *q = strchr(url, '?');

	return q ? q + 1 : "";
}

/* the SDP (RFC 4566), the same layout as minisatip's, with a fixed pids=0 in the fmtp */
void rtsp_describe(char *out, size_t outlen, uint32_t sid, const char *localhost, const struct tune_req *req)
{
	const struct tune_req *tr = req ? req : (tuner_is_tuned() ? tuner_cur() : NULL);
	struct tune_req def;
	struct be_stats st;
	char fmtp[1024];

	if (!tr) {
		params_defaults(&def);
		tr = &def;
	}
	if (tuner_stats(&st) < 0 || req)
		memset(&st, 0, sizeof(st));		/* a DESCRIBE with parameters: no live signal */
	ses1_format(fmtp, sizeof(fmtp), tr, &st, tuner_is_tuned() || req != NULL, "0");
	snprintf(out, outlen,
		 "v=0\r\n"
		 "o=- %010u %010u IN IP4 %s\r\n"
		 "s=SatIPServer:1 1,0,0\r\n"
		 "t=0 0\r\n"
		 "m=video 0 RTP/AVP 33\r\n"
		 "c=IN IP4 0.0.0.0\r\n"
		 "a=control:stream=1\r\n"
		 "a=fmtp:33 %s\r\n"
		 "a=sendonly\r\n",
		 sid, sid, localhost, fmtp);
}

static int do_options(struct conn *c, const struct rq *r)
{
	return reply(c, 200, r->cseq, "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n", NULL);
}

static int do_describe(struct conn *c, const struct rq *r)
{
	char sdp[1536], hdr[256];
	struct qparams q;
	uint32_t sid = rand32() & 0x7fffffff;

	if (params_parse(query_of(r->url), &q) < 0)
		return reply(c, 400, r->cseq, NULL, NULL);
	if (q.have_tune) {
		/* DESCRIBE with parameters: report them; the tuner is not touched */
		if (!q.have_src) q.tr.src = 1;
		if (!q.have_sr) q.tr.sr_ksps = 27500;
		rtsp_describe(sdp, sizeof(sdp), sid, c->local_ip, &q.tr);
	} else
		rtsp_describe(sdp, sizeof(sdp), sid, c->local_ip, NULL);
	snprintf(hdr, sizeof(hdr), "Content-Base: rtsp://%s/\r\nContent-Type: application/sdp\r\n", c->local_ip);
	return reply(c, 200, r->cseq, hdr, sdp);
}

static int session_ok(const struct conn *c, const struct rq *r)
{
	return c->sid[0] && !strncmp(r->session, c->sid, strlen(c->sid)) &&
	       (r->session[strlen(c->sid)] == 0 || r->session[strlen(c->sid)] == ';');
}

static int do_setup(struct conn *c, const struct rq *r)
{
	char hdr[512];
	int cp_rtp, cp_rtcp, sp_rtp = 0, sp_rtcp = 0, rc;

	if (c->owns && r->session[0] && !session_ok(c, r))
		return reply(c, 454, r->cseq, NULL, NULL);
	if (session_busy_for(c))
		return reply(c, 503, r->cseq, NULL, NULL);
	if (strstr(r->transport, "multicast"))
		return reply(c, 461, r->cseq, NULL, NULL);
	if (parse_client_port(r->transport, &cp_rtp, &cp_rtcp) < 0)
		return reply(c, 400, r->cseq, NULL, NULL);
	rc = session_apply(c, query_of(r->url), 1);
	if (rc)
		return reply(c, rc, r->cseq, NULL, NULL);
	if (c->have_rtp)
		rtp_close(&c->rtp);
	if (rtp_open(&c->rtp, c->peer_ip, cp_rtp, cp_rtcp, &sp_rtp, &sp_rtcp, cfg.bind_ip) < 0) {
		session_close(c);
		return reply(c, 503, r->cseq, NULL, NULL);
	}
	c->have_rtp = 1;
	if (!c->sid[0])
		snprintf(c->sid, sizeof(c->sid), "%08X", rand32());
	c->alive = 1;
	snprintf(hdr, sizeof(hdr),
		 "Session: %s;timeout=%d\r\n"
		 "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X\r\n",
		 c->sid, SESSION_TIMEOUT_S, cp_rtp, cp_rtcp, sp_rtp, sp_rtcp, c->rtp.ssrc);
	return reply(c, 200, r->cseq, hdr, NULL);
}

static int do_play(struct conn *c, const struct rq *r)
{
	char hdr[160];
	int rc;

	if (!c->owns || !session_ok(c, r))
		return reply(c, 454, r->cseq, NULL, NULL);
	if (!c->have_rtp)
		return reply(c, 455, r->cseq, NULL, NULL);
	if (query_of(r->url)[0]) {
		rc = session_apply(c, query_of(r->url), 0);
		if (rc)
			return reply(c, rc, r->cseq, NULL, NULL);
	}
	if (!tuner_is_tuned())
		return reply(c, 503, r->cseq, NULL, NULL);
	if (!c->playing) {
		c->playing = 1;
		stream_start(&c->str);
		rx_consumers_changed();
		LOGI("RTP to %s started", c->peer_ip);
	}
	c->alive = 1;
	snprintf(hdr, sizeof(hdr), "Session: %s;timeout=%d\r\n", c->sid, SESSION_TIMEOUT_S);
	return reply(c, 200, r->cseq, hdr, NULL);
}

static int do_teardown(struct conn *c, const struct rq *r)
{
	if (c->sid[0] && r->session[0] && !session_ok(c, r))
		return reply(c, 454, r->cseq, NULL, NULL);
	if (c->owns || c->str.nwant)
		session_close(c);
	c->sid[0] = 0;
	return reply(c, 200, r->cseq, NULL, NULL);
}

static int do_keepalive(struct conn *c, const struct rq *r)
{
	if (!session_ok(c, r))
		return reply(c, 454, r->cseq, NULL, NULL);
	c->alive = 1;
	return reply(c, 200, r->cseq, NULL, NULL);
}

/* one request line + headers (the body, if any, is ignored) */
static int parse(const char *req, struct rq *r)
{
	const char *p = req, *e;

	memset(r, 0, sizeof(*r));
	e = strstr(p, "\r\n");
	if (!e)
		return -1;
	if (sscanf(p, "%15s %511s", r->method, r->url) != 2)
		return -1;
	if (e - p < 9 || memcmp(e - 9, " RTSP/1.0", 9))	/* the request line, not some header */
		return -1;
	p = e + 2;
	while (*p && !(p[0] == '\r' && p[1] == '\n')) {
		e = strstr(p, "\r\n");
		if (!e)
			break;
		if (!strncasecmp(p, "CSeq:", 5)) {
			r->cseq = strtol(p + 5, NULL, 10);
			r->has_cseq = 1;
		} else if (!strncasecmp(p, "Session:", 8)) {
			const char *v = p + 8;
			while (*v == ' ')
				v++;
			snprintf(r->session, sizeof(r->session), "%.*s", (int)(e - v), v);
		} else if (!strncasecmp(p, "Transport:", 10)) {
			snprintf(r->transport, sizeof(r->transport), "%.*s", (int)(e - (p + 10)), p + 10);
		}
		p = e + 2;
	}
	return r->has_cseq ? 0 : -2;
}

static int request(struct conn *c, const char *req)
{
	struct rq r;
	int rc;

	rc = parse(req, &r);
	if (rc < 0)			/* bad request line, or no CSeq */
		return reply(c, 400, 0, NULL, NULL);
	c->last_ms = mono_ms();
	if (!strcmp(r.method, "OPTIONS"))
		return do_options(c, &r);
	if (!strcmp(r.method, "DESCRIBE"))
		return do_describe(c, &r);
	if (!strcmp(r.method, "SETUP"))
		return do_setup(c, &r);
	if (!strcmp(r.method, "PLAY"))
		return do_play(c, &r);
	if (!strcmp(r.method, "TEARDOWN"))
		return do_teardown(c, &r);
	if (!strcmp(r.method, "GET_PARAMETER") || !strcmp(r.method, "SET_PARAMETER"))
		return do_keepalive(c, &r);
	return reply(c, 501, r.cseq, NULL, NULL);
}

/* Content-Length of the request in rbuf[0, hlen) (headers only), 0 without one, -1 when bad */
static long content_length(const char *rbuf, size_t hlen)
{
	const char *p = rbuf;

	while ((p = memmem(p, hlen - (size_t)(p - rbuf), "\r\n", 2)) && (size_t)(p - rbuf) + 2 < hlen) {
		p += 2;
		if (!strncasecmp(p, "Content-Length:", 15)) {
			char *e;
			long v = strtol(p + 15, &e, 10);

			return v < 0 || v > RBUF_MAX / 2 ? -1 : v;
		}
	}
	return 0;
}

/* consumes complete requests from c->rbuf (a body, e.g. SET_PARAMETER's, is skipped); -1 = close the connection */
int rtsp_handle(struct conn *c)
{
	static char req[REQ_MAX];	/* static: one request at a time, keeps the 32 KB stack free */
	for (;;) {
		char *end = memmem(c->rbuf, c->rlen, "\r\n\r\n", 4);
		size_t reqlen;

		if (!end) {
			if (c->rlen >= RBUF_MAX) {
				reply(c, 400, 0, NULL, NULL);
				return -1;
			}
			return 0;
		}
		reqlen = (size_t)(end + 4 - c->rbuf);
		long body = content_length(c->rbuf, reqlen);

		if (body < 0 || reqlen + (size_t)body > RBUF_MAX) {
			reply(c, 400, 0, NULL, NULL);
			return -1;
		}
		if (c->rlen < reqlen + (size_t)body)
			return 0;		/* the body is still coming */
		memcpy(req, c->rbuf, reqlen);
		req[reqlen] = 0;
		reqlen += (size_t)body;
		memmove(c->rbuf, c->rbuf + reqlen, c->rlen - reqlen);
		c->rlen -= reqlen;
		if (request(c, req) < 0)
			return -1;
	}
}
