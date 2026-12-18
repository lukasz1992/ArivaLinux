/*
 * ctl.c - the control socket of networkd (proto.h).  No threads: the main poll() loop gives us the readable
 * fds.  Every write is non-blocking (MSG_DONTWAIT) and complete: a client whose socket buffer is full is
 * disconnected, it never stalls the network manager.  Request lines are bounded (NETD_LINE_MAX).
 */
#define _GNU_SOURCE			/* accept4() */
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "ctl.h"
#include "out.h"

struct ctl_client ctl_cl[CTL_MAX];	/* .bss: the slots are freed by the first ctl_open() */

int ctl_open(const char *path)
{
	static int init;
	struct sockaddr_un a;
	mode_t um;
	int fd, r;

	for (r = 0; !init && r < CTL_MAX; r++)
		ctl_cl[r].fd = -1;
	init = 1;
	if (strlen(path) >= sizeof(a.sun_path))
		return -1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, path, strlen(path) + 1);
	if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)) < 0)
		return -1;
	mkdir("/run", 0755);
	unlink(path);				/* a stale socket of an earlier networkd */
	um = umask(077);			/* created 0600: never a window with a wider mode */
	r = bind(fd, (struct sockaddr *)&a, sizeof(a));
	umask(um);
	if (r || chmod(path, 0600) || listen(fd, CTL_MAX)) {
		close(fd);
		return -1;
	}
	return fd;
}

void ctl_drop(struct ctl_client *k)
{
	if (k->fd >= 0)
		close(k->fd);
	k->fd = -1;
}

/* the whole buffer or nothing: a full socket (EAGAIN) or a gone client drops the client */
static void send_all(struct ctl_client *k, const char *b, size_t n)
{
	while (n && k->fd >= 0) {
		ssize_t r = send(k->fd, b, n, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			ctl_drop(k);
			return;
		}
		b += r;
		n -= (size_t)r;
	}
}

/* prefix + formatted text + '\n'; returns -1 when the text did not fit (it is cut) */
static int vline(struct ctl_client *k, const char *pfx, const char *fmt, va_list ap)
{
	char b[NETD_LINE_MAX];
	size_t p = strlen(pfx);
	int n;

	memcpy(b, pfx, p);
	n = fmt_vsn(b + p, sizeof(b) - 1 - p, fmt, ap);	/* room for the newline */
	n += (int)p;
	b[n++] = '\n';
	send_all(k, b, (size_t)n);
	return n == (int)sizeof(b) - 1 ? -1 : 0;	/* filled up to the last byte: maybe cut */
}

void ctl_line(struct ctl_client *k, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (vline(k, "+ ", fmt, ap))
		k->trunc = 1;
	va_end(ap);
}

void ctl_end(struct ctl_client *k, const char *fmt, ...)
{
	va_list ap;
	int bad = k->trunc;

	k->trunc = 0;
	va_start(ap, fmt);
	if (bad) {
		static const char m[] = "err reply truncated\n";

		send_all(k, m, sizeof(m) - 1);
	} else if (vline(k, "", fmt, ap)) {
		warn("networkd: control: reply cut\n");
	}
	va_end(ap);
}

void ctl_event(const char *fmt, ...)
{
	va_list ap;
	int i;

	for (i = 0; i < CTL_MAX; i++) {
		if (ctl_cl[i].fd < 0 || !ctl_cl[i].events)
			continue;
		va_start(ap, fmt);
		vline(&ctl_cl[i], "event ", fmt, ap);
		va_end(ap);
	}
}

void ctl_quote(char *d, const char *s)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *u = (const unsigned char *)s;

	*d++ = '"';
	for (; *u; u++) {
		if (*u == '"' || *u == '\\') {
			*d++ = '\\';
			*d++ = (char)*u;
		} else if (*u >= 0x20 && *u < 0x7F) {
			*d++ = (char)*u;
		} else {
			*d++ = '\\';
			*d++ = 'x';
			*d++ = hex[*u >> 4];
			*d++ = hex[*u & 15];
		}
	}
	*d++ = '"';
	*d = 0;
}

void ctl_accept(int ls)
{
	int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i;

	if (fd < 0)
		return;
	for (i = 0; i < CTL_MAX; i++)
		if (ctl_cl[i].fd < 0) {
			memset(&ctl_cl[i], 0, sizeof(ctl_cl[i]));
			ctl_cl[i].fd = fd;
			return;
		}
	send(fd, "err too many clients\n", 21, MSG_DONTWAIT | MSG_NOSIGNAL);	/* best effort: closed anyway */
	close(fd);
}

int ctl_pollfds(struct pollfd *p)
{
	int i, n = 0;

	for (i = 0; i < CTL_MAX; i++)
		if (ctl_cl[i].fd >= 0) {
			p[n].fd = ctl_cl[i].fd;
			p[n].events = ctl_cl[i].wait ? 0 : POLLIN;	/* hang-ups are reported anyway */
			p[n++].revents = 0;
		}
	return n;
}

/* the complete lines in k->buf, while no reply is pending */
static void lines(struct ctl_client *k)
{
	while (k->fd >= 0 && !k->wait) {
		char *nl = memchr(k->buf, '\n', k->len);
		unsigned int n;

		if (k->skip) {			/* the tail of a too long line */
			if (!nl) {
				k->len = 0;
				return;
			}
			k->skip = 0;
		} else if (!nl) {
			if (k->len == sizeof(k->buf)) {
				ctl_end(k, "err line too long (max %d)", NETD_LINE_MAX - 1);
				k->skip = 1;
				k->len = 0;
			}
			return;
		} else {
			n = (unsigned int)(nl - k->buf);
			*nl = 0;
			if (n && k->buf[n - 1] == '\r')
				k->buf[--n] = 0;
			while (n && k->buf[n - 1] == ' ')
				k->buf[--n] = 0;
			if (!n)
				ctl_end(k, "err empty");
			else if (memchr(k->buf, 0, n))
				ctl_end(k, "err bad line (NUL byte)");
			else
				ctl_command(k, k->buf);
			if (k->fd < 0)		/* quit, or a full socket */
				return;
		}
		n = (unsigned int)(nl - k->buf) + 1;
		memmove(k->buf, k->buf + n, k->len - n);
		k->len -= n;
	}
}

void ctl_resume(struct ctl_client *k)
{
	k->wait = 0;
	lines(k);
}

static void rx(struct ctl_client *k)
{
	ssize_t r = read(k->fd, k->buf + k->len, sizeof(k->buf) - k->len);

	if (r < 0 && (errno == EINTR || errno == EAGAIN))
		return;
	if (r <= 0) {
		ctl_drop(k);
		return;
	}
	k->len += (unsigned int)r;
	lines(k);
}

void ctl_input(const struct pollfd *p, int n)
{
	int i, j;

	for (i = 0; i < n; i++) {
		if (!p[i].revents)
			continue;
		for (j = 0; j < CTL_MAX; j++)
			if (ctl_cl[j].fd == p[i].fd)
				break;
		if (j == CTL_MAX)		/* dropped earlier in this pass */
			continue;
		if (p[i].revents & POLLIN)
			rx(&ctl_cl[j]);
		else
			ctl_drop(&ctl_cl[j]);	/* POLLHUP / POLLERR / POLLNVAL */
	}
}
