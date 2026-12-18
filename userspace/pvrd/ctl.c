/*
 * ctl.c - pvrd's control socket (proto.h).  No threads: the main loop's poll() says which fd is readable.  Every
 * write is non-blocking and whole: a client whose socket buffer is full is disconnected, it never stalls the recorder.
 * Request lines are bounded (PVRD_LINE_MAX); a too long line is answered once and its tail is skipped.
 */
#define _GNU_SOURCE				/* accept4() */
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "ctl.h"
#include "fmt.h"

struct ctl_client ctl_cl[PVRD_CLIENTS];
static unsigned next_uid = 1;

int ctl_listen(const char *path)
{
	struct sockaddr_un a;
	mode_t um;
	int fd, i, r;

	for (i = 0; i < PVRD_CLIENTS; i++)
		ctl_cl[i].fd = -1;
	if (strlen(path) >= sizeof(a.sun_path))
		return -1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, path, strlen(path) + 1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	unlink(path);				/* a stale socket of an earlier pvrd */
	um = umask(077);			/* created 0600: never a window with a wider mode */
	r = bind(fd, (struct sockaddr *)&a, sizeof(a));
	umask(um);
	if (r || chmod(path, 0600) || listen(fd, PVRD_CLIENTS)) {
		close(fd);
		unlink(path);
		return -1;
	}
	return fd;
}

void ctl_drop(struct ctl_client *k)
{
	if (k->fd >= 0)
		close(k->fd);
	k->fd = -1;
	k->wait = 0;
	k->events = 0;
	k->len = 0;
	k->skip = 0;
}

/* the whole buffer or nothing: a full socket (EAGAIN) or a gone client disconnects the client */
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

/* prefix + formatted text + '\n'.  Returns 1 when the text did not fit (it was cut). */
static int vline(struct ctl_client *k, const char *pfx, const char *fmt, va_list ap)
{
	char b[PVRD_LINE_MAX];
	size_t p = strlen(pfx), room = sizeof(b) - p;
	int n, cut = 0;

	memcpy(b, pfx, p);
	n = vfmt(b + p, room, fmt, ap);
	if (n < 0)
		return 0;
	if ((size_t)n >= room) {		/* keep room for the newline */
		n = (int)room - 2;
		cut = 1;
	}
	b[p + n] = '\n';
	send_all(k, b, p + n + 1);
	return cut;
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
	} else {
		vline(k, "", fmt, ap);
	}
	va_end(ap);
}

void ctl_event(const char *text)
{
	char b[PVRD_LINE_MAX];
	int i, n = fmt(b, sizeof(b) - 1, "event %s", text);

	if (n < 0)
		return;
	if (n > (int)sizeof(b) - 2)
		n = (int)sizeof(b) - 2;
	b[n] = '\n';
	for (i = 0; i < PVRD_CLIENTS; i++)
		if (ctl_cl[i].fd >= 0 && ctl_cl[i].events)
			send_all(&ctl_cl[i], b, (size_t)n + 1);
}

void ctl_accept(int ls)
{
	int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i;

	if (fd < 0)
		return;
	for (i = 0; i < PVRD_CLIENTS; i++)
		if (ctl_cl[i].fd < 0) {
			memset(&ctl_cl[i], 0, sizeof(ctl_cl[i]));
			ctl_cl[i].fd = fd;
			ctl_cl[i].uid = next_uid++;
			if (!next_uid)
				next_uid = 1;
			return;
		}
	send(fd, "err too many clients\n", 21, MSG_DONTWAIT | MSG_NOSIGNAL);	/* best effort: closed anyway */
	close(fd);
}

struct ctl_client *ctl_find(unsigned uid)
{
	int i;

	for (i = 0; i < PVRD_CLIENTS; i++)
		if (ctl_cl[i].fd >= 0 && ctl_cl[i].uid == uid)
			return &ctl_cl[i];
	return NULL;
}

int ctl_pollfds(struct pollfd *p)
{
	int i, n = 0;

	for (i = 0; i < PVRD_CLIENTS; i++)
		if (ctl_cl[i].fd >= 0) {
			p[n].fd = ctl_cl[i].fd;
			p[n].events = ctl_cl[i].wait ? 0 : POLLIN;	/* hang-ups are reported anyway */
			p[n++].revents = 0;
		}
	return n;
}

/* the complete lines in k->buf, while no request is pending */
static void lines(struct ctl_client *k)
{
	while (k->fd >= 0 && !k->wait) {
		char *nl = memchr(k->buf, '\n', k->len);
		unsigned int n;

		if (k->skip) {				/* the tail of a too long line */
			if (!nl) {
				k->len = 0;
				return;
			}
			k->skip = 0;
		} else if (!nl) {
			if (k->len == sizeof(k->buf)) {
				ctl_end(k, "err line too long (max %d)", PVRD_LINE_MAX - 1);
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
			if (k->fd < 0)			/* quit, or a full socket */
				return;
			n = (unsigned int)(nl - k->buf) + 1;
			memmove(k->buf, k->buf + n, k->len - n);
			k->len -= n;
			continue;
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
		for (j = 0; j < PVRD_CLIENTS; j++)
			if (ctl_cl[j].fd == p[i].fd)
				break;
		if (j == PVRD_CLIENTS)			/* dropped earlier in this pass */
			continue;
		if (p[i].revents & POLLIN)
			rx(&ctl_cl[j]);
		else
			ctl_drop(&ctl_cl[j]);		/* POLLHUP / POLLERR / POLLNVAL */
	}
}
