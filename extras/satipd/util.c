/*
 * util.c - logging, monotonic clock, random numbers.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "satipd.h"

struct config cfg;
static unsigned rnd_state = 0x12345678u;

void logmsg(int lvl, const char *fmt, ...)
{
	static const char *tag[] = { "E", "W", "I", "D" };
	va_list ap;

	if (lvl > cfg.verbose)
		return;
	fprintf(stderr, "satipd[%s]: ", tag[lvl & 3]);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

uint64_t mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}

uint64_t mono_ms(void)
{
	return mono_us() / 1000;
}

/* xorshift: good enough for SSRC and session ids; seeded from /dev/urandom at start */
uint32_t rand32(void)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return rnd_state;
}

void rand_seed(void)
{
	unsigned s = 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		if (read(fd, &s, sizeof(s)) != sizeof(s))
			s = 0;
		close(fd);
	}
	s ^= (unsigned)mono_us() ^ ((unsigned)getpid() << 16);
	rnd_state = s ? s : 0x9e3779b9u;
}
