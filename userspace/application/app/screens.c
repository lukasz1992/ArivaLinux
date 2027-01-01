/* screens.c: the screens that are not lists: the picture with its overlays, menu tiles, guide, teletext, player. */
#include <sys/utsname.h>
#include <sys/sysinfo.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "ui.h"
#include "../svc/display.h"
#include "tv.h"
#include "rec.h"
#include "logo.h"
#include "../svc/disk.h"
#include "../svc/player.h"
#include "../svc/softcam.h"
#include "../dvb/epg.h"
#include "../dvb/sub.h"
#include "../dvb/ttx.h"

#define SUB_LINES 3
static int sub_y, sub_h;		/* where the band belongs, and how far down it is used */
static int subtitles_stale;	/* the live view was covered: draw them again */
#define BAND_W GFX_W
#define BAND_H 256
static void subtitles(struct view *v);

/* ---- the picture: banner, channel number, volume ------------------------------------------------------------- */
#define BANNER_W 1760
#define BANNER_H 240
#define BANNER_Y (GFX_H - BANNER_H - 48)

/* i[4]: digits typed */
static int banner_y = GFX_H, zap_list = LIST_TV, muted, volume = -1;
static uint32_t banner_until, digits_until, volume_until, shown_serial;
static time_t shown_minute;		/* of the clock on what was drawn last */
static struct channel *step_to;		/* quick steps: where they have got, tuned when they stop */
static struct channel *previous;

static const char *sat_name(const struct channel *c)
{
	return c->tp.sat < nsats ? sats[c->tp.sat].name : "";
}

static void draw_banner(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	struct channel *c = step_to ? step_to : tv_current;	/* a key held: the channel the steps have reached */
	static struct si_event now;
	const struct si_event *e, *next;
	char a[8], text[360];
	const char *tags[5];
	int ntags = 0, k, x, dolby = 0;
	const int at = 236;	/* of the name */

	if (!c)
		return;
	e = tv_event(c, 0);
	if (e) {			/* the next one may come in the same place */
		now = *e;
		e = &now;
	}
	next = tv_event(c, 1);
	shown_serial = tv_event_serial();
	gfx_round(s, 0, 0, s->w, s->h, 20, col.panel, 0);
	gfx_round(s, 28, 28, 184, 80, 12, col.accent, col.panel);
	snprintf(text, sizeof(text), "%d", db_number(zap_list, c));
	ui_text_center(s, 120, 36, 176, GFX_TITLE, col.white, col.accent, text);
	logo_draw_large(s, c, 120 - LOGO_W / 2, 114, 0x101624);	/* col.panel; under the number */
	ui_text(s, at, 30, 1100 - at, GFX_TITLE, col.white, col.panel, c->name);
	ui_text_right(s, s->w - 40, 36, 160, GFX_NORMAL, col.white, col.panel, ui_clock(ui_time(), a));
	ui_text(s, 1190, 78, 340, GFX_SMALL, col.grey, col.panel, sat_name(c));	/* its own line under the clock */
	if (e) {
		int done = e->dur ? (int)((long long)(ui_time() - e->start) * 1000 / e->dur) : 0;

		snprintf(text, sizeof(text), "%s  %s", ui_clock(e->start, a), e->title);
		ui_text(s, at, 108, 1160 - at, GFX_NORMAL, col.white, col.panel, text);
		ui_bar(s, 1190, 126, 540, 12, done < 0 ? 0 : done > 1000 ? 1000 : done, col.accent, col.panel);
	}
	if (next) {
		snprintf(text, sizeof(text), "%s  %s", ui_clock(next->start, a), next->title);
		ui_text(s, at, 166, 1160 - at, GFX_SMALL, col.grey, col.panel, text);
	}
	for (k = 0; k < c->es.naudio; k++)
		dolby |= c->es.audio[k].kind == 2 || c->es.audio[k].kind == 3;
	if (c->es.txt_pid)
		tags[ntags++] = "TXT";
	if (c->es.nsubs)
		tags[ntags++] = "SUB";
	if (dolby)
		tags[ntags++] = "AC-3";
	if (c->flags & CH_SCRAMBLED)
		tags[ntags++] = "$";
	for (k = 0, x = s->w - 30 - ntags * 108; k < ntags; k++, x += 108) {
		gfx_round(s, x, 164, 96, 42, 8, col.panel_hi, col.panel);
		ui_text_center(s, x + 48, 168, 90, GFX_SMALL, col.accent_hi, col.panel_hi, tags[k]);
	}
	if (rec_active()) {		/* over the satellite's name, beside the clock */
		gfx_round(s, 1190, 40, 28, 28, 14, col.red, col.panel);
		ui_text(s, 1230, 36, 100, GFX_SMALL, col.white, col.panel, "REC");
	}
	shown_minute = ui_time() / 60;
	ui_changed(v, s);
}

static void show_banner(struct view *v)
{
	if (!tv_current)
		return;
	draw_banner(v);
	/* radio: there is no picture, the banner stays */
	banner_until = tv_current->flags & CH_RADIO ? 0 : gfx_now() + ui_banner_ms();
	gfx_anim(&banner_y, BANNER_Y, 200, GFX_OUT);
}

static void watch(struct channel *c, int list);
static void draw_number(struct view *v);

static void number_drop(struct view *v)
{
	v->i[4] = 0;
	step_to = NULL;
	v->layer[1]->visible = 0;
}

/* timeshift: the live view is paused, or waits for the buffer to be complete to play it */
#define SHIFT_AFTER_MS 3000		/* on one channel before the buffer starts by itself */
#define SHIFT_BACK_MS 10000		/* REW goes this far back */
static uint32_t shift_after, frozen_at;
static int frozen, shift_play = -1;	/* shift_play: seconds into the buffer */
static int play_from;			/* the player: go there once the file is open */

static void shift_reset(void)
{
	frozen = 0;
	shift_play = -1;
	shift_delete();
	shift_after = ui_timeshift() ? gfx_now() + SHIFT_AFTER_MS : 0;
}

static void shift_pause(void)
{
	const char *err = NULL;

	if (!tv_current || frozen || tv_is_sealed(tv_current))
		return;
	if (!shift_running())
		err = shift_start(tv_current);
	if (err) {
		ui_toast(T(err));
		return;
	}
	frozen = 1;
	frozen_at = shift_length();
	tv_hold(1);
	ui_toast(T("shift.paused"));
}

/* from ms into the buffer: the writing ends, then the file is played (live_tick) */
static void shift_watch(uint32_t ms)
{
	frozen = 0;
	shift_play = ms / 1000;
	shift_stop();
}

static struct channel *wanted;
static int wanted_list;

/* a channel of another transponder while recording: only by ending the recording */
static void give_up_recording(int b)
{
	if (b)
		return;
	rec_stop();
	ui_zap(wanted, wanted_list);
}

static struct channel *unlocked;	/* the PIN has just been given for it */

void ui_relock(void)
{
	unlocked = NULL;
	if (previous && db_index(LIST_ALL, previous) < 0)	/* it has just been deleted */
		previous = NULL;
}

static void unlock_done(int ok)
{
	if (!ok) {
		ui_toast(T("pin.bad"));
		return;
	}
	unlocked = wanted;
	ui_zap(wanted, wanted_list);
}

/* the list to step through from this channel: the one asked for when it has the channel, else all of its kind (never
 * television and radio together) */
static int list_with(const struct channel *c, int list)
{
	int kind = c->flags & CH_RADIO ? LIST_RADIO : LIST_TV;

	if (LIST_KIND(list) != LIST_ALL && db_index(list, c) >= 0)
		return list;
	return db_index(kind, c) >= 0 ? kind : LIST_ALL;
}

static void watch(struct channel *c, int list)
{
	int shown;

	if (!c)
		return;
	list = list_with(c, list);
	/* the PIN is asked on the way in: from a channel without one, after power on, from another list.  Between locked
	   channels of one list it is not asked again */
	shown = tv_current && !tv_is_sealed(tv_current);
	if (c->flags & CH_LOCKED && c != unlocked &&
	    !(shown && (c == tv_current || (tv_current->flags & CH_LOCKED && list == zap_list)))) {
		wanted = c, wanted_list = list;
		ui_pin(unlock_done);
		return;
	}
	if (rec_blocks(c) && c != tv_current) {
		wanted = c, wanted_list = list;
		ui_dialog("rec.title", T("rec.zap_ask"), "rec.stop", "btn.cancel", give_up_recording);
		return;
	}
	if (tv_current && tv_current != c)
		previous = tv_current;
	unlocked = NULL;
	zap_list = list;
	shift_reset();
	tv_seal(NULL);
	tv_zap(c);
	db_set("list", zap_list);
	db_remember("ch", c);
}

void ui_zap(struct channel *c, int list)
{
	struct view *v;

	ui_home();
	v = ui_top();
	/* (a tuning would throw the pause buffer away) */
	if (c && c == tv_current && !tv_is_sealed(c) && !frozen) {
		zap_list = list_with(c, list);
		db_set("list", zap_list);
	} else
		watch(c, list);
	show_banner(v);
}

int ui_zap_list(void)
{
	return zap_list;
}

/* a step through the list, round at the ends */
static void step(struct view *v, int delta)
{
	static uint32_t last;
	uint32_t now = gfx_now();
	int quick = last && now - last < 400, n = db_count(zap_list), i;
	struct channel *from = step_to ? step_to : tv_current, *c;

	last = now | 1;
	number_drop(v);
	if (!n)
		return;
	i = from ? db_index(zap_list, from) : -1;
	c = db_nth(zap_list, i < 0 ? 0 : (i + delta + n) % n);
	if (quick && c && tv_current) {	/* a key held: a tuning for every repeat would lag behind, only the banner follows */
		step_to = c;
		digits_until = now + 350;
		show_banner(v);
		return;
	}
	watch(c, zap_list);
	show_banner(v);
}

static void back(struct view *v)
{
	watch(previous, zap_list);
	show_banner(v);
}

/* the number being typed, top right */
static void draw_number(struct view *v)
{
	struct gfx_surf *s = v->surf[1];
	struct channel *c = db_by_number(zap_list, v->i[4]);

	ui_number_box(s, v->i[4], c ? c->name : "—");
	ui_changed(v, s);
}

static void draw_volume_on(struct view *v, struct gfx_surf *s)
{
	char text[16];

	gfx_round(s, 0, 0, s->w, s->h, 16, col.panel, 0);
	ui_text(s, 24, 14, 200, GFX_SMALL, col.white, col.panel, T(muted ? "live.muted" : "live.volume"));
	ui_bar(s, 220, 26, 420, 16, muted ? 0 : volume * 10, col.accent, col.panel);
	snprintf(text, sizeof(text), "%d", volume);
	ui_text_right(s, s->w - 24, 14, 80, GFX_SMALL, col.white, col.panel, text);
	ui_changed(v, s);
}

