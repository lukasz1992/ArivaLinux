#define _GNU_SOURCE			/* syscall(), O_DIRECTORY */
/* util.c - the formatter, errno texts, decimal parsing and line reading of diskd (util.h). No stdio, no libgcc
 * division: decimal output of a 64-bit value is done in 32-bit steps.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "util.h"

#define LINE_BUF	512		/* each_line: longest line (with the NUL) */

struct out {
	char *b;
	size_t n;			/* the buffer size */
	size_t o;			/* the length so far (may exceed n: then cut) */
};

static void oc(struct out *w, char c)
{
	if (w->o + 1 < w->n)
		w->b[w->o] = c;
	w->o++;
}

static void os(struct out *w, const char *s)
{
	while (*s)
		oc(w, *s++);
}

/* v / 10: the quotient back in *v, the remainder returned.  Only 32-bit divisions (no libgcc __udivdi3). */
static unsigned div10(unsigned long long *v)
{
	unsigned long long n = *v;
	unsigned hi = (unsigned)(n >> 32), lo = (unsigned)n;
	unsigned qh = hi / 10, r = hi % 10, x, q1, q0;

	x = (r << 16) | (lo >> 16);
	q1 = x / 10;
	r = x % 10;
	x = (r << 16) | (lo & 0xFFFFU);
	q0 = x / 10;
	r = x % 10;
	*v = ((unsigned long long)qh << 32) | ((unsigned long long)q1 << 16) | q0;
	return r;
}

static void ou(struct out *w, unsigned long long v)
{
	char d[24];
	int k = 0;

	do
		d[k++] = (char)('0' + div10(&v));
	while (v);
	while (k)
		oc(w, d[--k]);
}

int vfmt(char *b, size_t n, const char *f, va_list ap)
{
	struct out w = { b, n, 0 };

	for (; *f; f++) {
		if (*f != '%') {
			oc(&w, *f);
			continue;
		}
		f++;
		switch (*f) {
		case 's': {
			const char *s = va_arg(ap, const char *);

			os(&w, s ? s : "(null)");
			break;
		}
		case 'd': {
			int v = va_arg(ap, int);

			if (v < 0) {
				oc(&w, '-');
				ou(&w, 0U - (unsigned)v);
			} else {
				ou(&w, (unsigned)v);
			}
			break;
		}
		case 'u':
			ou(&w, va_arg(ap, unsigned int));
			break;
		case 'l':				/* only %llu */
			if (f[1] == 'l' && f[2] == 'u') {
				f += 2;
				ou(&w, va_arg(ap, unsigned long long));
			} else {
				oc(&w, '%');
				oc(&w, 'l');
			}
			break;
		case '%':
			oc(&w, '%');
			break;
		case 0:				/* a lone '%' at the end */
			f--;
			break;
		default:
			oc(&w, '%');
			oc(&w, *f);
			break;
		}
	}
	if (n)
		b[w.o < n ? w.o : n - 1] = 0;
	return (int)w.o;
}

int fmt(char *b, size_t n, const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = vfmt(b, n, f, ap);
	va_end(ap);
	return k;
}

void say(const char *f, ...)
{
	char b[320];
	va_list ap;
	int k;
	size_t len;

	va_start(ap, f);
	k = vfmt(b, sizeof b - 1, f, ap);
	va_end(ap);
	len = (size_t)k < sizeof b - 2 ? (size_t)k : sizeof b - 2;
	b[len] = '\n';
	(void)!write(2, b, len + 1);	/* nowhere to report it */
}

const char *errstr(int e)
{
	static const struct { int e; const char *s; } t[] = {
		{ EPERM, "Operation not permitted" },
		{ ENOENT, "No such file or directory" },
		{ EINTR, "Interrupted system call" },
		{ EIO, "Input/output error" },
		{ EBADF, "Bad file descriptor" },
		{ EAGAIN, "Resource temporarily unavailable" },
		{ ENOMEM, "Cannot allocate memory" },
		{ EACCES, "Permission denied" },
		{ EBUSY, "Device or resource busy" },
		{ EEXIST, "File exists" },
		{ ENODEV, "No such device" },
		{ ENOTDIR, "Not a directory" },
		{ EISDIR, "Is a directory" },
		{ EINVAL, "Invalid argument" },
		{ EFBIG, "File too large" },
		{ ENOSPC, "No space left on device" },
		{ EROFS, "Read-only file system" },
		{ ENAMETOOLONG, "File name too long" },
		{ ELOOP, "Too many levels of symbolic links" },
		{ ENOTBLK, "Block device required" },
	};
	static char other[24];
	size_t i;

	for (i = 0; i < sizeof t / sizeof t[0]; i++)
		if (t[i].e == e)
			return t[i].s;
	fmt(other, sizeof other, "errno %d", e);
	return other;
}

int dec_u64(const char *s, unsigned long long *v)
{
	unsigned long long r = 0;

	if (!*s)
		return 0;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return 0;
		r = (r << 3) + (r << 1) + (unsigned)(*s - '0');	/* r * 10 */
	}
	*v = r;
	return 1;
}

int each_line(const char *path, int (*fn)(char *line, void *arg), void *arg)
{
	char b[LINE_BUF];
	size_t len = 0;
	int fd, skip = 0, stop = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	for (;;) {
		char *nl = memchr(b, '\n', len);
		ssize_t r;

		if (!nl) {
			if (len == sizeof b - 1) {	/* a whole buffer without '\n': the line is too long, dropped */
				skip = 1;
				len = 0;
			}
			r = read(fd, b + len, sizeof b - 1 - len);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				break;
			len += (size_t)r;
			continue;
		}
		*nl = 0;
		if (skip) {
			skip = 0;
		} else if (fn(b, arg)) {
			stop = 1;
			break;
		}
		len = len - (size_t)(nl - b) - 1;
		memmove(b, nl + 1, len);
	}
	if (!stop && !skip && len) {		/* the last line, without '\n' */
		b[len] = 0;
		stop = fn(b, arg) ? 1 : 0;
	}
	close(fd);
	return stop;
}

/* the kernel's struct linux_dirent64 (little-endian layout: 8 + 8 + 2 + 1 bytes, then the name) */
struct dent64 {
	unsigned long long ino;
	long long off;
	unsigned short reclen;
	unsigned char type;
	char name[1];
};

int each_dirent(const char *path, int (*fn)(const char *name, void *arg), void *arg)
{
	unsigned long long buf[128];		/* 8-byte aligned: the entries are read in place */
	int fd, stop = 0;

	fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	while (!stop) {
		long n = syscall(SYS_getdents64, fd, buf, sizeof buf);
		long off = 0;

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		while (off < n && !stop) {
			struct dent64 *d = (struct dent64 *)((char *)buf + off);

			if (!d->reclen)
				break;
			if (strcmp(d->name, ".") && strcmp(d->name, ".."))
				stop = fn(d->name, arg) ? 1 : 0;
			off += d->reclen;
		}
	}
	close(fd);
	return stop;
}
