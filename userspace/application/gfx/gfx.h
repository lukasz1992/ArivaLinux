/*
 * gfx: the application's OSD engine.  8 bpp with a palette (CLUT8), two pages flipped at vsync, fills and copies by
 * the 2D engine.  A frame is described by layers (a solid rectangle or a window into a surface); gfx_frame()
 * repaints only what changed.  Animations move layer fields and fade palette banks.
 *
 * Colours are palette indices from gfx_color().  A pixel replaces what is below it: the palette's alpha blends the
 * OSD with the video only, never one layer with another.  So anti-aliased text is drawn against a known background.
 */
#ifndef APPLICATION_GFX_H
#define APPLICATION_GFX_H

#include <stddef.h>
#include <stdint.h>

#define GFX_W		1920
#define GFX_H		1080
#define GFX_TILE_MAX	(64 * 1024)	/* a surface is strips of at most this: no-MMU memory is contiguous */

#define ARGB(a, r, g, b) ((uint32_t)(a) << 24 | (uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))
#define RGB(r, g, b)	 ARGB(255, r, g, b)

struct gfx_rect { int x, y, w, h; };

/* ---- palette ------------------------------------------------------------------------------------------------- */
#define GFX_BANK_B	100		/* indices 1..99 are bank A, 101..199 their copies in bank B */

uint8_t gfx_color(uint32_t argb);	/* index of a colour (allocated on first use); 0 is fully transparent */
uint8_t gfx_color_own(uint32_t argb);	/* an entry nobody else is given: for gfx_recolor() */
void gfx_recolor(uint8_t color, uint32_t argb);	/* what is already drawn in it changes on screen */
void gfx_fade(int bank, int level);	/* alpha of a bank (0 or GFX_BANK_B) scaled by level 0..255 */

/* ---- surfaces ------------------------------------------------------------------------------------------------ */
struct gfx_surf {
	int w, h, pitch, strip, nstrips;	/* strip: lines per strip */
	uint8_t bank;				/* 0 or GFX_BANK_B: added to every colour drawn */
	uint8_t keyed;				/* a window on the screen: index 0 leaves what is there */
	uint8_t *mem[];
};

struct gfx_surf *gfx_surf_new(int w, int h, uint8_t bank);
void gfx_surf_free(struct gfx_surf *s);
static inline uint8_t *gfx_row(const struct gfx_surf *s, int y)
{
	return s->mem[y / s->strip] + (y % s->strip) * s->pitch;
}

void gfx_fill(struct gfx_surf *s, int x, int y, int w, int h, uint8_t c);
/* rounded rectangle of radius r; its edge is blended towards "under" (0: transparent) */
void gfx_round(struct gfx_surf *s, int x, int y, int w, int h, int r, uint8_t c, uint8_t under);

/* ---- text ---------------------------------------------------------------------------------------------------- */
enum gfx_face { GFX_SMALL, GFX_NORMAL, GFX_TITLE, GFX_MONO, GFX_FACES };
/* GFX_MONO holds the common characters and one alphabet at a time */
enum gfx_alphabet { GFX_LATIN, GFX_CYRILLIC, GFX_GREEK, GFX_ALPHABETS };
void gfx_mono_alphabet(enum gfx_alphabet a);

int gfx_font_load(const char *path);
int gfx_line_height(enum gfx_face f);
int gfx_text_width(enum gfx_face f, const char *utf8);
/* text with its line's top at y, colour fg on the background bg that is already there; at most maxw pixels wide
 * (cut with an ellipsis); returns the width used */
int gfx_text(struct gfx_surf *s, int x, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg, const char *utf8);

/* ---- teletext cells (font GFX_MONO) ------------------------------------------------------------------------- */
#define GFX_CELL_W	36
#define GFX_CELL_H	42
#define GFX_CELL_DOUBLE		1	/* twice the height */
#define GFX_CELL_MOSAIC		2	/* ch: the 2 x 3 blocks, bit 0 top left, 1 top right, ... 5 bottom right */
#define GFX_CELL_SEPARATED	4	/* mosaic blocks with gaps */