static void draw_volume(struct view *v)
{
	draw_volume_on(v, v->surf[2]);
}

/* "no signal", "scrambled" or "no channels" in the middle of the picture */
static void message(struct view *v)
{
	struct gfx_surf *s = v->surf[3];
	const char *key = !tv_current ? (db_count(LIST_ALL) ? NULL : "live.no_channels") :
			  tv_no_signal() ? "live.no_signal" : tv_current->flags & CH_SCRAMBLED && !softcam_active() ? "live.scrambled" : NULL;
	static const char *shown;

	if (key && (key != shown || !v->layer[3]->visible)) {
		gfx_round(s, 0, 0, s->w, s->h, 20, col.panel, 0);
		ui_text_center(s, s->w / 2, 34, s->w - 40, GFX_NORMAL, col.white, col.panel, T(key));
		ui_changed(v, s);
		shown = key;
	}
	v->layer[3]->visible = key != NULL;
}

static void scan_asked(int b)
{
	if (b == 0)
		ui_open(&page_view, &pg_scan);
	else if (b < 0 && ui_dialog_closed_by() == K_MENU)	/* asked for the menu: do not swallow the first press */
		ui_open(&tiles_view, NULL);
}

static void live_open(struct view *v)
{
	int i, list = db_get("list", LIST_TV);
	struct channel *c = db_recall("ch");

	if (volume < 0)
		volume = db_get("volume", 60);
	ui_surf(v, (GFX_W - BANNER_W) / 2, GFX_H, BANNER_W, BANNER_H, 0);
	ui_surf(v, GFX_W - 560, 60, 500, 140, 0);
	ui_surf(v, (GFX_W - 760) / 2, 60, 760, 68, 0);
	ui_surf(v, (GFX_W - 900) / 2, 420, 900, 120, 0);
	ui_surf(v, 0, GFX_H - BAND_H - 60, BAND_W, BAND_H, 0);
	for (i = 0; i < 5; i++) {
		v->layer[i]->key = 1;
		if (i)
			v->layer[i]->visible = 0;
	}
	player_volume(volume, muted);
	if (!c)
		c = db_nth(LIST_ALL, 0);
	if (c) {
		watch(c, list);
		show_banner(v);
	}
}

static void live_tick(struct view *v, uint32_t now)
{
	if (banner_until && (int32_t)(now - banner_until) >= 0) {
		banner_until = 0;
		gfx_anim(&banner_y, GFX_H, 180, GFX_IN);
	} else if ((banner_until || (tv_current && tv_current->flags & CH_RADIO)) &&
		   (shown_serial != tv_event_serial() || shown_minute != ui_time() / 60)) {
		draw_banner(v);
	}
	if ((v->i[4] || step_to) && (int32_t)(now - digits_until) >= 0) {
		struct channel *c = step_to ? step_to : db_by_number(zap_list, v->i[4]);

		number_drop(v);
		if (c) {
			watch(c, zap_list);
			show_banner(v);
		}
	}
	if (shift_play >= 0 && !shift_running() && ui_top() == v) {
		play_from = shift_play;
		shift_play = -1;
		if (shift_path()[0]) {
			ui_open(&player_view, (void *)shift_path());
			return;
		}
	}
	if (shift_after && (int32_t)(now - shift_after) >= 0) {	/* quietly: without a disk there is no buffer */
		shift_after = 0;
		if (tv_current && !rec_active() && !shift_running() && !frozen)
			shift_start(tv_current);
	}
	if (volume_until && (int32_t)(now - volume_until) >= 0) {
		volume_until = 0;
		v->layer[2]->visible = muted;		/* mute stays on the screen */
	}
	message(v);
	subtitles(v);
	v->layer[0]->y = banner_y;
	/* subtitles at the bottom step above the banner */
	v->layer[4]->y = sub_y > GFX_H / 2 && sub_y + sub_h + 10 > banner_y ? banner_y - sub_h - 10 : sub_y;
}

static void say(const char *key)
{
	if (key)
		ui_toast(T(key));
}

int ui_busy(void)
{
	if (!rec_active())
		return 0;
	say("rec.busy");
	return 1;
}

/* records what the channel watched sends now, up to the end of the programme when it is known */
static void record_now(void)
{
	const struct si_event *e = tv_event(tv_current, 0);

	int spare = 60 * ui_margin(1);

	if (tv_current)
		say(rec_start(tv_current, e ? e->start + e->dur + spare : 0, spare, e ? e->title : NULL));
}

static void record_done(int b)
{
	struct view *v = ui_top();

	if (!b) {
		record_now();
		show_banner(v);
	}
}

static void stop_done(int b)
{
	if (!b)
		rec_stop();
}

static void ask_record(void)
{
	const struct si_event *e = tv_event(tv_current, 0);
	char text[320], a[8];

	if (!tv_current)
		return;
	if (tv_is_sealed(tv_current)) {		/* the PIN first */
		ui_zap(tv_current, zap_list);
		return;
	}
	if (rec_active()) {
		ui_dialog("rec.title", T("rec.stop_ask"), "rec.stop", "btn.cancel", stop_done);
		return;
	}
	if (e)
		snprintf(text, sizeof(text), T("rec.ask"), e->title, ui_clock(e->start + e->dur, a));
	else
		snprintf(text, sizeof(text), T("rec.ask_open"), tv_current->name);
	ui_dialog("rec.title", text, "btn.record", "btn.cancel", record_done);
}

static void plan_go(struct channel *c, const struct si_event *e, int remind);

static struct channel *planned;		/* what waits for the PIN */
static struct si_event planned_event;

static void plan_pin(int ok)
{
	if (!ok) {
		ui_toast(T("pin.bad"));
		return;
	}
	if (planned_event.start <= ui_time())	/* recorded at once: it is watched as well */
		unlocked = planned;
	plan_go(planned, &planned_event, 0);
}

/* a programme of a channel: record it, or (remind) switch to it when it begins.  A recording of a locked channel
   is planned only with the PIN: the timer then needs none */
static void plan(struct channel *c, const struct si_event *e, int remind)
{
	time_t now = ui_time();

	if (!c || !e) {
		say("epg.none");
		return;
	}
	if (e->start + (time_t)e->dur <= now) {
		say("epg.past");
		return;
	}
	if (!remind && c->flags & CH_LOCKED && (e->start > now || c != tv_current || tv_is_sealed(c))) {
		planned = c;
		planned_event = *e;
		ui_pin(plan_pin);
		return;
	}
	plan_go(c, e, remind);
}

static void plan_go(struct channel *c, const struct si_event *e, int remind)
{
	struct timer t = { 0 };
	time_t now = ui_time();

	if (e->start <= now) {		/* it has begun: record at once */
		if (remind)
			ui_zap(c, zap_list);
		else if (rec_active())
			say("rec.busy");
		else {
			ui_zap(c, zap_list);
			record_now();
		}
		return;
	}
	t.sat = c->tp.sat, t.onid = c->onid, t.tsid = c->tsid, t.sid = c->sid;
	t.action = remind ? TM_SWITCH : TM_RECORD;
	t.before = remind ? 1 : ui_margin(0);
	t.after = remind ? 0 : ui_margin(1);
	t.start = e->start - 60 * t.before;
	t.end = e->start + e->dur + 60 * t.after;
	snprintf(t.title, sizeof(t.title), "%.63s", e->title);
	{
		const char *err = timer_add(&t);

		say(err ? err : remind ? "epg.reminder" : "timer.saved");
	}
}

static int standby_tuned;	/* a timer has the tuner while the receiver is in standby */
static void wake(struct channel *c);

static void timer_zap(struct channel *c, int record)
{
	if (!record && !ui_in_standby()) {	/* a reminder: as if chosen by hand, a locked channel with the PIN */
		ui_zap(c, zap_list);
		return;
	}
	if (!record) {			/* in standby: the receiver is switched on for it */
		wake(c);
		return;
	}
	/* a locked channel: recorded, but neither picture nor sound until somebody gives the PIN */
	if (c->flags & CH_LOCKED && c != unlocked && (c != tv_current || tv_is_sealed(c))) {
		if (!ui_in_standby()) {
			ui_home();
			shift_reset();
			shift_after = 0;
			ui_toast(T("rec.locked"));
		} else {
			standby_tuned = 1;
		}
		tv_stop();
		tv_seal(c);
		tv_zap(c);
		return;
	}
	if (ui_in_standby()) {		/* it stays there: tuned for the recording, nothing is played */
		tv_zap(c);
		tv_hold(1);
		standby_tuned = 1;
		return;
	}
	ui_zap(c, zap_list);
}

static struct timer soon;	/* the one the question is about */
static uint32_t soon_at;

static void soon_done(int b)
{
	if (b != 1)
		return;
	timer_skip(&soon);
	ui_toast(T("timer.skipped"));
}

/* a minute before a timer takes the picture away it is said, and can be left out */
static void soon_tick(void)
{
	struct timer *t;
	struct channel *c;
	char text[256];

	if (ui_dialog_shows("timer.soon")) {
		if (gfx_now() - soon_at > 20000) {	/* no answer: it stays */
			while (ui_is_toast(ui_top()))
				ui_close();
			ui_close();
		}
		return;
	}
	if (ui_in_standby() || ui_is_popup(ui_top()) || !(t = timer_soon(60)))
		return;
	c = timer_channel(t);
	if (c == tv_current && !ui_over_film())
		return;
	t->warned = 1;
	soon = *t;
	soon_at = gfx_now();
	snprintf(text, sizeof(text), "%s\n%s%s%s", T(t->action == TM_SWITCH ? "timer.soon_switch" : "timer.soon_record"), c->name,
		 t->title[0] ? " – " : "", t->title);
	ui_dialog("timer.soon", text, "btn.ok", "btn.skip", soon_done);
}

void ui_record_tick(void)
{
	static int was;
	const char *news;

	if (ui_timeshift() && !ui_in_standby())	/* so that pause and the buffer do not wait for the disk */
		disk_prepare();
	soon_tick();
	news = rec_tick(timer_zap);

	say(news);
	if (standby_tuned && !rec_active()) {
		standby_tuned = 0;
		if (ui_in_standby())
			tv_standby();
	}
	if (rec_active() != was) {
		was = rec_active();
		shown_minute = 0;		/* the REC mark of the banner: drawn again */
	}
}

static void show_list(int list)
{
	ui_open(&page_view, ui_list_page(list));
}

/* TV <-> radio: the channel last watched of the other kind, else its first */
static void tv_radio(struct view *v)
{
	int list = LIST_KIND(zap_list) == LIST_RADIO ? LIST_TV : LIST_RADIO;
	struct channel *c = previous && db_index(list, previous) >= 0 ? previous : db_nth(list, 0);

	if (c) {
		watch(c, list);
		show_banner(v);
	} else {
		ui_toast(T("chan.empty"));
	}
}

