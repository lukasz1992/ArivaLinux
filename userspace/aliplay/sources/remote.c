/* remote.c: reads from a file in the network.  The descriptor is one end of a SOCK_SEQPACKET pair, at the other end is
 * fetch (userspace/fetch/remote.h has the messages): a request says where and how much, the reply brings the bytes.
 * What is asked for in small pieces (lengths of NAL units, sound frames) comes from two buffers here, one for each
 * place the file is being read at.  One thread at a time. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include "remote.h"
#include "state.h"
#include "../../fetch/remote.h"

static int remote = -1;
static int64_t size;
static struct near { int64_t at; int n; unsigned used; uint8_t *p; } near[2];
static unsigned tick;

int remote_is(int fd)
{
	int type = 0;
	socklen_t n = sizeof(type);

	return !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &n) && type == SOCK_SEQPACKET;
}

void remote_use(int fd)
{
	int i;

	remote = fd;
	size = -1;
	for (i = 0; i < 2; i++) {
		if (fd < 0) {
			free(near[i].p);
			near[i].p = NULL;
		} else if (!near[i].p) {
			near[i].p = malloc(REMOTE_MAX);
		}
		near[i].n = 0;
	}
}

/* one request; the bytes that came, -1: none.  The answer to a request given up before (a seek) is passed over: only
 * one that begins at off counts */
static int ask(int64_t off, uint32_t n, uint32_t kind, void *buf)
{
	struct remote_ask q = { off, n, kind };
	struct remote_reply a;
	struct iovec v[2] = { { &a, sizeof(a) }, { buf, n } };
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };

	if (send(remote, &q, sizeof(q), MSG_NOSIGNAL) != sizeof(q))
		return -1;
	for (;;) {
		struct pollfd p = { .fd = remote, .events = POLLIN };
		ssize_t r;

		if (stop_req)
			return -1;
		if (poll(&p, 1, 100) <= 0)
			continue;
		r = recvmsg(remote, &m, MSG_DONTWAIT);
		if (r < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (r < (ssize_t)sizeof(a))
			return -1;
		if (a.off != off || a.asked != n || a.kind != kind)
			continue;
		if (kind == REMOTE_SIZE)
			size = a.size;
		return a.n < 0 || a.n != r - (ssize_t)sizeof(a) ? -1 : a.n;
	}
}

int64_t remote_size(int fd)
{
	struct stat st;

	if (fd != remote)
		return fstat(fd, &st) ? -1 : (int64_t)st.st_size;
	if (size < 0)
		ask(0, 0, REMOTE_SIZE, NULL);
	return size;
}

ssize_t remote_pread(int fd, void *buf, size_t n, off_t off, int index)
{
	uint8_t *out = buf;
	size_t left = n;

	if (fd != remote)
		return pread(fd, buf, n, off);
	if (remote_size(fd) < 0 || off < 0 || off > size || (int64_t)n > size - off) {
		errno = EIO;
		return -1;
	}
	while (left) {
		struct near *b = NULL;
		size_t k = left;
		int i;

		if (index) {
			k = k > REMOTE_MAX ? REMOTE_MAX : k;
			if (ask(off, (uint32_t)k, REMOTE_INDEX, out) != (int)k)
				goto bad;
		} else {
			for (i = 0; i < 2; i++)
				if (off >= near[i].at && off < near[i].at + near[i].n)
					b = &near[i];
			if (!b) {
				b = near[0].used <= near[1].used ? &near[0] : &near[1];
				if (!b->p)
					goto bad;
				b->n = 0;
				b->at = off;
				i = size - off > REMOTE_MAX ? REMOTE_MAX : (int)(size - off);
				if (ask(off, (uint32_t)i, REMOTE_DATA, b->p) != i)
					goto bad;
				b->n = i;
			}
			b->used = ++tick;
			if (k > (size_t)(b->at + b->n - off))
				k = (size_t)(b->at + b->n - off);
			memcpy(out, b->p + (off - b->at), k);
		}
		out += k;
		off += (off_t)k;
		left -= k;
	}
	return (ssize_t)n;
bad:
	errno = EIO;
	return -1;
}
