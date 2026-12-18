/*
 * alisocket - a test client of the daemons' control sockets (aliplayerd, diskd, networkd, pvrd).  They all speak the
 * same line protocol: one request line, zero or more data lines, then one final "ok ..." / "err ..." line; a final
 * "ok stream ..." keeps the connection open for "event ..." lines.  alisocket knows no commands: it only relays.
 *
 *   alisocket SOCKET WORD...      one request: the words joined with blanks ("alisocket diskd info sda1")
 *   alisocket SOCKET [-]          every line of stdin is a request ("printf 'list\nhelp\n' | alisocket diskd")
 *
 * SOCKET: a path, or a daemon's name: "diskd" (or "disk") -> /run/diskd.sock, same for aliplayerd/aliplay,
 * networkd/network, pvrd/pvr.  Every reply line is printed as it comes.  After "ok stream" the events are printed
 * until Ctrl-C.  ALISOCKET_TIMEOUT: seconds to wait for a final line (default 30, 0 = no limit).  No stdio.
 * Exit: 0 all ok, 1 an err reply, 2 usage, 3 no daemon / connection lost, 4 no reply in time.
 * A diagnostic tool (dist/<board>/diag), not in the image: the application uses the sockets itself.
 */
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define BUF		8192		/* longer than any protocol line */
#define REPLY_S		30		/* longer than the slowest command (diskd's benchmark, forced unmount) */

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

static int fail(const char *a, const char *b, int rc)
{
	out(2, "alisocket: ", 11, 0);
	out(2, a, strlen(a), 0);
	if (b)
		out(2, b, strlen(b), 0);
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

/* SOCKET as given (a path) or a daemon's name, with or without the trailing "d" */
static const char *sock_path(const char *s)
{
	static const char *const known[][2] = {
		{ "aliplayerd", "/run/aliplayerd.sock" }, { "aliplay", "/run/aliplayerd.sock" },
		{ "diskd", "/run/diskd.sock" }, { "disk", "/run/diskd.sock" },
		{ "networkd", "/run/networkd.sock" }, { "network", "/run/networkd.sock" },
		{ "pvrd", "/run/pvrd.sock" }, { "pvr", "/run/pvrd.sock" },
	};

	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (!strcmp(s, known[i][0]))
			return known[i][1];
	return s;
}

int main(int argc, char **argv)
{
	static char in[BUF], cmd[BUF];
	const char *path, *t = getenv("ALISOCKET_TIMEOUT");
	int timeout_ms = (t ? atoi(t) : REPLY_S) * 1000;
	size_t len = 0;
	struct sockaddr_un a;
	int fd, i, pending = 0, stream = 0, rc = 0, from_stdin, nl_last = 1;

	if (argc < 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))
		return fail("usage: alisocket SOCKET|aliplayerd|diskd|networkd|pvrd [WORD... | -]", NULL, 2);
	path = sock_path(argv[1]);
	from_stdin = argc < 3 || (argc == 3 && !strcmp(argv[2], "-"));
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(a.sun_path))
		return fail("socket path too long: ", path, 2);
	strcpy(a.sun_path, path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
		return fail("cannot connect to ", path, 3);
	if (!from_stdin) {
		for (i = 2; i < argc; i++)	/* a newline would make two requests of one */
			if (strchr(argv[i], '\n'))
				return fail("newline in an argument", NULL, 2);
		for (i = 2; i < argc; i++)
			if ((i > 2 && out(fd, " ", 1, 1)) || out(fd, argv[i], strlen(argv[i]), 1))
				return fail("send failed", NULL, 3);
		if (out(fd, "\n", 1, 1))
			return fail("send failed", NULL, 3);
		pending = 1;
	}
	for (;;) {
		struct pollfd p[2] = { { fd, POLLIN, 0 }, { 0, POLLIN, 0 } };
		ssize_t r;
		char *nl;
		int k;

		if (!from_stdin && !pending && !stream)
			return rc;
		k = poll(p, from_stdin ? 2 : 1, pending && !stream && timeout_ms > 0 ? timeout_ms : -1);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0)
			return fail("poll failed", NULL, 3);
		if (!k)
			return fail("no reply (timeout) from ", path, 4);
		if (p[0].revents) {
			r = read(fd, in + len, sizeof(in) - len);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				return pending || stream ? fail("connection closed", NULL, 3) : rc;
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
						return fail("send failed", NULL, 3);
					pending++;
				}
				continue;
			}
			if (out(fd, cmd, (size_t)r, 1))
				return fail("send failed", NULL, 3);
			for (i = 0; i < r; i++)
				pending += cmd[i] == '\n';
			nl_last = cmd[r - 1] == '\n';
		}
	}
}
