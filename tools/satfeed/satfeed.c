/* satfeed: a satellite from a SAT>IP server (minisatip) for a receiver without a dish - for tests only.
 * The drivers report lock (ali_s3505 test_feed) and tell what was tuned and which PIDs are asked for; the server is
 * asked for the same by HTTP and the stream is written to dvr0, from where it goes through the hardware demux.
 *   satfeed HOST PORT [-v]      HOST: an address;  Ctrl-C puts the real tuner back
 * SATFEED_TUNED, SATFEED_PIDS, SATFEED_DVR, SATFEED_ENABLE: other files, for a test on a PC. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NPIDS	160
#define BUF	(87 * 188)

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

static const char *file_of(const char *env, const char *pattern)
{
	static glob_t g[4];
	static int n;
	const char *e = getenv(env);

	if (e)
		return e;
	if (!glob(pattern, 0, NULL, &g[n]) && g[n].gl_pathc)
		return g[n++].gl_pathv[0];
	fprintf(stderr, "satfeed: no %s (an image without the test support?)\n", pattern);
	exit(1);
}

static int slurp(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY);
	ssize_t r = fd < 0 ? -1 : read(fd, buf, n - 1);

	if (fd >= 0)
		close(fd);
	buf[r > 0 ? r : 0] = 0;
	return r > 0;
}

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY);

	if (fd < 0 || write(fd, text, strlen(text)) < 0)
		perror(path);
	if (fd >= 0)
		close(fd);
}

/* a connection with the answer's header behind it; -1: failed */
static int request(const struct sockaddr_in *to, const char *host, const char *query)
{
	char req[2048], head[512];
	int s = socket(AF_INET, SOCK_STREAM, 0), n = 0;
	struct timeval tv = { 3, 0 };

	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (s < 0 || connect(s, (const struct sockaddr *)to, sizeof(*to)))
		goto fail;
	snprintf(req, sizeof(req), "GET /?%s HTTP/1.0\r\nHost: %s\r\n\r\n", query, host);
	if (write(s, req, strlen(req)) != (ssize_t)strlen(req))
		goto fail;
	while (n < (int)sizeof(head) - 1) {	/* byte by byte: the stream follows */
		if (read(s, head + n, 1) != 1)
			goto fail;
		n++;
		if (n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4))
			break;
	}
	head[n] = 0;
	if (!strstr(head, " 200 "))
		goto fail;
	return s;
fail:
	if (s >= 0)
		close(s);
	return -1;
}

/* the programme tables the PAT names: the player reads them one after another, so all are asked for at once */
static unsigned pmt[NPIDS], npmt;

static void learn(const char *p, int n)
{
	for (; n >= 188; p += 188, n -= 188) {
		const unsigned char *k = (const unsigned char *)p;
		unsigned at = 4, len, i;

		if ((k[1] & 0x5F) != 0x40 || k[2] || !(k[3] & 0x10))	/* PID 0, the start of a section */
			continue;
		if (k[3] & 0x20)
			at += 1 + k[4];
		if (at >= 188 || (at += 1 + k[at]) + 8 > 188 || k[at] != 0)
			continue;
		len = ((k[at + 1] & 0x0F) << 8 | k[at + 2]) + 3;
		if (len < 12 || at + len > 188)
			continue;
		for (npmt = 0, i = 8; i + 4 <= len - 4 && npmt < NPIDS; i += 4)
			if (k[at + i] | k[at + i + 1])
				pmt[npmt++] = (k[at + i + 2] & 0x1F) << 8 | k[at + i + 3];
	}
}

