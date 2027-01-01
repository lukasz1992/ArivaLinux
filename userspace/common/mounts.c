/* mounts.c - reading /proc/mounts (diskd, initd): no stdio */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include "mounts.h"

/* /proc/mounts read whole into buf (it is small); its length, 0 if it cannot be read */
size_t mounts_read(char *buf, size_t size)
{
	int fd = open("/proc/mounts", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t r;

	if (fd < 0)
		return 0;
	while (n < size - 1 && (r = read(fd, buf + n, size - 1 - n)) > 0)
		n += (size_t)r;
	close(fd);
	buf[n] = 0;
	return n;
}

/* field k (0: device, 1: mount point) of the /proc/mounts line at l into out; 0 if it is missing or too long */
int mounts_field(const char *l, int k, char *out, size_t size)
{
	size_t n;

	while (k-- > 0) {
		l += strcspn(l, " \n");
		if (*l != ' ')
			return 0;
		l++;
	}
	n = strcspn(l, " \n");
	if (!n || n >= size)
		return 0;
	memcpy(out, l, n);
	out[n] = 0;
	return 1;
}