/* left, right, volume and mute: what they mean for the sound, wherever a picture plays */
static void volume_press(int key)
{
	if (key == K_MUTE) {
		muted = !muted;
	} else {
		volume += key == K_RIGHT || key == K_VOLUP ? 5 : -5;
		volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
		muted = 0;
		db_set("volume", volume);
	}
	player_volume(volume, muted);
}

/* the same bar for another screen with a picture: its surface n, hidden until a sound key */
void ui_volume_bar_add(struct view *v, int n)
{
	if (volume < 0)
		volume = db_get("volume", 60);
	ui_surf(v, (GFX_W - 760) / 2, 60, 760, 68, 0);
	v->layer[n]->key = 1;
	v->layer[n]->visible = muted;
	if (muted)
		draw_volume_on(v, v->surf[n]);
}

/* a sound key on such a screen (key 0: the time of the bar is over, mute stays on the screen) */
void ui_volume_bar_key(struct view *v, int n, int key)
{
	if (key) {
		volume_press(key);
		draw_volume_on(v, v->surf[n]);
	}
	v->layer[n]->visible = key || muted;
}

void ui_volume_key(int key)
{
	char text[64];

	volume_press(key);
	if (muted)
		snprintf(text, sizeof(text), "%s", T("live.muted"));
	else
		snprintf(text, sizeof(text), "%s %d%%", T("live.volume"), volume);
	ui_toast(text);
}

int ui_has_teletext(void)
{
	return tv_current && tv_current->es.txt_pid;
}

static int live_key(struct view *v, int key)
{
	if (key >= K_0 && key <= K_9) {
		int d = key - K_0;

		if (step_to)
			number_drop(v);
		if (!d && !v->i[4]) {		/* 0: the previous channel */
			back(v);
			return 1;
		}
		v->i[4] = v->i[4] * 10 + d;
		if (v->i[4] > 9999)
			v->i[4] = d;
		/* no channel, and no digit more that could make one: not worth looking at for long */
		digits_until = gfx_now() + (v->i[4] > 999 && !db_by_number(zap_list, v->i[4]) ? 700 : 2000);
		v->layer[1]->visible = 1;
		draw_number(v);
		return 1;
	}
	/* anything else than OK gives the number up (the steps go on from it) */
	if (key != K_OK && key != K_UP && key != K_CHUP && key != K_DOWN && key != K_CHDN) {
		int stepping = step_to != NULL;

		number_drop(v);
		if (stepping)
			draw_banner(v);		/* back to the channel that is on */
	}
	switch (key) {
	case K_UP: case K_CHUP: step(v, 1); break;
	case K_DOWN: case K_CHDN: step(v, -1); break;
	case K_PREV: back(v); break;
	case K_LEFT: case K_RIGHT: case K_VOLUP: case K_VOLDN: case K_MUTE:
		volume_press(key);
		v->layer[2]->visible = 1;
		volume_until = gfx_now() + 2000;
		draw_volume(v);
		break;
	case K_OK:
		if (v->i[4] || step_to) {
			digits_until = gfx_now();
			break;
		}
		if (tv_is_sealed(tv_current)) {		/* tuned by a timer, not shown: the PIN */
			ui_zap(tv_current, zap_list);
			break;
		}
		/* fall through */
	case K_LIST: show_list(zap_list); break;
	case K_MENU: ui_open(&tiles_view, NULL); break;
	case K_EPG: ui_open(&epg_view, NULL); break;
	case K_INFO:
		/* the banner is there already (a radio's stays, without a time) */
		if (tv_current && (banner_until || (tv_current->flags & CH_RADIO && banner_y < GFX_H)))
			ui_detail(tv_current, tv_event(tv_current, 0), zap_list);
		else
			show_banner(v);
		break;
	case K_EXIT: banner_until = 1; break;
	case K_RED:
		if (ui_has_teletext())
			ui_open(&teletext_view, NULL);
		else if (tv_current)
			say("ttx.none");
		break;
	case K_GREEN:
		if (tv_current && tv_current->es.naudio)
			ui_open(&page_view, &pg_audio);
		else if (tv_current)
			say("track.none");
		break;
	case K_YELLOW: ui_open(&page_view, &pg_subtitles); break;
	case K_BLUE: ui_find_channel(zap_list); break;
	case K_RECORD: ask_record(); break;
	case K_STOP:
		if (frozen) {		/* back to live: what was missed is gone */
			frozen = 0;
			tv_hold(0);
			tv_replay();
			break;
		}
		if (rec_active())
			ask_record();
		break;
	case K_TVRADIO: tv_radio(v); break;
	case K_FAV: ui_open(&page_view, &pg_favorites); break;
	case K_SAT: ui_open(&page_view, &pg_satellites); break;
	case K_PAUSE:
		if (frozen)		/* the second time: on from there, as in the player */
			shift_watch(frozen_at);
		else
			shift_pause();
		break;
	case K_REW:
		if (frozen)
			shift_watch(frozen_at > SHIFT_BACK_MS ? frozen_at - SHIFT_BACK_MS : 0);
		else if (shift_running())
			shift_watch(shift_length() > SHIFT_BACK_MS ? shift_length() - SHIFT_BACK_MS : 0);
		else
			ui_toast(T("shift.none"));
		break;
	case K_PLAY:
		if (frozen)
			shift_watch(frozen_at);
		else
			ui_toast(T("live.is_live"));
		break;
	case K_FF: ui_toast(T("live.is_live")); break;
	default: return 0;
	}
	return 1;
}

static void live_closed(struct view *v)
{
	v->layer[0]->visible = 1;
	subtitles_stale = 1;
	v->layer[2]->visible = muted;
	if (muted)
		draw_volume(v);
	if (tv_current && db_index(zap_list, tv_current) < 0) {	/* taken out of the favourites, or off its satellite's list */
		zap_list = list_with(tv_current, zap_list);
		db_set("list", zap_list);
	}
	show_banner(v);
	if (frozen && !tv_held()) {	/* paused, then the tuner was used for something else: it is live again */
		frozen = 0;
		shift_after = ui_timeshift() ? gfx_now() + SHIFT_AFTER_MS : 0;
	}
	if (ui_timeshift() && !shift_running() && !frozen && shift_play < 0)
		shift_after = gfx_now() + SHIFT_AFTER_MS;
	if (!tv_current) {	/* the list was made while another screen was on */
		struct channel *c = db_recall("ch");

		if (!c)
			c = db_nth(LIST_TV, 0) ? db_nth(LIST_TV, 0) : db_nth(LIST_ALL, 0);
		/* (a locked one is not: the PIN would be asked each time a screen closes, also the PIN's own) */
		if (c && !(c->flags & CH_LOCKED))
			watch(c, LIST_TV), show_banner(v);
	}
}

/* the first start: nothing to watch yet */
void ui_first_run(void)
{
	display_power(1);	/* should the application have gone while in standby */
	fprintf(stderr, "application: %d channels\n", db_count(LIST_ALL));
	if (!db_count(LIST_ALL))
		ui_dialog("inst.scan", T("live.scan_ask"), "btn.search", "btn.cancel", scan_asked);
}

/* the overlays of the picture must not show through the window another screen leaves open for it */
static void live_covered(struct view *v)
{
	int i;

	number_drop(v);
	for (i = 0; i < v->nsurf; i++)
		v->layer[i]->visible = 0;
}

const struct view_type live_view = { live_open, live_key, live_tick, live_closed, live_covered };

/* ---- main menu: tiles beside the picture --------------------------------------------------------------------- */
#define TILE_W 380
#define TILE_H 252		/* two rows with the gap end with the picture of the menu (y 600); the third is below */
static const struct { const char *title, *sub; const struct page *page; } tiles[6] = {
	{ "menu.tv", "menu.tv_sub", &pg_tv }, { "menu.radio", "menu.radio_sub", &pg_radio },
	{ "menu.media", "menu.media_sub", &pg_media }, { "menu.apps", "menu.apps_sub", &pg_apps },
	{ "menu.install", "menu.install_sub", &pg_install }, { "menu.settings", "menu.settings_sub", &pg_settings },
};
static int tiles_x;

static void draw_tiles(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	int i;

	gfx_fill(s, 0, 0, s->w, s->h, col.bg);
	for (i = 0; i < 6; i++) {
		int x = (i & 1) * (TILE_W + 40), y = (i / 2) * (TILE_H + 36);
		uint8_t c = i == v->i[0] ? col.accent : col.panel_hi;

		gfx_round(s, x, y, TILE_W, TILE_H, 20, c, col.bg);
		ui_text(s, x + 40, y + 50, TILE_W - 70, GFX_TITLE, col.white, c, T(tiles[i].title));
		ui_wrap(s, x + 40, y + 130, TILE_W - 70, 2, GFX_SMALL, i == v->i[0] ? col.accent_hi : col.grey, c,
			T(tiles[i].sub));
	}
	ui_changed(v, s);
}

static void tiles_window(void)
{
	gfx_video_window(900, 60, 960, 540);	/* (widgets.c: why this size) */
}

static void tiles_build(struct view *v)
{
	gfx_layer_fill(col.bg, 0, 0, 900, GFX_H);
	gfx_layer_fill(col.bg, 1860, 0, 60, GFX_H);
	gfx_layer_fill(col.bg, 900, 0, 960, 60);
	gfx_layer_fill(col.bg, 900, 600, 960, GFX_H - 600);
	ui_surf(v, 60, 60, 2 * TILE_W + 40, 3 * TILE_H + 72, 0);	/* top row level with the picture; the second ends with its bottom */
	draw_tiles(v);
}

static void tiles_open(struct view *v)
{
	tiles_build(v);
	tiles_window();
	tiles_x = -200;
	gfx_anim(&tiles_x, 60, 220, GFX_OUT);
}

static void tiles_tick(struct view *v, uint32_t now)
{
	(void)now;
	v->layer[0]->x = tiles_x;
}

static int tiles_key(struct view *v, int key)
{
	int i = v->i[0];

	if (key == K_LEFT || key == K_RIGHT)
		i ^= 1;
	else if (key == K_UP)
		i = (i + 4) % 6;
	else if (key == K_DOWN)
		i = (i + 2) % 6;
	else if (key >= K_1 && key <= K_6)
		i = key - K_1;
	else if (key == K_OK) {
		ui_open(&page_view, tiles[i].page);
		return 1;
	} else if (key == K_MENU) {	/* back to the picture, whichever it is */
		ui_close();
		return 1;
	} else
		return 0;
	v->i[0] = i;
	draw_tiles(v);
	return 1;
}

static void tiles_closed(struct view *v)
{
	tiles_window();
	if (!v->nsurf)		/* given back while a page covered the screen */
		tiles_build(v);
	else
		draw_tiles(v);
	tiles_x = -200;
	gfx_anim(&tiles_x, 60, 180, GFX_OUT);
}

const struct view_type tiles_view = { tiles_open, tiles_key, tiles_tick, tiles_closed };

