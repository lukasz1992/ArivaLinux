/*
 * gfx_fb.c: the receiver.  /dev/fb0 in CLUT8 with two pages (FBIOPAN_DISPLAY + FBIO_WAITFORVSYNC), fills and copies
 * by the 2D engine (ALI_GE_IOCRUN), by the CPU if the engine does not answer.
 */
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "soft.h"
#include "../../../kernel/files/include/uapi/linux/ali-ge.h"

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, __u32)
#endif

#define GMA_WINDOW	"/sys/devices/platform/ali-gma.0/window"
#define VPO_WINDOW	"/sys/devices/platform/ali-vpo/window"

static int fd = -1, pages, back, pitch, use_ge = 1;
static uint8_t *fb;
static size_t fblen;
static struct fb_var_screeninfo var;
static struct ali_ge_cmd cmds[ALI_GE_MAX];
static const struct gfx_surf *cmd_surf[ALI_GE_MAX];	/* for the CPU fallback */
static int ncmds;

int gfx_be_open(void)
{
	struct fb_fix_screeninfo fix;

	fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &var) || ioctl(fd, FBIOGET_FSCREENINFO, &fix)) {
		perror("/dev/fb0");
		goto fail;
	}
	if (var.bits_per_pixel != 8 || var.xres != GFX_W || var.yres != GFX_H) {
		fprintf(stderr, "gfx: /dev/fb0 is %ux%u at %u bpp, wanted %dx%d at 8\n", var.xres, var.yres,
			var.bits_per_pixel, GFX_W, GFX_H);
		goto fail;
	}
	pitch = fix.line_length;
	fblen = fix.smem_len;
	fb = mmap(NULL, fblen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fb == MAP_FAILED) {
		perror("mmap /dev/fb0");
		goto fail;
	}
	pages = var.yres_virtual >= 2 * GFX_H ? 2 : 1;
	/* only what changes is drawn afterwards: neither page may hold anything from before */
	memset(fb, 0, (size_t)pitch * GFX_H * pages);
	back = 0;
	if (pages == 2)
		back = var.yoffset < GFX_H;
	return 0;
fail:
	if (fd >= 0)
		close(fd);
	fd = -1;
	return -1;
}

void gfx_be_close(void)
{
	if (fd >= 0) {
		munmap(fb, fblen);
		close(fd);
		fd = -1;
	}
}

static void flush(void)
{
	struct ali_ge_run run = { (uintptr_t)cmds, (uint32_t)ncmds };
	int i;

	if (!ncmds)
		return;
	if (use_ge && ioctl(fd, ALI_GE_IOCRUN, &run)) {
		perror("gfx: 2D engine, continuing with the CPU");
		use_ge = 0;
	}
	for (i = 0; i < ncmds && !use_ge; i++) {
		const struct ali_ge_cmd *c = &cmds[i];
		struct gfx_rect r = { c->x, c->y, c->w, c->h };

		if (c->op == ALI_GE_FILL)
			soft_fill(fb, pitch, r, c->color);
		else
			soft_blit(fb, pitch, cmd_surf[i], c->sx, cmd_surf[i]->strip * (c->reserved) + c->sy, r,
				  c->flags & ALI_GE_KEY);
	}
	ncmds = 0;
}

static struct ali_ge_cmd *add(void)
{
	struct ali_ge_cmd *c;

	if (ncmds == ALI_GE_MAX)
		flush();
	c = &cmds[ncmds++];
	*c = (struct ali_ge_cmd){ 0 };
	return c;
}

void gfx_be_fill(struct gfx_rect r, uint8_t color)
{
	struct ali_ge_cmd *c = add();

	c->op = ALI_GE_FILL;
	c->color = color;
	c->x = r.x;
	c->y = back * GFX_H + r.y;
	c->w = r.w;
	c->h = r.h;
}

/* one command per strip of the surface.  "reserved" carries the strip number for the CPU fallback (the kernel does
 * not read it). */
