/*
 * http.c - HTTP/1.1 on port cfg.http_port: GET /?<sat>params -> raw TS (video/mp2t, Connection: close),
 * /desc.xml (UPnP device description, X_SATIPCAP DVBS2-1), /state.json, /bandwidth.json.
 * The TS of an HTTP client waits in a queue of chunks (block, offset, length); the queue is capped by
 * cfg.buf_cap bytes, further TS is dropped and counted.  A chunk is sent with writev() straight from the
 * block; the block is freed after its last chunk is sent.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include "conn.h"

static uint64_t drops_total;

void http_queue_chunk(struct conn *c, struct blk *b, uint32_t off, uint32_t len)
{
	struct chunk *k;

	if (!len)
		return;
	k = c->qtail;
	if (k && k->b == b && k->off + k->len == off && c->qbytes + len <= cfg.buf_cap) {
		k->len += len;			/* goes on where the last piece ends: one piece */
		c->qbytes += len;
		return;
	}
	if (c->qbytes + len > cfg.buf_cap || !(k = malloc(sizeof(*k)))) {
		c->qdrops += len;
		drops_total += len;
		return;
	}
	k->next = NULL;
	k->b = b;
	blk_ref(b);
	k->off = off;
	k->len = len;
	k->sent = 0;
	if (c->qtail)
		c->qtail->next = k;
	else
		c->qhead = k;
	c->qtail = k;
	c->qbytes += len;
}

/* 1 = queue empty, 0 = still queued (socket full), -1 = error: close the client */
int http_queue_flush(struct conn *c)
{
	struct iovec iov[16];
	struct chunk *k;
	int n = 0;
	ssize_t w;
	size_t left;

	for (k = c->qhead; k && n < 16; k = k->next, n++) {
		iov[n].iov_base = k->b->mem + k->off + k->sent;
		iov[n].iov_len = k->len - k->sent;
	}
	if (!n)
		return 1;
	w = writev(c->fd, iov, n);
	if (w < 0)
		return (errno == EAGAIN || errno == EINTR) ? 0 : -1;
	c->alive = 1;				/* the socket accepted data: the client is alive */
	c->tx_bytes += w;
	left = (size_t)w;
	while (left && c->qhead) {
		size_t rem;

		k = c->qhead;
		rem = k->len - k->sent;
		if (left >= rem) {
			left -= rem;
			c->qbytes -= rem;
			c->qhead = k->next;
			if (!c->qhead)
				c->qtail = NULL;
			blk_free(k->b);
			free(k);
		} else {
			k->sent += left;
			c->qbytes -= left;
			left = 0;
		}
	}
	return c->qhead ? 0 : 1;
}

void http_queue_clear(struct conn *c)
{
	while (c->qhead) {
		struct chunk *k = c->qhead;

		c->qhead = k->next;
		blk_free(k->b);
		free(k);
	}
	c->qtail = NULL;
	c->qbytes = 0;
}

uint64_t http_queue_bytes(void)
{
	uint64_t t = 0;
	unsigned i;

	for (i = 0; i < NCONN_MAX; i++)
		if (conn_tab[i])
			t += conn_tab[i]->qbytes;
	return t;
}

uint64_t http_dropped(void)
{
	return drops_total;
}

static const char *status(int code)
{
	switch (code) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 503: return "Service Unavailable";
	default:  return "Error";
	}
}

static void respond(struct conn *c, int code, const char *ctype, const char *extra, const char *body)
{
	char hdr[512];
	size_t blen = body ? strlen(body) : 0;
	int n;

	n = snprintf(hdr, sizeof(hdr),
		     "HTTP/1.1 %d %s\r\nServer: %s\r\nContent-Type: %s\r\n%sContent-Length: %zu\r\n"
		     "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
		     code, status(code), SERVER_NAME, ctype, extra ? extra : "", blen);
	if (n > 0 && (size_t)n < sizeof(hdr)) {
		conn_send(c, hdr, n);
		if (blen)
			conn_send(c, body, blen);
	}
	c->kill = 1;				/* every non-stream answer closes the connection */
}

static const char desc_xml[] =
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
	"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\r\n"
	"<specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
	"<device>\r\n"
	"<deviceType>urn:ses-com:device:SatIPServer:1</deviceType>\r\n"
	"<friendlyName>satipd</friendlyName>\r\n"
	"<manufacturer>satipd</manufacturer>\r\n"
	"<modelName>satipd</modelName>\r\n"
	"<modelNumber>1.0</modelNumber>\r\n"
	"<UDN>uuid:b8c2a4e0-5d1f-4c3a-9e7b-000000000001</UDN>\r\n"
	"<satip:X_SATIPCAP xmlns:satip=\"urn:ses-com:satip\">DVBS2-1</satip:X_SATIPCAP>\r\n"
	"</device>\r\n"
	"</root>\r\n";

