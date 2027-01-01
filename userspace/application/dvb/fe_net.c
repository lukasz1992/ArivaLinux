/* fe_net.c: the virtual tuner: a SAT>IP server's stream over HTTP, written into the demux in place of the tuner's
 * (dvr0: the filters, the player and the recorder see no difference).  The address of a stream names its PIDs, so
 * a PID that is not in it takes a new stream; several wanted within SETTLE ms make one.
 *
 * One thread reads the network and writes dvr0; the main thread only says what is wanted (under mu). */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "dvb.h"
#include "fe_net.h"
#include "../app/mem.h"

#define TS	188
#define BUF	(TS * 128)
#define PIDS	72
#define ROOM	(160 * 1024)	/* of the socket (rmem_max): the window is as much, 22 Mbit/s with 58 ms to the server and back */
#define SETTLE	60		/* ms */
#define SILENCE	5000		/* ms without data: a new connection */
#define AGAIN	1000		/* ms until the next try after one that failed (404: no tuner free) */
#define STACK	(12 * 1024)

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint32_t addr;			/* host order; 0: the box's own tuner */
static uint16_t port;
static struct tp want_tp;
static int want_src;
static uint16_t pid[PIDS];
static int npid;
static unsigned int serial;		/* of what is wanted */
static uint32_t asked;			/* when it changed */
static int on, busy, started;		/* busy: the thread has dvr0 */
static uint32_t data_at;		/* the last data of the transponder wanted; 0: none */
static uint8_t *buf;

static uint32_t ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (t.tv_sec * 1000u + t.tv_nsec / 1000000) | 1;
}

static int changed(unsigned int mine)
{
	int r;

	pthread_mutex_lock(&mu);
	r = !on || serial != mine;
	pthread_mutex_unlock(&mu);
	return r;
}

/* waits for the socket in pieces, so that a new wish is noticed; 0: give up */
static int ready(int fd, int events, int timeout, unsigned int mine)
{
	struct pollfd p = { fd, events, 0 };
	uint32_t t = ms();

	while (!changed(mine) && ms() - t < (uint32_t)timeout)
		if (poll(&p, 1, 50) > 0)
			return 1;
	return 0;
}

/* the request; -1, or the socket where the reply's header has been read, *n bytes of the stream in buf already */
static int connect_to(char *req, int len, unsigned int mine, int *n)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(addr) };
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), err = 0, have = 0, r;
	socklen_t sl = sizeof(err);
	int room = ROOM;
	char *end;

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));	/* before connect(): the window's scale is said there */
	if ((connect(fd, (struct sockaddr *)&a, sizeof(a)) && errno != EINPROGRESS) || !ready(fd, POLLOUT, SILENCE, mine) ||
	    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &sl) || err || send(fd, req, len, MSG_NOSIGNAL) != len)
		goto bad;
	while (have < 2048 && ready(fd, POLLIN, SILENCE, mine)) {
		r = recv(fd, buf + have, 2048 - have, 0);
		if (r <= 0)
			goto bad;
		have += r;
		buf[have] = 0;
		end = strstr((char *)buf, "\r\n\r\n");
		if (!end)
			continue;
		if (strncmp((char *)buf + 8, " 200", 4)) {
			fprintf(stderr, "virtual tuner: %.40s\n", strtok((char *)buf, "\r"));
			goto bad;
		}
		end += 4;
		*n = have - (int)(end - (char *)buf);
		memmove(buf, end, *n);
		return fd;
	}
bad:
	close(fd);
	return -1;
}

/* whole packets go to dvr0, the rest stays at the front */
static int pass(int dvr, int n)
{
	int at = 0, len, r;

	while (at < n && buf[at] != 0x47)
		at++;
	len = (n - at) / TS * TS;
	for (int done = 0; done < len; done += r) {
		r = write(dvr, buf + at + done, len - done);
		if (r <= 0) {
			if (r < 0 && errno == EINTR) {
				r = 0;
				continue;
			}
			break;		/* EIO: the TSG was restarted: go on with what comes next */
		}
	}
	at += len;
	memmove(buf, buf + at, n - at);
	return n - at;
}

