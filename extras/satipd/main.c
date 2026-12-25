/*
 * main.c - satipd: options, listeners (RTSP, HTTP), the single epoll loop, the 100 ms tick
 * (RTCP receive/send, stats cache, liveness every 3 s, idle connections).
 *
 * Usage: satipd [-p rtsp_port] [-P http_port] [-b bind_ip] [-a adapter] [-L lnb_low] [-H lnb_high]
 *               [-S lnb_switch_mhz] [-n] [-c buf_cap_bytes] [-R rtcp_ms] [-F] [-f ts_file] [-v]...
 *               [-A src_map]
 *   -A SRC[-END]:ADAPTER:POSITION,...  virtual satellites (params.c)
 *   -n   no DiSEqC 1.0 (voltage/tone only)      -F  fake backend (host tests)
 *   -H 0 single LO                               -v  more log (-vv debug)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include "conn.h"

uint64_t start_ms;
static int ep = -1, listen_rtsp_fd = -1, listen_http_fd = -1, timer_fd = -1;
static volatile sig_atomic_t quit;
static int nconn;
static struct evh h_lrtsp = { EV_LISTEN_RTSP, -1, NULL };
static struct evh h_lhttp = { EV_LISTEN_HTTP, -1, NULL };
static struct evh h_dvr = { EV_DVR, -1, NULL };
static struct evh h_timer = { EV_TIMER, -1, NULL };

static void usage(FILE *f)
{
	fprintf(f, "usage: satipd [-p rtsp_port] [-P http_port] [-b bind_ip] [-a adapter] [-L lnb_low]\n"
		   "              [-H lnb_high] [-S lnb_switch_mhz] [-n] [-c buf_cap] [-R rtcp_ms]\n"
		   "              [-A src_map]\n"
		   "              [-F] [-f ts_file] [-v]...\n");
}

static void on_signal(int s)
{
	(void)s;
	quit = 1;
}

static int ep_add(int fd, uint32_t events, void *ptr)
{
	struct epoll_event e;

	memset(&e, 0, sizeof(e));
	e.events = events;
	e.data.ptr = ptr;
	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
}

void conn_set_out(struct conn *c, int on)
{
	struct epoll_event e;

	if (c->want_out == !!on)
		return;
	c->want_out = !!on;
	memset(&e, 0, sizeof(e));
	e.events = EPOLLIN | EPOLLRDHUP | (on ? EPOLLOUT : 0);
	e.data.ptr = &c->h_tcp;
	epoll_ctl(ep, EPOLL_CTL_MOD, c->fd, &e);
}

static int listen_on(int port, const char *ip)
{
	struct sockaddr_in a;
	int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
		LOGE("bad bind address %s", ip);
		close(fd);
		return -1;
	}
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 8) < 0) {
		LOGE("listen on %s:%d: %s", ip, port, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void conn_destroy(struct conn *c)
{
	unsigned i;

	session_close(c);
	if (c->kind == CK_HTTP && c->playing) {
		struct linger l = { 1, 0 };	/* close with RST: the kernel drops what is not sent yet, now */

		setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
	}
	http_queue_clear(c);
	epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, NULL);
	close(c->fd);
	for (i = 0; i < NCONN_MAX; i++)
		if (conn_tab[i] == c)
			conn_tab[i] = NULL;
	LOGI("%s closed (%s)", c->kind == CK_RTSP ? "RTSP" : "HTTP", c->peer_ip);
	nconn--;
	free(c);
}

