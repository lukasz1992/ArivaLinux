/* host check of avc.c: gcc -Dioctl=fake_ioctl -I. -o avc_host avc_host.c avc.c; AVC_WAIT2=1 ./avc_host stream.264
 * (stream.264 = Annex B, e.g. the first IDR of testmedia/movie_avc.mp4); compare the printed queue with analysis/ve_runs.py */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include "ali-ve.h"
int avc_play(const uint8_t *es, size_t len, int fd);
int fake_ioctl(int fd, unsigned long cmd, ...)
{
	va_list ap; void *arg; va_start(ap, cmd); arg = va_arg(ap, void *); va_end(ap);
	(void)fd;
	if (cmd == ALI_VE_IOCPOOL) {
		struct ali_ve_pool *p = arg;
		p->vbv = 0x03872000; p->frames = 0x02672000; p->mbcol = 0x0399E000; p->neigh = 0x03872000 + 0x100000;
		p->maf = 0x03A5F000; p->frame_size = 0x300000; p->vbv_size = 1 << 20; return 0;
	}
	if (cmd == ALI_VE_IOCAVC) {
		struct ali_ve_avc *a = arg; struct ali_ve_avc_write *w = (void *)(uintptr_t)a->writes;
		printf("QUEUE %u\n", a->count);
		for (unsigned i = 0; i < a->count; i++) printf("W %05x %08x\n", w[i].offset, w[i].value);
		return 0;
	}
	if (cmd == ALI_VE_IOCSTATUS) { memset(arg, 0, sizeof(struct ali_ve_status)); return 0; }
	return 0;
}
int main(int argc, char **argv)
{
	static uint8_t es[1 << 22]; FILE *f = fopen(argv[1], "rb"); size_t n = fread(es, 1, sizeof es, f);
	return avc_play(es, n, 3);
}
