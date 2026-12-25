/*
 * rtp.c - RTP out (7x188 TS per packet, PT 33, 90 kHz clock, random SSRC) and RTCP:
 * compound SR + SDES (CNAME "satipd") + APP "SES1" (the tuner status string), every cfg.rtcp_ms.
 * RTP is sent with sendmmsg(); each message is {12-byte header from hdr[], 1316 bytes inside the block}:
 * no copy of the payload.  A full socket buffer drops the packets (UDP), counted in drops.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "satipd.h"

#define RTP_BATCH	32
#define NTP_UNIX_DIFF	2208988800u

static struct mmsghdr mh[RTP_BATCH];
static struct iovec iov[RTP_BATCH][2];
static uint8_t hdr[RTP_BATCH][12];

static void put16(uint8_t *p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint32_t clock90(void)
{
	return (uint32_t)(mono_us() * 9 / 100);
}

static int udp_bind(const char *ip, int port)
{
	struct sockaddr_in a;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
		a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int udp_connect(int fd, const char *ip, int port)
{
	struct sockaddr_in a;

	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
		return -1;
	return connect(fd, (struct sockaddr *)&a, sizeof(a));
}

/* an RTP/RTCP pair: RTP on an even port, RTCP on the next one (RFC 3550 convention) */
int rtp_open(struct rtp_out *o, const char *peer_ip, int cport_rtp, int cport_rtcp, int *sport_rtp, int *sport_rtcp, const char *bind_ip)
{
	int i, fa = -1, fb = -1, port = 0;

	memset(o, 0, sizeof(*o));
	o->rtp_fd = o->rtcp_fd = -1;
	for (i = 0; i < 200 && fa < 0; i++) {
		port = 10000 + (int)(rand32() % 25000) * 2;
		fa = udp_bind(bind_ip, port);
		if (fa >= 0) {
			fb = udp_bind(bind_ip, port + 1);
			if (fb < 0) {
				close(fa);
				fa = -1;
			}
		}
	}
	if (fa < 0 || fb < 0)
		return -1;
	if (udp_connect(fa, peer_ip, cport_rtp) < 0 || udp_connect(fb, peer_ip, cport_rtcp) < 0) {
		close(fa);
		close(fb);
		return -1;
	}
	{
		int sz = 128 * 1024;

		setsockopt(fa, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	}
	o->rtp_fd = fa;
	o->rtcp_fd = fb;
	o->ssrc = rand32();
	o->seq = (uint16_t)rand32();
	o->next_rtcp_ms = 0;
	*sport_rtp = port;
	*sport_rtcp = port + 1;
	return 0;
}

void rtp_close(struct rtp_out *o)
{
	if (o->rtp_fd >= 0)
		close(o->rtp_fd);
	if (o->rtcp_fd >= 0)
		close(o->rtcp_fd);
	o->rtp_fd = o->rtcp_fd = -1;
}

/* nbytes is a multiple of RTP_PAYLOAD; the packets are read straight from the block */
void rtp_send_block(struct rtp_out *o, struct blk *b, uint32_t off, uint32_t nbytes)
{
	uint32_t npk = nbytes / RTP_PAYLOAD, done = 0, ts;

	if (o->rtp_fd < 0 || !npk)
		return;
	ts = clock90();
	while (done < npk) {
		unsigned cnt = npk - done < RTP_BATCH ? npk - done : RTP_BATCH, i;
		int r;

		for (i = 0; i < cnt; i++) {
			uint8_t *h = hdr[i];

			h[0] = 0x80;			/* V=2, no padding, no extension, CC=0 */
			h[1] = RTP_PT;			/* marker 0 */
			put16(h + 2, o->seq++);
			put32(h + 4, ts);
			put32(h + 8, o->ssrc);
			iov[i][0].iov_base = h;
			iov[i][0].iov_len = 12;
			iov[i][1].iov_base = b->mem + off + (done + i) * RTP_PAYLOAD;
			iov[i][1].iov_len = RTP_PAYLOAD;
			memset(&mh[i], 0, sizeof(mh[i]));
			mh[i].msg_hdr.msg_iov = iov[i];
			mh[i].msg_hdr.msg_iovlen = 2;
		}
		r = sendmmsg(o->rtp_fd, mh, cnt, MSG_DONTWAIT);
		if (r < 0) {
			o->drops += cnt;
		} else {
			o->drops += cnt - r;
			o->pkts += r;
			o->octets += (uint32_t)r * RTP_PAYLOAD;
		}
		done += cnt;
	}
}

static int pad4(int n)
{
	return (n + 3) & ~3;
}

/* compound RTCP: SR, SDES (CNAME), APP "SES1" with the status string (ses1 <= 900 bytes) */
static void rtp_send_rtcp(struct rtp_out *o, const char *ses1)
{
	uint8_t pkt[1400];
	struct timeval tv;
	uint64_t frac;
	uint32_t secs;
	int n = 0, sl = (int)strlen(ses1), app_len;

	gettimeofday(&tv, NULL);
	secs = (uint32_t)tv.tv_sec + NTP_UNIX_DIFF;
	frac = (uint64_t)tv.tv_usec * 4294967296ull / 1000000u;

	/* SR: sender info, no report blocks */
	pkt[0] = 0x80;
	pkt[1] = 200;
	put16(pkt + 2, 6);
	put32(pkt + 4, o->ssrc);
	put32(pkt + 8, secs);
	put32(pkt + 12, (uint32_t)frac);
	put32(pkt + 16, clock90());
	put32(pkt + 20, o->pkts);
	put32(pkt + 24, o->octets);
	n = 28;

	/* SDES: one chunk, CNAME item, end marker, padded to 4 bytes */
	memset(pkt + n, 0, 20);
	pkt[n] = 0x81;				/* V=2, SC=1 */
	pkt[n + 1] = 202;
	put16(pkt + n + 2, 4);			/* (20 / 4) - 1 */
	put32(pkt + n + 4, o->ssrc);
	pkt[n + 8] = 1;				/* CNAME */
	pkt[n + 9] = 6;
	memcpy(pkt + n + 10, "satipd", 6);
	n += 20;

	/* APP: subtype 0, name "SES1", data = status string padded to 4 bytes */
	app_len = 12 + pad4(sl);
	if (n + app_len > (int)sizeof(pkt))
		return;
	memset(pkt + n, 0, app_len);
	pkt[n] = 0x80;
	pkt[n + 1] = 204;
	put16(pkt + n + 2, (unsigned)(app_len / 4 - 1));
	put32(pkt + n + 4, o->ssrc);
	memcpy(pkt + n + 8, "SES1", 4);
	memcpy(pkt + n + 12, ses1, sl);
	n += app_len;

	if (send(o->rtcp_fd, pkt, n, MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
		o->drops++;
}

void rtp_rtcp_maybe(struct rtp_out *o, const char *ses1)
{
	uint64_t now = mono_ms();

	if (o->rtcp_fd < 0 || now < o->next_rtcp_ms)
		return;
	o->next_rtcp_ms = now + (uint64_t)cfg.rtcp_ms;
	rtp_send_rtcp(o, ses1);
}

/* drains what the client sent on RTCP (receiver reports); 1 if anything arrived: the client is alive */
int rtp_read_rtcp(struct rtp_out *o)
{
	uint8_t buf[1500];
	int got = 0;

	if (o->rtcp_fd < 0)
		return 0;
	for (;;) {
		ssize_t n = recv(o->rtcp_fd, buf, sizeof(buf), MSG_DONTWAIT);

		if (n < 0)
			break;
		if (n >= 4 && (buf[0] >> 6) == 2)
			got = 1;
	}
	return got;
}
