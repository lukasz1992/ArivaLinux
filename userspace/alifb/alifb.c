/*
 * alifb: picture tester for the ALi HDMI output (framebuffer + ali-hdmi sysfs), no libraries.
 *
 *   alifb [-d /dev/fbN] pattern NAME   draw a test pattern (labelled with the output mode and pixel format):
 *        bars    75% colour bars over a grey ramp
 *        grid    64-pixel grid, edge markers (overscan: rows/columns 0..3), centre cross, circle (aspect ratio)
 *        ramp    red, green, blue and grey ramps 0..255 (shows the 5-bit steps of ARGB1555)
 *        check   1-pixel and 2-pixel checkerboards (scaler filter), white/black
 *        white black red green blue grey  or  RRGGBB (hex)   a solid colour
 *   alifb info           HDMI state (mode, TV, sink, CEC), the framebuffer format and the decoded EDID
 *   alifb edid [-x]      the decoded EDID (-x: also as hex)
 *   alifb mode [MODE]    show the output mode / set it (720p50 ... 1080p60, auto)
 *   alifb cycle [SEC] [-a]  each mode the TV lists (-a: every mode) for SEC seconds (default 5) with the grid,
 *                        then the mode from before
 *   alifb irq [SEC]      HDMI interrupts per second over SEC seconds (default 5), by source (irq_stats)
 *   alifb clut [-l LAYER] [-b 8|4|2] [-s WxH] [-t SEC] [-a ALPHA] [-n] [-D DW0] [-L LINEBUF] [-e]
 *                        experiment: show a palette (CLUT) bitmap on GMA layer LAYER (default 0) for SEC seconds
 *                        (default 20), then give the layer back to ali-gma.  The bitmap (default 1920x1080, 8 bpp)
 *                        is shown 1:1 when it matches the output, else scaled.  The head is the driver's (filter
 *                        coefficients, RGB->YCbCr matrix) with format CLUT8 0xC / CLUT4 0xA / CLUT2 0x8 in DW0
 *                        bits 7..4, bit 10 (palette) set and DW1 = a 256-entry ARGB8888 palette (as the PDK's
 *                        gma_m36f head; never checked on the A54 before).  -a palette alpha (default 0xFF),
 *                        -n other pixel order in a byte (4/2 bpp), -D the whole DW0, -L 0xB80063B8 during the
 *                        test, -e turn the layer on (layer 1 is off until unblanked).  Ctrl-C restores too.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#ifdef __mips__
#include <sys/cachectl.h>
#endif
#include <time.h>
#include <unistd.h>

#ifndef HDMI
#define HDMI "/sys/devices/platform/ali-hdmi/"
#endif

static const char *fbdev = "/dev/fb0";

/* ---- sysfs ------------------------------------------------------------------------------------------ */
static int read_file(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY), r;

	if (fd < 0)
		return -1;
	r = read(fd, buf, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = 0;
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' '))
		buf[--r] = 0;
	return r;
}

static int write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY), r;

	if (fd < 0)
		return -1;
	r = write(fd, s, strlen(s));
	close(fd);
	return r < 0 ? -1 : 0;
}

static const char *attr(const char *name)
{
	static char buf[8][512];
	static int i;
	char path[128];

	i = (i + 1) % 8;
	snprintf(path, sizeof(path), HDMI "%s", name);
	if (read_file(path, buf[i], sizeof(buf[i])) < 0)
		strcpy(buf[i], "?");
	return buf[i];
}

static void msleep(unsigned int ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };

	nanosleep(&t, NULL);
}

/* ---- framebuffer ------------------------------------------------------------------------------------ */
struct fb {
	int fd;
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	unsigned int w, h, bpp, pitch;
	uint8_t *buf;
};

static int fb_open(struct fb *f)
{
	f->fd = open(fbdev, O_RDWR);
	if (f->fd < 0 || ioctl(f->fd, FBIOGET_VSCREENINFO, &f->var) || ioctl(f->fd, FBIOGET_FSCREENINFO, &f->fix)) {
		fprintf(stderr, "alifb: %s: %s\n", fbdev, strerror(errno));
		return -1;
	}
	f->w = f->var.xres;
	f->h = f->var.yres;
	f->bpp = f->var.bits_per_pixel / 8;
	f->pitch = f->fix.line_length ? f->fix.line_length : f->w * f->bpp;
	f->buf = calloc(f->pitch, f->h);
	if (!f->buf || (f->bpp != 2 && f->bpp != 4)) {
		fprintf(stderr, "alifb: %u bits per pixel not supported\n", f->var.bits_per_pixel);
		return -1;
	}
	ioctl(f->fd, FBIOBLANK, FB_BLANK_UNBLANK);	/* layer 1 is off until unblanked */
	return 0;
}