/* ---- programme guide ----------------------------------------------------------------------------------------- */
#define EPG_ROWS 5
#define EPG_NAME 300
#define EPG_SPAN 7200		/* seconds across */
#define EPG_ROW_H 72
#define EPG_W 1800

/* i[0]: channel of the list; i[2]: first channel shown.  The cursor is a time: the programme of the row that covers it. */
static time_t epg_from, epg_cur;
static struct channel *detail_channel;
static struct si_event detail_event;
static int detail_known, detail_list;	/* the list it was opened from: "watch" goes on in it */

static struct channel *epg_channel(int i)
{
	return db_nth(zap_list, i);
}

static int epg_selected(int row, struct si_event *e)
{
	const struct channel *c = epg_channel(row);

	return c && epg_at(c->tsid, c->sid, epg_cur, e) && e->start < epg_from + EPG_SPAN;
}

void ui_detail(struct channel *c, const struct si_event *e, int list)
{
	detail_list = list;
	detail_channel = c;
	detail_known = e != NULL;
	if (e)
		detail_event = *e;
	ui_open(&detail_view, NULL);
}

/* "today", "tomorrow" or the day of the week, with the date */
static const char *day_name(time_t t, char *buf, size_t size)
{
	time_t now = ui_time(), next = now + 86400;
	struct tm d, a, b;
	char key[8];

	localtime_r(&t, &d);
	localtime_r(&now, &a);
	localtime_r(&next, &b);
	snprintf(key, sizeof(key), "day.%d", d.tm_wday);
	snprintf(buf, size, "%s, %02d.%02d", T(d.tm_yday == a.tm_yday ? "epg.today" :
		 d.tm_yday == b.tm_yday ? "epg.tomorrow" : key), d.tm_mday, d.tm_mon + 1);
	return buf;
}

static void draw_epg(struct view *v)
{
	struct gfx_surf *info = v->surf[0], *g = v->surf[1];
	struct channel *c = epg_channel(v->i[0]);
	static struct si_event e, ev;
	int have = epg_selected(v->i[0], &e);
	char a[8], b[8], text[200], day[48];
	int px = EPG_W - EPG_NAME, row, count = db_count(zap_list);
	time_t t;

	gfx_fill(info, 0, 0, info->w, info->h, col.bg);
	if (c) {
		ui_text(info, 0, 0, info->w, GFX_TITLE, col.white, col.bg, have ? e.title : c->name);
		if (have) {
			snprintf(text, sizeof(text), "%s  ·  %s–%s  ·  %u min", c->name, ui_clock(e.start, a),
				 ui_clock(e.start + e.dur, b), (unsigned)(e.dur / 60));
			ui_text(info, 0, 74, info->w, GFX_SMALL, col.accent_hi, col.bg, text);
			ui_wrap(info, 0, 124, info->w, 9, GFX_NORMAL, col.grey, col.bg, e.text);
		} else {
			ui_text(info, 0, 124, info->w, GFX_NORMAL, col.grey, col.bg, T("epg.none"));
		}
	} else {
		ui_text(info, 0, 124, info->w, GFX_NORMAL, col.grey, col.bg, T("chan.empty"));
	}
	ui_changed(v, info);

	gfx_fill(g, 0, 0, g->w, g->h, col.bg);
	ui_text(g, 0, 0, EPG_NAME - 10, GFX_SMALL, col.grey, col.bg, day_name(epg_from, day, sizeof(day)));
	for (t = epg_from; t < epg_from + EPG_SPAN; t += 1800)
		ui_text(g, EPG_NAME + (int)(t - epg_from) * px / EPG_SPAN + 8, 0, 120, GFX_SMALL, col.grey, col.bg,
			ui_clock(t, a));
	for (row = 0; row < EPG_ROWS && v->i[2] + row < count; row++) {
		int i = v->i[2] + row, y = 48 + row * EPG_ROW_H, on = 0;
		struct channel *ch = epg_channel(i);

		snprintf(text, sizeof(text), "%d  %s", db_number(zap_list, ch), ch->name);
		ui_text(g, 0, y + 16, EPG_NAME - 12, GFX_SMALL, i == v->i[0] ? col.white : col.grey, col.bg, text);
		for (t = epg_from; t < epg_from + EPG_SPAN && epg_at(ch->tsid, ch->sid, t, &ev) &&
		     ev.start < epg_from + EPG_SPAN; t = ev.start + ev.dur) {
			int x0 = (int)(ev.start - epg_from), x1 = x0 + (int)ev.dur, w;
			uint8_t bg = i == v->i[0] && have && ev.start == e.start ? col.accent : col.panel_hi;

			on |= bg == col.accent;
			x0 = x0 < 0 ? 0 : x0;
			x1 = x1 > EPG_SPAN ? EPG_SPAN : x1;
			w = (x1 - x0) * px / EPG_SPAN - 4;
			if (w <= 0)
				continue;
			gfx_round(g, EPG_NAME + x0 * px / EPG_SPAN, y, w, EPG_ROW_H - 6, 8, bg, col.bg);
			if (w > 60)
				gfx_text(g, EPG_NAME + x0 * px / EPG_SPAN + 14, y + 16, w - 20, GFX_SMALL, col.white,
					 bg, ev.title);
		}
		if (i == v->i[0] && !on)	/* the cursor where nothing is known */
			gfx_fill(g, EPG_NAME, y, 6, EPG_ROW_H - 6, col.accent);
	}
	/* now */
	t = ui_time() - epg_from;
	if (t >= 0 && t < EPG_SPAN)
		gfx_fill(g, EPG_NAME + (int)t * px / EPG_SPAN, 40, 3, EPG_ROWS * EPG_ROW_H, col.yellow);
	{
		static const char *const hint[4] = { "hint.day", "hint.record", "hint.remind", "hint.find" };

		ui_hints(g, 0, g->h - 44, g->w, col.bg, hint);
	}
	ui_changed(v, g);
	shown_serial = epg_serial();
	shown_minute = ui_time() / 60;
}

#define EPG_VX 900
#define EPG_VY 50
#define EPG_VW 960
#define EPG_VH 540
#define EPG_TOP 600		/* the grid begins under the picture */

/* the window of two hours that shows the cursor */
static void epg_scroll(void)
{
	if (epg_cur < epg_from || epg_cur >= epg_from + EPG_SPAN - 900)
		epg_from = (epg_cur / 1800 - (epg_cur > ui_time() + 1800)) * 1800;
}

static void epg_open(struct view *v)
{
	int i = tv_current ? db_index(zap_list, tv_current) : 0;

	gfx_layer_fill(col.bg, 0, 0, EPG_VX, EPG_TOP);
	gfx_layer_fill(col.bg, EPG_VX + EPG_VW, 0, GFX_W - EPG_VX - EPG_VW, EPG_TOP);
	gfx_layer_fill(col.bg, EPG_VX, 0, EPG_VW, EPG_VY);
	gfx_layer_fill(col.bg, EPG_VX, EPG_VY + EPG_VH, EPG_VW, EPG_TOP - EPG_VY - EPG_VH);
	gfx_layer_fill(col.bg, 0, EPG_TOP, GFX_W, GFX_H - EPG_TOP);
	ui_surf(v, 60, 50, 800, 540, 0);
	ui_surf(v, 60, EPG_TOP + 5, EPG_W, 470, 0);
	v->i[0] = i < 0 ? 0 : i;
	v->i[2] = v->i[0] - v->i[0] % EPG_ROWS;
	epg_cur = ui_time();
	epg_from = (epg_cur / 1800) * 1800;
	draw_epg(v);
	gfx_video_window(EPG_VX, EPG_VY, EPG_VW, EPG_VH);
}

static void epg_tick(struct view *v, uint32_t now)
{
	if (now - v->t > 1000 && (shown_serial != epg_serial() || shown_minute != ui_time() / 60)) {
		v->t = now;
		draw_epg(v);
	}
}

static void epg_found(const char *text)
{
	if (*text)
		ui_search_events(text);
}

static int epg_key(struct view *v, int key)
{
	static struct si_event e;
	int c = v->i[0], count = db_count(zap_list);
	struct channel *ch = epg_channel(c);
	time_t now = ui_time(), last = now + 7 * 86400;
	int have = epg_selected(c, &e);

	switch (key) {
	case K_LEFT:
		if (ch && epg_before(ch->tsid, ch->sid, have ? e.start : epg_cur, &e) && e.start + (time_t)e.dur > now)
			epg_cur = e.start;
		else
			epg_cur -= 1800;
		break;
	case K_RIGHT:		/* not past the last programme known */
		if (!have)
			epg_cur += 1800;
		else if (ch && epg_at(ch->tsid, ch->sid, e.start + e.dur, &e))
			epg_cur = e.start;
		break;
	case K_RED: case K_NEXT: epg_cur += 86400; break;
	case K_PREV: epg_cur -= 86400; break;
	case K_UP: case K_DOWN: case K_CHUP: case K_CHDN:
		c += key == K_UP ? -1 : key == K_DOWN ? 1 : key == K_CHUP ? -EPG_ROWS : EPG_ROWS;
		c = c >= count ? count - 1 : c;
		v->i[0] = c < 0 ? 0 : c;
		if (key == K_CHUP || key == K_CHDN) {	/* a page: the cursor keeps its row */
			int top = v->i[2] + (key == K_CHUP ? -EPG_ROWS : EPG_ROWS);

			top = top > count - EPG_ROWS ? count - EPG_ROWS : top;
			v->i[2] = top < 0 ? 0 : top;
		}
		break;
	case K_EPG:		/* the key that opened it closes it */
		ui_close();
		return 1;
	case K_OK:
		if (ch)
			ui_zap(ch, zap_list);
		return 1;
	case K_INFO:
		if (ch && have)
			ui_detail(ch, &e, zap_list);
		else
			say("epg.none");
		return 1;
	case K_GREEN: case K_RECORD: plan(ch, have ? &e : NULL, 0); return 1;
	case K_YELLOW: plan(ch, have ? &e : NULL, 1); return 1;
	case K_BLUE: ui_keyboard("epg.search", "", 0, epg_found); return 1;
	default: return 0;
	}
	epg_cur = epg_cur < now ? now : epg_cur > last ? last : epg_cur;
	epg_scroll();
	if (v->i[0] < v->i[2])
		v->i[2] = v->i[0];
	if (v->i[0] >= v->i[2] + EPG_ROWS)
		v->i[2] = v->i[0] - EPG_ROWS + 1;
	draw_epg(v);
	return 1;
}

static void epg_closed(struct view *v)
{
	gfx_video_window(EPG_VX, EPG_VY, EPG_VW, EPG_VH);
	draw_epg(v);
}

const struct view_type epg_view = { epg_open, epg_key, epg_tick, epg_closed };