/* one cell with its background; ch: a code point as it stands (no shaping) */
/* teletext's own colours: returns the index of the first, the others follow.  For a surface that is drawn anew after
 * each call */
uint8_t gfx_ttx_colours(const uint32_t argb[32]);
void gfx_cell(struct gfx_surf *s, int x, int y, unsigned int ch, uint8_t fg, uint8_t bg, int flags);

/* ---- layers -------------------------------------------------------------------------------------------------- */
#define GFX_LAYERS	96

struct gfx_layer {
	struct gfx_surf *surf;	/* NULL: a solid rectangle of "color" */
	int x, y, w, h;		/* on the screen; may be partly or fully outside */
	int sx, sy;		/* surface pixel shown at (x, y) */
	uint8_t color;
	uint8_t key;		/* surface pixels of index 0 let the layers below show */
	uint8_t visible;
	void (*draw)(struct gfx_surf *screen, void *arg);	/* see gfx_layer_draw */
	void *arg;
	uint8_t solid;		/* draw() covers every pixel: nothing below needs painting */
	/* private */
	uint8_t dirty;
	struct gfx_rect shown;
	uint32_t sig;
};

/* layers are stacked in the order they are added */
/* a layer without a surface: draw() paints the whole of it straight onto the screen, "screen" being a window of
 * w x h there, whenever something under it changes or gfx_layer_changed() is called.  It costs no memory.  The
 * rectangle lies inside the screen. */
struct gfx_layer *gfx_layer_draw(int x, int y, int w, int h, uint8_t bank,
				 void (*draw)(struct gfx_surf *screen, void *arg), void *arg);
struct gfx_layer *gfx_layer_add(struct gfx_surf *surf, int x, int y, int w, int h);
struct gfx_layer *gfx_layer_fill(uint8_t color, int x, int y, int w, int h);
struct gfx_layer *gfx_layer_at(int i);	/* the i'th, counted from the bottom */
void gfx_layer_changed(struct gfx_layer *l);	/* its surface was drawn into */
void gfx_layers_clear(void);
/* stack use (a screen over a screen): remember the number of layers, later remove those added since */
int gfx_layers_mark(void);
void gfx_layers_pop(int mark);

int gfx_open(void);
void gfx_close(void);
/* composes and shows one frame, waiting for vsync; returns 0 when nothing had to be drawn */
int gfx_frame(void);
void gfx_redraw(void);	/* the next frame repaints the whole screen */

/* ---- animation ----------------------------------------------------------------------------------------------- */
enum gfx_ease { GFX_LINEAR, GFX_OUT, GFX_IN, GFX_IN_OUT };

uint32_t gfx_now(void);		/* ms (the host backend counts frames instead) */
void gfx_anim_enable(int on);	/* off: every animation jumps to its end */
/* *val from its current value to "to" in ms; a running animation of val is replaced */
void gfx_anim(int *val, int to, int ms, enum gfx_ease ease);
void gfx_anim_fade(int bank, int from, int to, int ms);
int gfx_anim_step(void);	/* advances to gfx_now(); returns how many are still running */

/* ---- video --------------------------------------------------------------------------------------------------- */
void gfx_video_window(int x, int y, int w, int h);	/* in OSD coordinates; w = 0: full screen */
void gfx_video_refresh(void);			/* call now and then: the output mode may change under a window */

/* ---- backend (gfx_fb.c: the receiver, gfx_host.c: PC) --------------------------------------------------------- */
int gfx_be_open(void);
void gfx_be_close(void);
void gfx_be_fill(struct gfx_rect r, uint8_t c);
void gfx_be_blit(const struct gfx_surf *s, int sx, int sy, struct gfx_rect r, int key);
void gfx_be_palette(const uint32_t *argb);	/* 256 entries */
/* s (one strip) shows r of the page being drawn; whatever was queued before is done by now */
void gfx_be_window(struct gfx_surf *s, struct gfx_rect r);
int gfx_be_present(void);			/* 1 if there are two pages */
uint32_t gfx_be_now(void);
#ifdef GFX_HOST
void gfx_host_tick(void);			/* one field has passed */
void gfx_host_snapshot(const char *path);	/* the picture on the screen, as PPM */
#endif

#endif