static long ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
	static char buf[BUF], text[1024], query[1800];
	struct sockaddr_in to = { .sin_family = AF_INET };
	const char *tuned, *pids, *dvr, *enable;
	unsigned asked[NPIDS], nasked = 0, asked_seq = 0;
	int sock = -1, out, verbose = argc > 3, have = 0;
	long changed = 0, looked = 0, said = 0, retry = 0;
	unsigned long long total = 0;

	if (argc < 3 || !inet_aton(argv[1], &to.sin_addr)) {
		fprintf(stderr, "usage: satfeed ADDRESS PORT [-v]\n");
		return 2;
	}
	to.sin_port = htons(atoi(argv[2]));
	tuned = file_of("SATFEED_TUNED", "/sys/module/ali_s3505/parameters/test_tuned");
	enable = file_of("SATFEED_ENABLE", "/sys/module/ali_s3505/parameters/test_feed");
	pids = file_of("SATFEED_PIDS", "/sys/bus/platform/devices/*/pids");
	dvr = getenv("SATFEED_DVR") ? getenv("SATFEED_DVR") : "/dev/dvb/adapter0/dvr0";
	out = open(dvr, O_WRONLY);
	if (out < 0) {
		perror(dvr);
		return 1;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);
	put(enable, "Y");
	while (!stop) {
		long now = ms();
		unsigned now_seq;

		/* another transponder: as with a real tuner nothing of the old one may follow */
		if (sock >= 0 && slurp(tuned, text, sizeof(text)) && sscanf(text, "%u", &now_seq) == 1 && now_seq != asked_seq) {
			close(sock);
			sock = -1;
			have = 0;
			retry = now;
			looked = 0;
		}
		if (now - looked >= 100) {		/* what is wanted now */
			unsigned want[NPIDS], n = 1, seq = 0, khz = 0, ksym = 0, s2 = 0, v18 = 0, tone = 0, i, j, missing = 0;
			char *p = text, *end;

			looked = now;
			want[0] = 0;
			if (slurp(pids, text, sizeof(text)))
				for (;;) {
					unsigned long pid = strtoul(p, &end, 10);

					if (end == p)
						break;
					p = end;
					for (j = 0; j < n && want[j] != pid; j++)
						;
					if (j == n && n < NPIDS && pid < 0x1FFF)
						want[n++] = pid;
				}
			if (slurp(tuned, text, sizeof(text)) &&
			    sscanf(text, "%u %u %u %u %u %u", &seq, &khz, &ksym, &s2, &v18, &tone) == 6 && khz) {
				if (seq != asked_seq)
					npmt = 0;	/* another transponder, other tables */
				for (i = 0; i < npmt; i++) {
					for (j = 0; j < n && want[j] != pmt[i]; j++)
						;
					if (j == n && n < NPIDS)
						want[n++] = pmt[i];
				}
				for (i = 0; i < n; i++) {
					for (j = 0; j < nasked && asked[j] != want[i]; j++)
						;
					missing += j == nasked;
				}
				if (!missing && seq == asked_seq)
					changed = 0;
				else if (!changed)
					changed = now;
				/* a moment for the rest of the filters to be set */
				if ((changed && now - changed >= (sock < 0 ? 100 : 300)) || (sock < 0 && now >= retry)) {
					int len, next;

					len = snprintf(query, sizeof(query), "src=1&freq=%u&pol=%s&sr=%u&msys=%s&pids=",
						       khz / 1000 + (tone ? 10600 : 9750), v18 ? "h" : "v", ksym,
						       s2 ? "dvbs2" : "dvbs");
					for (i = 0; i < n && len < (int)sizeof(query) - 8; i++)
						len += snprintf(query + len, sizeof(query) - len, "%s%u", i ? "," : "", want[i]);
					next = request(&to, argv[1], query);	/* before the old one goes: the tuner stays */
					if (sock >= 0)
						close(sock);
					sock = next;
					have = 0;
					changed = 0;
					retry = now + 2000;
					if (sock >= 0) {
						memcpy(asked, want, n * sizeof(want[0]));
						nasked = n;
						asked_seq = seq;
					}
					fprintf(stderr, "satfeed: %s%s\n", sock < 0 ? "FAILED " : "", query);
				}
			}
		}
		if (sock < 0) {
			usleep(100000);
		} else {
			struct pollfd in = { sock, POLLIN, 0 };
			int n, at = 0;

			if (poll(&in, 1, 100) > 0) {
				n = read(sock, buf + have, BUF - have);
				if (n <= 0) {
					close(sock);
					sock = -1;
					continue;
				}
				have += n;
				while (have && buf[0] != 0x47)
					memmove(buf, buf + 1, --have);
				n = have - have % 188;		/* whole packets only */
				while (at < n && !stop) {
					ssize_t w = write(out, buf + at, n - at);

					if (w > 0)
						at += w;
					else if (errno != EINTR && errno != EAGAIN && errno != EIO) {
						perror(dvr);
						stop = 1;
					}
				}
				learn(buf, n);
				total += n;
				memmove(buf, buf + n, have - n);
				have -= n;
			}
		}
		if (verbose && now - said >= 5000) {
			said = now;
			fprintf(stderr, "satfeed: %llu KB\n", total >> 10);
		}
	}
	put(enable, "N");
	return 0;
}
