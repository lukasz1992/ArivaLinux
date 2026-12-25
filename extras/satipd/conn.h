/*
 * conn.h - one TCP connection (RTSP or HTTP) and, when it owns the tuner, its session; the protocol
 * functions shared by main.c, session.c, rtsp.c, http.c, stream.c.
 */
#ifndef CONN_H
#define CONN_H

#include <netinet/in.h>
#include "satipd.h"

#define RBUF_MAX	4096

enum { CK_RTSP = 1, CK_HTTP };
enum { EV_LISTEN_RTSP = 1, EV_LISTEN_HTTP, EV_CONN, EV_DVR, EV_TIMER };

struct conn;
struct evh {				/* epoll data.ptr points to one of these */
	int type;			/* EV_* */
	int fd;
	struct conn *c;			/* NULL for listeners, dvr, timer */
};

struct chunk {				/* a piece of a block queued for an HTTP client */
	struct chunk *next;
	struct blk *b;
	uint32_t off, len, sent;
};

struct conn {
	int kind;			/* CK_RTSP / CK_HTTP */
	int fd;
	struct evh h_tcp;
	char peer_ip[INET_ADDRSTRLEN];
	char local_ip[INET_ADDRSTRLEN];
	uint64_t last_ms;		/* last activity */
	char rbuf[RBUF_MAX];
	size_t rlen;
	int owns;			/* holds the tuner */
	int playing;			/* RTP PLAY done / HTTP body streaming */
	int alive;			/* activity since the last liveness check */
	int misses;
	int want_out;			/* EPOLLOUT registered */
	int kill;			/* close at the end of this loop turn */
	char sid[16];			/* RTSP session id */
	struct rtp_out rtp;
	int have_rtp;
	struct stream str;		/* PIDs of this client */
	struct chunk *qhead, *qtail;	/* HTTP send queue */
	size_t qbytes;
	uint64_t qdrops;
	uint64_t tx_bytes;
};

extern struct conn *conn_tab[NCONN_MAX];
extern struct conn *session_owner;	/* the connection holding the tuner, or NULL */
extern uint64_t start_ms;

/* main.c */
void conn_set_out(struct conn *c, int on);

/* session.c */
int session_apply(struct conn *c, const char *query, int is_setup);	/* 0, 400, 404, 503 */
void session_close(struct conn *c);
void session_tick(uint64_t now_ms);
int session_busy_for(struct conn *c);

/* rtsp.c */
int conn_send(struct conn *c, const char *buf, size_t len);
int rtsp_handle(struct conn *c);
void rtsp_describe(char *out, size_t outlen, uint32_t sid, const char *localhost, const struct tune_req *req);

/* http.c */
void http_serve(struct conn *c, const char *req);
void http_queue_chunk(struct conn *c, struct blk *b, uint32_t off, uint32_t len);
int http_queue_flush(struct conn *c);	/* 1 empty, 0 queued, -1 error */
void http_queue_clear(struct conn *c);
uint64_t http_queue_bytes(void);
uint64_t http_dropped(void);
void http_state_json(char *buf, size_t len);
void http_bandwidth_json(char *buf, size_t len);

#endif
