/*
 * disk - a thin test client of diskd's control socket (proto.h).  No knowledge of the commands: the arguments are
 * joined into one request line ("disk mount sda1" -> "mount sda1\n"), or, with no argument or "-", every line of
 * stdin is a request ("echo list | disk -").  Every reply line is printed as it comes; a request ends at its final
 * "ok ..."/"err ..." line.  A final "ok stream ..." keeps the connection open: the event lines that follow are
 * printed until Ctrl-C.  No stdio.
 * Exit: 0 all ok, 1 an err reply, 2 usage, 3 no diskd / connection lost, 4 no reply in 20 s.
 */
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "proto.h"

#define REPLY_MS	20000		/* longer than diskd's longest command (a benchmark or a forced unmount: see README) */
#define BUF		(2 * DISKD_LINE_OUT)

static int out(int fd, const char *s, size_t n, int sock)
{
	while (n) {
		ssize_t r = sock ? send(fd, s, n, MSG_NOSIGNAL) : write(fd, s, n);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		s += r;
		n -= (size_t)r;
	}
	return 0;
}

static int fail(const char *msg, int rc)
{
	out(2, "disk: ", 6, 0);
	out(2, msg, strlen(msg), 0);
	out(2, "\n", 1, 0);
	return rc;
}

/* a final reply line: 1 ok, 2 err, 3 ok stream; 0 anything else (data, events) */
static int final(const char *l, size_t n)
{
	if (n >= 3 && !memcmp(l, "ok", 2) && (l[2] == ' ' || l[2] == '\n'))
		return n >= 10 && !memcmp(l, "ok stream", 9) && (l[9] == ' ' || l[9] == '\n') ? 3 : 1;
	return n >= 4 && !memcmp(l, "err", 3) && (l[3] == ' ' || l[3] == '\n') ? 2 : 0;
}

int main(int argc, char **argv)
{
	static char in[BUF], cmd[DISKD_LINE_MAX];
	size_t len = 0;
	struct sockaddr_un a;
	int fd, i, pending = 0, stream = 0, rc = 0, from_stdin = argc < 2 || (argc == 2 && !strcmp(argv[1], "-"));
	int nl_last = 1;			/* the last byte sent from stdin was a newline */

	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, DISKD_SOCK, sizeof(DISKD_SOCK));
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
		return fail(DISKD_SOCK ": cannot connect (diskd not running?)", 3);
	if (!from_stdin) {
		for (i = 1; i < argc; i++)	/* a newline would make two requests of one */
			if (strchr(argv[i], '\n'))
				return fail("newline in an argument", 2);
		for (i = 1; i < argc; i++)
			if ((i > 1 && out(fd, " ", 1, 1)) || out(fd, argv[i], strlen(argv[i]), 1))
				return fail("send failed", 3);
		if (out(fd, "\n", 1, 1))
			return fail("send failed", 3);
		pending = 1;
	}
	for (;;) {
		struct pollfd p[2] = { { fd, POLLIN, 0 }, { 0, POLLIN, 0 } };
		ssize_t r;
		char *nl;
		int k;

		if (!from_stdin && !pending && !stream)
			return rc;
		k = poll(p, from_stdin ? 2 : 1, pending && !stream ? REPLY_MS : -1);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0)
			return fail("poll failed", 3);
		if (!k)
			return fail("no reply from diskd (timeout)", 4);
		if (p[0].revents) {
			r = read(fd, in + len, sizeof(in) - len);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				return fail("connection closed", 3);
			len += (size_t)r;
			while ((nl = memchr(in, '\n', len)) || len == sizeof(in)) {
				size_t n = nl ? (size_t)(nl - in) + 1 : len;	/* longer than a protocol line: as is */
				int f = nl && !stream ? final(in, n) : 0;

				out(1, in, n, 0);
				if (f && pending)
					pending--;
				if (f == 2)
					rc = 1;
				if (f == 3)
					stream = 1;
				memmove(in, in + n, len - n);
				len -= n;
			}
		}
		if (from_stdin && p[1].revents) {	/* requests: forwarded as they are, counted per newline */
			r = read(0, cmd, sizeof(cmd));
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0) {
				from_stdin = 0;
				if (!nl_last) {		/* a last line without a newline */
					if (out(fd, "\n", 1, 1))
						return fail("send failed", 3);
					pending++;
				}
				continue;
			}
			if (out(fd, cmd, (size_t)r, 1))
				return fail("send failed", 3);
			for (i = 0; i < r; i++)
				pending += cmd[i] == '\n';
			nl_last = cmd[r - 1] == '\n';
		}
	}
}