static void accept_loop(int type)
{
	int lfd = type == EV_LISTEN_RTSP ? listen_rtsp_fd : listen_http_fd;

	for (;;) {
		struct sockaddr_in pa, la;
		socklen_t sl = sizeof(pa);
		struct conn *c;
		unsigned i;
		int fd = accept4(lfd, (struct sockaddr *)&pa, &sl, SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (fd < 0)
			break;
		if (nconn >= NCONN_MAX) {
			LOGW("too many connections");
			close(fd);
			continue;
		}
		c = calloc(1, sizeof(*c));
		if (!c) {
			close(fd);
			continue;
		}
		c->kind = type == EV_LISTEN_RTSP ? CK_RTSP : CK_HTTP;
		if (c->kind == CK_HTTP) {
			/* HTTP has no keepalive requests and a quiet stream (no lock, a silent PID) sends nothing: the TCP
			   connection is the session, its liveness is TCP keepalive with the same numbers (session.c) */
			int on = 1, idle = SESSION_TIMEOUT_S, intvl = CHECK_PERIOD_MS / 1000, cnt = CHECK_MISSES_MAX;

			setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
			setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
			setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
			setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
			/* keepalive does not run while data waits for an ACK: a dead link would be noticed minutes later */
			{
				unsigned ms = 10000;

				setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof(ms));
			}
		}
		c->fd = fd;
		c->h_tcp.type = EV_CONN;
		c->h_tcp.fd = fd;
		c->h_tcp.c = c;
		c->last_ms = mono_ms();
		stream_init(&c->str);
		inet_ntop(AF_INET, &pa.sin_addr, c->peer_ip, sizeof(c->peer_ip));
		sl = sizeof(la);
		if (getsockname(fd, (struct sockaddr *)&la, &sl) == 0)
			inet_ntop(AF_INET, &la.sin_addr, c->local_ip, sizeof(c->local_ip));
		if (ep_add(fd, EPOLLIN | EPOLLRDHUP, &c->h_tcp) < 0) {
			close(fd);
			free(c);
			continue;
		}
		for (i = 0; i < NCONN_MAX && conn_tab[i]; i++)
			;
		conn_tab[i] = c;
		nconn++;
		LOGI("%s connection from %s", c->kind == CK_RTSP ? "RTSP" : "HTTP", c->peer_ip);
	}
}

static void conn_event(struct conn *c, uint32_t ev)
{
	static char buf[RBUF_MAX];	/* static: the 32 KB user stack is small */

	if (c->kind == CK_HTTP && (ev & EPOLLOUT)) {
		int r = http_queue_flush(c);

		if (r < 0) {
			c->kill = 1;
			return;
		}
		conn_set_out(c, r == 0);
	}
	if (!(ev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)))
		return;
	if (c->kind == CK_RTSP) {
		ssize_t n = recv(c->fd, c->rbuf + c->rlen, RBUF_MAX - c->rlen, MSG_DONTWAIT);

		if (n == 0 || (n < 0 && errno != EAGAIN)) {
			c->kill = 1;
			return;
		}
		if (n > 0) {
			c->rlen += (size_t)n;
			c->last_ms = mono_ms();
			if (rtsp_handle(c) < 0)
				c->kill = 1;
		}
	} else if (!c->playing) {
		ssize_t n = recv(c->fd, c->rbuf + c->rlen, RBUF_MAX - 1 - c->rlen, MSG_DONTWAIT);

		if (n == 0 || (n < 0 && errno != EAGAIN)) {
			c->kill = 1;
			return;
		}
		if (n > 0) {
			c->rlen += (size_t)n;
			c->rbuf[c->rlen] = 0;
			if (strstr(c->rbuf, "\r\n\r\n") || c->rlen >= RBUF_MAX - 1) {
				if (c->rlen >= RBUF_MAX - 1 && !strstr(c->rbuf, "\r\n\r\n"))
					c->kill = 1;
				else
					http_serve(c, c->rbuf);
			}
		}
	} else {
		/* streaming: the client talks but we do not care; EOF means it went away */
		ssize_t n = recv(c->fd, buf, sizeof(buf), MSG_DONTWAIT);

		if (n == 0 || (n < 0 && errno != EAGAIN)) {
			c->kill = 1;
			return;
		}
		if (n > 0)
			c->alive = 1;
	}
}

