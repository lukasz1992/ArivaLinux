/* web.c: television and radio from the internet: the three lists and the screen that plays what is chosen.  The data
 * comes through userspace/fetch (svc/net.c) and goes to the player as a descriptor. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ui.h"
#include "tv.h"
#include "../svc/net.h"
#include "../svc/player.h"
#include "../svc/tee.h"
#include "../svc/disk.h"
#include "rec.h"
#include "../svc/web.h"
#include "rakuten.h"
#include "tvp.h"
#include "arte.h"
#include "websub.h"
#include "../svc/display.h"
#include "mem.h"

#define VIDEO_LINES	1080	/* the richest picture internet television is asked for */
#define URL_MAX		4096
#define M3U_FILE	"/tmp/app-list.m3u"
#define JSON_FILE	"/tmp/app-web.json"

enum source { SRC_RADIO, SRC_M3U, SRC_RAKUTEN, SRC_TVP, SRC_ARTE };

static struct station *stations;		/* STATIONS of them */
static int nstations;
static struct m3u_entry *m3u;
static int nm3u;
static char m3u_file[720];

static struct fetch listing = FETCH_INIT;	/* a list being downloaded */
static struct fetch stream = FETCH_INIT;	/* what is being played, or the request for its address */

static void stations_read(void)
{
	char path[256];
	char preset[256];

	snprintf(preset, sizeof(preset), "%s/stations.txt", ui_res_dir());
	db_conf_path("stations.txt", path, sizeof(path));
	nstations = stations_load(path, preset, stations, STATIONS);
}

static void stations_write(void)
{
	char path[256];

	db_conf_path("stations.txt", path, sizeof(path));
	if (!db_frozen() && stations_save(path, stations, nstations))
		ui_toast(T("disk.ro"));
}

static const char *why(const char *err);

/* the same words for the Rakuten page */
const char *ui_web_why(const char *err)
{
	return why(err);
}

/* ---- playing ------------------------------------------------------------------------------------------------- */
/*
 * A television stream goes from fetch straight to the player: it is not recorded and there is no timeshift.  A radio
 * stream goes through tee.c, which lets it wait on the disk while paused.
 */
static char shift_file[128];
static int paused;
static uint32_t digits_until;
static int digits, previous = -1;
static int picked = -1;		/* chosen in the list over the stream */
static int restart;		/* the station played was deleted from the menu: the next one when the screen is back */
static int restart_s;		/* a TVP film in two parts: the second the next begin() starts it from (a seek) */
static int from_s;		/* the one begin() is starting from */

/* i[0]: source; i[1]: entry; i[2]: state; i[3]: banner shown; i[4]: video (pictures, not a station) */
static uint32_t volume_until;	/* the volume bar, the view's surface 1, is up till then */

enum state { W_ADDRESS, W_CONNECT, W_PLAY, W_FAILED };

static int entries(int source)
{
	return source == SRC_RADIO ? nstations : source == SRC_M3U ? nm3u : source == SRC_TVP ? tvp_entries() :
	       source == SRC_ARTE ? arte_entries() : rakuten_entries();
}

static const char *entry_name(int source, int i)
{
	if (i < 0 || i >= entries(source))	/* the list has been replaced under the stream */
		return "";
	return source == SRC_RADIO ? stations[i].name : source == SRC_M3U ? m3u[i].name :
	       source == SRC_TVP ? tvp_name(i) : source == SRC_ARTE ? arte_name(i) : rakuten_name(i);
}

/* fetch says what went wrong in English: the few kinds in the menu's language */
static const char *why(const char *err)
{
	if (strstr(err, "DRM") || strstr(err, "not supported"))
		return T("web.protected");
	if (strstr(err, "parts of files"))
		return T("web.no_parts");
	if (strstr(err, "too large"))
		return T("web.too_large");
	if (strstr(err, "refused"))
		return T("web.refused");
	if (strstr(err, "host") || strstr(err, "connection") || strstr(err, "reply") || strstr(err, "network"))
		return T("web.network");
	return T("play.failed");
}

