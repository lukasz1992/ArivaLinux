/*
 * application: the receiver's main application, /bin/application: television from the satellite,
 * worked with the remote control.
 *
 *   application [-r resource-directory] [-l pl|en]
 *
 * The PC build (make host) runs a script of keys instead: APP_KEYS="menu down ok" APP_SHOTS=DIR writes the screen
 * after each of them as DIR/NNN-key.ppm.
 */
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include "../../common/arena_use.h"
#include "zone.h"
#include "rec.h"
#include "tv.h"
#include "ui.h"
#include "../svc/panel.h"
#include "mem.h"
#include "logo.h"

#ifndef RES_DIR
#define RES_DIR "/usr/share/application"
#endif

/* The arena (../../common/arena.h), in pieces of 64 KiB: what is asked for while the program runs, and malloc.  The most at
 * once: the guide's screen (1.5 MB of surfaces) or an internet stream and its lists. */
#ifndef ARENA_PIECES
#define ARENA_PIECES	50
#endif

static const char *res = RES_DIR;

const char *ui_res_dir(void)
{
	return res;
}

/*
 * The memory log: a program needs 512 KiB in one piece (order 7), a surface strip or a download block 64 KiB
 * (order 4, the ordinary zone).  One line in the log when one of the two is gone, one when it is back, and whenever
 * "why" says that something was refused.  No allocation: it has to work then.
 */
void mem_log(const char *why)
{
	static int was = 1;
	char text[512], line[200], *p = text;
	int fd = open("/proc/buddyinfo", O_RDONLY | O_CLOEXEC), big = 0, small = 0, used = 0;
	ssize_t n = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		close(fd);
	if (n <= 0)
		return;
	text[n] = 0;
	while (*p) {
		char *end = p + strcspn(p, "\n"), *z = strstr(p, "zone"), *q;
		int order, len;

		if (!z || z > end)
			break;
		for (z += 4; *z == ' '; z++)
			;
		len = strcspn(z, " ");
		used += snprintf(line + used, used < (int)sizeof(line) ? sizeof(line) - used : 0, " %.*s:", len, z);
		for (q = z + len, order = 0; q < end; order++) {
			unsigned long count = strtoul(q, &q, 10);

			if (order >= 7 && count)
				big = 1;
			if (order >= 4 && count && !strncmp(z, "Normal", 6))
				small = 1;
			used += snprintf(line + used, used < (int)sizeof(line) ? sizeof(line) - used : 0, " %lu", count);
			while (q < end && *q == ' ')
				q++;
		}
		p = *end ? end + 1 : end;
	}
	if (why || (big && small) != was) {
		was = big && small;
		fprintf(stderr, "application: memory %s; free blocks by order%s\n",
			why ? why : was ? "back" : big ? "no 64 KiB block" : "no 512 KiB block", line);
	}
}

/* one pass: animations, the screen's own work, a frame */
static int step(void)
{
	static uint32_t looked;
	int running = gfx_anim_step();

	if (gfx_now() - looked >= 5000) {
		looked = gfx_now();
		mem_log(NULL);
		arena_report_growth();
	}

	tv_tick(gfx_now());
	logo_tick(gfx_now());
	db_tick(gfx_now());
	ui_record_tick();
	ui_web_tick();
	ui_panel_tick(gfx_now());
	ui_time_tick(gfx_now());
	ui_net_tick(gfx_now());
	ui_display_tick(gfx_now());
	ui_sleep_tick(gfx_now());
	ui_tick(gfx_now());
	return gfx_frame() || running;
}

#ifdef GFX_HOST
static void run(void)
{
	const char *keys = getenv("APP_KEYS"), *dir = getenv("APP_SHOTS");
	char name[32], path[512];
	int n = 0, i, len;

	while (keys && *keys) {
		int fields = 40;

		len = strcspn(keys, " ");
		snprintf(name, sizeof(name), "%.*s", len, keys);
		keys += len + strspn(keys + len, " ");
		if (name[0] == '~') {		/* "~2000": real milliseconds (for the daemons) */
			for (i = atoi(name + 1) / 20; i > 0; i--) {
				step();
				gfx_host_tick();
				usleep(20000);
			}
			fields = 1;
		} else if (name[0] == '+')		/* "+250": let that many fields pass */
			fields = atoi(name + 1);
		else if (name[0] == '!' && key_by_name(name + 1)) {	/* "!chup": as a held key repeats */
			fields = 7;
			ui_key(key_by_name(name + 1));
		}
		else if (key_by_name(name))
			ui_key(key_by_name(name));
		else if (len)
			fprintf(stderr, "application: unknown key \"%s\"\n", name);
		for (i = 0; i < fields; i++) {
			step();
			gfx_host_tick();
		}
		if (dir) {
			snprintf(path, sizeof(path), "%s/%03d-%s.ppm", dir, n++, name);
			gfx_host_snapshot(path);
		}
	}
	printf("%d texts cut short\n", ui_truncated);
}
#else
#include <linux/input.h>

#define INPUTS 4