/* sends what is queued for every HTTP client right after new TS was queued */
static void flush_http(void)
{
	unsigned i;

	for (i = 0; i < NCONN_MAX; i++) {
		struct conn *c = conn_tab[i];
		int r;

		if (!c || c->kind != CK_HTTP || !c->playing || !c->qhead)
			continue;
		r = http_queue_flush(c);
		if (r < 0)
			c->kill = 1;
		else
			conn_set_out(c, r == 0);
	}
}

/* RTCP: receiver reports from the client (alive), SR/SDES/APP towards it (SES1 status) */
static void rtcp_tick(struct conn *c)
{
	char pids[400], ses1[900];
	struct be_stats st;

	if (!c->have_rtp)
		return;
	if (rtp_read_rtcp(&c->rtp))
		c->alive = 1;
	if (!c->playing)
		return;
	stream_pidstr(&c->str, pids, sizeof(pids));
	if (tuner_stats(&st) < 0)
		memset(&st, 0, sizeof(st));
	ses1_format(ses1, sizeof(ses1), tuner_cur(), &st, tuner_is_tuned(), pids);
	rtp_rtcp_maybe(&c->rtp, ses1);
}

static void on_tick(void)
{
	static uint64_t last_stats, last_check;
	uint64_t now;
	unsigned i;
	uint64_t exp;

	if (read(timer_fd, &exp, sizeof(exp)) < 0)
		return;
	now = mono_ms();
	for (i = 0; i < NCONN_MAX; i++) {
		struct conn *c = conn_tab[i];

		if (!c)
			continue;
		if (c->kind == CK_RTSP)
			rtcp_tick(c);
		if (!c->owns && !c->playing && now - c->last_ms > IDLE_CONN_MS) {
			LOGI("idle connection %s closed", c->peer_ip);
			c->kill = 1;
		}
	}
	if (now - last_stats >= 1000) {
		last_stats = now;
		tuner_refresh_stats();
	}
	if (now - last_check >= CHECK_PERIOD_MS) {
		last_check = now;
		session_tick(now);
	}
}