static const char *status_text(struct view *v)
{
	const char *now;

	if (v->i[2] == W_FAILED)
		return why(stream.err);
	if (v->i[2] != W_PLAY)
		return T("web.connecting");
	if (stream.buffering)
		return T("web.buffering");
	if (player_status()->dur) {		/* a film from a file: where it is */
		static char at[48];
		int p = player_status()->pos, d = player_status()->dur;

		snprintf(at, sizeof(at), "%d:%02d:%02d / %d:%02d:%02d", p / 3600, p / 60 % 60, p % 60, d / 3600, d / 60 % 60, d % 60);
		return at;
	}
	if (!stream.title[0] && v->i[0] == SRC_RAKUTEN && (now = rakuten_now(v->i[1])))
		return now;		/* the guide's programme, when the stream does not name itself */
	return stream.title;
}

static int is_file(void)	/* one MP4 file, which the player reads by itself: it can be sought in */
{
	return !strcmp(stream.type, "mp4");
}

static int is_film(void)	/* pictures that have an end, and wait when they are paused */
{
	return is_file() || !strcmp(stream.type, "fmp4a");
}

static void draw(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	const char *name = entry_name(v->i[0], v->i[1]);
	char num[16], a[8], title[160];

	if (v->i[4]) {
		if (digits_until)
			snprintf(num, sizeof(num), "%d_", digits);
		else
			snprintf(num, sizeof(num), "%d", v->i[1] + 1);
		gfx_round(s, 0, 0, s->w, s->h, 20, col.panel, 0);
		gfx_round(s, 28, 28, 184, 80, 12, col.accent, col.panel);
		ui_text_center(s, 120, 36, 176, GFX_TITLE, col.white, col.accent, num);
		ui_text(s, 236, 30, 1064, GFX_TITLE, col.white, col.panel, name);
		ui_text_right(s, s->w - 40, 36, 160, GFX_NORMAL, col.white, col.panel, ui_clock(ui_time(), a));
		ui_text(s, 236, 100, s->w - 276, GFX_NORMAL, col.accent_hi, col.panel,
			paused ? T("web.paused") : status_text(v));
		ui_text(s, 236, 154, s->w - 476, GFX_SMALL, col.grey, col.panel,
			T(v->i[2] != W_PLAY || !is_film() ? "web.live_keys" : is_file() || stream.seekable ? "web.film_keys" : "web.keys"));
	} else {
		gfx_fill(s, 0, 0, s->w, s->h, col.bg);
		gfx_round(s, 450, 0, 300, 300, 40, col.panel_hi, col.bg);
		gfx_round(s, 560, 180, 80, 70, 35, col.accent, col.panel_hi);
		gfx_fill(s, 632, 70, 14, 145, col.accent);
		gfx_round(s, 632, 70, 70, 30, 15, col.accent, col.panel_hi);
		if (digits_until)
			snprintf(title, sizeof(title), "%d_", digits);
		else
			snprintf(title, sizeof(title), "%d. %s", v->i[1] + 1, name);
		ui_text_center(s, 600, 350, 1100, GFX_TITLE, col.white, col.bg, title);
		ui_text_center(s, 600, 440, 1100, GFX_NORMAL, col.accent_hi, col.bg,
			       paused ? T("shift.paused") : status_text(v));
		ui_text_center(s, 600, 520, 1100, GFX_SMALL, col.dim, col.bg, T("web.radio_keys"));
	}
	ui_changed(v, s);
}

static void banner(struct view *v)
{
	v->i[3] = 1;
	v->layer[0]->visible = 1;
	v->t = gfx_now();
	draw(v);
}

static void failed(struct view *v)
{
	printf("application: stream not played: %s (%s)\n", stream.err[0] ? stream.err : "no reason given",
	       stream.type[0] ? stream.type : "no data");
	v->i[2] = W_FAILED;
	banner(v);
}

/* the chosen entry from its start: the address (asked for first when it is Rakuten's), then the stream */
static int rate_taken;		/* the picture rate of this channel has been read */

/* Rakuten TV is mostly 29.97 (and ARTE is 25): the television goes to that rate once the player has counted the pictures */
static void match_rate(const struct view *v)
{
	int fps;

	if (rate_taken || (v->i[0] != SRC_RAKUTEN && v->i[0] != SRC_ARTE) || v->i[2] != W_PLAY)
		return;
	fps = player_video_fps();
	if (fps > 0) {
		rate_taken = 1;
		display_match(fps);
	}
}

