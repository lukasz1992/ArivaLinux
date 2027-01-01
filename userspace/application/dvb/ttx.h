/* ttx.h: teletext of the channel watched (ETS 300 706: level 1.5 and the colours of 2.5), from its PES packets (EN 300 472) */
#ifndef APPLICATION_TTX_H
#define APPLICATION_TTX_H

#include <stdint.h>

#define TTX_COLS 40
#define TTX_ROWS 25

struct ttx_cell {
	uint16_t ch;		/* Unicode; with TTX_MOSAIC: bits 0..5 the 2 x 3 blocks */
	uint8_t fg, bg;		/* 0..31 into ttx_palette(): four CLUTs of 8, the first is black, red, green, yellow, blue,
				 * magenta, cyan, white; 8 is transparent */
	uint8_t flags;
};
#define TTX_DOUBLE	1	/* also covers the cell below */
#define TTX_MOSAIC	2
#define TTX_SEPARATED	4
#define TTX_CONCEALED	8
#define TTX_BOXED	16	/* inside a box: what a subtitle page shows */
#define TTX_COVERED	32	/* the lower half of a double height cell */

void ttx_reset(const char *lang);		/* another channel: forget everything */
void ttx_pes(const uint8_t *pes, int len);
/* changes whenever the page does; 0: not received */
uint32_t ttx_version(int number);
uint32_t ttx_clock_version(void);		/* the header that runs through (with the time) */
/* the page as on the screen (not received: only the header row); links: the coloured keys, 0 = none.  Returns the
 * alphabet of its characters: 0 Latin, 1 Cyrillic, 2 Greek (the values of gfx.h's enum gfx_alphabet) */
int ttx_format(int number, struct ttx_cell cell[TTX_ROWS][TTX_COLS], int links[4]);
/* the page's colour map: 12 bit, red in the low four */
void ttx_palette(int number, uint16_t map[32]);
int ttx_step(int number, int dir);		/* the next received page in that direction */

uint16_t ttx_compose(int mark, int c);	/* a Latin letter with an accent (ISO 6937's, low half); 0: none */

#endif