static const char *fb_format(const struct fb *f)
{
	static char s[32];

	if (f->var.transp.length)
		snprintf(s, sizeof(s), "ARGB%u%u%u%u", f->var.transp.length, f->var.red.length, f->var.green.length,
			 f->var.blue.length);
	else
		snprintf(s, sizeof(s), "RGB%u%u%u", f->var.red.length, f->var.green.length, f->var.blue.length);
	return s;
}

static uint32_t fb_pixel(const struct fb *f, unsigned int r, unsigned int g, unsigned int b)
{
	const struct fb_var_screeninfo *v = &f->var;

	return (r >> (8 - v->red.length)) << v->red.offset | (g >> (8 - v->green.length)) << v->green.offset |
	       (b >> (8 - v->blue.length)) << v->blue.offset |
	       (v->transp.length ? ((1u << v->transp.length) - 1) << v->transp.offset : 0);	/* opaque */
}

static void put(struct fb *f, unsigned int x, unsigned int y, uint32_t p)
{
	uint8_t *d;

	if (x >= f->w || y >= f->h)
		return;
	d = f->buf + y * f->pitch + x * f->bpp;
	if (f->bpp == 1) {
		d[0] = p;
	} else if (f->bpp == 2) {
		d[0] = p;
		d[1] = p >> 8;
	} else {
		d[0] = p;
		d[1] = p >> 8;
		d[2] = p >> 16;
		d[3] = p >> 24;
	}
}

static void rect(struct fb *f, unsigned int x, unsigned int y, unsigned int w, unsigned int h, uint32_t p)
{
	unsigned int i, j;

	for (j = y; j < y + h; j++)
		for (i = x; i < x + w; i++)
			put(f, i, j, p);
}

static int fb_flush(struct fb *f)
{
	size_t n = (size_t)f->pitch * f->h, done = 0;

	if (lseek(f->fd, 0, SEEK_SET) < 0)
		return -1;
	while (done < n) {
		ssize_t r = write(f->fd, f->buf + done, n - done);

		if (r <= 0) {
			fprintf(stderr, "alifb: write %s: %s\n", fbdev, r < 0 ? strerror(errno) : "short");
			return -1;
		}
		done += r;
	}
	return 0;
}

/* ---- 5x7 font ---------------------------------------------------------------------------------------- */
static const char glyph_chars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ :.-/()%=";
static const uint8_t glyphs[][7] = {
	{ 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },
	{ 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },
	{ 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },
	{ 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
	{ 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },
	{ 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 }, { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E },
	{ 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E }, { 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C },
	{ 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F }, { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 },
	{ 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F }, { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },
	{ 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E }, { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C },
	{ 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 }, { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },
	{ 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 }, { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 },
	{ 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 },
	{ 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D }, { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },
	{ 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E }, { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },
	{ 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E }, { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 },
	{ 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A }, { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 },
	{ 0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04 }, { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F },
	{ 0, 0, 0, 0, 0, 0, 0 },                      { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 },
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C }, { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 },
	{ 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00 }, { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 },
	{ 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 }, { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 },
	{ 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 },
};

/* text at (x, y), each font pixel s x s, on a box of bg */
static void text(struct fb *f, unsigned int x, unsigned int y, unsigned int s, const char *t, uint32_t fg, uint32_t bg)
{
	unsigned int len = strlen(t), i, r, c;

	rect(f, x - s, y - s, (6 * len + 1) * s, 9 * s, bg);
	for (i = 0; i < len; i++) {
		char ch = t[i] >= 'a' && t[i] <= 'z' ? t[i] - 32 : t[i];
		const char *p = strchr(glyph_chars, ch);
		const uint8_t *g = glyphs[p && ch ? p - glyph_chars : 36];

		for (r = 0; r < 7; r++)
			for (c = 0; c < 5; c++)
				if (g[r] & (0x10 >> c))
					rect(f, x + (6 * i + c) * s, y + r * s, s, s, fg);
	}
}

/* ---- patterns ----------------------------------------------------------------------------------------- */
static void pat_bars(struct fb *f)
{
	static const uint8_t c[8][3] = {
		{ 191, 191, 191 }, { 191, 191, 0 }, { 0, 191, 191 }, { 0, 191, 0 },
		{ 191, 0, 191 }, { 191, 0, 0 }, { 0, 0, 191 }, { 0, 0, 0 },
	};
	unsigned int i, x, top = f->h * 2 / 3;

	for (i = 0; i < 8; i++)
		rect(f, i * f->w / 8, 0, (i + 1) * f->w / 8 - i * f->w / 8, top, fb_pixel(f, c[i][0], c[i][1], c[i][2]));
	for (x = 0; x < f->w; x++) {
		unsigned int v = x * 255 / (f->w - 1);

		rect(f, x, top, 1, f->h - top, fb_pixel(f, v, v, v));
	}
}