/* ---- programme details (ui_detail) ----------------------------------------------------------------------------- */
static void draw_detail(struct view *v)
{
	static const char *const button[3] = { "btn.watch", "btn.record", "btn.remind" };
	struct gfx_surf *s = v->surf[0];
	int i;

	for (i = 0; i < 3; i++) {
		uint8_t c = i == v->i[0] ? col.accent : col.track;

		gfx_round(s, 60 + i * 300, s->h - 110, 260, 70, 12, c, col.panel);
		ui_text_center(s, 190 + i * 300, s->h - 98, 240, GFX_NORMAL, col.white, c, T(button[i]));
	}
	ui_changed(v, s);
}

/* i[1]: the first line shown; i[2]: lines there are; i[3]: lines that fit; i[4]: the whole text has come */
static char detail_text[2048];

static void detail_lines(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	int y = 200 + v->i[5], lh = gfx_line_height(GFX_NORMAL), more;

	v->i[3] = (s->h - 120 - y) / lh;
	gfx_fill(s, 60, y, 1280, v->i[3] * lh, col.panel);
	v->i[2] = ui_wrap_part(s, 60, y, 1280, v->i[1], v->i[3], GFX_NORMAL, col.white, col.panel,
			       v->i[4] ? detail_text : detail_event.text);
	more = v->i[2] > v->i[3];
	gfx_fill(s, 1180, s->h - 100, 160, lh, col.panel);
	if (more) {
		ui_text(s, 1220, s->h - 98, 50, GFX_NORMAL, v->i[1] ? col.white : col.track, col.panel, "▲");
		ui_text(s, 1280, s->h - 98, 50, GFX_NORMAL, v->i[1] + v->i[3] < v->i[2] ? col.white : col.track, col.panel, "▼");
	}
	ui_changed(v, s);
}

static void detail_tick(struct view *v, uint32_t now)
{
	(void)now;
	if (!v->i[4] && detail_known && tv_full_text_got() && strlen(detail_text) > strlen(detail_event.text)) {
		v->i[4] = 1;
		detail_lines(v);
	}
}

static void detail_dropped(struct view *v)
{
	(void)v;
	tv_full_text(NULL, 0, NULL, 0);
}

static void detail_open(struct view *v)
{
	struct channel *c = detail_channel;
	const struct si_event *e = detail_known ? &detail_event : NULL;
	struct gfx_surf *s = ui_surf(v, 260, 180, 1400, 720, 0);
	char a[8], b[8], day[48], text[200];
	int down;

	v->layer[0]->key = 1;
	gfx_round(s, 0, 0, s->w, s->h, 24, col.panel, 0);
	/* a title of two lines moves the rest down */
	down = ui_wrap(s, 60, 40, 1280, 2, GFX_TITLE, col.white, col.panel, e ? e->title : c ? c->name : "") - 40 -
	       gfx_line_height(GFX_TITLE);
	down = down < 0 ? 0 : down;
	if (e && c) {
		snprintf(text, sizeof(text), "%s  ·  %s  ·  %s–%s", c->name, day_name(e->start, day, sizeof(day)),
			 ui_clock(e->start, a), ui_clock(e->start + e->dur, b));
		ui_text(s, 60, 120 + down, 1280, GFX_NORMAL, col.accent_hi, col.panel, text);
		v->i[5] = down;
		detail_lines(v);
		tv_full_text(c, e->start, detail_text, sizeof(detail_text));
	} else {
		ui_text(s, 60, 200 + down, 1280, GFX_NORMAL, col.grey, col.panel, T("epg.none"));
	}
	draw_detail(v);
}

static int detail_key(struct view *v, int key)
{
	if (key == K_LEFT || key == K_RIGHT) {
		v->i[0] = (v->i[0] + (key == K_RIGHT ? 1 : 2)) % 3;
		draw_detail(v);
	} else if ((key == K_UP || key == K_DOWN) && v->i[2] > v->i[3]) {
		int last = v->i[2] - v->i[3], to = v->i[1] + (key == K_DOWN ? 1 : -1) * (v->i[3] > 2 ? v->i[3] - 1 : 1);

		v->i[1] = to < 0 ? 0 : to > last ? last : to;
		detail_lines(v);
	} else if (key == K_OK) {
		if (v->i[0])
			plan(detail_channel, detail_known ? &detail_event : NULL, v->i[0] == 2);
		else
			ui_zap(detail_channel, detail_list);
	} else if (key == K_INFO) {
		ui_close();
	} else {
		return 0;
	}
	return 1;
}

const struct view_type detail_view = { detail_open, detail_key, detail_tick, NULL, NULL, detail_dropped };

/* ---- teletext ------------------------------------------------------------------------------------------------ */
static struct ttx_cell ttx_cells[TTX_ROWS][TTX_COLS];
static int ttx_links[4], ttx_page = 100, ttx_typed, ttx_digits, ttx_reveal;
static uint32_t ttx_shown, ttx_clock, ttx_of;	/* ttx_of: the channel ttx_page is of */

static void ttx_colours(uint8_t c[8])
{
	static const uint32_t rgb[8] = { 0x000000, 0xFF3030, 0x30E030, 0xF0E030, 0x3060FF, 0xE040E0, 0x30E0E0, 0xF0F0F0 };
	int i;

	for (i = 0; i < 8; i++)
		c[i] = gfx_color(0xFF000000u | rgb[i]);
}

static void ttx_cell_draw(struct gfx_surf *s, int x, int y, const struct ttx_cell *cell, uint8_t fg, uint8_t bg)
{
	int flags = (cell->flags & TTX_DOUBLE ? GFX_CELL_DOUBLE : 0) | (cell->flags & TTX_MOSAIC ? GFX_CELL_MOSAIC : 0) |
		    (cell->flags & TTX_SEPARATED ? GFX_CELL_SEPARATED : 0);

	if (cell->flags & TTX_COVERED)
		return;
	if (cell->flags & TTX_CONCEALED && !ttx_reveal)
		gfx_cell(s, x, y, ' ', fg, bg, flags & GFX_CELL_DOUBLE);
	else
		gfx_cell(s, x, y, cell->ch, fg, bg, flags);
}

static void draw_ttx(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	uint8_t first, black = v->i[1] ? col.panel : col.black;
	uint16_t map[32];
	uint32_t argb[32];
	int x, y;

	ttx_shown = ttx_version(ttx_page);
	ttx_clock = ttx_clock_version();
	gfx_mono_alphabet(ttx_format(ttx_page, ttx_cells, ttx_links));
	if (ttx_digits) {		/* the number being typed */
		int n = ttx_typed;

		for (x = 3; x >= 1; x--) {
			if (x > ttx_digits) {
				ttx_cells[0][x].ch = '-';
			} else {
				ttx_cells[0][x].ch = '0' + n % 10;
				n /= 10;
			}
		}
	}
	ttx_palette(ttx_page, map);
	for (x = 0; x < 32; x++)	/* 8: transparent */
		argb[x] = x == 8 ? 0 : 0xFF000000u | (map[x] & 0x00F) * 0x110000 | (map[x] & 0x0F0) * 0x110 |
					(map[x] >> 8) * 0x11;
	first = gfx_ttx_colours(argb);
	for (y = 0; y < TTX_ROWS; y++)
		for (x = 0; x < TTX_COLS; x++) {
			const struct ttx_cell *cell = &ttx_cells[y][x];

			ttx_cell_draw(s, x * GFX_CELL_W, y * GFX_CELL_H, cell, first + cell->fg,
				      cell->bg && cell->bg != 8 ? first + cell->bg : black);
		}
	if (!ttx_shown) {
		const char *msg = T(tv_current && tv_current->es.txt_pid ? "ttx.wait" : "ttx.none");

		ui_text_center(s, s->w / 2, 10 * GFX_CELL_H, s->w, GFX_NORMAL, col.white, black, msg);
	}
	ui_changed(v, s);
}

static void ttx_open(struct view *v)
{
	gfx_layer_fill(col.black, 0, 0, GFX_W, GFX_H);
	ui_surf(v, (GFX_W - TTX_COLS * GFX_CELL_W) / 2, (GFX_H - TTX_ROWS * GFX_CELL_H) / 2, TTX_COLS * GFX_CELL_W,
		TTX_ROWS * GFX_CELL_H, 0);
	ttx_digits = ttx_reveal = 0;
	if (tv_current && ttx_of != ((uint32_t)tv_current->tsid << 16 | tv_current->sid)) {	/* another channel: from its first page */
		ttx_of = (uint32_t)tv_current->tsid << 16 | tv_current->sid;
		ttx_page = 100;
	}
	draw_ttx(v);
}

static void ttx_tick(struct view *v, uint32_t now)
{
	if (now - v->t < 200)
		return;
	v->t = now;
	if (ttx_version(ttx_page) != ttx_shown || ttx_clock_version() != ttx_clock)
		draw_ttx(v);
}

/* i[1]: transparent */
static int ttx_key(struct view *v, int key)
{
	if (key == K_VOLUP || key == K_VOLDN || key == K_MUTE)
		return 0;		/* as on every screen */
	if (key < K_0 || key > K_9)
		ttx_digits = 0;		/* a number half typed is given up */
	if (key >= K_0 && key <= K_9) {
		if (!ttx_digits && (key == K_0 || key == K_9))
			return 1;		/* pages are 100..899 */
		ttx_typed = ttx_digits ? ttx_typed * 10 + key - K_0 : key - K_0;
		if (++ttx_digits == 3) {
			ttx_page = ttx_typed;
			ttx_digits = 0;
		}
	} else if (key >= K_RED && key <= K_BLUE) {
		if (!ttx_links[key - K_RED])
			return 1;
		ttx_page = ttx_links[key - K_RED];
	} else if (key == K_UP || key == K_RIGHT || key == K_CHUP) {
		ttx_page = ttx_step(ttx_page, 1);
	} else if (key == K_DOWN || key == K_LEFT || key == K_CHDN) {
		ttx_page = ttx_step(ttx_page, -1);
	} else if (key == K_OK) {
		v->i[1] = !v->i[1];
		gfx_layer_at(v->mark)->visible = !v->i[1];
	} else if (key == K_INFO) {
		ttx_reveal = !ttx_reveal;
	} else if (key != K_EXIT && key != K_MENU) {
		return 1;
	} else {
		return 0;
	}
	draw_ttx(v);
	return 1;
}

const struct view_type teletext_view = { ttx_open, ttx_key, ttx_tick, NULL };

/* ---- teletext subtitles: the boxed rows of their page, over the picture --------------------------------------- */
static int sub_number(void)
{
	const struct channel *c = tv_current;

	int i = c ? tv_sub(c) : 0;

	return i && c->es.subs[i - 1].kind == 1 ? c->es.subs[i - 1].page : 0;
}

