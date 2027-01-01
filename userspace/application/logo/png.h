/* png.h: a channel picture (PNG, 320x240, colour type 3, bit depth 1/2/4/8, not interlaced) scaled to two canvases of
 * 4-bit-style palette indices: 160x120 (2x2 box) and 80x60 (4x4 box), both taken from the original.  Alpha-weighted:
 * mean alpha < 128 -> index 0 (transparent), else the nearest of logo_pal[1..15] to the weighted colour. */
#ifndef PNG_H
#define PNG_H
#include <stddef.h>
#include <stdint.h>
/* c160: 160*120 bytes, c80: 80*60 bytes, both written in full.  Returns 0, or -1 for anything not taken as a logo. */
int png_logo(const uint8_t *p, size_t n, uint8_t *c160, uint8_t *c80);
#endif