static void pat_grid(struct fb *f)
{
	uint32_t white = fb_pixel(f, 255, 255, 255), grey = fb_pixel(f, 96, 96, 96);
	const uint32_t edge[3] = { fb_pixel(f, 255, 0, 0), fb_pixel(f, 0, 255, 0), white };
	unsigned int x, y, i, cx = f->w / 2, cy = f->h / 2;
	int r = f->h * 2 / 5, dx = r, dy = 0, err = 1 - r;

	rect(f, 0, 0, f->w, f->h, fb_pixel(f, 0, 0, 0));
	for (x = 0; x < f->w; x += 64)
		rect(f, x, 0, 1, f->h, grey);
	for (y = 0; y < f->h; y += 64)
		rect(f, 0, y, f->w, 1, grey);
	/* edges: outermost line red, then green, then white: how many rows/columns the TV crops */
	for (i = 0; i < 3; i++) {
		rect(f, i, i, f->w - 2 * i, 1, edge[i]);
		rect(f, i, f->h - 1 - i, f->w - 2 * i, 1, edge[i]);
		rect(f, i, i, 1, f->h - 2 * i, edge[i]);
		rect(f, f->w - 1 - i, i, 1, f->h - 2 * i, edge[i]);
	}
	rect(f, cx - 40, cy, 81, 1, white);
	rect(f, cx, cy - 40, 1, 81, white);
	/* circle (midpoint): an ellipse on the TV = wrong aspect ratio */
	while (dx >= dy) {
		put(f, cx + dx, cy + dy, white); put(f, cx - dx, cy + dy, white);
		put(f, cx + dx, cy - dy, white); put(f, cx - dx, cy - dy, white);
		put(f, cx + dy, cy + dx, white); put(f, cx - dy, cy + dx, white);
		put(f, cx + dy, cy - dx, white); put(f, cx - dy, cy - dx, white);
		dy++;
		if (err < 0) {
			err += 2 * dy + 1;
		} else {
			dx--;
			err += 2 * (dy - dx) + 1;
		}
	}
}

static void pat_ramp(struct fb *f)
{
	unsigned int x, band = f->h / 4;

	for (x = 0; x < f->w; x++) {
		unsigned int v = x * 255 / (f->w - 1);

		rect(f, x, 0, 1, band, fb_pixel(f, v, 0, 0));
		rect(f, x, band, 1, band, fb_pixel(f, 0, v, 0));
		rect(f, x, 2 * band, 1, band, fb_pixel(f, 0, 0, v));
		rect(f, x, 3 * band, 1, f->h - 3 * band, fb_pixel(f, v, v, v));
	}
}

static void pat_check(struct fb *f)
{
	uint32_t w = fb_pixel(f, 255, 255, 255), b = fb_pixel(f, 0, 0, 0);
	unsigned int x, y;

	for (y = 0; y < f->h; y++)
		for (x = 0; x < f->w; x++)
			put(f, x, y, x < f->w / 2 ? (((x ^ y) & 1) ? w : b) : ((((x >> 1) ^ (y >> 1)) & 1) ? w : b));
}

static int solid(const char *name, unsigned int *rgb)
{
	static const struct { const char *n; unsigned int v; } c[] = {
		{ "white", 0xFFFFFF }, { "black", 0 }, { "red", 0xFF0000 }, { "green", 0x00FF00 },
		{ "blue", 0x0000FF }, { "grey", 0x808080 }, { "gray", 0x808080 },
	};
	unsigned int i;
	char *e;

	for (i = 0; i < sizeof(c) / sizeof(c[0]); i++)
		if (!strcmp(name, c[i].n)) {
			*rgb = c[i].v;
			return 0;
		}
	if (strlen(name) != 6)
		return -1;
	*rgb = strtoul(name, &e, 16);
	return *e ? -1 : 0;
}

static int draw(const char *name)
{
	struct fb f;
	unsigned int rgb;
	char label[96];

	if (fb_open(&f))
		return 1;
	if (!strcmp(name, "bars"))
		pat_bars(&f);
	else if (!strcmp(name, "grid"))
		pat_grid(&f);
	else if (!strcmp(name, "ramp"))
		pat_ramp(&f);
	else if (!strcmp(name, "check"))
		pat_check(&f);
	else if (!solid(name, &rgb))
		rect(&f, 0, 0, f.w, f.h, fb_pixel(&f, rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF));
	else {
		fprintf(stderr, "alifb: unknown pattern %s\n", name);
		return 1;
	}
	if (strcmp(name, "check") && solid(name, &rgb)) {
		snprintf(label, sizeof(label), "%s  %ux%u %s  %s", attr("mode"), f.w, f.h, fb_format(&f), name);
		text(&f, f.w / 2 - strlen(label) * 9, f.h / 2 + 60, 3, label, fb_pixel(&f, 255, 255, 255),
		     fb_pixel(&f, 0, 0, 0));
	}
	if (fb_flush(&f))
		return 1;
	printf("%s on %s (%ux%u %s), output %s\n", name, fbdev, f.w, f.h, fb_format(&f), attr("mode"));
	return 0;
}