/* surface 4 of the live view is the band for both kinds of subtitles */
/* an OSD colour for a subtitle colour: rounded, so that the palette cannot fill up with shades */
static uint8_t sub_colour(uint32_t argb)
{
	uint32_t a = argb >> 24, c = 0;
	int k;

	if (a < 0x40)
		return 0;
	for (k = 0; k < 24; k += 8)
		c |= (((argb >> k & 255) + 42) / 85 * 85) << k;
	return gfx_color((a < 0xC0 ? 0x80000000u : 0xFF000000u) | c);
}

static void dvb_subtitles(struct view *v)
{
	static uint32_t shown;
	static uint16_t from[BAND_W];
	struct sub_region r[SUB_REGIONS];
	struct gfx_surf *s = v->surf[4];
	int n, i, x, y, dw, dh, top = GFX_H, bottom = 0, last;

	if (shown == tv_subtitle_serial() && !subtitles_stale)
		return;
	subtitles_stale = 0;
	shown = tv_subtitle_serial();
	n = tv_subtitle_shown() ? sub_regions(r) : 0;
	sub_size(&dw, &dh);
	for (i = 0; i < n; i++) {
		int y0 = r[i].y * GFX_H / dh, y1 = (r[i].y + r[i].h) * GFX_H / dh;

		top = y0 < top ? y0 : top;
		bottom = y1 > bottom ? y1 : bottom;
	}
	v->layer[4]->visible = n != 0;
	if (!n)
		return;
	if (bottom - top > BAND_H)	/* the lower part is where the text is */
		top = bottom - BAND_H;
	gfx_fill(s, 0, 0, s->w, s->h, 0);
	for (i = 0; i < n; i++) {
		int x0 = r[i].x * GFX_W / dw, x1 = (r[i].x + r[i].w) * GFX_W / dw;
		int y0 = r[i].y * GFX_H / dh, y1 = (r[i].y + r[i].h) * GFX_H / dh;
		uint8_t map[256], known[256] = { 0 };

		x1 = x1 > GFX_W ? GFX_W : x1;
		for (x = x0; x < x1; x++) {
			int at = x * dw / GFX_W - r[i].x;

			from[x] = at < 0 ? 0 : at >= r[i].w ? r[i].w - 1 : at;
		}
		for (y = y0 > top ? y0 : top, last = -1; y < y1 && y < top + BAND_H; y++) {
			int sy = y * dh / GFX_H - r[i].y;
			uint8_t *out = gfx_row(s, y - top);
			const uint8_t *in;

			sy = sy < 0 ? 0 : sy >= r[i].h ? r[i].h - 1 : sy;
			if (sy == last && x1 > x0) {
				memcpy(out + x0, gfx_row(s, y - top - 1) + x0, x1 - x0);
				continue;
			}
			last = sy;
			in = r[i].pix + sy * r[i].w;
			for (x = x0; x < x1; x++) {
				int e = in[from[x]];

				if (!known[e]) {
					known[e] = 1;
					map[e] = sub_colour(r[i].argb[e]);
				}
				out[x] = map[e];
			}
		}
	}
	sub_y = top;
	sub_h = bottom - top;
	ui_changed(v, s);
}

static void subtitles(struct view *v)
{
	static uint32_t shown;
	static int was;
	struct gfx_surf *s = v->surf[4];
	int number = sub_number(), links[4], x, y, lines = 0, row[SUB_LINES];
	uint32_t now = number ? ttx_version(number) : 0;
	uint8_t c[8];

	if (!number) {		/* DVB subtitles, or none */
		if (was)
			v->layer[4]->visible = 0;
		was = 0;
		dvb_subtitles(v);
		return;
	}
	was = 1;
	v->layer[4]->visible = now != 0;
	if (!now || (now == shown && !subtitles_stale))
		return;
	shown = now;
	subtitles_stale = 0;
	ttx_colours(c);
	gfx_mono_alphabet(ttx_format(number, ttx_cells, links));
	gfx_fill(s, 0, 0, s->w, s->h, 0);
	for (y = TTX_ROWS - 1; y > 0 && lines < SUB_LINES; y--)
		for (x = 0; x < TTX_COLS; x++)
			if (ttx_cells[y][x].flags & TTX_BOXED && ttx_cells[y][x].ch > ' ') {
				row[lines++] = y;
				break;
			}
	for (y = 0; y < lines; y++) {		/* row[] is from the bottom up */
		const struct ttx_cell *r = ttx_cells[row[lines - 1 - y]];
		int first = TTX_COLS, last = -1, shift;

		for (x = 0; x < TTX_COLS; x++)
			if (r[x].flags & TTX_BOXED && r[x].ch > ' ')
				first = x < first ? x : first, last = x;
		shift = (TTX_COLS - (last - first + 1)) / 2 - first;	/* centred */
		for (x = first; x <= last; x++)
			ttx_cell_draw(s, (GFX_W - TTX_COLS * GFX_CELL_W) / 2 + (x + shift) * GFX_CELL_W,
				      BAND_H - (lines - y) * 2 * GFX_CELL_H, &r[x], c[r[x].fg & 7], c[0]);
	}
	sub_y = GFX_H - BAND_H - 60;
	sub_h = BAND_H;
	ui_changed(v, s);
}

/* the tuner is free again: the channel, unless a network stream waits below (it begins anew when it shows) */
static void tv_again(void)
{
	if (tv_current && !ui_over_stream())
		tv_zap(tv_current);
}

/* ---- player of a file: arg is its path --------------------------------------------------------------------------- */
/* i[0]: position in seconds; i[1]: paused; i[3]: bar shown; i[4]: length */
static void draw_player(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	const char *name = strrchr(v->arg, '/');
	char text[160];
	int p = v->i[0], len = v->i[4];

	gfx_round(s, 0, 0, s->w, s->h, 20, col.panel, 0);
	if (v->arg == (void *)shift_path())
		snprintf(text, sizeof(text), "%s", "Timeshift");
	else
		snprintf(text, sizeof(text), "%s", name ? name + 1 : (const char *)v->arg);
	ui_text(s, 40, 24, 1300, GFX_NORMAL, col.white, col.panel, text);
	ui_text_right(s, s->w - 40, 24, 300, GFX_NORMAL, col.accent_hi, col.panel,
		      v->i[1] ? T("play.paused") : "▶");
	ui_bar(s, 40, 96, s->w - 80, 14, len > 0 ? (int)((long long)p * 1000 / len) : 0, col.accent, col.panel);
	snprintf(text, sizeof(text), "%d:%02d:%02d", p / 3600, p / 60 % 60, p % 60);
	ui_text(s, 40, 126, 200, GFX_SMALL, col.white, col.panel, text);
	snprintf(text, sizeof(text), "%d:%02d:%02d", len / 3600, len / 60 % 60, len % 60);
	ui_text_right(s, s->w - 40, 126, 200, GFX_SMALL, col.grey, col.panel, len ? text : "");
	ui_text_center(s, s->w / 2, 126, 1200, GFX_SMALL, col.grey, col.panel, T("play.keys"));
	ui_changed(v, s);
}

static void player_rate_new(struct view *v)
{
	unlink("/tmp/video.fps");
	v->i[6] = 0;
}

static void player_rate(struct view *v)
{
	int fps;

	if (v->i[6] || player_is_audio(v->arg) || !(fps = player_video_fps()))
		return;
	v->i[6] = 1;
	display_match(fps);
}

static void player_show(struct view *v)
{
	v->i[3] = 1;
	v->layer[0]->visible = 1;
	v->t = gfx_now();
	draw_player(v);
}

static int player_other(struct view *v, int dir)
{
	const char *next = v->arg == (void *)shift_path() ? NULL : ui_next_file(v->arg, dir);

	if (!next)
		return 0;
	v->arg = (void *)next;
	v->i[0] = v->i[1] = v->i[4] = 0;
	player_rate_new(v);
	player_file(v->arg, db_get("passthrough", 0));
	gfx_layer_at(v->mark)->color = player_is_audio(v->arg) ? col.bg : 0;	/* (player_open) */
	player_show(v);
	return 1;
}

/* playing a file takes the demux from the tuner */
static void player_open(struct view *v)
{
	player_rate_new(v);
	tv_stop();
	tv_retune_needed();
	player_file(v->arg, db_get("passthrough", 0));
	/* what was on the screen is covered: by nothing (the picture), or for music by the background */
	ui_release_below(v);
	gfx_layer_fill(player_is_audio(v->arg) ? col.bg : 0, 0, 0, GFX_W, GFX_H);
	gfx_video_window(0, 0, 0, 0);
	ui_surf(v, 80, GFX_H - 230, 1760, 184, 0);
	v->layer[0]->key = 1;
	v->i[3] = 1;
	draw_player(v);
}

static void player_tick(struct view *v, uint32_t now)
{
	const struct player_status *st = player_status();

	player_rate(v);
	if (play_from && (st->dur || st->pos)) {
		player_seek(play_from, 0);
		play_from = 0;
	}
	if (st->ended) {
		int failed = !st->pos && !st->dur;

		/* music goes on with the next file */
		if (!player_is_audio(v->arg) || !player_other(v, 1))
			ui_close();
		if (failed)			/* on top of what is there now */
			ui_toast(T("play.failed"));
		return;
	}
	if (st->pos != v->i[0] || st->dur != v->i[4]) {
		v->i[0] = st->pos;
		v->i[4] = st->dur;
		if (v->i[3])
			draw_player(v);
	}
	if (v->i[3] && !v->i[1] && !player_is_audio(v->arg) && now - v->t > 5000) {
		v->i[3] = 0;
		v->layer[0]->visible = 0;
	}
}

static int player_key(struct view *v, int key)
{
	switch (key) {
	case K_PLAY: v->i[1] = 0; player_pause(0); break;
	case K_PAUSE: case K_OK: v->i[1] = !v->i[1]; player_pause(v->i[1]); break;
	case K_LEFT: v->i[1] = 0; player_seek(-10, 1); break;
	case K_RIGHT: v->i[1] = 0; player_seek(10, 1); break;
	case K_UP: case K_FF: v->i[1] = 0; player_seek(60, 1); break;
	case K_DOWN: case K_REW: v->i[1] = 0; player_seek(-60, 1); break;
	case K_NEXT: player_other(v, 1); return 1;
	case K_PREV: player_other(v, -1); return 1;
	case K_STOP: ui_close(); return 1;
	case K_VOLUP: case K_VOLDN: case K_MUTE: ui_volume_key(key); return 1;
	case K_INFO: break;
	case K_EXIT:
		if (!v->i[3] || player_is_audio(v->arg))	/* (music: there is nothing but the bar) */
			return 0;
		v->i[3] = 0;
		v->layer[0]->visible = 0;
		return 1;
	default:
		if (key >= K_0 && key <= K_9 && v->i[4]) {
			v->i[1] = 0;
			player_seek((int)((long long)v->i[4] * (key - K_0) / 10), 0);
			break;
		}
		return 1;		/* no zapping while a file plays */
	}
	player_show(v);
	return 1;
}