/* the subtitles: surface 2 of the view, a television's only */
#define SUB_W		1600
#define SUB_ROW		60

static void subtitle(struct view *v, const char *text)
{
	static char shown[256];
	struct gfx_surf *s = v->i[4] ? v->surf[2] : NULL;
	const char *p;
	char row[256];
	uint8_t back;
	int lines = 1, y;

	if (!s || !strcmp(shown, text))
		return;
	snprintf(shown, sizeof(shown), "%s", text);
	v->layer[2]->visible = text[0] != 0;
	if (!text[0])
		return;
	for (p = text; *p; p++)
		lines += *p == '\n';
	gfx_fill(s, 0, 0, s->w, s->h, 0);
	back = gfx_color(0xA0000000u);
	for (y = s->h / SUB_ROW - (lines > s->h / SUB_ROW ? s->h / SUB_ROW : lines), p = text; y < s->h / SUB_ROW; y++) {
		size_t n = strcspn(p, "\n");
		int w;

		snprintf(row, sizeof(row), "%.*s", (int)n, p);
		p += n + (p[n] != 0);
		w = gfx_text_width(GFX_TITLE, row) + 48;
		w = w > s->w ? s->w : w;
		gfx_fill(s, (s->w - w) / 2, y * SUB_ROW, w, SUB_ROW, back);
		ui_text_center(s, s->w / 2, y * SUB_ROW + (SUB_ROW - gfx_line_height(GFX_TITLE)) / 2, w - 8, GFX_TITLE,
			       col.white, back, row);
	}
	ui_changed(v, s);
}

static void begin(struct view *v)
{
	char *url = malloc(URL_MAX), body[512], at[256];
	int source = v->i[0], i = v->i[1], bad = 1;

	player_stop();
	tee_stop();
	fetch_kill(&stream);
	if (shift_file[0])
		unlink(shift_file);
	paused = restart = 0;
	digits_until = 0;
	unlink("/tmp/video.fps");
	rate_taken = 0;
	websub_stop();
	subtitle(v, "");
	v->i[2] = source == SRC_RADIO || source == SRC_M3U ? W_CONNECT : W_ADDRESS;
	stream.max_height = source == SRC_RAKUTEN ? VIDEO_LINES : 0;
	from_s = restart_s;
	restart_s = 0;
	if (url && i < entries(source)) {
		if (source == SRC_RADIO) {
			bad = fetch_stream(&stream, stations[i].url);
		} else if (source == SRC_M3U) {
			bad = m3u_url(m3u_file, m3u[i].at, url, URL_MAX) || fetch_stream(&stream, url);
		} else if (source == SRC_TVP) {
			tvp_request(i, at, sizeof(at));
			stream.max_height = VIDEO_LINES;
			bad = fetch_get(&stream, at, NULL, JSON_FILE);
		} else if (source == SRC_ARTE) {
			arte_request(i, at, sizeof(at));
			stream.max_height = VIDEO_LINES;
			bad = fetch_get(&stream, at, NULL, JSON_FILE);
		} else {
			rakuten_request(i, at, sizeof(at), body, sizeof(body));
			bad = fetch_get(&stream, at, body, JSON_FILE);
		}
	}
	free(url);
	if (bad)
		failed(v);
	else
		banner(v);
}

/*
 * A film in two parts (fragmented MP4 pipes) cannot be sought in: the player reads the pipes from their start.  So the
 * download starts again at the segment that holds the time asked for (fetch skips the ones before it), and the player
 * with it.  The time the film is at is the segment's start (stream.from_ms, which fetch says) plus the player's position.
 */
static void seek_film(struct view *v, int seconds)
{
	long long pos = player_pos_ms(), at;

	at = stream.from_ms + (pos < 0 ? 0 : pos) + 1000LL * seconds;	/* (no position yet: from where it starts) */
	restart_s = at < 0 ? 0 : (int)(at / 1000);
	fprintf(stderr, "application: film at %lld s, seek to %d s\n", (at - 1000LL * seconds) / 1000, restart_s);
	begin(v);
}