static void stream(int dvr)
{
	static const char *const fec[8] = { "", "12", "23", "34", "56", "78", "89", "910" };
	static const char *const mod[3] = { "qpsk", "8psk", "16apsk" };
	static char req[640];
	unsigned int mine;
	int n, i, fd, r;
	struct tp t;

	pthread_mutex_lock(&mu);
	while (on && ms() - asked < SETTLE) {
		pthread_mutex_unlock(&mu);
		usleep(10000);
		pthread_mutex_lock(&mu);
	}
	mine = serial;
	t = want_tp;
	n = snprintf(req, sizeof(req), "GET /?src=%d&freq=%u.%03u&pol=%c&sr=%u&msys=%s&mtype=%s", want_src, t.khz / 1000,
		     t.khz % 1000, t.pol_h ? 'h' : 'v', t.ksym, t.s2 ? "dvbs2" : "dvbs", t.s2 ? mod[t.mod % 3] : "qpsk");
	if (t.fec & 7)
		n += snprintf(req + n, sizeof(req) - n, "&fec=%s", fec[t.fec & 7]);
	for (i = 0; i < npid; i++)
		n += snprintf(req + n, sizeof(req) - n, "%s%u", i ? "," : "&pids=", pid[i]);
	pthread_mutex_unlock(&mu);
	n += snprintf(req + n, sizeof(req) - n, " HTTP/1.0\r\n\r\n");	/* (72 PIDs of 5 characters fit) */
	fd = connect_to(req, n, mine, &n);
	if (fd < 0) {
		for (i = 0; i < AGAIN / 50 && !changed(mine); i++)
			usleep(50000);
		return;
	}
	for (;;) {
		n = pass(dvr, n);
		if (!ready(fd, POLLIN, SILENCE, mine))
			break;
		r = recv(fd, buf + n, BUF - n, 0);
		if (r <= 0) {
			if (r < 0 && errno == EAGAIN)
				continue;
			break;
		}
		n += r;
		pthread_mutex_lock(&mu);
		if (serial == mine)
			data_at = ms();
		pthread_mutex_unlock(&mu);
	}
	close(fd);
}

static void *worker(void *arg)
{
	int dvr;

	(void)arg;
	for (;;) {
		pthread_mutex_lock(&mu);
		busy = 0;
		pthread_cond_broadcast(&cv);
		while (!on)
			pthread_cond_wait(&cv, &mu);
		busy = 1;
		pthread_mutex_unlock(&mu);
		dvr = open("/dev/dvb/adapter0/dvr0", O_WRONLY | O_CLOEXEC);
		if (dvr < 0) {
			perror("dvr0");
			usleep(500000);
			continue;
		}
		while (on)
			stream(dvr);
		close(dvr);
	}
	return NULL;
}

int net_tuner(void)
{
	return addr != 0;
}

void net_tuner_set(uint32_t ip, uint16_t p)
{
	net_tuner_stop();
	addr = ip;
	port = p;
}

/* dvr0 is free when this returns: a file is played through it */
void net_tuner_stop(void)
{
	pthread_mutex_lock(&mu);
	on = 0;
	data_at = 0;
	while (busy)
		pthread_cond_wait(&cv, &mu);
	pthread_mutex_unlock(&mu);
}

int net_tuner_tune(const struct tp *tp, int diseqc_port)
{
	pthread_attr_t a;
	pthread_t th;

	if (!started) {
		if (!buf && !(buf = mem_keep(BUF)))
			return -1;
		pthread_attr_init(&a);
		pthread_attr_setguardsize(&a, 0);
		pthread_attr_setstacksize(&a, STACK);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		started = !pthread_create(&th, &a, worker, NULL);
		pthread_attr_destroy(&a);
		if (!started)
			return -1;
	}
	pthread_mutex_lock(&mu);
	want_tp = *tp;
	want_src = diseqc_port < 0 ? 1 : diseqc_port + 1;
	serial++;
	asked = ms();
	data_at = 0;
	on = 1;
	pthread_cond_broadcast(&cv);
	pthread_mutex_unlock(&mu);
	return 0;
}

int net_tuner_lock(void)
{
	int r;

	pthread_mutex_lock(&mu);
	r = data_at && ms() - data_at < 1500;
	pthread_mutex_unlock(&mu);
	return r;
}

static void add(uint16_t p)
{
	int i;

	for (i = 0; i < npid && pid[i] != p; i++)
		;
	if (i == npid && npid < PIDS && p < 0x1fff) {
		pid[npid++] = p;
		serial++;
		asked = ms();
	}
}

void net_tuner_pid(uint16_t p)
{
	pthread_mutex_lock(&mu);
	add(p);
	pthread_mutex_unlock(&mu);
}

/* what is known to be needed from here on, in one stream; the tables every channel needs come with it */
void net_tuner_pids(const uint16_t *p, int n)
{
	static const uint16_t tables[] = { 0, 0x11, 0x12, 0x14 };
	static uint16_t last[PIDS];
	static int nlast;
	int i, k, had, more = 0;

	pthread_mutex_lock(&mu);
	/* all of them in the stream that runs, and nothing of another channel's: it stays */
	for (i = 0; i < nlast; i++) {
		for (k = 0; k < n && p[k] != last[i]; k++)
			;
		more |= k == n;
	}
	nlast = n < PIDS ? n : PIDS;
	if (nlast)
		memcpy(last, p, nlast * sizeof(p[0]));
	for (i = 0; i < n; i++) {
		for (k = 0, had = p[i] == 0x1fff || !p[i]; k < npid; k++)
			had |= pid[k] == p[i];
		more |= !had;
	}
	if (more || !npid || !n) {
		npid = 0;
		for (i = 0; i < 4; i++)
			add(tables[i]);
		for (i = 0; i < n; i++)
			if (p[i])
				add(p[i]);
	}
	pthread_mutex_unlock(&mu);
}