void http_state_json(char *buf, size_t len)
{
	struct be_stats st;
	const struct tune_req *tr = tuner_cur();
	int clients = 0, tuned = tuner_is_tuned(), i;
	uint64_t rtp_drops = 0;

	for (i = 0; i < NCONN_MAX; i++)
		if (conn_tab[i] && conn_tab[i]->playing) {
			clients++;
			rtp_drops += conn_tab[i]->rtp.drops;
		}
	if (tuner_stats(&st) < 0)
		memset(&st, 0, sizeof(st));
	snprintf(buf, len,
		 "{\"version\":\"%s\",\"uptime\":%llu,\"tuner_s2\":1,\"tuner_t\":0,\"tuner_c\":0,"
		 "\"ad_0\":{\"adapter\":%d,\"tuned\":%d,\"lock\":%d,\"level\":%d,\"quality\":%d,"
		 "\"freq\":%u,\"pol\":\"%c\",\"msys\":\"%s\",\"sr\":%u,\"src\":%d,\"pids\":%d},"
		 "\"st_0\":{\"clients\":%d,\"rx_bytes\":%llu,\"queued_bytes\":%llu,\"http_dropped\":%llu,"
		 "\"rtp_drops\":%llu,\"blocks\":%u,"
		 "\"dvr_overflows\":%llu,\"nomem_bytes\":%llu}}",
		 SERVER_NAME, (unsigned long long)((mono_ms() - start_ms) / 1000), cfg.adapter,
		 tuned, st.lock, st.level, st.quality,
		 tuned ? tr->rf_khz / 1000 : 0, tuned ? tr->pol_ch : 'v', tuned ? (tr->sys == SY_DVBS2 ? "dvbs2" : "dvbs") : "",
		 tuned ? tr->sr_ksps : 0, tuned ? tr->src : 0, tuner_pid_count(),
		 clients, (unsigned long long)rx_total_bytes(), (unsigned long long)http_queue_bytes(),
		 (unsigned long long)drops_total, (unsigned long long)rtp_drops, blk_in_use(),
		 (unsigned long long)dvr_overflows, (unsigned long long)rx_nomem_bytes);
}

void http_bandwidth_json(char *buf, size_t len)
{
	uint64_t tx = 0, rtp_pkts = 0, rtp_drops = 0;
	int i;

	for (i = 0; i < NCONN_MAX; i++)
		if (conn_tab[i]) {
			tx += conn_tab[i]->tx_bytes;
			rtp_pkts += conn_tab[i]->rtp.pkts;
			rtp_drops += conn_tab[i]->rtp.drops;
		}
	snprintf(buf, len,
		 "{\"rx_bytes\":%llu,\"tx_bytes\":%llu,\"rtp_packets\":%llu,\"rtp_drops\":%llu,"
		 "\"http_dropped\":%llu,\"queued_bytes\":%llu}",
		 (unsigned long long)rx_total_bytes(), (unsigned long long)tx, (unsigned long long)rtp_pkts,
		 (unsigned long long)rtp_drops, (unsigned long long)drops_total,
		 (unsigned long long)http_queue_bytes());
}

static void start_stream(struct conn *c, const char *query)
{
	static const char head[] = "Content-Type: video/mp2t\r\nCache-Control: no-cache\r\n";
	char hdr[256];
	int rc;

	if (session_busy_for(c)) {
		respond(c, 503, "text/plain", NULL, "tuner busy\n");
		return;
	}
	rc = session_apply(c, query, 0);
	if (rc) {
		respond(c, rc, "text/plain", NULL, rc == 404 ? "no tuning parameters\n" : "tuning failed\n");
		return;
	}
	snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nServer: %s\r\n%sConnection: close\r\n\r\n", SERVER_NAME, head);
	if (conn_send(c, hdr, strlen(hdr)) < 0) {
		c->kill = 1;
		return;
	}
	c->playing = 1;
	c->alive = 1;
	stream_start(&c->str);
	rx_consumers_changed();
	LOGI("HTTP stream to %s", c->peer_ip);
}

/* req: the request line and the headers (NUL-terminated by the caller) */
void http_serve(struct conn *c, const char *req)
{
	char method[16], url[512], path[256];
	const char *q;
	size_t plen;

	c->last_ms = mono_ms();
	if (sscanf(req, "%15s %511s", method, url) != 2) {
		respond(c, 400, "text/plain", NULL, "bad request\n");
		return;
	}
	if (strcmp(method, "GET")) {
		respond(c, 405, "text/plain", "Allow: GET\r\n", "method not allowed\n");
		return;
	}
	q = strchr(url, '?');
	plen = q ? (size_t)(q - url) : strlen(url);
	if (plen >= sizeof(path)) {
		respond(c, 400, "text/plain", NULL, "bad request\n");
		return;
	}
	memcpy(path, url, plen);
	path[plen] = 0;
	if (!strcmp(path, "/") || !strcmp(path, "/stream")) {
		start_stream(c, q ? q + 1 : "");
	} else if (!strcmp(path, "/desc.xml")) {
		char extra[64];

		snprintf(extra, sizeof(extra), "X-SATIP-RTSP-Port: %d\r\n", cfg.rtsp_port);
		respond(c, 200, "text/xml; charset=utf-8", extra, desc_xml);
	} else if (!strcmp(path, "/state.json")) {
		char body[1024];

		http_state_json(body, sizeof(body));
		respond(c, 200, "application/json; charset=utf-8", NULL, body);
	} else if (!strcmp(path, "/bandwidth.json")) {
		char body[512];

		http_bandwidth_json(body, sizeof(body));
		respond(c, 200, "application/json; charset=utf-8", NULL, body);
	} else
		respond(c, 404, "text/plain", NULL, "not found\n");
}