static int parse_args(int argc, char **argv)
{
	const char *map = NULL;		/* parsed at the end: it needs -a */
	int o;

	cfg.rtsp_port = 554;
	cfg.http_port = 8875;
	cfg.bind_ip = "0.0.0.0";
	cfg.adapter = 0;
	cfg.lnb_low = 9750;
	cfg.lnb_high = 10600;
	cfg.lnb_switch = 11700;
	cfg.diseqc = 1;
	cfg.buf_cap = 8u * 1024 * 1024;
	cfg.rtcp_ms = RTCP_PERIOD_MS;
	for (o = 0; o < SRC_MAX; o++)
		cfg.src_map[o] = o < 4 ? (uint8_t)o : SRC_NONE;
	while ((o = getopt(argc, argv, "p:P:b:a:L:H:S:nc:R:A:Ff:vh")) != -1) {
		switch (o) {
		case 'p': cfg.rtsp_port = atoi(optarg); break;
		case 'P': cfg.http_port = atoi(optarg); break;
		case 'b': cfg.bind_ip = optarg; break;
		case 'a': cfg.adapter = atoi(optarg); break;
		case 'L': cfg.lnb_low = atoi(optarg); break;
		case 'H': cfg.lnb_high = atoi(optarg); break;
		case 'S': cfg.lnb_switch = atoi(optarg); break;
		case 'n': cfg.diseqc = 0; break;
		case 'c': cfg.buf_cap = (size_t)strtoul(optarg, NULL, 10); break;
		case 'R': cfg.rtcp_ms = atoi(optarg); break;
		case 'A': map = optarg; break;
#ifdef WITH_FAKE
		case 'F': cfg.backend_fake = 1; break;
		case 'f': cfg.fake_file = optarg; cfg.backend_fake = 1; break;
#endif
		case 'v': cfg.verbose++; break;
		case 'h': usage(stdout); return -1;
		default: usage(stderr); return -1;
		}
	}
	if (cfg.rtsp_port < 1 || cfg.rtsp_port > 65535 || cfg.http_port < 1 || cfg.http_port > 65535 ||
	    cfg.rtcp_ms < 20 || cfg.buf_cap < BLK_SIZE || cfg.lnb_low <= 0 || cfg.lnb_low > 20000 ||
	    cfg.lnb_high < 0 || cfg.lnb_high > 20000 || cfg.lnb_switch <= 0 || cfg.lnb_switch > 20000)	/* MHz; -H 0: single LO */
		return -1;
	if (map && parse_src_map(map, cfg.adapter, cfg.src_map) < 0)
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	struct sigaction sa;
	struct epoll_event evs[32];
	struct itimerspec it = { { 0, TICK_MS * 1000000 }, { 0, TICK_MS * 1000000 } };
	int ts_fd, i;

	if (parse_args(argc, argv) < 0)
		return 2;
	signal(SIGPIPE, SIG_IGN);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	rand_seed();
	start_ms = mono_ms();
#ifdef WITH_FAKE
	be = cfg.backend_fake ? &be_fake_ops : &be_dvb_ops;
#else
	be = &be_dvb_ops;
#endif

	ts_fd = tuner_init();
	if (ts_fd < 0) {
		LOGE("backend %s: cannot open the tuner", be ? be->name : "?");
		return 1;
	}
	listen_rtsp_fd = listen_on(cfg.rtsp_port, cfg.bind_ip);
	listen_http_fd = listen_on(cfg.http_port, cfg.bind_ip);
	if (listen_rtsp_fd < 0 || listen_http_fd < 0)
		return 1;
	timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (timer_fd < 0 || timerfd_settime(timer_fd, 0, &it, NULL) < 0) {
		LOGE("timerfd: %s", strerror(errno));
		return 1;
	}
	ep = epoll_create1(EPOLL_CLOEXEC);
	if (ep < 0) {
		LOGE("epoll_create1: %s", strerror(errno));
		return 1;
	}
	h_lrtsp.fd = listen_rtsp_fd;
	h_lhttp.fd = listen_http_fd;
	h_dvr.fd = ts_fd;
	h_timer.fd = timer_fd;
	if (ep_add(listen_rtsp_fd, EPOLLIN, &h_lrtsp) < 0 || ep_add(listen_http_fd, EPOLLIN, &h_lhttp) < 0 ||
	    ep_add(ts_fd, EPOLLIN, &h_dvr) < 0 || ep_add(timer_fd, EPOLLIN, &h_timer) < 0) {
		LOGE("epoll_ctl: %s", strerror(errno));
		return 1;
	}
	LOGI("satipd: RTSP %s:%d, HTTP %s:%d, backend %s, adapter %d",
	     cfg.bind_ip, cfg.rtsp_port, cfg.bind_ip, cfg.http_port, be->name, cfg.adapter);

	while (!quit) {
		int n = epoll_wait(ep, evs, 32, -1);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			LOGE("epoll_wait: %s", strerror(errno));
			break;
		}
		for (i = 0; i < n; i++) {
			struct evh *h = evs[i].data.ptr;

			switch (h->type) {
			case EV_LISTEN_RTSP:
			case EV_LISTEN_HTTP:
				accept_loop(h->type);
				break;
			case EV_CONN:
				conn_event(h->c, evs[i].events);
				break;
			case EV_DVR:
				rx_on_readable();
				flush_http();
				break;
			case EV_TIMER:
				on_tick();
				break;
			}
		}
		for (i = 0; i < NCONN_MAX; i++)
			if (conn_tab[i] && conn_tab[i]->kill)
				conn_destroy(conn_tab[i]);
	}
	for (i = 0; i < NCONN_MAX; i++)
		if (conn_tab[i])
			conn_destroy(conn_tab[i]);
	tuner_release();
	rx_reset();
	LOGI("satipd stopped");
	return 0;
}
