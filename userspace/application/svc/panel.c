/* panel.c: see panel.h */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "panel.h"

#define PANEL "/sys/devices/platform/fd650/"
#define LED(n) "/sys/class/leds/a54:" n "/brightness"

static void put(const char *path, const char *s, int n)
{
#ifdef GFX_HOST
	if (getenv("APP_TRACE"))
		fprintf(stderr, "panel: %s = \"%.*s\"\n", path, n, s);
#else
	int f = open(path, O_WRONLY | O_CLOEXEC);

	if (f >= 0) {
		if (write(f, s, n) != n) {
			/* no panel: nothing to do about it */
		}
		close(f);
	}
#endif
}

void panel_text(const char *four)
{
	static char shown[5] = "\1";

	if (strncmp(shown, four, 4)) {
		snprintf(shown, sizeof(shown), "%.4s", four);
		put(PANEL "display", shown, 4);
	}
}

/* level: 0 the darkest .. 7 the brightest.  The FD650's field: 1..7 rising, 0 is its eighth, brightest step */
void panel_brightness(int level)
{
	static int set = -1;
	char c = '0' + ((level + 1) & 7);

	if (set != (level & 7)) {
		set = level & 7;
		put(PANEL "brightness", &c, 1);
	}
}

void panel_led(int led, int on)
{
	static const char *const path[PANEL_LEDS] = { LED("red:standby"), LED("green:lock"), LED("green:colon") };
	static signed char is[PANEL_LEDS] = { -1, -1, -1 };

	if (is[led] != !!on) {
		is[led] = !!on;
		put(path[led], on ? "1" : "0", 1);
	}
}
