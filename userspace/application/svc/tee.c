/* tee.c: see tee.h.  The files and the player's pipe belong to the thread: the other side only hands new ones over. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include "tee.h"

#define CHUNK		(16 * 1024)
#define FLUSH		(512 * 1024)	/* written back and dropped from the cache: no-MMU memory is short */

static pthread_t thread;
static int running, input = -1, output = -1;
static volatile int quit, delaying;
static int delay_fd = -1;		/* handed over before delaying is set */
static uint64_t delay_max;

/* whole, or -1: the disk is full or gone */
static int store(const uint8_t *p, size_t n, uint64_t *size, uint64_t *flushed)
{
	if (*size + n > delay_max)
		return -1;
	while (n) {
		ssize_t w = write(delay_fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w, n -= w, *size += w;
	}
	if (*size - *flushed >= FLUSH) {
		sync_file_range(delay_fd, *flushed, *size - *flushed, SYNC_FILE_RANGE_WRITE);
		posix_fadvise(delay_fd, 0, *flushed, POSIX_FADV_DONTNEED);
		*flushed = *size;
	}
	return 0;
}

static void *run(void *arg)
{
	uint8_t *buf = arg;
	size_t have = 0, at = 0;
	uint64_t size = 0, flushed = 0, fed = 0;	/* of the delay file */

	while (!quit) {
		struct pollfd p[2] = { { input, POLLIN, 0 }, { output, POLLOUT, 0 } };
		ssize_t n;

		if (delaying) {		/* in at one end of the file, out at the other */
			if (at < have) {	/* what the player had not taken yet goes first */
				if (store(buf + at, have - at, &size, &flushed))
					break;
				at = have = 0;
				continue;
			}
			if (fed >= size)
				p[1].fd = -1;
			if (poll(p, 2, 100) <= 0)
				continue;
			if (p[0].revents) {
				n = read(input, buf, CHUNK);
				if (n > 0 && store(buf, n, &size, &flushed))
					break;
				if (!n || (n < 0 && errno != EINTR && errno != EAGAIN))
					break;
			}
			if (p[1].revents) {
				size_t left = size - fed;

				n = pread(delay_fd, buf, left < CHUNK ? left : CHUNK, fed);
				if (n > 0)
					n = write(output, buf, n);
				if (n > 0)
					fed += n;
				else if (n < 0 && errno != EINTR && errno != EAGAIN)
					break;
			}
			continue;
		}
		if (at == have) {
			if (poll(p, 1, 100) <= 0)
				continue;
			n = read(input, buf, CHUNK);
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			if (n <= 0)
				break;
			have = n, at = 0;
		}
		n = write(output, buf + at, have - at);
		if (n > 0)
			at += n;
		else if (errno == EAGAIN || errno == EINTR)
			poll(p + 1, 1, 100);
		else
			break;
	}
	close(output);			/* the end of the stream reaches the player */
	delaying = 0;
	free(buf);
	return NULL;
}

int tee_start(int in)
{
	uint8_t *buf = malloc(CHUNK);
	pthread_attr_t a;
	int p[2], err;

	tee_stop();
	quit = delaying = 0;
	if (!buf || pipe2(p, O_CLOEXEC)) {
		free(buf);
		close(in);
		return -1;
	}
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	input = in;
	output = p[1];
	pthread_attr_init(&a);
	pthread_attr_setguardsize(&a, 0);		/* as fetch.c's threads */
	pthread_attr_setstacksize(&a, 8 * 1024 - 2048);
	err = pthread_create(&thread, &a, run, buf);
	pthread_attr_destroy(&a);
	if (err) {
		free(buf);
		close(in);
		close(p[0]);
		close(p[1]);
		input = -1;
		return -1;
	}
	running = 1;
	return p[0];
}

void tee_stop(void)
{
	if (!running)
		return;
	quit = 1;
	pthread_join(thread, NULL);
	running = 0;
	close(input);
	input = -1;
	if (delay_fd >= 0)
		close(delay_fd);
	delay_fd = -1;
}

int tee_delay(const char *path, int gb)
{
	if (!running || delay_fd >= 0)
		return -1;
	unlink(path);
	delay_fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (delay_fd < 0)
		return -1;
	delay_max = (uint64_t)(gb < 1 ? 1 : gb > 3 ? 3 : gb) << 30;	/* FAT: under 4 GiB */
	__sync_synchronize();
	delaying = 1;
	return 0;
}

int tee_delaying(void)
{
	return running && delaying;
}
