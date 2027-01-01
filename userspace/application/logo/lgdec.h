/* lgdec.h: decoder of a .lg logo file (format in lgenc.h).  Linked into the application: no static memory, no other
 * dependency.  Draws one of the two sizes into the caller's buffer; every length is checked. */
#ifndef LGDEC_H
#define LGDEC_H
#include <stddef.h>
#include <stdint.h>
#define LG_FILE_MAX (4 + 2 * 7 + 160 * 120 + 80 * 60)	/* the largest file: both pictures, one token per pixel */
/* file: len bytes.  small 0: the 160x120 picture, 1: the 80x60 one.  out: the whole frame (160*120 or 80*60 bytes,
 * stride bytes per row, stride >= the frame width), cleared by the caller; one byte per pixel: 0 transparent,
 * 1..15 palette; the logo goes at its offset in the frame.  Returns 1 when drawn; 0 when that size is not in the
 * file or the data is bad (then part of the logo may be drawn).  Writes only inside the picture's box. */
int lg_decode(const uint8_t *file, int len, int small, uint8_t *out, int stride);
#endif