/* radio: nothing is kept until it is paused; then the stream waits on the disk */
static void radio_pause_key(struct view *v)
{
	char dir[96];
	const char *err;

	if (v->i[2] != W_PLAY)
		return;
	if (!paused && !tee_delaying()) {
		err = disk_recordings(dir, sizeof(dir), 1);	/* (diskd makes the disk writable) */
		if (!err) {
			snprintf(shift_file, sizeof(shift_file), "%s/.webshift.ts", dir);
			if (tee_delay(shift_file, ui_ts_gb()))
				err = "rec.failed";
		}
		if (err) {
			ui_toast(T(err));
			return;
		}
	}
	paused = !paused;
	player_pause(paused);
	banner(v);
}

/* ---- another channel ------------------------------------------------------------------------------------------- */
static void tune(struct view *v, int i)
{
	if (i < 0 || i >= entries(v->i[0])) {
		if (v->i[4]) {		/* no such number: the banner goes */
			v->i[3] = 0;
			v->layer[0]->visible = 0;
		} else {
			draw(v);		/* without the digits typed */
		}
		return;
	}
	if (i != v->i[1])
		previous = v->i[1];
	v->i[1] = i;
	begin(v);
}

static int list_count(const struct page *p);
static void list_row(const void *page, int i, struct row *r);
static void list_keys(struct view *v, const struct page *p, int key, int cur);
static const struct page pg_streams = { "tv.channels", LEFT, { 0 }, list_count, list_row, list_keys, 0, 0 };
static int list_source, list_playing;

static int list_count(const struct page *p)
{
	(void)p;
	return entries(list_source);
}

static void list_row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i < entries(list_source)) {
		snprintf(r->num, sizeof(r->num), "%d", i + 1);
		snprintf(r->label, sizeof(r->label), "%s", entry_name(list_source, i));
		r->check = i == list_playing;
	}
}

static void list_keys(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (key == K_LIST) {
		ui_close();
	} else if (key == K_OK || key == K_PLAY) {
		picked = cur;
		ui_close();
	}
}

static void show_list(struct view *v)
{
	struct view *list;

	list_source = v->i[0];
	list_playing = v->i[1];
	picked = -1;
	list = ui_open(&page_view, &pg_streams);
	if (list)
		page_goto(list, list_playing);
}

/* the picture plays from the tuner no more: the demux is the stream's now */
static void net_open(struct view *v)
{
	int source = v->i[0] = (int)(long)v->arg >> 16, i = (int)(long)v->arg & 0xffff;

	v->i[1] = i;
	v->i[4] = source != SRC_RADIO;
	tv_stop();
	tv_retune_needed();
	ui_release_below(v);		/* the page under it is not to be seen */
	gfx_layer_fill(v->i[4] ? 0 : col.bg, 0, 0, GFX_W, GFX_H);
	gfx_video_window(0, 0, 0, 0);
	if (v->i[4]) {
		ui_surf(v, 80, GFX_H - 260, 1760, 214, 0);
		v->layer[0]->key = 1;
	} else {
		ui_surf(v, 360, 240, 1200, 600, 0);
	}
	volume_until = 0;
	ui_volume_bar_add(v, 1);
	if (source == SRC_ARTE) {
		ui_surf(v, (GFX_W - SUB_W) / 2, GFX_H - 60 - 3 * SUB_ROW, SUB_W, 3 * SUB_ROW, 0);
		v->layer[2]->key = 1;
		v->layer[2]->visible = 0;
	}
	begin(v);
}

static void leave(const struct view *v)
{
	int i = v->i[0] == SRC_ARTE ? arte_row(v->i[1]) : v->i[0] == SRC_TVP ? tvp_row(v->i[1]) : v->i[1];

	ui_close();
	ui_path_open(i);
}

