/*
 * application - the receiver's main application (/bin/application, started by initd).  ONLY A TEST PROGRAM for now (not a real application): it drives
 * the FD650K front panel through sysfs (kernel driver drivers/auxdisplay/fd650.c), nothing else.
 *
 *   display     "test" (4 characters) written once at start
 *   LEDs        every second the red standby LED and the green lock LED swap: red on/green off, then green on/red off
 *   brightness  waits 5 s, brightens one step every 0.2 s (BASE -> TOP), waits 1 s, dims one step every 0.2 s (TOP -> BASE),
 *               and again from the start
 *
 * One 0.2 s tick drives all of it, from an absolute CLOCK_MONOTONIC time line (no drift).  Only open/write/close, no
 * stdio: a few kB.  A missing attribute (no panel) is ignored.  SIGTERM (initd at shutdown) ends it at once.
 */
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#ifndef PANEL_DIR			/* the platform device of the panel; overridable for a test on the host */
#define PANEL_DIR	"/sys/devices/platform/fd650/"
#endif
#ifndef LEDS_DIR
#define LEDS_DIR	"/sys/class/leds/"
#endif

#define TICK_NS		200000000L	/* 0.2 s */
#define LED_TICKS	5		/* 1 s */
#define WAIT_TICKS	25		/* 5 s from the last change to the first brightening step */
#define HOLD_TICKS	5		/* 1 s from the last brightening step to the first dimming step */
#define BASE		3		/* the kernel's boot setting (board-ariva54.c); the driver takes 0..7, higher = brighter */
#define TOP		7

static void put(const char *path, const char *s, int n)
{
	int fd = open(path, O_WRONLY);

	if (fd >= 0) {
		ssize_t r = write(fd, s, n);

		(void)r;		/* no panel / bus error: nothing to do about it */
		close(fd);
	}
}

static void level(int v)
{
	char c = '0' + v;

	put(PANEL_DIR "brightness", &c, 1);
}

int main(void)
{
	struct timespec t;
	enum { WAIT, UP, HOLD, DOWN } st = WAIT;
	int lv = BASE, n = -1, tick = 0;	/* n: ticks since the last change; -1: the first change is 5 s after the start */

	put(PANEL_DIR "display", "test", 4);
	level(lv);
	clock_gettime(CLOCK_MONOTONIC, &t);

	for (;; tick++) {
		if (tick % LED_TICKS == 0) {
			int red = (tick / LED_TICKS & 1) == 0;

			put(LEDS_DIR "a54:red:standby/brightness", red ? "1" : "0", 1);
			put(LEDS_DIR "a54:green:lock/brightness", red ? "0" : "1", 1);
		}

		switch (st) {
		case WAIT:
			if (++n >= WAIT_TICKS - 1)
				st = UP;
			break;
		case UP:
			level(++lv);
			if (lv >= TOP)
				st = HOLD, n = 0;
			break;
		case HOLD:
			if (++n >= HOLD_TICKS - 1)
				st = DOWN;
			break;
		case DOWN:
			level(--lv);
			if (lv <= BASE)
				st = WAIT, n = 0;
			break;
		}

		t.tv_nsec += TICK_NS;
		if (t.tv_nsec >= 1000000000L) {
			t.tv_nsec -= 1000000000L;
			t.tv_sec++;
		}
		while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, 0))
			;		/* EINTR */
	}
}
