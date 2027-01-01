/* sock.c: see sock.h */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "sock.h"

void sock_close(struct sock *s)
{
	if (s->fd >= 0)
		close(s->fd);
	s->fd = -1;
	s->len = s->skip = 0;
}

int sock_connect(struct sock *s, const char *path)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };

	if (s->fd >= 0)
		return 1;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	s->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (s->fd >= 0 && connect(s->fd, (struct sockaddr *)&a, sizeof(a)))
		sock_close(s);
	return s->fd >= 0;
}

int sock_say(struct sock *s, const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (s->fd < 0 || n < 0 || n > (int)sizeof(line) - 2)
		return 0;
	line[n++] = '\n';
	if (send(s->fd, line, n, MSG_NOSIGNAL) != n) {
		sock_close(s);
		return 0;
	}
	return 1;
}

int sock_send_fd(struct sock *s, int fd, int fd2, const char *text)
{
	union { struct cmsghdr h; char space[CMSG_SPACE(2 * sizeof(int))]; } ctl;
	int fds[2] = { fd, fd2 }, n = fd2 < 0 ? 1 : 2;
	char line[128];
	struct iovec io = { line };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = &ctl, .msg_controllen = sizeof(ctl) };
	struct cmsghdr *h;

	if (s->fd < 0)
		return 0;
	io.iov_len = snprintf(line, sizeof(line), "%s\n", text);
	if (io.iov_len >= sizeof(line))
		return 0;
	memset(&ctl, 0, sizeof(ctl));
	h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET;
	h->cmsg_type = SCM_RIGHTS;
	h->cmsg_len = CMSG_LEN(n * sizeof(int));
	memcpy(CMSG_DATA(h), fds, n * sizeof(int));
	m.msg_controllen = CMSG_SPACE(n * sizeof(int));
	if (sendmsg(s->fd, &m, MSG_NOSIGNAL) != (ssize_t)io.iov_len) {
		sock_close(s);
		return 0;
	}
	return 1;
}

int sock_read(struct sock *s, void (*cb)(const char *))
{
	ssize_t n;

	if (s->fd < 0)
		return 0;
	while ((n = recv(s->fd, s->buf + s->len, sizeof(s->buf) - 1 - s->len, MSG_DONTWAIT)) > 0) {
		char *p = s->buf, *e;

		s->len += n;
		s->buf[s->len] = 0;
		while ((e = strchr(p, '\n'))) {
			*e = 0;
			if (s->skip)		/* the end of a line too long to take */
				s->skip = 0;
			else
				cb(p);
			if (s->fd < 0)
				return 0;
			p = e + 1;
		}
		s->len -= p - s->buf;
		memmove(s->buf, p, s->len);
		if (s->len == sizeof(s->buf) - 1)
			s->len = 0, s->skip = 1;
	}
	if (!n || (errno != EAGAIN && errno != EINTR)) {
		sock_close(s);
		return 0;
	}
	return 1;
}