static void net_tick(struct view *v, uint32_t now)
{
	const struct player_status *st = player_status();
	static int shown_pos;
	int changed = fetch_poll(&stream);

	match_rate(v);
	if (v->i[0] == SRC_ARTE)	/* (the banner lies where they do) */
		subtitle(v, v->i[2] != W_PLAY || v->i[3] ? "" : websub_text(player_pos_ms() < 0 ? -1 : player_pos_ms() + stream.from_ms));

	if (digits_until && (int32_t)(now - digits_until) >= 0) {
		digits_until = 0;
		tune(v, digits - 1);
		return;
	}

	if (volume_until && (int32_t)(now - volume_until) >= 0) {
		volume_until = 0;
		ui_volume_bar_key(v, 1, 0);
	}

	if (v->i[2] == W_ADDRESS && stream.done) {
		char *url = malloc(URL_MAX);

		stream.start_s = from_s;
		if (!stream.status && url && !(v->i[0] == SRC_TVP ? tvp_stream : v->i[0] == SRC_ARTE ? arte_stream : rakuten_stream)(JSON_FILE, url, URL_MAX) &&
		    !fetch_stream(&stream, url)) {
			v->i[2] = W_CONNECT;
			changed = 1;
			if (v->i[0] == SRC_ARTE)
				websub_start(url);
		} else {
			if (v->i[0] == SRC_TVP && !stream.status)	/* a reply without an address: DRM */
				snprintf(stream.err, sizeof(stream.err), "DRM");
			failed(v);
		}
		free(url);
		unlink(JSON_FILE);
	} else if (v->i[2] == W_CONNECT && stream.type[0]) {
		/* the kind is known and data follows: over to the player */
		/* a film in two parts goes to the player as it is: no thread between */
		int two = !strcmp(stream.type, "fmp4a");
		int fd = stream.datafd, fd2 = -1, video = v->i[4] && (is_film() || !strcmp(stream.type, "ts"));

		stream.datafd = -1;
		if (two) {
			fd2 = stream.datafd2;
			stream.datafd2 = -1;
		} else {
			if (!video)
				fd = tee_start(fd);
		}
		if (fd < 0) {
			failed(v);
			return;
		}
		player_stream(fd, fd2, video, db_get("passthrough", 0));
		v->i[2] = W_PLAY;
		v->t = now;
		changed = 1;
	} else if (v->i[2] == W_PLAY && is_film() && st->finished) {
		leave(v);
		return;
	} else if (v->i[2] != W_FAILED && v->i[2] != W_ADDRESS && ((v->i[2] == W_PLAY && st->ended) ||
		   (stream.done && !(v->i[2] == W_PLAY && is_film() && !stream.status)))) {
		failed(v);		/* (a film that has come in whole still plays for a while) */
		return;
	}
	if (v->i[4] && v->i[3] && v->i[2] == W_PLAY && st->dur && shown_pos != st->pos) {
		shown_pos = st->pos;
		changed = 1;
	}
	if (changed)
		draw(v);
	if (v->i[4] && v->i[3] && v->i[2] == W_PLAY && !paused && !digits_until && !stream.buffering && (!strcmp(stream.type, "ts") || is_film()) && now - v->t > 5000) {
		v->i[3] = 0;
		v->layer[0]->visible = 0;
	}
}

