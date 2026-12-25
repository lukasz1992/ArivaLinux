/* pool_stress: takes the video pool's memory and gives it back, again and again, while something else loads the disk (and
   with it the block cache in the pool's free part).  No decoding: /dev/alive hands the memory out, and this program writes
   a pattern over all of it as the hardware would, waits, and checks that nobody else wrote there.  Memory that comes
   into use as frame stores must hold zeros or an earlier pattern: never something from a disk.

     pool_stress SECONDS      exit 0 = PASS; built by `make pool-test`, not in the image */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "ali-ve.h"

static int mem;
static unsigned int bad;

static inline uint32_t pat(unsigned long a) { return (uint32_t)a * 2654435761u ^ 0x5A5A0000u; }

static int used(unsigned long *at, unsigned long *len)
{
	char b[256], *p;
	int fd = open("/sys/kernel/ali_pool/usage", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);

	if (fd >= 0)
		close(fd);
	if (n <= 0)
		return -1;
	b[n] = 0;
	*at = strtoul(b + 5, &p, 16);
	*len = strtoul(p, NULL, 10);
	return 0;
}

/* what: 0 write the pattern, 1 it must be there, 2 zero or pattern */
static void walk(unsigned long at, unsigned long len, int what)
{
	uint32_t *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, mem, (off_t)at);

	if (p == MAP_FAILED) {
		perror("mmap /dev/mem");
		bad++;
		return;
	}
	for (unsigned long i = 0; i < len / 4; i++) {
		uint32_t w = pat(at + 4 * i);

		if (!what) {
			p[i] = w;
		} else if (p[i] != w && (what == 1 || p[i])) {
			printf("BAD: 0x%08lx holds %08x (%s)\n", at + 4 * i, p[i], what == 1 ? "overwritten" : "not cleared");
			bad++;
			break;
		}
	}
	munmap(p, len);
}

int main(int argc, char **argv)
{
	static const struct { unsigned int codec, w, h; } size[] = {
		{ ALI_VE_CODEC_H264, 1920, 1088 }, { ALI_VE_CODEC_MPEG2, 720, 576 }, { ALI_VE_CODEC_H264, 1280, 720 },
		{ ALI_VE_CODEC_MPEG2, 1920, 1080 }, { ALI_VE_CODEC_H264, 352, 288 },
		{ ALI_VE_CODEC_H264, 720, 576 }, { ALI_VE_CODEC_MPEG2, 544, 576 }, { ALI_VE_CODEC_MPEG2, 1280, 720 },
	};
	time_t end = time(NULL) + (argc > 1 ? atoi(argv[1]) : 10);
	unsigned int rounds = 0, us_max = 0;

	mem = open("/dev/mem", O_RDWR);
	if (mem < 0) {
		perror("/dev/mem");
		return 2;
	}
	srand(1);
	{	/* the stream buffer is mapped by its owner only, also where no-MMU would share the owner's mapping */
		struct ali_ve_alloc a = { .vbv_size = 0x300000 };
		int fd = open("/dev/alive", O_RDWR), other = open("/dev/alive", O_RDWR);
		void *p = MAP_FAILED, *q;

		if (fd >= 0 && ioctl(fd, ALI_VE_IOCALLOC, &a) == 0)
			p = mmap(NULL, 0x300000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		q = mmap(NULL, 0x300000, PROT_READ | PROT_WRITE, MAP_SHARED, other, 0);
		printf("owner's mmap %s, a stranger's %s\n", p != MAP_FAILED ? "ok" : "REFUSED", q == MAP_FAILED ? "refused" : "ALLOWED");
		if (p == MAP_FAILED || q != MAP_FAILED)
			bad++;
		if (p != MAP_FAILED)
			munmap(p, 0x300000);
		close(other);
		close(fd);
	}
	do {
		struct ali_ve_alloc a = { .vbv_size = 0x300000 };
		unsigned long at, len, fixed;
		int fd = open("/dev/alive", O_RDWR);

		if (fd < 0 || ioctl(fd, ALI_VE_IOCALLOC, &a) < 0 || used(&at, &fixed)) {
			perror("take");
			return 2;
		}
		walk(at, fixed, 0);
		for (int i = rand() % 2 + 1; i--; ) {		/* also a new size without giving everything back */
			unsigned int k = rand() % 8, us;
			struct ali_ve_frames f = { .codec = size[k].codec, .width = size[k].w, .height = size[k].h, .frames = 8 };
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			if (ioctl(fd, ALI_VE_IOCFRAMES, &f) < 0 || used(&at, &len)) {
				perror("frames");
				return 2;
			}
			clock_gettime(CLOCK_MONOTONIC, &t1);
			us = (unsigned int)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000);
			us_max = us > us_max ? us : us_max;
			walk(at + fixed, len - fixed, 2);
			walk(at + fixed, len - fixed, 0);
			usleep((unsigned int)rand() % 200000);
			walk(at, len, 1);
		}
		close(fd);
		rounds++;
		usleep((unsigned int)rand() % 400000);		/* the cache fills it meanwhile */
	} while (time(NULL) < end && !bad);
	printf("pool_stress: %s, %u rounds, frames taken in at most %u us\n", bad ? "FAIL" : "PASS", rounds, us_max);
	return bad != 0;
}
