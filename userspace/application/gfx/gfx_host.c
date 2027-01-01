/*
 * gfx_host.c: the PC.  Two pages in memory; the clock advances 20 ms per frame (50 fields/s), so a run is
 * repeatable.  With GFX_DUMP=DIR every GFX_EVERY'th frame is written to DIR as a PPM: the OSD over a stand-in video
 * picture, as the television would mix them.
 */
#include <stdio.h>
#include <stdlib.h>
#include "soft.h"

static uint8_t page[2][GFX_W * GFX_H];
static uint32_t palette[256], ms;
static int back = 1, frames;
static struct gfx_rect video = { 0, 0, GFX_W, GFX_H };

int gfx_be_open(void)
{
	return 0;
}

void gfx_be_close(void)
{
}

void gfx_be_fill(struct gfx_rect r, uint8_t c)
{
	soft_fill(page[back], GFX_W, r, c);
}

void gfx_be_blit(const struct gfx_surf *s, int sx, int sy, struct gfx_rect r, int key)
{
	soft_blit(page[back], GFX_W, s, sx, sy, r, key);
}

void gfx_be_window(struct gfx_surf *s, struct gfx_rect r)
{
	s->pitch = GFX_W;
	s->mem[0] = page[back] + r.y * GFX_W + r.x;
}

void gfx_be_palette(const uint32_t *argb)
{
	int i;

	for (i = 0; i < 256; i++)
		palette[i] = argb[i];
}

/* a picture to stand for the video: sky, hills, a sun */
static uint32_t video_pixel(int x, int y)
{
	int u, v, hill, dx, dy;

	if (x < video.x || y < video.y || x >= video.x + video.w || y >= video.y + video.h)
		return 0;
	u = (x - video.x) * GFX_W / video.w;
	v = (y - video.y) * GFX_H / video.h;
	dx = u - 1350;
	dy = v - 260;
	if (dx * dx + dy * dy < 120 * 120)
		return 0xFFE9A0;
	hill = 700 + ((u % 640) - 320) * ((u % 640) - 320) / 900;
	if (v > hill)
		return 0x2F6B3A - ((v - hill) / 24) * 0x010201;
	return (uint32_t)(60 + v / 8) << 16 | (uint32_t)(120 + v / 10) << 8 | 200;
}

static void dump(const uint8_t *p, const char *path)
{
	static uint8_t line[GFX_W * 3];
	FILE *f;
	int x, y, k;

	f = fopen(path, "wb");
	if (!f) {
		perror(path);
		exit(1);
	}
	fprintf(f, "P6\n%d %d\n255\n", GFX_W, GFX_H);
	for (y = 0; y < GFX_H; y++) {
		for (x = 0; x < GFX_W; x++) {
			uint32_t o = palette[p[y * GFX_W + x]], a = o >> 24, v = a < 255 ? video_pixel(x, y) : 0;

			for (k = 0; k < 3; k++)
				line[3 * x + k] = (((o >> (16 - 8 * k)) & 255) * a + ((v >> (16 - 8 * k)) & 255) * (255 - a)) /
						  255;
		}
		fwrite(line, 1, sizeof(line), f);
	}
	fclose(f);
}

int gfx_be_present(void)
{
	back ^= 1;
	return 1;
}

uint32_t gfx_be_now(void)
{
	return ms;
}

/* the demo's loop calls gfx_host_tick() once per field, drawn or not: what is on the screen then is dumped */
void gfx_host_tick(void)
{
	const char *dir = getenv("GFX_DUMP"), *every = getenv("GFX_EVERY");
	int step = every ? atoi(every) : 1;

	if (dir && step > 0 && frames % step == 0) {
		char path[512];

		snprintf(path, sizeof(path), "%s/f%05d.ppm", dir, frames);
		dump(page[back ^ 1], path);
	}
	ms += 20;
	frames++;
}

void gfx_host_snapshot(const char *path)
{
	dump(page[back ^ 1], path);
}

void gfx_video_window(int x, int y, int w, int h)
{
	video = w ? (struct gfx_rect){ x, y, w, h } : (struct gfx_rect){ 0, 0, GFX_W, GFX_H };
}