static int net_key(struct view *v, int key)
{
	int n = entries(v->i[0]);

	if (key >= K_0 && key <= K_9) {
		if (!digits_until) {
			if (key == K_0) {	/* the previous channel */
				tune(v, previous);
				return 1;
			}
			digits = 0;
		}
		digits = digits * 10 + key - K_0;
		if (digits > 999)
			digits = key - K_0;
		digits_until = gfx_now() + 2000;
		banner(v);
		return 1;
	}
	if (key != K_OK && digits_until) {	/* a number half typed is given up */
		digits_until = 0;
		banner(v);
	}
	/* a film in two parts stops where it is: the player waits, and the download with it */
	if (v->i[2] == W_PLAY && is_film() && (key == K_PAUSE || key == K_PLAY)) {
		paused = key == K_PAUSE && !paused;
		player_pause(paused);
		banner(v);
		return 1;
	}
	if (v->i[2] == W_PLAY && is_file() && (key == K_REW || key == K_FF)) {
		paused = 0;			/* (a seek goes on playing) */
		player_seek(key == K_FF ? 60 : -60, 1);
		banner(v);
		return 1;
	}
	if (v->i[2] == W_PLAY && stream.seekable && !strcmp(stream.type, "fmp4a") && (key == K_REW || key == K_FF)) {
		seek_film(v, key == K_FF ? 60 : -60);
		return 1;
	}
	if (!strcmp(stream.type, "fmp4a") && (key == K_REW || key == K_FF))
		return 1;		/* (no seeking: live channels, radio) */
	switch (key) {
	case K_CHUP: case K_UP: case K_NEXT:
		tune(v, n ? (v->i[1] + 1) % n : -1);
		return 1;
	case K_CHDN: case K_DOWN: case K_PREV:
		tune(v, n ? (v->i[1] + n - 1) % n : -1);
		return 1;
	case K_LEFT: case K_RIGHT: case K_VOLUP: case K_VOLDN: case K_MUTE:
		ui_volume_bar_key(v, 1, key);
		volume_until = gfx_now() + 2000;
		return 1;
	case K_OK:
		if (digits_until) {
			digits_until = 0;
			tune(v, digits - 1);
			return 1;
		}
		/* fall through */
	case K_LIST:
		show_list(v);
		return 1;
	case K_INFO:
		banner(v);
		return 1;
	case K_PAUSE:
		if (!v->i[4])
			radio_pause_key(v);
		else if (v->i[2] == W_PLAY)
			ui_toast(T("web.no_pause"));
		return 1;
	case K_PLAY:
		if (v->i[2] == W_FAILED)	/* once more */
			begin(v);
		else if (paused && !v->i[4])
			radio_pause_key(v);
		else if (v->i[2] == W_PLAY)
			ui_toast(T("live.is_live"));
		return 1;
	case K_REW:
		return 1;
	case K_FF:
		ui_toast(T("live.is_live"));
		return 1;
	case K_STOP:
		if (tee_delaying())		/* radio: the stream from now again */
			begin(v);
		else
			leave(v);
		return 1;
	case K_EXIT:		/* one BACK is the list, with the banner up too */
		if (digits_until) {
			digits_until = 0;
			banner(v);
		} else {
			leave(v);
		}
		return 1;
	case K_MENU:		/* the menu over the stream, which goes on in the tiles' window */
		ui_open(&tiles_view, NULL);
		return 1;
	default:
		return 1;
	}
}

static void net_dropped(struct view *v)
{
	player_stop();
	websub_stop();
	subtitle(v, "");
	tee_stop();
	fetch_kill(&stream);
	if (shift_file[0])
		unlink(shift_file);
	paused = restart = 0;
	digits_until = 0;
	previous = picked = -1;
	display_match(0);
	if (tv_current)
		tv_zap(tv_current);
}

/* under another screen: banner and volume bar away */
static void net_covered(struct view *v)
{
	volume_until = digits_until = 0;
	v->layer[0]->visible = 0;
	v->layer[1]->visible = 0;
	subtitle(v, "");
}

static void net_closed(struct view *v)
{
	ui_volume_bar_key(v, 1, 0);
	if (restart || (v->i[2] == W_PLAY && !player_streaming())) {	/* a file, a scan ... had the player: the stream again */
		tv_stop();
		tv_retune_needed();
		begin(v);
		return;
	}
	if (picked >= 0) {
		int i = picked;

		picked = -1;
		if (i != v->i[1] || v->i[2] == W_FAILED) {	/* (the one that failed: once more) */
			tune(v, i);
			return;
		}
		v->layer[0]->visible = !v->i[4];
		return;
	}
	v->layer[0]->visible = !v->i[4];
	if (v->i[2] != W_PLAY || !v->i[4])
		banner(v);
}

static const struct view_type net_view = { net_open, net_key, net_tick, net_closed, net_covered, net_dropped };

int ui_is_stream(const struct view *v)
{
	return v->type == &net_view;
}

/*
 * The screens under the player are closed, not covered: their surfaces are some MB, and the download and the player
 * need that memory.  leave() puts them back.
 */
static void play(int source, int i)
{
	if (ui_busy())		/* a stream and a recording cannot share the demux */
		return;
	ui_path_keep();
	ui_home();
	ui_open(&net_view, (void *)(long)(source << 16 | i));
}

void ui_play_tvp(int i)
{
	play(SRC_TVP, i);
}