/* ---- EDID --------------------------------------------------------------------------------------------- */
static void edid_dtd(const uint8_t *d, const char *what)
{
	unsigned int clk = (d[0] | d[1] << 8) * 10, ha, hb, va, vb, hz10;

	if (!clk)
		return;
	ha = d[2] | (d[4] & 0xF0) << 4;
	hb = d[3] | (d[4] & 0x0F) << 8;
	va = d[5] | (d[7] & 0xF0) << 4;
	vb = d[6] | (d[7] & 0x0F) << 8;
	hz10 = (ha + hb) && (va + vb) ? (unsigned int)((unsigned long long)clk * 10000 / ((ha + hb) * (va + vb))) : 0;
	printf("  %s: %ux%u%s %u.%u Hz, %u.%02u MHz, total %ux%u\n", what, ha, d[17] & 0x80 ? va * 2 : va,
	       d[17] & 0x80 ? "i" : "", hz10 / 10, hz10 % 10, clk / 1000, clk % 1000 / 10, ha + hb, va + vb);
}

static void edid_desc(const uint8_t *d)
{
	char s[14];
	int i;

	if (d[0] || d[1]) {
		edid_dtd(d, "timing");
		return;
	}
	memcpy(s, d + 5, 13);
	s[13] = 0;
	for (i = 0; i < 13; i++)
		if (s[i] == '\n')
			s[i] = 0;
	for (i = strlen(s) - 1; i >= 0 && s[i] == ' '; i--)
		s[i] = 0;
	if (d[3] == 0xFC)
		printf("  name: %s\n", s);
	else if (d[3] == 0xFF)
		printf("  serial: %s\n", s);
	else if (d[3] == 0xFD)
		printf("  range: %u-%u Hz vertical, %u-%u kHz horizontal, max %u MHz\n", d[5], d[6], d[7], d[8], d[9] * 10);
}

static void edid_cea(const uint8_t *c)
{
	static const char * const afmt[] = { "?", "LPCM", "AC-3", "MPEG-1", "MP3", "MPEG-2", "AAC", "DTS", "ATRAC",
					     "DSD", "E-AC-3", "DTS-HD", "MLP", "DST", "WMA Pro", "?" };
	unsigned int i = 4, end = c[2], j;

	printf("CEA extension rev %u: underscan %s, basic audio %s, YCbCr 4:4:4 %s, 4:2:2 %s, %u native DTDs\n", c[1],
	       c[3] & 0x80 ? "yes" : "no", c[3] & 0x40 ? "yes" : "no", c[3] & 0x20 ? "yes" : "no",
	       c[3] & 0x10 ? "yes" : "no", c[3] & 0x0F);
	while (i < end && end <= 127) {
		unsigned int tag = c[i] >> 5, len = c[i] & 0x1F;

		if (i + 1 + len > end)
			break;
		if (tag == 2) {
			printf("  video:");
			for (j = 1; j <= len; j++)
				printf(" %u%s", c[i + j] & 0x7F, c[i + j] & 0x80 ? "*" : "");
			printf("   (VIC; * native; 4 720p60 5 1080i60 16 1080p60 19 720p50 20 1080i50 31 1080p50)\n");
		} else if (tag == 1) {
			for (j = 1; j + 2 <= len; j += 3)
				printf("  audio: %s, %u ch, rates%s%s%s%s%s%s%s\n", afmt[(c[i + j] >> 3) & 15],
				       (c[i + j] & 7) + 1, c[i + j + 1] & 1 ? " 32" : "", c[i + j + 1] & 2 ? " 44.1" : "",
				       c[i + j + 1] & 4 ? " 48" : "", c[i + j + 1] & 8 ? " 88.2" : "",
				       c[i + j + 1] & 16 ? " 96" : "", c[i + j + 1] & 32 ? " 176.4" : "",
				       c[i + j + 1] & 64 ? " 192" : "");
		} else if (tag == 3 && len >= 5 && c[i + 1] == 0x03 && c[i + 2] == 0x0C && c[i + 3] == 0) {
			printf("  HDMI vendor block: physical address %x.%x.%x.%x\n", c[i + 4] >> 4, c[i + 4] & 15,
			       c[i + 5] >> 4, c[i + 5] & 15);
		} else if (tag == 4) {
			printf("  speakers: 0x%02x\n", len ? c[i + 1] : 0);
		}
		i += 1 + len;
	}
	for (i = end; i + 18 <= 127; i += 18)
		if (c[i] || c[i + 1])
			edid_dtd(c + i, "timing");
}