/* back to the channel */
static void player_dropped(struct view *v)
{
	display_match(0);	/* the mode of the menu again */
	play_from = 0;
	(void)v;
	player_stop();
	tv_again();
}

const struct view_type player_view = { player_open, player_key, player_tick, NULL, NULL, player_dropped };

/* ---- scanning: arg is the job (pages.c makes it) ----------------------------------------------------------------- */
static struct scan_status scan_st;
static int scan_new_tv, scan_new_radio, scan_running;
static char scan_last[5][64];
static const struct scan_job *job;

/* a channel found: a known one is brought up to date, keeping its place and marks */
static void scan_found(const struct tp *tp, const struct scan_service *s)
{
	struct channel c, *old;
	int i;

	memset(&c, 0, sizeof(c));
	if (s->name[0])
		snprintf(c.name, sizeof(c.name), "%s", s->name);
	else
		snprintf(c.name, sizeof(c.name), "%u MHz · %u", tp->khz / 1000, s->sid);
	snprintf(c.provider, sizeof(c.provider), "%.23s", s->provider);
	c.tp = *tp;
	c.onid = s->onid, c.tsid = s->tsid, c.sid = s->sid, c.pmt = s->pmt;
	c.es = s->es;
	c.flags = (s->es.vpid ? 0 : CH_RADIO) | (s->scrambled ? CH_SCRAMBLED : 0);
	/* the audio in the language of the menus, if there is one */
	for (i = 0; i < c.es.naudio; i++)
		if (!strcmp(c.es.audio[i].lang, ui_language_iso())) {
			c.audio = i;
			break;
		}
	old = db_find(&c);
	if (old) {
		c.flags |= old->flags & (CH_FAV | CH_HIDDEN | CH_LOCKED);
		c.audio = (old->audio & 0x7F) < c.es.naudio ? old->audio : c.audio;
		c.sub = old->sub;
		c.lcn = old->lcn;
		c.fav = old->fav;
		/* the user's name stays; so does the old one when the tables gave none this time */
		if (old->flags & CH_RENAMED || !s->name[0])
			memcpy(c.name, old->name, sizeof(c.name));
		c.flags |= old->flags & CH_RENAMED;
		*old = c;
	} else {
		if (!db_add(&c))
			return;
		memmove(scan_last[1], scan_last[0], 4 * sizeof(scan_last[0]));
		snprintf(scan_last[0], sizeof(scan_last[0]), "%s", c.name);
		if (c.flags & CH_RADIO)
			scan_new_radio++;
		else
			scan_new_tv++;
	}
}

/* a bar of the signal, or words when the tuner (one on the network) tells only whether it is locked */
static void draw_level(struct gfx_surf *s, int x, int y, int w, int h, int permille, const struct dvb_signal *st)
{
	if (st->lock_only)
		ui_text(s, x, y + h / 2 - 26, w, GFX_NORMAL, col.grey, col.bg, T("sig.no_data"));
	else
		ui_bar(s, x, y, w, h, permille, col.green, col.bg);
}

static void draw_scan(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	struct dvb_signal st = { 0 };
	int p = scan_st.total ? scan_st.done * 1000 / scan_st.total : 1000, i;
	const struct tp *tp = scan_st.tp;
	char text[96];

	gfx_fill(s, 0, 0, s->w, s->h, col.bg);
	ui_text(s, 0, 0, s->w, GFX_TITLE, col.white, col.bg, T(scan_running ? "scan.running" : "scan.done"));
	ui_bar(s, 0, 110, s->w, 24, p, col.accent, col.bg);
	if (scan_running && tp) {
		snprintf(text, sizeof(text), "%s %d / %d    %u %c %u", T("scan.transponder"), scan_st.done + 1,
			 scan_st.total, tp->khz / 1000, tp->pol_h ? 'H' : 'V', tp->ksym);
		ui_text(s, 0, 160, s->w, GFX_NORMAL, col.grey, col.bg, text);
		dvb_status(&st);
	}
	ui_text(s, 0, 240, 200, GFX_NORMAL, col.grey, col.bg, T("sig.strength"));
	draw_level(s, 240, 256, 700, 16, st.strength, &st);
	ui_text(s, 0, 300, 200, GFX_NORMAL, col.grey, col.bg, T("sig.quality"));
	draw_level(s, 240, 316, 700, 16, st.quality, &st);
	snprintf(text, sizeof(text), "%s: %d     %s: %d     %s: %d", T("scan.tv"), scan_st.tv, T("scan.radio"),
		 scan_st.radio, T("scan.new"), scan_new_tv + scan_new_radio);
	ui_text(s, 0, 390, s->w, GFX_NORMAL, col.white, col.bg, text);
	for (i = 0; i < 5; i++)
		ui_text(s, 0, 460 + i * 56, 800, GFX_NORMAL, i ? col.grey : col.white, col.bg, scan_last[i]);
	ui_text(s, 0, s->h - 50, s->w, GFX_SMALL, col.dim, col.bg, T(scan_running ? "scan.stop_keys" :
		scan_st.tv + scan_st.radio ? "scan.save_keys" : "scan.close_keys"));
	ui_changed(v, s);
}

static void scan_open(struct view *v)
{
	job = v->arg;
	gfx_layer_fill(col.bg, 0, 0, GFX_W, GFX_H);
	ui_surf(v, 360, 120, 1200, 860, 0);
	tv_stop();
	tv_retune_needed();
	memset(scan_last, 0, sizeof(scan_last));
	memset(&scan_st, 0, sizeof(scan_st));
	scan_new_tv = scan_new_radio = 0;
	scan_running = 1;
	db_edit_begin();		/* so that the result can be dropped (no memory: it stays) */
	scan_numbers(job->numbers);
	scan_start(job->tp, job->n, db_port_of, scan_found);
	scan_step(&scan_st);
	draw_scan(v);
}

#ifdef GFX_HOST
#define SCAN_STEPS 100000	/* the PC draws far fewer frames than a scan takes */
#else
#define SCAN_STEPS 4
#endif

static void scan_tick(struct view *v, uint32_t now)
{
	int done = scan_st.done, found = scan_st.tv + scan_st.radio, i;

	if (!scan_running)
		return;
	for (i = 0; i < SCAN_STEPS && scan_running; i++)
		scan_running = scan_step(&scan_st);
	if (scan_st.done != done || scan_st.tv + scan_st.radio != found || now - v->t > 500 || !scan_running) {
		v->t = now;
		draw_scan(v);
	}
}

static const char *scan_said;	/* what the job had to say of its result */
static int scan_left;		/* decided already: scan_dropped() has nothing to keep */

static void twin_gone(struct channel *c, struct channel *kept)
{
	timers_follow(c, kept);
	tv_forget(c);
}

/* what was found is kept: saved, numbered as the operator says, the services sent twice removed */
static int scan_keep(void)
{
	db_edit_end(1, NULL);
	if (!(scan_new_tv + scan_new_radio + scan_st.tv + scan_st.radio))
		return 0;
	db_save_channels();
	scan_said = NULL;
	if (job->finish)
		scan_said = job->finish();		/* the operator's numbers */
	printf("scan: %d services sent twice removed\n", db_drop_twins(twin_gone));
	ui_relock();			/* the previous channel may have been one of them */
	db_save_channels();
	return 1;
}

/* what was found stays unless it is thrown away: the file is written when the screen is left */
static void scan_leave(struct view *v, int save)
{
	(void)v;
	scan_left = 1;
	scan_stop();
	scan_running = 0;
	if (save)
		save = scan_keep() ? 1 : -1;
	if (save > 0) {
		ui_home();
		ui_toast(db_channels_unsaved() ? T("save.failed") : scan_said ? scan_said : T("scan.saved"));
	} else {
		if (!save)
			db_edit_end(0, NULL);
		ui_close();
		if (save)
			ui_toast(T("rakuten.none"));
	}
	tv_again();
}

static int scan_key(struct view *v, int key)
{
	if (key == K_OK && !scan_running)
		scan_leave(v, 1);
	else if (key == K_STOP && scan_running) {
		scan_stop();
		scan_running = 0;
		draw_scan(v);
	} else if (key == K_EXIT || key == K_MENU) {
		scan_leave(v, 1);
	} else if (key == K_RED) {
		scan_leave(v, 0);
	}
	return 1;
}

/* dropped from outside (standby): what was found stays */
static void scan_dropped(struct view *v)
{
	(void)v;
	scan_stop();
	scan_running = 0;
	if (!scan_left)
		scan_keep();
	scan_left = 0;
}

const struct view_type scan_view = { scan_open, scan_key, scan_tick, NULL, NULL, scan_dropped };

/* ---- tuner and signal: of the transponder in arg, else of the channel watched ------------------------------------- */
static int sig_tp, sig_row, sig_moved;	/* the transponder shown, the field the arrows change, tuned away */
static uint32_t sig_tune_at;		/* when the tuner follows the arrows; 0: it has */

static const struct tp *signal_tp(const struct view *v)
{
	if (sig_tp >= 0 && sig_tp < ntps)
		return &tps[sig_tp];
	return v->arg ? v->arg : tv_current ? &tv_current->tp : NULL;
}

/* the saved transponder that is this one, or -1 */
static int signal_find(const struct tp *t)
{
	int i;

	for (i = 0; t && i < ntps; i++)
		if (tps[i].sat == t->sat && tps[i].khz == t->khz && tps[i].pol_h == t->pol_h)
			return i;
	return -1;
}