static int key_of(int code)
{
	static const struct { short code; char key; } map[] = {
		{ KEY_NUMERIC_0, K_0 }, { KEY_NUMERIC_1, K_1 }, { KEY_NUMERIC_2, K_2 }, { KEY_NUMERIC_3, K_3 },
		{ KEY_NUMERIC_4, K_4 }, { KEY_NUMERIC_5, K_5 }, { KEY_NUMERIC_6, K_6 }, { KEY_NUMERIC_7, K_7 },
		{ KEY_NUMERIC_8, K_8 }, { KEY_NUMERIC_9, K_9 }, { KEY_UP, K_UP }, { KEY_DOWN, K_DOWN },
		{ KEY_LEFT, K_LEFT }, { KEY_RIGHT, K_RIGHT }, { KEY_OK, K_OK }, { KEY_MENU, K_MENU },
		{ KEY_EXIT, K_EXIT }, { KEY_INFO, K_INFO }, { KEY_EPG, K_EPG }, { KEY_LIST, K_LIST },
		{ KEY_RED, K_RED }, { KEY_GREEN, K_GREEN }, { KEY_YELLOW, K_YELLOW }, { KEY_BLUE, K_BLUE },
		{ KEY_CHANNELUP, K_CHUP }, { KEY_CHANNELDOWN, K_CHDN }, { KEY_VOLUMEUP, K_VOLUP },
		{ KEY_VOLUMEDOWN, K_VOLDN }, { KEY_MUTE, K_MUTE }, { KEY_POWER, K_POWER }, { KEY_TV, K_TVRADIO },
		{ KEY_FAVORITES, K_FAV }, { KEY_SAT, K_SAT }, { KEY_SLEEP, K_SLEEP }, { KEY_PLAY, K_PLAY },
		{ KEY_PAUSE, K_PAUSE }, { KEY_STOP, K_STOP }, { KEY_RECORD, K_RECORD },
		{ KEY_FASTFORWARD, K_FF }, { KEY_REWIND, K_REW }, { KEY_NEXT, K_NEXT }, { KEY_PREVIOUS, K_PREV },
		{ KEY_PAGEUP, K_PGUP }, { KEY_PAGEDOWN, K_PGDN }, { KEY_SWITCHVIDEOMODE, K_HDMI },
		{ KEY_ZOOM, K_ASPECT }, { KEY_PVR, K_PVR }, { KEY_EDIT, K_EDIT },
	};
	unsigned int i;

	for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
		if (map[i].code == code)
			return map[i].key;
	return K_NONE;
}

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

/* a key held down counts again only where that means "more of the same": never for OK, power, mute, pause, digits */
static int repeats(int key)
{
	return key == K_UP || key == K_DOWN || key == K_LEFT || key == K_RIGHT || key == K_CHUP || key == K_CHDN ||
	       key == K_VOLUP || key == K_VOLDN || key == K_PGUP || key == K_PGDN || key == K_FF || key == K_REW;
}

static void run(void)
{
	struct pollfd fds[INPUTS];
	struct input_event ev;
	char path[32];
	int i, n = 0, busy = 1;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	for (i = 0; i < 8 && n < INPUTS; i++) {
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		fds[n].fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		fds[n].events = POLLIN;
		if (fds[n].fd >= 0)
			n++;
	}
	while (!stop && !ui_quit) {
		/* while something moves, gfx_frame() waits for vsync and paces the loop */
		poll(fds, n, busy ? 0 : 100);
		for (i = 0; i < n; i++)
			while (read(fds[i].fd, &ev, sizeof(ev)) == sizeof(ev))
				if (ev.type == EV_KEY && ev.value && key_of(ev.code) &&
				    (ev.value != 2 || repeats(key_of(ev.code))))
					ui_key(key_of(ev.code));
		busy = step();
		gfx_video_refresh();
	}
}
#endif

int main(int argc, char **argv)
{
	const char *lang = "pl";
	char font[256];
	int o;

	while ((o = getopt(argc, argv, "r:l:")) != -1)
		if (o == 'r')
			res = optarg;
		else if (o == 'l')
			lang = optarg;
		else
			return 2;
	arena_take_pieces("application", ARENA_PIECES);
	arena_starting(1);
	/* everything that is needed later, while memory is still in large pieces (mem.h) */
	dvb_reserve();
	ui_pages_reserve();
	ui_web_reserve();
	ui_fastscan_reserve();
	logo_reserve();
	if (scan_reserve() || tv_reserve()) {
		fprintf(stderr, "application: no memory\n");
		return 1;
	}
	snprintf(font, sizeof(font), "%s/font.bin", res);
	if (gfx_font_load(font) || lang_load(res, lang)) {
		fprintf(stderr, "application: no font or language file in %s\n", res);
		return 1;
	}
	if (gfx_open())
		return 1;
	theme_init();
	logo_open();
	db_load(res);
	ui_virtual_tuner();
	zone_load(res);
	ui_keyboard_load(res);
	ui_settings_load();
	ui_languages(res);
	ui_language_start(lang);
	rec_load();
	arena_starting(0);
	ui_open(&live_view, NULL);
	ui_first_run();
	run();
	db_save_settings();
	tv_standby();
	panel_text("    ");
	panel_led(PANEL_GREEN, 0);
	panel_led(PANEL_COLON, 0);
	gfx_video_window(0, 0, 0, 0);
	gfx_layers_clear();
	gfx_frame();
	gfx_close();
	return 0;
}
