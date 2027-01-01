/* display.c: see display.h */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "display.h"

#define HDMI "/sys/devices/platform/ali-hdmi/"
#define VPO "/sys/devices/platform/ali-vpo/"

static int put(const char *path, const char *value)
{
#ifdef GFX_HOST
	if (getenv("APP_TRACE"))
		fprintf(stderr, "display: %s = %s\n", path, value);
	return 1;
#else
	int f = open(path, O_WRONLY | O_CLOEXEC), ok;

	if (f < 0)
		return 0;
	ok = write(f, value, strlen(value)) == (ssize_t)strlen(value);
	close(f);
	return ok;
#endif
}

static const char *matched;	/* what display_match() set over "auto", NULL: nothing */

void display_match(int fps100)
{
	const char *want = NULL;
#ifndef GFX_HOST
	char now[160] = "";
	int f;
	ssize_t n;
#endif

	if (fps100 >= 2990 && fps100 <= 3005)
		want = fps100 >= 2999 ? "1080p60" : "1080p5994";
	else if (fps100 >= 5980 && fps100 <= 6010)
		want = fps100 >= 5997 ? "1080p60" : "1080p5994";
	if (want == matched || (want && matched && !strcmp(want, matched)))
		return;
#ifndef GFX_HOST
	if (want && !matched) {
		/* only over "auto", and only what the television lists */
		f = open(HDMI "mode", O_RDONLY | O_CLOEXEC);
		n = f >= 0 ? read(f, now, sizeof(now) - 1) : 0;
		if (f >= 0)
			close(f);
		if (n <= 0 || !strstr(now, "(auto)"))
			return;
		memset(now, 0, sizeof(now));
		f = open(HDMI "modes", O_RDONLY | O_CLOEXEC);
		n = f >= 0 ? read(f, now, sizeof(now) - 1) : 0;
		if (f >= 0)
			close(f);
		if (n <= 0 || !strstr(now, "1080p60*"))
			return;
	}
#endif
	if (put(HDMI "mode", want ? want : "auto"))
		matched = want;
}

int display_mode(int i)
{
	static const char *const mode[] = { "auto", "720p50", "1080p50", "720p60", "1080p60" };

	matched = NULL;		/* a mode chosen by hand is not taken back later */
	return put(HDMI "mode", mode[(unsigned int)i % 5]);
}

void display_aspect(int i)
{
	static const char *const aspect[] = { "letterbox", "panscan", "stretch" };

	put(VPO "aspect", aspect[(unsigned int)i % 3]);
}

#ifndef GFX_HOST
/* the number a sysfs file holds, "a.b.c.d" packed four bits each */
static int number(const char *path)
{
	char text[16] = "";
	int f = open(path, O_RDONLY | O_CLOEXEC), v = 0, i;
	ssize_t n = 0;

	if (f >= 0) {
		n = read(f, text, sizeof(text) - 1);
		close(f);
	}
	if (n <= 0)
		return -1;
	if (!strchr(text, '.'))
		return atoi(text);
	for (i = 0; i < n; i++)
		if (text[i] != '.' && text[i] != '\n')
			v = v << 4 | (text[i] <= '9' ? text[i] - '0' : (text[i] | 32) - 'a' + 10);
	return v;
}
#endif

/* one frame: header, opcode, up to two bytes */
static void cec_send(int to, const unsigned char *data, int n)
{
#ifdef GFX_HOST
	if (getenv("APP_TRACE"))
		fprintf(stderr, "display: cec to %d: opcode 0x%02x, %d bytes\n", to, data[0], n);
#else
	unsigned char frame[8];
	int from = number(HDMI "cec_logical_addr"), f;

	if (from < 0 || from > 15 || (f = open("/dev/cec0", O_WRONLY | O_CLOEXEC)) < 0)
		return;
	frame[0] = from << 4 | to;
	memcpy(frame + 1, data, n);
	if (write(f, frame, n + 1) < 0) {
		/* nothing listens: a television without CEC */
	}
	close(f);
#endif
}

/* standby: the HDMI output goes dark, CEC stays */
void display_power(int on)
{
	int f = open(HDMI "output", O_WRONLY | O_CLOEXEC);

	if (f >= 0) {
		if (write(f, on ? "1" : "0", 1) != 1)
			perror("display: hdmi output");
		close(f);
	}
}

void cec_on(void)
{
	static const unsigned char image_view_on[1] = { 0x04 };
	unsigned char source[3] = { 0x82, 0, 0 };	/* Active Source */
	int pa = 0;

#ifndef GFX_HOST
	pa = number(HDMI "cec_phys_addr");
	if (pa < 0)
		return;
#endif
	source[1] = pa >> 8;
	source[2] = pa;
	cec_send(0, image_view_on, 1);
	cec_send(15, source, 3);
}

void cec_off(void)
{
	static const unsigned char standby[1] = { 0x36 };

	cec_send(0, standby, 1);
}