void ui_play_arte(int i)
{
	play(SRC_ARTE, i);
}

void ui_play_rakuten(int i)
{
	play(SRC_RAKUTEN, i);
}

/* ---- internet radio ------------------------------------------------------------------------------------------ */
static char new_url[256];
static int doomed;

static int radio_count(const struct page *p)
{
	(void)p;
	stations_read();
	return nstations;
}

static void radio_row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i < nstations)
		snprintf(r->label, sizeof(r->label), "%s", stations[i].name);
}

static void named(const char *name)
{
	const char *host = strstr(new_url, "://");

	if (!name || nstations >= STATIONS)
		return;
	if (name[0])
		snprintf(stations[nstations].name, sizeof(stations[0].name), "%.63s", name);
	else		/* no name typed: that of the server */
		snprintf(stations[nstations].name, sizeof(stations[0].name), "%.*s", host ? (int)strcspn(host + 3, "/") : 0,
			 host ? host + 3 : "");
	db_utf8_cut(stations[nstations].name);
	for (char *p = stations[nstations].name; *p; p++)	/* in the file: a line, its name up to the first '|' */
		if (*p == '|' || (unsigned char)*p < ' ')
			*p = ' ';
	snprintf(stations[nstations].url, sizeof(stations[0].url), "%s", new_url);
	nstations++;
	stations_write();
	page_refresh(ui_top());
	page_goto(ui_top(), nstations - 1);
}

static void addressed(const char *url)
{
	if (!url || !strstr(url, "://")) {
		ui_toast(T("web.bad_address"));
		return;
	}
	snprintf(new_url, sizeof(new_url), "%.255s", url);
	ui_keyboard("radio.name", "", 0, named);
}

/* the radio plays under the menu: it follows the list */
static void station_gone(int i)
{
	struct view *v = ui_over_stream();

	if (!v || v->i[0] != SRC_RADIO)
		return;
	previous = previous == i ? -1 : previous > i ? previous - 1 : previous;
	if (i < v->i[1]) {
		v->i[1]--;
	} else if (i == v->i[1] && nstations) {		/* the one that took its place, once the menu is left */
		if (i == nstations)
			v->i[1]--;
		player_stop();
		tee_stop();
		fetch_kill(&stream);
		restart = 1;
	} else if (i == v->i[1]) {		/* that was the last one: the end of it, the menu stays */
		ui_path_keep();
		ui_home();
		ui_path_open(0);
	}
}

static void station_delete(int b)
{
	if (b || doomed >= nstations)
		return;
	memmove(&stations[doomed], &stations[doomed + 1], (nstations - doomed - 1) * sizeof(stations[0]));
	nstations--;
	stations_write();
	page_refresh(ui_top());
	station_gone(doomed);
}

static void radio_keys(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (key == K_GREEN) {
		if (nstations >= STATIONS) {
			ui_toast(T("radio.full"));
			return;
		}
		ui_keyboard_long(sizeof(new_url));
		ui_keyboard("radio.address", "http://", 0, addressed);
	} else if (cur < nstations && (key == K_OK || key == K_PLAY)) {
		play(SRC_RADIO, cur);
	} else if (cur < nstations && key == K_RED) {
		doomed = cur;
		ui_dialog("edit.delete", stations[cur].name, "btn.delete", "btn.cancel", station_delete);
	}
}

const struct page pg_webradio = { "radio.web", FULL, { "hint.delete", "hint.add" }, radio_count, radio_row, radio_keys,
				  0, 0 };

void ui_web_reserve(void)
{
	stations = mem_keep(STATIONS * sizeof(*stations));
	if (!stations) {
		fprintf(stderr, "application: no memory for the station list\n");
		exit(1);
	}
	m3u = mem_keep(M3U_MAX * sizeof(*m3u));
}

/* ---- IPTV: a playlist from an address, or a file from a disk --------------------------------------------------- */
static int m3u_alloc(void)
{
	if (!m3u)
		m3u = mem_keep(M3U_MAX * sizeof(*m3u));
	return m3u != NULL;
}