static int edid(int hex)
{
	uint8_t e[256];
	int fd = open(HDMI "edid", O_RDONLY), n, i, b;

	if (fd < 0) {
		perror("alifb: " HDMI "edid");
		return 1;
	}
	n = read(fd, e, sizeof(e));
	close(fd);
	if (n < 128) {
		printf("EDID: none (no TV seen, or it could not be read: see dmesg)\n");
		return 1;
	}
	for (b = 0; b < n / 128; b++) {
		uint8_t s = 0;

		for (i = 0; i < 128; i++)
			s += e[128 * b + i];
		printf("EDID block %d: checksum %s\n", b, s ? "BAD" : "ok");
	}
	printf("EDID %d bytes: %c%c%c product %04x serial %u, week %u/%u, version %u.%u, %u extension(s)\n", n,
	       '@' + ((e[8] >> 2) & 31), '@' + (((e[8] & 3) << 3) | e[9] >> 5), '@' + (e[9] & 31), e[10] | e[11] << 8,
	       e[12] | e[13] << 8 | e[14] << 16 | (unsigned int)e[15] << 24, e[16], 1990 + e[17], e[18], e[19], e[126]);
	printf("  input: %s, %u x %u cm\n", e[20] & 0x80 ? "digital" : "analogue", e[21], e[22]);
	edid_dtd(e + 54, "preferred");
	for (i = 1; i < 4; i++)
		edid_desc(e + 54 + 18 * i);
	if (n >= 256 && e[128] == 0x02)
		edid_cea(e + 128);
	if (hex)
		for (i = 0; i < n; i++)
			printf("%02x%s", e[i], (i & 15) == 15 ? "\n" : " ");
	return 0;
}

/* ---- info, mode, cycle, irq --------------------------------------------------------------------------- */
static int info(void)
{
	struct fb f;

	printf("output: %s   modes: %s\n", attr("mode"), attr("modes"));
	printf("TV: connected %s, sink %s, CEC %s / logical %s\n", attr("connected"), attr("sink"),
	       attr("cec_phys_addr"), attr("cec_logical_addr"));
	printf("irq: %s\n", attr("irq_stats"));
	if (!fb_open(&f))
		printf("%s: %ux%u %s, line %u bytes\n", fbdev, f.w, f.h, fb_format(&f), f.pitch);
	edid(0);
	return 0;
}

static int set_mode(const char *m)
{
	if (write_file(HDMI "mode", m) < 0) {
		fprintf(stderr, "alifb: mode %s: %s\n", m, strerror(errno));
		return -1;
	}
	return 0;
}

