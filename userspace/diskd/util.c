#define _GNU_SOURCE			/* syscall(), O_DIRECTORY */
/* util.c - errno texts, decimal parsing and line reading of diskd (util.h). No stdio, no libgcc
 * division: decimal output of a 64-bit value is done in 32-bit steps.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "util.h"

#define LINE_BUF	512		/* each_line: longest line (with the NUL) */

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
