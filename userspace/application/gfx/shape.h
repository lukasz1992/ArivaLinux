/* shape.h: see shape.c */
#ifndef APPLICATION_SHAPE_H
#define APPLICATION_SHAPE_H
#include <stdint.h>

#define SHAPE_MAX 384		/* glyphs of one line */

int gfx_is_mark(unsigned int cp);
/* returns the number of glyphs in out (at most SHAPE_MAX); *rtl: the line reads from the right */
int gfx_shape(const char *utf8, uint16_t *out, int *rtl);
#endif