static int cycle(unsigned int sec, int all)
{
	char modes[256], before[64], *tok, *save;
	int auto_before;

	snprintf(modes, sizeof(modes), "%s", attr("modes"));
	snprintf(before, sizeof(before), "%s", attr("mode"));
	auto_before = strstr(before, "(auto)") != NULL;
	strtok(before, " ");
	for (tok = strtok_r(modes, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
		size_t l = strlen(tok);
		int listed = l && tok[l - 1] == '*';

		if (listed)
			tok[l - 1] = 0;
		if (!listed && !all)
			continue;
		printf("%-8s %s ... ", tok, listed ? "(TV lists it)" : "(not listed)");
		fflush(stdout);
		if (set_mode(tok))
			continue;
		msleep(500);
		draw("grid");
		msleep(sec * 1000);
	}
	set_mode(auto_before ? "auto" : before);
	printf("back to %s\n", attr("mode"));
	return 0;
}

static int irq_get(unsigned int v[9])
{
	return sscanf(attr("irq_stats"), "total %u mdi %u hdcp %u ifm_err %u ctrl_pkt %u cmu %u cec %u empty %u throttled %u",
		      &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 9 ? 0 : -1;
}

static int irq(unsigned int sec)
{
	static const char * const n[9] = { "total", "mdi", "hdcp", "ifm_err", "ctrl_pkt", "cmu", "cec", "empty",
					   "throttled" };
	unsigned int a[9], b[9], i;

	if (!sec)
		sec = 1;
	if (irq_get(a)) {
		fprintf(stderr, "alifb: no irq_stats (ali-hdmi not loaded?)\n");
		return 1;
	}
	msleep(sec * 1000);
	irq_get(b);
	printf("HDMI interrupts over %u s:", sec);
	for (i = 0; i < 9; i++)
		printf(" %s %u/s", n[i], (b[i] - a[i]) / sec);
	printf("\nregisters: %s\n", strchr(attr("irq_stats"), '\n') ? strchr(attr("irq_stats"), '\n') + 1 : "?");
	return 0;
}

static int usage(void);

/* ---- clut: palette bitmap on a GMA layer (experiment, registers and RAM directly) --------------------- */
#define GMA_REGS	0x18006000UL	/* 0xB8006000 page: +0x1E8 layer order, +0x3B8 line buffer, +0x300/+0x380 */
#define KSEG1(p)	((volatile uint32_t *)(0xA0000000UL | (p)))

static volatile sig_atomic_t clut_stop;

static void clut_sig(int s)
{
	(void)s;
	clut_stop = 1;
}

/* 0 black 1 white 2 grey 3 red 4 green 5 blue 6 yellow 7 cyan 8 magenta 9..15 75% bars / dark grey,
 * 16..231 6x6x6 cube, 232..255 grey ramp */
static uint32_t clut_colour(unsigned int i, unsigned int a)
{
	static const uint32_t base[16] = {
		0x000000, 0xFFFFFF, 0x606060, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0x00FFFF,
		0xFF00FF, 0xBFBFBF, 0xBFBF00, 0x00BFBF, 0x00BF00, 0xBF00BF, 0xBF0000, 0x0000BF,
	};
	uint32_t rgb;

	if (i < 16)
		rgb = base[i];
	else if (i < 232) {
		unsigned int c = i - 16, r = c / 36, g = c / 6 % 6, b = c % 6;

		rgb = (r * 51) << 16 | (g * 51) << 8 | b * 51;
	} else {
		unsigned int v = 8 + (i - 232) * 10;

		rgb = v << 16 | v << 8 | v;
	}
	return a << 24 | rgb;
}

/* the picture as palette indices, one byte a pixel (packed to 4/2 bpp afterwards) */
static void clut_picture(struct fb *f, unsigned int depth, const char *label)
{
	unsigned int ncol = 1u << depth, x, y, i, cx = f->w / 2, cy = f->h / 2;
	unsigned int white = 1, grey = 2, red = 3, green = depth > 1 ? 4 : 1;
	int r = f->h * 2 / 5, dx = r, dy = 0, err = 1 - r;

	rect(f, 0, 0, f->w, f->h, 0);
	for (x = 0; x < f->w; x += 64)
		rect(f, x, 0, 1, f->h, grey);
	for (y = 0; y < f->h; y += 64)
		rect(f, 0, y, f->w, 1, grey);
	for (i = 0; i < 3; i++) {
		unsigned int e = i == 0 ? red : i == 1 ? green : white;

		rect(f, i, i, f->w - 2 * i, 1, e);
		rect(f, i, f->h - 1 - i, f->w - 2 * i, 1, e);
		rect(f, i, i, 1, f->h - 2 * i, e);
		rect(f, f->w - 1 - i, i, 1, f->h - 2 * i, e);
	}
	/* bars: every colour of a 2/4 bpp palette, the 16 base colours at 8 bpp */
	for (i = 0; i < (ncol < 16 ? ncol : 16); i++)
		rect(f, 64 + i * (f->w - 128) / 16, 64, (f->w - 128) / 16 - 4, f->h / 8, i);
	if (ncol == 256)	/* the whole palette, 16 x 16 swatches, under the bars */
		for (i = 0; i < 256; i++)
			rect(f, 64 + (i % 16) * 24, 64 + f->h / 8 + 32 + (i / 16) * 24, 22, 22, i);
	rect(f, cx - 40, cy, 81, 1, white);
	rect(f, cx, cy - 40, 1, 81, white);
	while (dx >= dy) {
		put(f, cx + dx, cy + dy, white); put(f, cx - dx, cy + dy, white);
		put(f, cx + dx, cy - dy, white); put(f, cx - dx, cy - dy, white);
		put(f, cx + dy, cy + dx, white); put(f, cx - dy, cy + dx, white);
		put(f, cx + dy, cy - dx, white); put(f, cx - dy, cy - dx, white);
		dy++;
		if (err < 0) {
			err += 2 * dy + 1;
		} else {
			dx--;
			err += 2 * (dy - dx) + 1;
		}
	}
	text(f, f->w / 2 - strlen(label) * 9, f->h / 2 + 60, 3, label, white, 0);
	/* 1-pixel checkerboard, bottom right: shows whether pixels are in the right order inside a byte */
	for (y = f->h - 200; y < f->h - 72; y++)
		for (x = f->w - 328; x < f->w - 72; x++)
			put(f, x, y, ((x ^ y) & 1) ? white : (x & 2 ? red : 0));
}

static int clut(int argc, char **argv)
{
	unsigned int layer = 0, depth = 8, sw = 1920, sh = 1080, sec = 20, alpha = 0xFF, nswap = 0, enable = 0;
	unsigned int ow, oh, pitch, fmt, i, x, y;
	uint32_t dw0 = 0, linebuf = 0, have_dw0 = 0, have_lb = 0;
	uint32_t old_head, old_ctrl, old_lb, *h, *pal, *dh;
	volatile uint32_t *regs, *lr;
	size_t size, bsize;
	uint8_t *mem, *bm;
	unsigned long phys;
	char label[96], mode[64];
	struct fb f;
	int fd, j;

	for (j = 0; j < argc; j++) {
		const char *a = argv[j], *v = j + 1 < argc ? argv[j + 1] : NULL;

		if (!strcmp(a, "-n"))
			nswap = 1;
		else if (!strcmp(a, "-e"))
			enable = 1;
		else if (!v)
			return usage();
		else if (!strcmp(a, "-l"))
			layer = strtoul(v, NULL, 0), j++;
		else if (!strcmp(a, "-b"))
			depth = strtoul(v, NULL, 0), j++;
		else if (!strcmp(a, "-t"))
			sec = strtoul(v, NULL, 0), j++;
		else if (!strcmp(a, "-a"))
			alpha = strtoul(v, NULL, 0) & 0xFF, j++;
		else if (!strcmp(a, "-D"))
			dw0 = strtoul(v, NULL, 16), have_dw0 = 1, j++;
		else if (!strcmp(a, "-L"))
			linebuf = strtoul(v, NULL, 16), have_lb = 1, j++;
		else if (!strcmp(a, "-s") && sscanf(v, "%ux%u", &sw, &sh) == 2)
			j++;
		else
			return usage();
	}
	if (layer > 1 || (depth != 8 && depth != 4 && depth != 2) || sw < 64 || sh < 64 || sw > 2047 || sh > 2047) {
		fprintf(stderr, "alifb: clut: layer 0/1, -b 8/4/2, 64..2047 pixels\n");
		return 2;
	}
	fmt = depth == 8 ? 0xC : depth == 4 ? 0xA : 0x8;
	snprintf(mode, sizeof(mode), "%s", attr("mode"));
	strtok(mode, " ");
	ow = strstr(mode, "1080") ? 1920 : 1280;
	oh = strstr(mode, "1080") ? 1080 : 720;
	pitch = (sw * depth / 8 + 15) & ~15u;
	bsize = (size_t)pitch * sh;
	size = 0x1000 + bsize;				/* head (0x280) + palette (+0x400) on the first page */

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	regs = fd < 0 ? MAP_FAILED : mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, GMA_REGS);
	if (regs == MAP_FAILED) {	/* userland runs in kernel mode (no MMU): the KSEG1 view directly */
		fprintf(stderr, "alifb: /dev/mem mmap: %s, registers through KSEG1\n", strerror(errno));
		regs = KSEG1(GMA_REGS);
	}
	lr = regs + (0x300 + 0x80 * layer) / 4;
	mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) {
		fprintf(stderr, "alifb: clut: %zu bytes: %s\n", size, strerror(errno));
		return 1;
	}
	phys = (unsigned long)mem & 0x1FFFFFFF;
	if (((unsigned long)mem & 0xE0000000) != 0x80000000 || (phys & 0xFFF)) {
		fprintf(stderr, "alifb: clut: buffer at %p is not a KSEG0 page\n", mem);
		return 1;
	}
	h = (uint32_t *)mem;
	pal = (uint32_t *)(mem + 0x400);
	bm = mem + 0x1000;

	old_ctrl = lr[0];
	old_head = lr[1];
	old_lb = regs[0x3B8 / 4];
	if (!old_head || (old_head & 0xE0000000)) {
		fprintf(stderr, "alifb: clut: layer %u has no head (0x%08x)\n", layer, old_head);
		return 1;
	}
	dh = (uint32_t *)KSEG1(old_head);
	for (i = 0; i < 0x280 / 4; i++)			/* coefficients and matrix as the driver set them */
		h[i] = dh[i];
	printf("layer %u: ctrl %08x head %08x (DW0 %08x DW4 %08x DW5 %08x DW9 %08x), line buffer %08x, output %s\n",
	       layer, old_ctrl, old_head, dh[0], dh[4], dh[5], dh[9], old_lb, mode);

	if (!have_dw0) {
		dw0 = (dh[0] & ~0xFCu) | fmt << 4 | 1 << 10;	/* format, palette; scale/filter set below */
		if (sw != ow || sh != oh)
			dw0 |= 0x04 | (sw < ow || sh < oh ? 0x08 : 0);	/* edge filter when scaling up, as ali-gma */
	}
	h[0] = dw0;
	h[1] = phys + 0x400;
	h[2] = (ow - 1) << 16;
	h[3] = (oh - 1) << 16;
	h[4] = sh << 16 | sw;
	h[5] = pitch << 16 | (dh[5] & 0xFFFF);
	h[6] = 0;
	h[7] = phys + 0x1000;
	h[8] = 0;
	h[9] = (dw0 & 0x04) ? ((sh << 12) / oh) << 16 | ((sw << 12) / ow) : 0;
	for (i = 0; i < 256; i++)
		pal[i] = clut_colour(i, alpha);

	f.w = sw;
	f.h = sh;
	f.bpp = 1;
	f.pitch = sw;
	f.buf = calloc(sw, sh);
	if (!f.buf) {
		fprintf(stderr, "alifb: clut: no memory for the picture\n");
		return 1;
	}
	snprintf(label, sizeof(label), "%s  %ux%u CLUT%u  layer %u", mode, sw, sh, depth, layer);
	clut_picture(&f, depth, label);
	for (y = 0; y < sh; y++) {			/* pack: 8/depth pixels a byte, first one low or (-n) high */
		uint8_t *s = f.buf + y * sw, *d = bm + y * pitch;
		unsigned int per = 8 / depth;

		memset(d, 0, pitch);
		for (x = 0; x < sw; x++) {
			unsigned int k = x % per, sh2 = nswap ? (per - 1 - k) * depth : k * depth;

			d[x / per] |= (s[x] & ((1u << depth) - 1)) << sh2;
		}
	}
	free(f.buf);
#ifdef __mips__
	cacheflush(mem, size, BCACHE);			/* write back: the engine reads RAM */
#endif
	printf("new head %08lx: DW0 %08x pal %08x win %ux%u src %ux%u pitch %u DW9 %08x, bitmap %08lx (%zu bytes)\n",
	       phys, h[0], h[1], ow, oh, sw, sh, pitch, h[9], phys + 0x1000, bsize);

	signal(SIGINT, clut_sig);
	signal(SIGTERM, clut_sig);
	signal(SIGHUP, clut_sig);
	if (have_lb)
		regs[0x3B8 / 4] = linebuf;
	lr[0x50 / 4] |= 1;
	lr[1] = phys;
	lr[0x50 / 4] &= ~1u;
	if (enable)
		lr[0] = old_ctrl | 1;
	printf("showing for %u s ...\n", sec);
	fflush(stdout);
	for (i = 0; i < sec * 10 && !clut_stop; i++)
		msleep(100);
	if (lr[1] != phys)
		printf("note: the head was changed meanwhile (%08x; a mode change?), left as it is\n", lr[1]);
	else {
		lr[0x50 / 4] |= 1;
		lr[1] = old_head;
		lr[0x50 / 4] &= ~1u;
	}
	lr[0] = old_ctrl;
	regs[0x3B8 / 4] = old_lb;
	msleep(200);					/* a few frames before the buffer goes back */
	printf("restored: layer %u head %08x ctrl %08x, line buffer %08x\n", layer, lr[1], lr[0], regs[0x3B8 / 4]);
	munmap(mem, size);
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: alifb [-d /dev/fbN] pattern bars|grid|ramp|check|white|black|red|green|blue|grey|RRGGBB\n"
			"       alifb info | edid [-x] | mode [MODE] | cycle [SEC] [-a] | irq [SEC]\n"
			"       alifb clut [-l LAYER] [-b 8|4|2] [-s WxH] [-t SEC] [-a ALPHA] [-n] [-D DW0] [-L LINEBUF] [-e]\n");
	return 2;
}