static void m3u_read(const char *file)
{
	snprintf(m3u_file, sizeof(m3u_file), "%s", file);
	nm3u = m3u_alloc() ? m3u_load(m3u_file, m3u, M3U_MAX) : 0;
}

/* the address is kept, the list itself is not: it is downloaded when the page is first opened */
static uint32_t list_failed_at;

static void address_read(char *url, size_t n)
{
	FILE *f = db_open("iptv-address");

	url[0] = 0;
	if (f) {
		if (fgets(url, n, f))
			url[strcspn(url, "\r\n")] = 0;
		fclose(f);
	}
}

static void list_download(void)
{
	char url[512];

	address_read(url, sizeof(url));
	if (url[0])
		fetch_get(&listing, url, NULL, M3U_FILE);
}

static int iptv_count(const struct page *p)
{
	if (p == &pg_iptv && nm3u && strcmp(m3u_file, M3U_FILE))
		nm3u = 0;		/* the list of a file from a disk */
	/* a failure: tried again when the page is opened later, not by the redrawing that shows it */
	if (listing.done == 2 && gfx_now() - list_failed_at > 3000)
		fetch_kill(&listing);
	if (!nm3u && !listing.job && !listing.done) {
		if (access(M3U_FILE, F_OK)) {
			list_download();
		} else {
			m3u_read(M3U_FILE);
		}
	}
	return nm3u;
}

static void iptv_row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i < nm3u) {
		snprintf(r->num, sizeof(r->num), "%d", i + 1);
		snprintf(r->label, sizeof(r->label), "%s", m3u[i].name);
	}
}

static const char *iptv_help(const struct page *p, int i)
{
	(void)p, (void)i;
	if (listing.job)
		return T("web.loading");
	if (listing.done && listing.status)
		return why(listing.err);
	return nm3u ? NULL : T("iptv.empty");
}

static void list_address(const char *url)
{
	FILE *f;

	if (!url || !strstr(url, "://")) {
		ui_toast(T("web.bad_address"));
		return;
	}
	f = db_save_begin("iptv-address");
	if (!f) {
		ui_toast(T("disk.ro"));
		return;
	}
	fputs(url, f);
	fputc('\n', f);
	if (db_save_end(f, "iptv-address")) {
		ui_toast(T("disk.ro"));
		return;
	}
	unlink(M3U_FILE);
	nm3u = 0;
	list_download();
	page_refresh(ui_top());
}

static void iptv_keys(struct view *v, const struct page *p, int key, int cur)
{
	(void)v;
	if (key == K_GREEN && p == &pg_iptv) {
		char url[512];

		address_read(url, sizeof(url));
		ui_keyboard_long(sizeof(url) - 1);	/* (a new line after it in the file) */
		ui_keyboard("iptv.address", url[0] ? url : "http://", 0, list_address);
	} else if (cur < nm3u && (key == K_OK || key == K_PLAY))
		play(SRC_M3U, cur);
}

const struct page pg_iptv = { "tv.iptv", FULL, { 0, "hint.address" }, iptv_count, iptv_row, iptv_keys, iptv_help, 0 };
/* a list opened from a disk */
const struct page pg_m3u = { "tv.iptv", FULL, { 0 }, iptv_count, iptv_row, iptv_keys, iptv_help, 0 };

void ui_open_m3u(const char *file)
{
	if (listing.job)
		unlink(M3U_FILE);	/* only a part of it */
	fetch_kill(&listing);
	m3u_read(file);
	if (nm3u)
		ui_open(&page_view, &pg_m3u);
	else
		ui_toast(T("iptv.empty"));
}

/* the lists that are on their way; called on every pass of the main loop */
void ui_web_tick(void)
{
	struct view *top;

	rakuten_tick();
	tvp_tick();
	arte_tick();
	fetch_poll(&listing);
	if (listing.done != 1)
		return;
	top = page_shown();
	if (!listing.status) {
		m3u_read(M3U_FILE);
	} else {
		unlink(M3U_FILE);
	}
	if (top && top->arg == &pg_iptv)
		page_refresh(top);
	/* done with.  A failure stays for the help text until the page is opened again */
	if (!listing.status)
		fetch_kill(&listing);
	else
		listing.done = 2, list_failed_at = gfx_now();
}