void gfx_be_blit(const struct gfx_surf *s, int sx, int sy, struct gfx_rect r, int key)
{
	int done = 0;

	while (done < r.h) {
		int strip = (sy + done) / s->strip, line = (sy + done) % s->strip, h = s->strip - line;
		struct ali_ge_cmd *c = add();

		if (h > r.h - done)
			h = r.h - done;
		c->op = ALI_GE_BLIT;
		c->flags = key ? ALI_GE_KEY : 0;
		c->x = r.x;
		c->y = back * GFX_H + r.y + done;
		c->w = r.w;
		c->h = h;
		c->sx = sx;
		c->sy = line;
		c->spitch = s->pitch;
		c->reserved = strip;
		c->src = (uintptr_t)s->mem[strip];
		cmd_surf[ncmds - 1] = s;
		done += h;
	}
}

void gfx_be_window(struct gfx_surf *s, struct gfx_rect r)
{
	flush();		/* the CPU writes through the same uncached memory the engine does */
	s->pitch = pitch;
	s->mem[0] = fb + (back * GFX_H + r.y) * pitch + r.x;
}

void gfx_be_palette(const uint32_t *argb)
{
	uint16_t r[256], g[256], b[256], a[256];
	struct fb_cmap map = { 0, 256, r, g, b, a };
	int i;

	for (i = 0; i < 256; i++) {
		a[i] = (argb[i] >> 24) * 257;
		r[i] = ((argb[i] >> 16) & 255) * 257;
		g[i] = ((argb[i] >> 8) & 255) * 257;
		b[i] = (argb[i] & 255) * 257;
	}
	if (ioctl(fd, FBIOPUTCMAP, &map))
		perror("gfx: palette");
}

int gfx_be_present(void)
{
	uint32_t zero = 0;

	flush();
	if (pages == 2) {
		var.yoffset = back * GFX_H;
		if (ioctl(fd, FBIOPAN_DISPLAY, &var))
			perror("gfx: page flip");
		back ^= 1;
	}
	ioctl(fd, FBIO_WAITFORVSYNC, &zero);	/* the old page is off the screen from here on */
	return pages == 2;
}

uint32_t gfx_be_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static int win[4];			/* what was asked for, in OSD coordinates */
static unsigned int win_ow, win_oh;	/* the output it was computed for */

/* the OSD layer covers the whole output: its window is the size of the output */
static int output_size(unsigned int *ow, unsigned int *oh)
{
	unsigned int ox, oy;
	char s[64];
	int f = open(GMA_WINDOW, O_RDONLY | O_CLOEXEC), n;

	n = f < 0 ? 0 : read(f, s, sizeof(s) - 1);
	if (f >= 0)
		close(f);
	s[n > 0 ? n : 0] = 0;
	return sscanf(s, "%u %u %u %u", &ox, &oy, ow, oh) == 4;
}

static void window_write(void)
{
	char s[64];
	int f, n;

	if (win[2]) {
		/* the video layer counts in output pixels */
		if (!output_size(&win_ow, &win_oh))
			return;
		n = snprintf(s, sizeof(s), "%d %d %u %u", win[0] * (int)win_ow / GFX_W, win[1] * (int)win_oh / GFX_H,
			     win[2] * win_ow / GFX_W, win[3] * win_oh / GFX_H);
	} else {
		n = snprintf(s, sizeof(s), "auto");
	}
	f = open(VPO_WINDOW, O_WRONLY | O_CLOEXEC);
	if (f >= 0) {
		ssize_t ret = write(f, s, n);

		(void)ret;
		close(f);
	}
}

void gfx_video_window(int x, int y, int w, int h)
{
	win[0] = x;
	win[1] = y;
	win[2] = w;
	win[3] = h;
	window_write();
}

void gfx_video_refresh(void)
{
	static uint32_t checked;
	unsigned int ow, oh;

	if (!win[2] || gfx_now() - checked < 500)
		return;
	checked = gfx_now();
	if (output_size(&ow, &oh) && (ow != win_ow || oh != win_oh))
		window_write();
}