int main(int argc, char **argv)
{
	int i = 1;

	if (i + 1 < argc && !strcmp(argv[i], "-d")) {
		fbdev = argv[i + 1];
		i += 2;
	}
	if (i >= argc)
		return usage();
	if (!strcmp(argv[i], "pattern") && i + 1 < argc)
		return draw(argv[i + 1]);
	if (!strcmp(argv[i], "info"))
		return info();
	if (!strcmp(argv[i], "edid"))
		return edid(i + 1 < argc && !strcmp(argv[i + 1], "-x"));
	if (!strcmp(argv[i], "mode")) {
		if (i + 1 < argc && set_mode(argv[i + 1]))
			return 1;
		printf("%s\n", attr("mode"));
		return 0;
	}
	if (!strcmp(argv[i], "cycle")) {
		unsigned int sec = 5;
		int all = 0, j;

		for (j = i + 1; j < argc; j++)
			if (!strcmp(argv[j], "-a"))
				all = 1;
			else
				sec = atoi(argv[j]);
		return cycle(sec, all);
	}
	if (!strcmp(argv[i], "clut"))
		return clut(argc - i - 1, argv + i + 1);
	if (!strcmp(argv[i], "irq"))
		return irq(i + 1 < argc ? atoi(argv[i + 1]) : 5);
	return usage();
}
