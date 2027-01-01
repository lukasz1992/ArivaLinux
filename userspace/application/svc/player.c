/* player.c: pictures and sound through aliplayerd.  Requests are sent and the replies read later: the screen does not
 * wait.  The PC build only traces the requests (APP_TRACE=1). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "player.h"
#include "sock.h"

#ifndef PLAYER_SOCK
#define PLAYER_SOCK "/run/aliplayerd.sock"
#endif

static struct sock sk = SOCK_INIT;
static struct player_status st;
static int file;		/* a file is being played: ask where it is */
static int net;			/* a stream: only its failure ends it (the one before it ends while it starts) */
static char playing[256];	/* the file */
static int pos_ms = -1;		/* what the daemon said last, */
static uint32_t pos_at;		/* and when */
static int live;		/* a channel was given to it last */
static int up, lost;		/* the connection; it has ended since the last thing was given to it */
static uint32_t net_at;		/* when the stream was started */

static uint32_t clock_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000u + t.tv_nsec / 1000000;
}

/* the daemon ended and was started again: it knows nothing of what played */
static void look(void)
{
	if (up && sk.fd < 0)
		lost = 1;
	up = sk.fd >= 0;
}

#ifndef GFX_HOST
static int link_up(void)
{
	look();
	sock_connect(&sk, PLAYER_SOCK);
	up = sk.fd >= 0;
	return up;
}
#endif

static void say(const char *fmt, ...)
{
	char line[400];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
#ifdef GFX_HOST
	if (getenv("APP_TRACE"))
		fprintf(stderr, "player: %s\n", line);
#else
	/* the second time: the daemon was started again since, the connection was to the old one */
	for (int i = 0; i < 2; i++)
		if (link_up() && sock_say(&sk, "%s", line))
			break;
	look();
#endif
}

void player_live(unsigned int vpid, unsigned int apid, unsigned int pmt, int passthrough, int reserve)
{
	file = net = 0;
	live = 1;
	say("live 0 pmt=%u vpid=%u apid=%u audio=%s reserve=%d", pmt, vpid, apid, passthrough ? "raw" : "pcm", reserve);
	say("play");
#ifndef GFX_HOST
	lost = sk.fd < 0;
#endif
}

int player_video_fps(void)
{
	char line[16] = "";
	FILE *f = fopen("/tmp/video.fps", "r");

	if (!f)
		return 0;
	if (!fgets(line, sizeof(line), f))
		line[0] = 0;
	fclose(f);
	return atoi(line);
}

int player_is_audio(const char *path)
{
	const char *ext = strrchr(path, '.');

	return ext && (!strcasecmp(ext, ".mp3") || !strcasecmp(ext, ".wav"));
}

/* the daemon wants to be told which streams: the first of each */
void player_file(const char *path, int passthrough)
{
	if (strpbrk(path, "\r\n"))	/* the protocol is a line: such a name cannot be said */
		return;
	memset(&st, 0, sizeof(st));
	pos_ms = -1;
	file = 1;
	net = live = 0;
	snprintf(playing, sizeof(playing), "%s", path);
	say("open %s %sapid=auto audio=%s", path, player_is_audio(path) ? "" : "vpid=auto ",
	    passthrough ? "raw" : "pcm");
	say("play");
	lost = 0;
}

void player_pause(int paused)
{
	st.paused = paused;
	say(paused ? "pause" : "play");
}

void player_seek(int seconds, int relative)
{
	if (relative)
		say("seek %s%d", seconds < 0 ? "" : "+", seconds);
	else
		say("seek %d", seconds);
}

/* the daemon gets the descriptor itself (SCM_RIGHTS) and ours is closed */
void player_stream(int fd, int fd2, int video, int passthrough)
{
	char text[64];

	memset(&st, 0, sizeof(st));
	pos_ms = -1;
	file = live = 0;
	net = 1;
	net_at = clock_ms();
	snprintf(text, sizeof(text), "open - %sapid=auto audio=%s", video ? "vpid=auto " : "",
		 passthrough ? "raw" : "pcm");
#ifdef GFX_HOST
	if (getenv("APP_TRACE"))
		fprintf(stderr, "player: %s (descriptors %d %d)\n", text, fd >= 0, fd2 >= 0);
	/* kept open: the PC build has no player, and fetch stays as it would with a slow one */
#else
	for (int i = 0; fd >= 0 && i < 2; i++)		/* (twice: as in say) */
		if (link_up() && sock_send_fd(&sk, fd, fd2, text)) {
			sock_say(&sk, "play");
			break;
		}
	lost = 0;
	if (fd >= 0)
		close(fd);
	if (fd2 >= 0)
		close(fd2);
#endif
	(void)fd, (void)fd2;
}

void player_stop(void)
{
	file = net = live = 0;
	say("stop");
	lost = 0;
}

void player_volume(int level, int mute)
{
	say("volume %d", level);
	say("mute %s", mute ? "on" : "off");
}

static void line(const char *s)
{
	const char *p;

	if ((p = strstr(s, " pos="))) {
		st.pos = atoi(p + 5);
		p = strchr(p, '.');
		pos_ms = st.pos * 1000 + (p ? atoi(p + 1) : 0);
		pos_at = clock_ms();
	}
	if ((p = strstr(s, " dur=")))
		st.dur = atoi(p + 5);
	if (!strncmp(s, "event end ", 10)) {	/* ours, not of what was stopped to make room for it */
		size_t n = strlen(playing);

		if (file && !strncmp(s + 10, playing, n) && s[10 + n] == ' ')
			st.ended = 1;
		if (net && !strncmp(s + 10, "- ", 2) && strstr(s, " err "))
			st.ended = 1;
		/* (the one before it ends while it starts) */
		else if (net && !strncmp(s + 10, "- ", 2) && clock_ms() - net_at > 3000)
			st.finished = 1;
	}
	if ((file || net) && !strncmp(s, "err open", 8))
		st.ended = 1;
}

void player_poll(void)
{
	static time_t asked;

	if ((file || net) && time(NULL) != asked) {
		asked = time(NULL);
		say("status");
	}
	sock_read(&sk, line);
	look();
	if (lost && (file || net))
		st.ended = 1;
}

int player_lost(void)
{
	return live && lost;
}

/* the daemon is asked once a second: in between the clock goes on, but not past the next answer */
int player_pos_ms(void)
{
	uint32_t since = clock_ms() - pos_at;

	if (pos_ms < 0 || st.paused)
		return pos_ms;
	return pos_ms + (int)(since > 1500 ? 1500 : since);
}

int player_is_live(void)
{
	return !file && !net;
}

int player_streaming(void)
{
	return net;
}

const struct player_status *player_status(void)
{
	return &st;
}
