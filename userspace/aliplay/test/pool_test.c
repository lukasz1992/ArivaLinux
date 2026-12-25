/* pool_test: the decoders' use of the video pool, without a demux.  Each argument is one source: an MPEG-1/2 (.m2v) or
   H.264 (.264) elementary stream, or several of the same codec joined with '+' (the picture size changes inside the
   stream).  The real decoders (m2vplay.c, avc.c), vmem.c and disp.c run on /dev/alive and /dev/alivpo; only ring.c is
   replaced: the stream is read into the VBV at once (at most its size, the rest of a file is left out).

   After every start and every change of the frames the free part of the pool (/sys/kernel/ali_pool/usage) is filled with
   a pattern through /dev/mem; the source ends with a check that it is still there: neither the decoder, nor the display,
   nor the CPU touched memory that is not theirs.  Not in the target build:
     make pool-test     -> ./pool_test (run it on the box or in AliSimulator; exit 0 = all sources PASS) */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ali-ve.h"
#include "disp.h"
#include "ring.h"
#include "state.h"
#include "vmem.h"

int avc_open(void);
void avc_close(void);
int avc_play(int fd);
int m2v_play(int fd);

int es_ring, es_seg_closed;
volatile int ring_input_done = 1;
extern uint8_t *es;
extern size_t es_len;
extern int es_eof;

static struct ali_ve_ring info;
static uint8_t *base;
static size_t map_len;
static int devmem = -1;
static unsigned long free_at, free_len, seen_at;	/* the patterned range */
static unsigned int fills, bad;

uint32_t ring_size(void) { return info.vbv_size; }
void ring_records(uint32_t *au, uint32_t *sc) { *au = info.au_count; *sc = info.sc_count; }
int ring_wait(void) { return 0; }
int ring_jump(size_t *at) { (void)at; return -1; }
int ring_pts(size_t off, uint64_t *pts) { (void)off; (void)pts; return 0; }
int ring_pts_au(size_t off, uint64_t *pts, uint64_t *id) { (void)off; (void)pts; (void)id; return 0; }

static int usage(int print)
{
	char b[256];
	int fd = open("/sys/kernel/ali_pool/usage", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);
	char *p;

	if (fd >= 0)
		close(fd);
	if (n <= 0)
		return -1;
	b[n] = 0;
	p = strstr(b, "free 0x");
	if (!p)
		return -1;
	free_at = strtoul(p + 5, &p, 16);
	free_len = strtoul(p, NULL, 10);
	if (print)
		for (p = strtok(b, "\n"); p; p = strtok(NULL, "\n"))
			printf("  %s\n", p);
	return 0;
}

static uint32_t *map_mem(unsigned long at, unsigned long len)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, devmem, (off_t)at);

	if (p == MAP_FAILED) {
		perror("mmap /dev/mem");
		return NULL;
	}
	return p;
}

/* the patterned range as far as it is still free now (the free part always ends at the same place) */
static void check(void)
{
	unsigned long at = free_at > seen_at ? free_at : seen_at, len = free_at + free_len - at;
	uint32_t *p;

	if (!seen_at || at >= free_at + free_len || !(p = map_mem(at, len)))
		return;
	for (unsigned long i = 0; i < len / 4; i++)
		if (p[i] != (uint32_t)(at + 4 * i) * 2654435761u) {
			printf("BAD: 0x%08lx was overwritten (%08x)\n", at + 4 * i, p[i]);
			bad++;
			break;
		}
	munmap(p, len);
}

/* called with every picture (the decoders release what they have read): a new layout gets a new pattern */
void ring_release(size_t keep)
{
	uint32_t *p;

	(void)keep;
	if (usage(0) || free_at == seen_at)
		return;
	check();
	seen_at = free_at;
	fills++;
	printf("pool:\n");
	usage(1);
	if (!free_len || !(p = map_mem(free_at, free_len)))
		return;
	for (unsigned long i = 0; i < free_len / 4; i++)
		p[i] = (uint32_t)(free_at + 4 * i) * 2654435761u;
	munmap(p, free_len);
}

static int load(char *names)
{
	es_len = 0;
	for (char *n = strtok(names, "+"); n; n = strtok(NULL, "+")) {
		size_t room = info.vbv_size - 65536 - es_len;
		int fd = open(n, O_RDONLY);
		ssize_t r;

		if (fd < 0) {
			perror(n);
			return -1;
		}
		if (room > 900000)
			room = 900000;			/* a share for every part */
		while (room && (r = read(fd, es + es_len, room)) > 0) {
			es_len += (size_t)r;
			room -= (size_t)r;
		}
		close(fd);
	}
	return 0;
}

static int source(char *names)
{
	int avc = strstr(names, ".264") != NULL, rc = 1, ve = open("/dev/alive", O_RDWR);
	struct ali_ve_stream flush = { .len = 65536 };

	printf("=== %s\n", names);
	bad = 0;
	seen_at = 0;
	if (ve < 0 || vmem_open(ve) || ioctl(ve, ALI_VE_IOCRING, &info) < 0) {
		perror("/dev/alive");
		goto out;
	}
	map_len = (info.sc_off + info.sc_count * sizeof(struct ali_ve_sc) + 4095) & ~(size_t)4095;
	base = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, ve, 0);
	if (base == MAP_FAILED) {
		perror("mmap /dev/alive");
		base = NULL;
		goto out;
	}
	es = base + info.vbv_off;
	es_ring = es_eof = 1;
	if (load(names) || ioctl(ve, ALI_VE_IOCVBVFLUSH, &flush) < 0)	/* (that much flushes the whole D-cache) */
		goto out;
	ring_release(0);
	disp_on = disp_sync = 1;
	if (avc)
		rc = avc_open() || avc_play(ve);
	else
		rc = m2v_play(ve);
	check();
out:
	disp_close();
	if (avc)
		avc_close();
	if (base)
		munmap(base, map_len);
	base = NULL;
	if (ve >= 0)
		close(ve);
	printf("closed:\n");
	ring_release(0);		/* everything is free now: nothing may write it any more */
	usleep(300000);
	if (usage(0))
		bad++;
	check();
	printf("%s: %u layout(s)\n", rc || bad ? "FAIL" : "PASS", fills);
	fills = 0;
	fflush(stdout);
	return rc || bad;
}

static void cache(const char *on)
{
	int fd = open("/sys/kernel/ali_pool/cache", O_WRONLY);

	if (fd < 0 || write(fd, on, 1) != 1)
		perror("/sys/kernel/ali_pool/cache");
	if (fd >= 0)
		close(fd);
}

int main(int argc, char **argv)
{
	unsigned long idle;
	int failed = 0;

	devmem = open("/dev/mem", O_RDWR);
	if (devmem < 0 || usage(1)) {
		perror("pool_test");
		return 2;
	}
	idle = free_len;
	cache("0");			/* the pattern goes where the block cache lives */
	for (int i = 1; i < argc; i++) {
		failed += source(argv[i]);
		if (free_len != idle) {
			printf("FAIL: %lu bytes were not given back\n", idle - free_len);
			failed++;
		}
	}
	cache("1");
	printf("pool_test: %s\n", failed ? "FAIL" : "PASS");
	return failed != 0;
}