static void draw_signal(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	const struct tp *tp = signal_tp(v);
	struct dvb_signal st;
	char text[128];
	uint8_t lock;

	dvb_status(&st);
	gfx_fill(s, 0, 0, s->w, s->h, col.bg);
	ui_text(s, 0, 0, s->w, GFX_TITLE, col.white, col.bg, T("inst.tuner"));
	if (tp) {
		int i;

		for (i = 0; i < 2; i++) {
			uint8_t bg = i == sig_row ? col.accent : col.panel_hi;

			gfx_round(s, 0, 80 + i * 70, s->w, 62, 12, bg, col.bg);
			ui_text(s, 20, 93 + i * 70, 260, GFX_NORMAL, col.white, bg, T(i ? "scan.transponder" : "sig.sat"));
			if (!i)
				snprintf(text, sizeof(text), "‹  %s  ›", tp->sat < nsats ? sats[tp->sat].name : "");
			else
				snprintf(text, sizeof(text), "‹  %u %c  %u  %s  %s %s  ›", tp->khz / 1000,
					 tp->pol_h ? 'H' : 'V', tp->ksym, dvb_fec_name[tp->fec & 7],
					 tp->s2 ? "DVB-S2" : "DVB-S", dvb_mod_name[tp->mod % 3]);
			ui_text(s, 290, 93 + i * 70, s->w - 310, GFX_NORMAL, col.white, bg, text);
		}
	}
	lock = st.lock ? col.green : col.red;
	gfx_round(s, 0, 230, 200, 64, 32, lock, col.bg);
	ui_text_center(s, 100, 240, 180, GFX_NORMAL, col.white, lock, st.lock ? "LOCK" : "—");
	ui_text(s, 0, 320, 250, GFX_NORMAL, col.grey, col.bg, T("sig.strength"));
	draw_level(s, 280, 334, 700, 24, st.strength, &st);
	snprintf(text, sizeof(text), "%d dBm", st.dbm10 / 10);
	ui_text(s, 1010, 320, 190, GFX_NORMAL, col.white, col.bg, st.dbm10 ? text : "");
	ui_text(s, 0, 400, 250, GFX_NORMAL, col.grey, col.bg, T("sig.quality"));
	draw_level(s, 280, 414, 700, 24, st.quality, &st);
	snprintf(text, sizeof(text), "%d.%d dB", st.cnr10 / 10, st.cnr10 % 10);
	ui_text(s, 1010, 400, 190, GFX_NORMAL, col.white, col.bg, st.cnr10 > 0 ? text : "");
	ui_text(s, 0, 480, 250, GFX_NORMAL, col.grey, col.bg, T("sig.errors"));
	if (st.lock_only)
		snprintf(text, sizeof(text), "%s", T("sig.no_data"));
	else
		snprintf(text, sizeof(text), "%u", (unsigned)st.errors);
	ui_text(s, 280, 480, 400, GFX_NORMAL, st.lock_only ? col.grey : col.white, col.bg, text);
	ui_text(s, 0, s->h - 50, s->w, GFX_SMALL, col.dim, col.bg, T("sig.keys"));
	ui_changed(v, s);
}

static void signal_open(struct view *v)
{
	gfx_layer_fill(col.bg, 0, 0, GFX_W, GFX_H);
	ui_surf(v, 360, 120, 1200, 860, 0);
	sig_tp = signal_find(v->arg ? v->arg : tv_current ? &tv_current->tp : NULL);
	if (sig_tp < 0 && !v->arg && !tv_current && ntps)
		sig_tp = 0;
	sig_row = 1;
	sig_moved = 0;
	sig_tune_at = 0;
	if (v->arg) {
		tv_stop();
		tv_retune_needed();
		dvb_tune(v->arg, db_port_of(v->arg));
	}
	draw_signal(v);
}

static void signal_tick(struct view *v, uint32_t now)
{
	int n = (now - v->t) / 500;

	/* tuning takes its time: not while the arrows are still being pressed */
	if (sig_tune_at && (int32_t)(now - sig_tune_at) >= 0 && sig_tp >= 0 && sig_tp < ntps) {
		sig_tune_at = 0;
		dvb_tune(&tps[sig_tp], db_port_of(&tps[sig_tp]));
	}
	if (n != v->i[0]) {
		v->i[0] = n;
		draw_signal(v);
	}
}

/* left and right: the next saved transponder of the satellite, or the next satellite that has any */
static void signal_step(struct view *v, int dir)
{
	const struct tp *now = signal_tp(v);
	int sat = now ? now->sat : 0, i = sig_tp, k;

	if (!ntps || ui_busy())		/* a recording holds the tuner */
		return;
	if (sig_row == 0) {
		for (k = 0; k < nsats; k++) {
			sat = (sat + dir + nsats) % nsats;
			for (i = 0; i < ntps && tps[i].sat != sat; i++)
				;
			if (i < ntps)
				break;
		}
	} else {
		for (k = 0; k < ntps; k++) {
			i = (i + dir + ntps) % ntps;
			if (tps[i].sat == sat)
				break;
		}
	}
	if (i < 0 || i >= ntps || i == sig_tp)
		return;
	sig_tp = i;
	sig_moved = 1;
	if (!sig_tune_at) {
		tv_stop();
		tv_retune_needed();
	}
	sig_tune_at = (gfx_now() + 400) | 1;
	draw_signal(v);
}

static int signal_key(struct view *v, int key)
{
	if (key == K_UP || key == K_DOWN) {
		sig_row = !sig_row;
		draw_signal(v);
	} else if (key == K_LEFT || key == K_RIGHT) {
		signal_step(v, key == K_RIGHT ? 1 : -1);
	} else if (key == K_VOLUP || key == K_VOLDN || key == K_MUTE) {
		return 0;		/* as on every screen */
	} else if (key == K_EXIT || key == K_MENU) {
		if (v->arg || sig_moved)	/* back to the channel */
			tv_again();
		return 0;
	}
	return 1;
}

const struct view_type signal_view = { signal_open, signal_key, signal_tick, NULL };

/* ---- system information -------------------------------------------------------------------------------------- */
static void info_open(struct view *v)
{
	static const char *const key[6] = { "info.model", "info.soc", "info.software", "info.kernel", "info.ip",
					    "info.memory" };
	char value[6][64], line[160];
	struct utsname u;
	struct sysinfo si;
	struct ifaddrs *all = NULL, *a;
	struct gfx_surf *s;
	FILE *f;
	int i;

	snprintf(value[0], 64, "Ferguson Ariva 54");
	snprintf(value[1], 64, "ALi C3503D, 64 MB RAM");
	snprintf(value[2], 64, "ArivaLinux");
	f = fopen("/etc/os-release", "r");
	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, "PRETTY_NAME=\"", 13))
			snprintf(value[2], 64, "%.*s", (int)strcspn(line + 13, "\""), line + 13);
	if (f)
		fclose(f);
	snprintf(value[3], 64, "%s", uname(&u) ? "?" : u.release);
	snprintf(value[4], 64, "—");
	if (!getifaddrs(&all))
		for (a = all; a; a = a->ifa_next)
			if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && strcmp(a->ifa_name, "lo")) {
				const unsigned char *ip = (const unsigned char *)&((struct sockaddr_in *)a->ifa_addr)->sin_addr;

				snprintf(value[4], 64, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
				break;
			}
	if (all)
		freeifaddrs(all);
	snprintf(value[5], 64, "%lu MB", sysinfo(&si) ? 0 :
		 (unsigned long)((unsigned long long)si.freeram * si.mem_unit >> 20));
	gfx_layer_fill(col.bg, 0, 0, GFX_W, GFX_H);
	s = ui_surf(v, 360, 120, 1200, 860, 0);
	gfx_fill(s, 0, 0, s->w, s->h, col.bg);
	ui_text(s, 0, 0, s->w, GFX_TITLE, col.white, col.bg, T("sys.info"));
	for (i = 0; i < 6; i++) {
		ui_text(s, 0, 130 + i * 72, 500, GFX_NORMAL, col.grey, col.bg, T(key[i]));
		ui_text(s, 520, 130 + i * 72, 680, GFX_NORMAL, col.white, col.bg, value[i]);
	}
}

const struct view_type info_view = { info_open, NULL, NULL, NULL };

/* the guide is gathered a minute after going to standby, then every six hours and when the night begins: the logos
 * come after it, in these hours only */
#ifndef NIGHT_FROM
#define NIGHT_FROM 3	/* hours */
#define NIGHT_TO 6
#endif
#ifndef EPG_FIRST_MS
#define EPG_FIRST_MS 60000u
#endif
#define EPG_AGAIN_MS (6 * 3600000u)

/* ---- standby and the sleep timer ------------------------------------------------------------------------------ */
static uint32_t sleep_at;
static int was_night;
static int sleep_min;
static struct channel *watched;		/* before standby: a timer may have tuned to another since */

static void standby_open(struct view *v)
{
	v->t = gfx_now() + EPG_FIRST_MS;
	watched = tv_current;
	was_night = ui_night();
	ui_sleep_is(sleep_min = 0);
	sleep_at = 0;
	tv_standby();
	shift_reset();
	shift_after = 0;
	if (ui_cec())
		cec_off();
	gfx_layer_fill(col.black, 0, 0, GFX_W, GFX_H);
	display_power(0);
}

/* out of standby, to this channel */
static void wake(struct channel *c)
{
	struct view *v = ui_top() - 1;	/* the picture, under the standby: the PIN may come over it */

	tv_epg_abort();
	display_power(1);
	if (ui_cec())
		cec_on();
	if (!c && !(c = db_recall("ch")))	/* the PIN was never given */
		c = db_nth(LIST_ALL, 0);
	if (c) {			/* before the picture is on top again: without a channel it looks for one itself */
		zap_list = list_with(c, zap_list);
		tv_seal(c->flags & CH_LOCKED ? c : NULL);
		tv_zap(c);
		db_set("list", zap_list);
		db_remember("ch", c);
	}
	ui_close();
	if (!c)
		return;
	show_banner(v);
	if (c->flags & CH_LOCKED) {	/* switched on again: not shown without the PIN */
		wanted = c, wanted_list = zap_list;
		ui_pin(unlock_done);
	}
}

/* only the power key wakes: to the channel watched before, unless a recording holds the tuner elsewhere */
static int standby_key(struct view *v, int key)
{
	(void)v;
	if (key == K_POWER)
		wake(watched && db_index(LIST_ALL, watched) >= 0 && !rec_blocks(watched) ? watched : tv_current);
	return 1;
}

int ui_night(void)
{
	time_t now = ui_time();
	int hour = localtime(&now)->tm_hour;

	return hour >= NIGHT_FROM && hour < NIGHT_TO;
}

static void standby_tick(struct view *v, uint32_t now)
{
	int done, night = ui_night();

	if (night && !was_night)
		v->t = now;
	was_night = night;
	if (!ui_standby_epg() || rec_active()) {
		tv_epg_abort();
		return;
	}
	if ((int32_t)(now - v->t) >= 0 && (done = tv_epg_step())) {
		if (done == 1)
			ui_epg_save();
		v->t = now + EPG_AGAIN_MS;
	}
}

static const struct view_type standby_view = { standby_open, standby_key, standby_tick, NULL };

void ui_standby(void)
{
	if (ui_top() && ui_top()->type == &standby_view)
		return;
	ui_home();
	ui_open(&standby_view, NULL);
}

void ui_sleep_set(int minutes)
{
	char text[64];

	sleep_min = minutes;
	ui_sleep_is(minutes);
	sleep_at = minutes ? gfx_now() + minutes * 60000u : 0;
	if (minutes)
		snprintf(text, sizeof(text), T("live.sleep"), minutes);
	else
		snprintf(text, sizeof(text), "%s", T("live.sleep_off"));
	page_refresh(ui_top());		/* the page of the setting, when it is the one shown */
	ui_toast(text);
}

void ui_sleep_step(void)
{
	ui_sleep_set(sleep_min >= 120 ? 0 : sleep_min + 30);
}

void ui_sleep_tick(uint32_t now)
{
	if (sleep_at && (int32_t)(now - sleep_at) >= 0 && !rec_active())	/* (a recording is waited for) */
		ui_standby();
}

int ui_in_standby(void)
{
	return ui_top() && ui_top()->type == &standby_view;
}

