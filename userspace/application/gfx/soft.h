/* soft.h: fills and copies by the CPU into an 8 bpp page (the PC backend; the receiver without the 2D engine) */
#ifndef GFX_SOFT_H
#define GFX_SOFT_H
#include <string.h>
#include "gfx.h"

static inline void soft_fill(uint8_t *page, int pitch, struct gfx_rect r, uint8_t c)
{
	int y;

	for (y = 0; y < r.h; y++)
		memset(page + (r.y + y) * pitch + r.x, c, r.w);
}

static inline void soft_blit(uint8_t *page, int pitch, const struct gfx_surf *s, int sx, int sy, struct gfx_rect r,
			     int key)
{
	int x, y;

	for (y = 0; y < r.h; y++) {
		const uint8_t *in = gfx_row(s, sy + y) + sx;
		uint8_t *out = page + (r.y + y) * pitch + r.x;

		if (!key)
			memcpy(out, in, r.w);
		else
			for (x = 0; x < r.w; x++)
				if (in[x])
					out[x] = in[x];
	}
}
#endif
