/* pages.c: every screen that is a list: channel lists, menus, settings, editors, recordings, timers. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <strings.h>
#include <sys/statvfs.h>
#include <stdio.h>
#include <stdlib.h>
#include "system.h"
#include "zone.h"
#include "../dvb/epg.h"
#include "ui.h"
#include "logo.h"
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tv.h"
#include "rec.h"
#include "../svc/disk.h"
#include "../svc/display.h"
#include "../svc/panel.h"
#include "../../fetch/fetchlib.h"
#include "../dvb/dvb.h"
#include "mem.h"

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ---- menus: rows that open something ------------------------------------------------------------------------- */
struct item {
	const char *label, *help;	/* language keys */
	const struct page *page;
	const struct view_type *view;
	void (*act)(void);
};
struct menu { const struct item *item; int n; };

static int menu_count(const struct page *p)
{
	return ((const struct menu *)p->data)->n;
}

static void menu_row(const void *page, int i, struct row *r)
{
	const struct item *it = &((const struct menu *)((const struct page *)page)->data)->item[i];

	snprintf(r->label, sizeof(r->label), "%s", T(it->label));
	if (it->page || it->view)
		snprintf(r->value, sizeof(r->value), "›");
}

static const char *menu_help(const struct page *p, int i)
{
	const char *h = ((const struct menu *)p->data)->item[i].help;

	return h ? T(h) : NULL;
}

static void menu_key(struct view *v, const struct page *p, int key, int cur)
{
	const struct item *it = &((const struct menu *)p->data)->item[cur];

	(void)v;
	if (key != K_OK && key != K_RIGHT)
		return;
	if (it->page)
		ui_open(&page_view, it->page);
	else if (it->view)
		ui_open(it->view, NULL);
	else if (it->act)
		it->act();
}

#define MENU(name, title_key, items) \
	static const struct menu name##_menu = { items, N(items) }; \
	const struct page name = { title_key, FULL, { 0 }, menu_count, menu_row, menu_key, menu_help, &name##_menu }

/* ---- settings: rows with values changed by left and right ---------------------------------------------------- */
struct opt {
	const char *label, *help;
	const char *values;	/* separated by '|'; those with a dot are language keys; NULL: a text */
	int *cur;
	void (*act)(struct view *v);
};
struct opts { const struct opt *opt; int n; };

static int values_count(const char *v)
{
	int n = 1;

	for (; *v; v++)
		n += *v == '|';
	return n;
}

static void value_text(const char *v, int i, char *out, int size)
{
	char one[64];
	int len;

	while (i-- && (v = strchr(v, '|')))
		v++;
	if (!v)
		v = "";
	len = strcspn(v, "|");
	snprintf(one, sizeof(one), "%.*s", len, v);
	/* a key is letters, a dot, letters */
	snprintf(out, size, "%s", strchr(one, '.') && one[0] >= 'a' && one[0] <= 'z' ? T(one) : one);
}

static int pin_stage, pin_typed, pin_value;	/* the PIN being changed: 1 the old one, 2 the new one, 3 the new one again */
static int pin_first;
static void change_pin(struct view *v);
static void pin_row_key(struct view *v, int key);

static int opt_count(const struct page *p)
{
	return ((const struct opts *)p->data)->n;
}

static void opt_row(const void *page, int i, struct row *r)
{
	const struct opt *o = &((const struct opts *)((const struct page *)page)->data)->opt[i];

	snprintf(r->label, sizeof(r->label), "%s", T(o->label));
	if (o->act == change_pin && pin_stage) {
		snprintf(r->label, sizeof(r->label), "%s", T(pin_stage == 1 ? "pin.old" : pin_stage == 2 ? "pin.new" : "pin.again"));
		snprintf(r->value, sizeof(r->value), "%.*s%.*s", pin_typed, "****", 4 - pin_typed, "____");
		return;
	}
	if (o->values && o->cur) {
		value_text(o->values, *o->cur, r->value, sizeof(r->value));
		r->arrows = 1;
	} else if (o->values) {
		value_text(o->values, 0, r->value, sizeof(r->value));
	}
}

static const char *opt_help(const struct page *p, int i)
{
	const char *h = ((const struct opts *)p->data)->opt[i].help;

	return h ? T(h) : NULL;
}

static void settings_changed(void);
static void load_disk_name(void);
static int key_used;
static int mode_shown;		/* the output mode in use and confirmed: the only one that is saved */
static void apply_mode(struct view *v);

static void opt_key(struct view *v, const struct page *p, int key, int cur)
{
	const struct opt *o = &((const struct opts *)p->data)->opt[cur];

	key_used = key;
	if (pin_stage) {
		pin_row_key(v, key);
		return;
	}
	if (o->cur && o->values && (key == K_LEFT || key == K_RIGHT || key == K_OK) && !(o->act == apply_mode && key == K_OK)) {
		int n = values_count(o->values);

		*o->cur = (*o->cur + (key == K_LEFT ? n - 1 : 1)) % n;
		if (o->act)
			o->act(v);
		settings_changed();
		page_refresh(v);
	} else if (o->act && (key == K_OK || (key == K_RIGHT && o->values && !strcmp(o->values, "›")))) {	/* ›: there is more behind it */
		o->act(v);
	}
}

#define OPTIONS(name, title_key, list) \
	static const struct opts name##_opts = { list, N(list) }; \
	const struct page name = { title_key, FULL, { 0 }, opt_count, opt_row, opt_key, opt_help, &name##_opts }

static struct {
	int lang, tvmode, aspect, passthrough, telnet, region, banner, anim, recdisk, before, after,
	    sleep, standby_epg, cec, audio1, audio2, sub1, sub2;
	int timeshift, ts_size;
	int panel, panel_standby, leds_off, bright;
	int diseqc, logos;
} set = { .logos = 1, .timeshift = 0, .anim = 1, .before = 1, .after = 2, .cec = 1, .audio2 = 1, .sub1 = 4, .sub2 = 4, .bright = 3, .banner = 1, .diseqc = 1, .tvmode = 0 };

/* the settings that are kept */
static const struct { const char *name; int *val; } kept[] = {
	{ "passthrough", &set.passthrough }, { "anim", &set.anim }, { "logos_on", &set.logos },
	{ "banner", &set.banner }, { "audio1", &set.audio1 }, { "audio2", &set.audio2 }, { "sub1", &set.sub1 },
	{ "sub2", &set.sub2 }, { "timeshift", &set.timeshift }, { "ts_size", &set.ts_size },
	{ "diseqc_on", &set.diseqc }, { "tvmode", &set.tvmode }, { "aspect", &set.aspect }, { "before", &set.before },
	{ "after", &set.after }, { "panel", &set.panel }, { "panel_standby", &set.panel_standby },
	{ "leds_off", &set.leds_off }, { "bright", &set.bright }, { "cec", &set.cec }, { "standby_epg", &set.standby_epg },
};

static void apply_antenna(void)
{
	db_diseqc = set.diseqc;
}

void ui_settings_load(void)
{
	unsigned int i;

	for (i = 0; i < (unsigned)N(kept); i++)
		*kept[i].val = db_get(kept[i].name, *kept[i].val);
	if ((unsigned)set.aspect > 2)	/* an index of names */
		set.aspect = 0;
	gfx_anim_enable(set.anim);
	set.sleep = 0;		/* a sleep timer does not outlive the program */
	set.telnet = system_telnet();
	load_disk_name();
	zone_apply();
	apply_antenna();
	mode_shown = set.tvmode;
	display_mode(set.tvmode);
	display_aspect(set.aspect);
	if (set.cec)
		cec_on();
}

int ui_cec(void)
{
	return set.cec;
}

static void settings_changed(void)
{
	unsigned int i;

	/* a mode only looked at, or not yet confirmed, must not come back at the next start */
	for (i = 0; i < (unsigned)N(kept); i++)
		db_set(kept[i].name, kept[i].val == &set.tvmode ? mode_shown : *kept[i].val);
	apply_antenna();
}

static void set_language(struct view *v)
{
	ui_language(set.lang);
	settings_changed();
	page_refresh(v);
}

static void set_anim(struct view *v)
{
	(void)v;
	gfx_anim_enable(set.anim);
}

#define LANGS "lang.pol|lang.eng|lang.ger|lang.fre|lang.none"

/* a new HDMI mode is kept only when confirmed within ten seconds: a television may not show it */
static int mode_pending;
static uint32_t mode_since;
static const struct view_type *mode_dialog;

static void mode_back(void)
{
	mode_pending = 0;
	set.tvmode = mode_shown;
	display_mode(set.tvmode);
	settings_changed();
	if (ui_top() && ui_top()->type == &page_view)
		page_refresh(ui_top());
}

static void mode_answer(int b)
{
	if (b) {
		mode_back();
		return;
	}
	mode_pending = 0;
	mode_shown = set.tvmode;
	settings_changed();
}

/* left and right choose; the screen follows when the choice rests for a moment, or at once with OK */
#define MODE_REST_MS	800u
static uint32_t mode_due;

static void switch_mode(void)
{
	mode_due = 0;
	if (set.tvmode == mode_shown)
		return;
	if (!display_mode(set.tvmode)) {
		ui_toast(T("av.refused"));
		set.tvmode = mode_shown;
		return;
	}
	mode_pending = 1;
	mode_since = gfx_now();
	ui_dialog("av.mode", T("av.keep"), "btn.keep", "btn.cancel", mode_answer);
	mode_dialog = ui_top()->type != &page_view ? ui_top()->type : NULL;	/* (no room for the question) */
}

static void apply_mode(struct view *v)
{
	(void)v;
	if (key_used == K_OK)
		switch_mode();
	else
		mode_due = gfx_now() + MODE_REST_MS;
}

void ui_display_tick(uint32_t now)
{
	if (mode_due && (int32_t)(now - mode_due) >= 0) {
		if (ui_is_toast(ui_top()))	/* the page is under it */
			return;
		if (ui_top()->type == &page_view && ui_top()->arg == &pg_av) {
			switch_mode();
			return;		/* `now` is from before the switch, which takes a while */
		} else {		/* the page was left before: nothing was switched */
			mode_due = 0;
			set.tvmode = mode_shown;
		}
	}
	if (mode_pending && (int32_t)(now - mode_since) > 10000) {
		if (ui_is_toast(ui_top()))	/* the question is under it */
			return;
		if (ui_top() && ui_top()->type == mode_dialog)
			ui_close();
		if (mode_pending)
			mode_back();
	}
}

static void apply_picture(struct view *v)
{
	(void)v;
	display_aspect(set.aspect);
}

void ui_next_aspect(void)
{
	static const char *const name[3] = { "val.bars", "val.zoom", "val.stretch" };

	set.aspect = (set.aspect + 1) % 3;
	display_aspect(set.aspect);
	settings_changed();
	page_refresh(ui_top());		/* the page of the setting, when it is the one shown */
	ui_toast(T(name[set.aspect]));
}

/* the channel on takes it at once (a stream: with the next start) */
static void apply_sound(struct view *v)
{
	(void)v;
	settings_changed();
	if (!ui_over_stream())
		tv_replay();
}

static const struct opt av_opts[] = {
	{ "av.mode", "help.mode", "val.auto|720p 50 Hz|1080p 50 Hz|720p 60 Hz|1080p 60 Hz", &set.tvmode,
	  apply_mode },
	{ "av.aspect", "help.aspect", "val.bars|val.zoom|val.stretch", &set.aspect, apply_picture },
	{ "av.passthrough", "help.passthrough", "PCM|Passthrough", &set.passthrough, apply_sound },
	{ "sys.cec", "help.cec", "val.off|val.on", &set.cec, 0 },
};
OPTIONS(pg_av, "set.av", av_opts);

static char language_names[24 * 24];

static const struct opt lang_opts[] = {
	{ "lang.menu", 0, language_names, &set.lang, set_language },
	{ "lang.audio1", 0, LANGS, &set.audio1, 0 },
	{ "lang.audio2", 0, LANGS, &set.audio2, 0 },
	{ "lang.sub1", 0, LANGS, &set.sub1, 0 },
	{ "lang.sub2", 0, LANGS, &set.sub2, 0 },
};
static const struct opts lang_list = { lang_opts, N(lang_opts) };

static int lang_count(const struct page *p)
{
	int i, len = 0;

	(void)p;
	for (i = 0; i < ui_language_count() && len < (int)sizeof(language_names); i++)
		len += snprintf(language_names + len, sizeof(language_names) - len, "%s%s", i ? "|" : "",
				ui_language_name(i));
	set.lang = ui_language_current();
	return N(lang_opts);
}
const struct page pg_language = { "set.language", FULL, { 0 }, lang_count, opt_row, opt_key, opt_help, &lang_list };

/* the time zone: a region on this page, then a city of it from a list */
static char region_values[160], zone_value[48];

/* "America/Argentina/Salta" without the region, blanks for underscores */
static void city_name(int i, char *out, int size)
{
	const char *s = strchr(zone_name(i), '/');
	char *p;

	snprintf(out, size, "%s", s ? s + 1 : "");
	for (p = out; *p; p++)
		if (*p == '_')
			*p = ' ';
}

static int city_count(const struct page *p)
{
	int n;

	(void)p;
	zone_first(set.region, &n);
	return n;
}

static void city_row(const void *page, int i, struct row *r)
{
	int n, first = zone_first(set.region, &n);

	(void)page;
	city_name(first + i, r->label, sizeof(r->label));
	r->check = first + i == zone_current();
}

static void city_key(struct view *v, const struct page *p, int key, int cur)
{
	int n, first = zone_first(set.region, &n);

	(void)v, (void)p;
	if (key != K_OK || cur >= n)
		return;
	zone_choose(first + cur);
	snprintf(zone_value, sizeof(zone_value), "%s", zone_name(zone_current()));
	ui_close();
}

static const struct page pg_cities = { "time.zone", FULL, { 0 }, city_count, city_row, city_key, 0, 0, 0 };

static void open_cities(struct view *v)
{
	int n, first = zone_first(set.region, &n), at = zone_current();

	(void)v;
	ui_open(&page_view, &pg_cities);
	if (at >= first && at < first + n)
		page_goto(ui_top(), at - first);
}

static const struct opt time_opts[] = {
	{ "time.region", 0, region_values, &set.region, 0 },
	{ "time.zone", "help.zone", zone_value, 0, open_cities },
};
static const struct opts time_list = { time_opts, N(time_opts) };

static int time_count(const struct page *p)
{
	static uint32_t filled;		/* when the view it was done for was opened */
	int i, n, first, len = 0, at = zone_current();

	(void)p;
	for (i = 0; i < zone_regions() && len < (int)sizeof(region_values); i++)
		len += snprintf(region_values + len, sizeof(region_values) - len, "%s%s", i ? "|" : "", zone_region(i));
	/* on opening the page: the region of the zone in use */
	if (filled != (ui_top()->t | 1)) {
		filled = ui_top()->t | 1;
		for (i = 0; i < zone_regions(); i++) {
			first = zone_first(i, &n);
			if (at >= first && at < first + n)
				set.region = i;
		}
	}
	snprintf(zone_value, sizeof(zone_value), "%s", zone_name(at));
	return N(time_opts);
}
const struct page pg_time = { "set.time", FULL, { 0 }, time_count, opt_row, opt_key, opt_help, &time_list };

static char logos_value[16];

static void fetch_logos(struct view *v)
{
	set.logos = 1;
	settings_changed();
	logo_now();
	ui_toast(T(logo_fetching() == 2 ? "look.logos_run" : "look.logos_wait"));
	page_refresh(v);
}

static const struct opt look_opts[] = {
	{ "look.banner", 0, "2 s|4 s|6 s|10 s", &set.banner, 0 },
	{ "look.anim", "help.anim", "val.off|val.on", &set.anim, set_anim },
	{ "look.logos", "help.logos", "val.off|val.on", &set.logos, 0 },
	{ "look.logos_now", "help.logos_now", logos_value, 0, fetch_logos },
};
static const struct opts look_list = { look_opts, N(look_opts) };

static int look_count(const struct page *p)
{
	(void)p;
	snprintf(logos_value, sizeof(logos_value), "%d%s", logo_count(),
		 logo_fetching() == 2 ? "  ..." : "");
	return N(look_opts);
}
const struct page pg_look = { "set.look", FULL, { 0 }, look_count, opt_row, opt_key, opt_help, &look_list };

int ui_logos(void)
{
	return set.logos;
}

int ui_timeshift(void)
{
	return set.timeshift;
}

int ui_banner_ms(void)
{
	static const int ms[4] = { 2000, 4000, 6000, 10000 };

	return ms[set.banner & 3];
}

int ui_standby_epg(void)
{
	return set.standby_epg;
}

int ui_ts_gb(void)
{
	return 2 << (set.ts_size & 3);
}

int ui_margin(int after)
{
	static const int min[5] = { 0, 2, 5, 10, 20 };

	return min[(unsigned int)(after ? set.after : set.before) % 5];
}

static char disk_name[64], disk_values[320] = "val.auto";
static char disk_of[5][64];

static void load_disk_name(void)
{
	FILE *f = db_open("recdisk");

	if (f && fgets(disk_name, sizeof(disk_name), f))
		disk_name[strcspn(disk_name, "\n")] = 0;
	if (f)
		fclose(f);
	disk_prefer(disk_name);
}

static void set_disk(struct view *v)
{
	FILE *f = db_save_begin("recdisk");

	(void)v;
	snprintf(disk_name, sizeof(disk_name), "%s", set.recdisk ? disk_of[set.recdisk] : "");
	if (f) {
		fprintf(f, "%s\n", disk_name);
		db_save_end(f, "recdisk");
	}
	disk_prefer(disk_name);
}

static const struct opt rec_opts[] = {
	{ "rec.timeshift", "help.timeshift", "val.off|val.on", &set.timeshift, 0 },
	{ "rec.ts_size", "help.ts_size", "2 GB|4 GB|8 GB|16 GB", &set.ts_size, 0 },
	{ "rec.disk", "help.disk", disk_values, &set.recdisk, set_disk },
	{ "rec.before", "help.margin", "val.none|2 min|5 min|10 min", &set.before, 0 },
	{ "rec.after", "help.margin", "val.none|2 min|5 min|10 min|20 min", &set.after, 0 },
};

/* the disks are asked for when the page is drawn, not more than every few seconds */
static int rec_count(const struct page *p)
{
	static uint32_t asked;
	struct disk_info d[4];
	int i, k, n, len, best = 0;

	(void)p;
	if (!asked || gfx_now() - asked > 3000) {
		asked = gfx_now() | 1;
		n = disk_list(d, 4);
		len = snprintf(disk_values, sizeof(disk_values), "val.auto");
		set.recdisk = 0;
		for (i = 0; i < n; i++) {
			/* ('|' is what separates the values) */
			snprintf(disk_of[i + 1], sizeof(disk_of[0]), "%s",
				 d[i].label[0] && !strchr(d[i].label, '|') ? d[i].label : d[i].dev);
			for (k = 0; k < n; k++)		/* two of one name: with their places */
				if (k != i && d[i].label[0] && !strcmp(d[i].label, d[k].label) && !strchr(d[i].label, '|'))
					snprintf(disk_of[i + 1], sizeof(disk_of[0]), "%s (%s)", d[i].label, d[i].dev);
			len += snprintf(disk_values + len, sizeof(disk_values) - len, "|%s", disk_of[i + 1]);
			k = disk_name[0] ? disk_matches(disk_name, d[i].label, d[i].dev) : 0;
			if (k > best)
				best = k, set.recdisk = i + 1;
		}
	}
	return N(rec_opts);
}
static const struct opts rec_list = { rec_opts, N(rec_opts) };
const struct page pg_recording = { "set.recording", FULL, { 0 }, rec_count, opt_row, opt_key, opt_help, &rec_list };

/* ---- the front panel ------------------------------------------------------------------------------------------- */
static const struct opt panel_opts[] = {
	{ "panel.on", 0, "panel.number|panel.clock|panel.blank", &set.panel, 0 },
	{ "panel.standby", 0, "panel.clock|panel.blank", &set.panel_standby, 0 },
	{ "panel.leds", "help.leds", "val.on|val.off", &set.leds_off, 0 },
	{ "panel.bright", 0, "1|2|3|4|5|6|7|8", &set.bright, 0 },
};
OPTIONS(pg_panel, "set.panel", panel_opts);

/* What the panel shows: the channel's number or the time.  The green LED: the tuner has a signal; the red one: standby,
 * and blinking while something is recorded */
void ui_panel_tick(uint32_t now)
{
	static uint32_t asked;
	static int lock;
	int standby = ui_in_standby(), what = standby ? set.panel_standby + 1 : set.panel, clock = 0;
	char text[8] = "    ";

	if (!asked || now - asked >= 1000) {
		struct dvb_signal st;

		lock = !standby && !dvb_status(&st) && st.lock;
		asked = now ? now : 1;
	}
	if (what == 0 && tv_current) {
		int n = db_number(ui_zap_list(), tv_current);

		if (n)
			snprintf(text, sizeof(text), "%4d", n % 10000);
	} else if (what == 1) {
		time_t t = ui_time();
		struct tm tm;

		localtime_r(&t, &tm);
		snprintf(text, sizeof(text), "%02d%02d", tm.tm_hour, tm.tm_min);
		clock = !((now / 500) & 1);	/* the colon blinks once a second */
	}
	panel_brightness(set.bright);
	panel_text(text);
	panel_led(PANEL_COLON, clock);		/* part of the time, not an indicator */
	panel_led(PANEL_GREEN, !set.leds_off && lock);
	panel_led(PANEL_RED, !set.leds_off && (rec_active() ? (int)(now / 500) & 1 : standby));
}

static void change_pin(struct view *v)
{
	pin_stage = 1;
	pin_typed = pin_value = 0;
	page_refresh(v);
}

/* the digits typed into the PIN's own row: the old one, then the new one twice; any other key gives up */
static void pin_row_key(struct view *v, int key)
{
	if (key < K_0 || key > K_9) {
		pin_stage = 0;
	} else {
		pin_value = pin_value * 10 + key - K_0;
		if (++pin_typed == 4) {
			if (pin_stage == 2) {
				pin_first = pin_value;
				pin_stage = 3;
			} else if (pin_stage == 3) {
				if (pin_value == pin_first)
					db_set("pin", pin_value);
				ui_toast(T(pin_value == pin_first ? "edit.saved" : "pin.differ"));
				pin_stage = 0;
			} else if (ui_pin_ok(pin_value)) {
				pin_stage = 2;
			} else {
				ui_toast(T("pin.bad"));
				pin_stage = 0;
			}
			pin_typed = pin_value = 0;
		}
	}
	page_refresh(v);
}

/* the system's own reboot and poweroff: init stops the services and unmounts the disks */
static void ui_restart(int off)
{
	db_save_settings();
	ui_epg_save();
	sync();
	ui_toast(T(off ? "power.bye" : "sys.restarting"));
#ifndef GFX_HOST
	if (!vfork()) {
		execl(off ? "/sbin/poweroff" : "/sbin/reboot", off ? "poweroff" : "reboot", (char *)0);
		_exit(1);
	}
#endif
}

/* the question, after a word about a recording that would end */
static const char *with_recording(const char *key)
{
	static char text[256];

	if (!rec_active())
		return T(key);
	snprintf(text, sizeof(text), "%s\n%s", T("power.recording"), T(key));
	return text;
}

static void factory_erase(int network)
{
	db_freeze();		/* what is in memory is not written back, neither here nor by db_tick() */
	system_forget(network);
	ui_restart(0);
}

static void factory_network(int b)
{
	if (b < 0)		/* BACK: nothing is erased */
		return;
	factory_erase(b == 1);	/* the first button keeps it */
}

static void factory_done(int b)
{
	if (!b)
		ui_dialog("sys.factory", T("sys.factory_net"), "btn.keep", "btn.erase", factory_network);
}

/* ---- the USB disk: configuration and update ------------------------------------------------------------------ */
static char usb[128];

static int usb_ready(void)
{
	const char *err = system_disk(usb, sizeof(usb));

	if (err)
		ui_toast(T(err));
	return !err;
}

static void backup(struct view *v)
{
	(void)v;
	if (usb_ready())
		ui_toast(T(system_backup(usb) > 0 ? "sys.backup_done" : "sys.backup_failed"));
}

static void restore_done(int b)
{
	if (b)
		return;
	int n = system_restore(usb);

	if (n <= 0) {
		ui_toast(T("sys.restore_failed"));
		if (!n)
			return;
		/* some files are already the ones from the stick: start again with what is there, do not save over it */
	}
	db_freeze();
	ui_restart(0);
}

static void restore(struct view *v)
{
	(void)v;
	if (usb_ready())
		ui_dialog("sys.restore", with_recording("sys.restore_ask"), "btn.restore", "btn.cancel", restore_done);
}

static char chosen_image[96];	/* by its name: the list is read again when the question closes */

/* the message just given gets onto the screen before something that takes long */
static void show_message(void)
{
	int i;

	for (i = 0; i < 30 && gfx_anim_step() + gfx_frame(); i++)
		;
}

static void update_done(int b)
{
	const char *err;
	int i;

	if (b)
		return;
	for (i = 0; system_image(i) && strcmp(system_image(i)->name, chosen_image); i++)
		;
	if (!system_image(i)) {		/* the disk was taken out */
		ui_dialog("sys.update", T("upd.none"), "btn.ok", NULL, NULL);
		return;
	}
	db_save_settings();
	ui_epg_save();
	sync();
	ui_toast(T("upd.writing"));
	show_message();
	err = system_update_run(usb, i);
	if (err)
		ui_dialog("sys.update", strncmp(err, "upd.", 4) ? err : T(err), "btn.ok", NULL, NULL);
}

static int image_count(const struct page *p)
{
	(void)p;
	return system_images(usb);
}

static void image_row(const void *page, int i, struct row *r)
{
	const struct system_image *m = system_image(i);

	(void)page;
	if (!m)
		return;
	snprintf(r->label, sizeof(r->label), "%.95s", m->name);
	db_utf8_cut(r->label);
	snprintf(r->value, sizeof(r->value), "%u KiB", m->kib);
}

static void image_key(struct view *v, const struct page *p, int key, int cur)
{
	const char *err;
	char text[256];

	(void)v, (void)p;
	if (key != K_OK || !system_image(cur))
		return;
	if (rec_active()) {
		ui_toast(T("rec.busy"));
		return;
	}
	snprintf(chosen_image, sizeof(chosen_image), "%s", system_image(cur)->name);
	ui_toast(T("upd.checking"));
	show_message();
	err = system_update_check(usb, cur);
	if (err) {
		ui_dialog("sys.update", strncmp(err, "upd.", 4) ? err : T(err), "btn.ok", NULL, NULL);
		return;
	}
	snprintf(text, sizeof(text), "%s\n%s", system_image(cur)->name, T("upd.ask"));
	db_utf8_cut(text);
	ui_dialog("sys.update", text, "btn.install", "btn.cancel", update_done);
}

static const struct page pg_images = { "sys.update", FULL, { 0 }, image_count, image_row, image_key, 0, 0, 0 };

static void update(struct view *v)
{
	(void)v;
	if (!usb_ready())
		return;
	if (!system_images(usb))
		ui_dialog("sys.update", T("upd.none"), "btn.ok", NULL, NULL);
	else
		ui_open(&page_view, &pg_images);
}

static void factory(struct view *v)
{
	(void)v;
	ui_dialog("sys.factory", with_recording("sys.factory_ask"), "btn.erase", "btn.cancel", factory_done);
}

static void show_info(struct view *v)
{
	(void)v;
	ui_open(&info_view, NULL);
}

void ui_sleep_is(int minutes)
{
	set.sleep = minutes / 30;
}

static void set_sleep(struct view *v)
{
	(void)v;
	ui_sleep_set(set.sleep * 30);
}

static void apply_telnet(struct view *v)
{
	(void)v;
	if (!system_set_telnet(set.telnet)) {
		set.telnet = system_telnet();
		ui_toast(T("sys.telnet_failed"));
	}
}

static void restart_done(int b)
{
	if (b == 0)
		ui_restart(0);
}

static void off_done(int b)
{
	if (b == 0)
		ui_restart(1);
}

static void power_off(void)
{
	ui_dialog("power.off", with_recording("power.off_ask"), "power.off", "btn.cancel", off_done);
}

static void reboot_box(void)
{
	ui_dialog("power.restart", with_recording("power.restart_ask"), "power.restart", "btn.cancel", restart_done);
}

static void off_row(struct view *v)
{
	(void)v;
	power_off();
}

static void restart_row(struct view *v)
{
	(void)v;
	reboot_box();
}

static const struct opt power_opts[] = {
	{ "sys.sleep", "help.sleep", "val.off|30 min|60 min|90 min|120 min", &set.sleep, set_sleep },
	{ "sys.standby_epg", "help.standby_epg", "val.off|val.on", &set.standby_epg, 0 },
	{ "power.restart", 0, "›", 0, restart_row },
	{ "power.off", "help.off", "›", 0, off_row },
};
OPTIONS(pg_power, "set.power", power_opts);

static const struct opt copy_opts[] = {
	{ "sys.backup", "help.backup", "", 0, backup },
	{ "sys.restore", "help.restore", "›", 0, restore },
	{ "sys.update", "help.update", "›", 0, update },
};
OPTIONS(pg_copy, "sys.copy", copy_opts);

static void open_copy(struct view *v)
{
	(void)v;
	ui_open(&page_view, &pg_copy);
}

static const struct opt system_opts[] = {
	{ "sys.pin", "help.pin", "****", 0, change_pin },
	{ "sys.telnet", "help.telnet", "val.off|val.on", &set.telnet, apply_telnet },
	{ "sys.info", 0, "›", 0, show_info },
	{ "sys.copy", "help.copy", "›", 0, open_copy },
	{ "sys.factory", "help.factory", "›", 0, factory },
};
static const struct opts pg_system_opts = { system_opts, N(system_opts) };
const struct page pg_system = { "set.system", FULL, { 0 }, opt_count, opt_row, opt_key, opt_help, &pg_system_opts,
				&pin_stage, 1 };

/* ---- menu tree ----------------------------------------------------------------------------------------------- */
static const struct item tv_items[] = {
	{ "tv.channels", "help.channels", &pg_channels, 0, 0 },
	{ "tv.guide", "help.guide", 0, &epg_view, 0 },
	{ "tv.favorites", "help.favorites", &pg_favorites, 0, 0 },
	{ "tv.iptv", "help.iptv", &pg_iptv, 0, 0 },
};
MENU(pg_tv, "menu.tv", tv_items);

static const struct item radio_items[] = {
	{ "radio.sat", "help.radio_sat", &pg_radio_sat, 0, 0 },
	{ "radio.web", "help.radio_web", &pg_webradio, 0, 0 },
};
MENU(pg_radio, "menu.radio", radio_items);

static const struct item media_items[] = {
	{ "media.recordings", "help.recordings", &pg_recordings, 0, 0 },
	{ "media.browse", "help.browse", &pg_disks, 0, 0 },
	{ "media.timers", "help.timers", &pg_timers, 0, 0 },
};
MENU(pg_media, "menu.media", media_items);

/* ---- the advanced settings: the virtual tuner ---------------------------------------------------------------- */
#define VT_PORT 5678			/* minisatip's */

/* the settings are numbers: the address is kept as two */
void ui_virtual_tuner(void)
{
	net_tuner_set((uint32_t)db_get("vt.ip", 0), db_get("vt.port", VT_PORT));
}

static void vt_text(char *out, int size)
{
	uint32_t ip = db_get("vt.ip", 0);

	out[0] = 0;
	if (ip)
		snprintf(out, size, "%u.%u.%u.%u:%d", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255, db_get("vt.port", VT_PORT));
}

/* nothing typed: the box's own tuner again */
static void vt_typed(const char *text)
{
	unsigned long v, ip = 0, port = VT_PORT;
	const char *p = text;
	char *e;
	int i, ok = 1;

	for (i = 0; *text && ok && i < 4; i++, p = e + (i < 4)) {
		v = strtoul(p, &e, 10);
		ok = e > p && *p >= '0' && *p <= '9' && v < 256 && (i == 3 || *e == '.');
		ip = ip << 8 | v;
	}
	if (*text && ok && *p == ':') {
		ok = p[1] >= '0' && p[1] <= '9';
		port = strtoul(p + 1, &e, 10);
		p = e;
	}
	if (*text && (!ok || *p || !(ip >> 24) || ip >> 24 > 223 || !port || port > 65535)) {
		ui_toast(T("adv.bad"));
		return;
	}
	tv_stop();
	tv_retune_needed();
	dvb_power_off();
	db_set("vt.ip", (int)ip);
	db_set("vt.port", port);
	ui_virtual_tuner();
	if (!ui_over_stream())
		tv_zap(tv_current);
	page_refresh(ui_top());
}

static int adv_count(const struct page *p)
{
	(void)p;
	return 1;
}

static void adv_row(const void *page, int i, struct row *r)
{
	(void)page, (void)i;
	snprintf(r->label, sizeof(r->label), "%s", T("adv.tuner"));
	vt_text(r->value, sizeof(r->value));
	if (!r->value[0])
		snprintf(r->value, sizeof(r->value), "%s", T("val.off"));
}

static void adv_key(struct view *v, const struct page *p, int key, int cur)
{
	char text[32];

	(void)v, (void)p, (void)cur;
	if (key != K_OK && key != K_RIGHT)
		return;
	if (rec_active()) {
		ui_toast(T("adv.busy"));
		return;
	}
	vt_text(text, sizeof(text));
	ui_keyboard_digits();
	ui_keyboard("adv.tuner", text, 0, vt_typed);
}

static const char *adv_help(const struct page *p, int i)
{
	(void)p, (void)i;
	return T("help.vt");
}
const struct page pg_advanced = { "inst.advanced", FULL, { 0 }, adv_count, adv_row, adv_key, adv_help, 0 };

static const struct item install_items[] = {
	{ "inst.scan", "help.scan", &pg_scan, 0, 0 },
	{ "inst.antenna", "help.antenna", &pg_antenna, 0, 0 },
	{ "inst.tuner", "help.tuner", 0, &signal_view, 0 },
	{ "inst.editor", "help.editor", &pg_editor, 0, 0 },
	{ "inst.advanced", "help.advanced", &pg_advanced, 0, 0 },
};
MENU(pg_install, "menu.install", install_items);

static struct tp *job_tp;
static struct scan_job scan_job;

static void full_scan(void)
{
	int i, n = 0;

	if (ui_busy())
		return;
	/* a list of its own: the database may be edited meanwhile; the block is kept */
	if (!job_tp)
		job_tp = mem_keep(TPS * sizeof(*job_tp));
	for (i = 0; job_tp && i < ntps; i++)
		if (tps[i].sat < nsats && sats[tps[i].sat].enabled)
			job_tp[n++] = tps[i];
	scan_job = (struct scan_job){ job_tp, n };
	if (n)
		ui_open(&scan_view, &scan_job);
	else
		ui_toast(T("scan.nothing"));
}

static const struct item scan_items[] = {
	{ "scan.fast", "help.fast", &pg_fastscan, 0, 0 },
	{ "scan.full", "help.full", 0, 0, full_scan },
	{ "scan.tp", "help.tp", &pg_satellites, 0, 0 },
};
MENU(pg_scan, "inst.scan", scan_items);

static const struct opt antenna_opts[] = {
	{ "ant.diseqc", "help.diseqc", "val.off|val.on", &set.diseqc, 0 },
	{ "ant.satellites", "help.satellites", "›", 0, 0 },
};
static void antenna_key(struct view *v, const struct page *p, int key, int cur)
{
	if (key == K_RED)
		ui_open(&signal_view, NULL);
	else if (cur == 1 && (key == K_OK || key == K_RIGHT))
		ui_open(&page_view, &pg_satellites);
	else
		opt_key(v, p, key, cur);
}
static const struct opts antenna_list = { antenna_opts, N(antenna_opts) };
const struct page pg_antenna = { "inst.antenna", FULL, { "hint.signal" }, opt_count, opt_row, antenna_key, opt_help,
				 &antenna_list };

static const struct item locale_items[] = {
	{ "set.language", "help.language", &pg_language, 0, 0 },
	{ "set.time", "help.time", &pg_time, 0, 0 },
};
MENU(pg_locale, "set.locale", locale_items);

static const struct item face_items[] = {
	{ "set.look", "help.look", &pg_look, 0, 0 },
	{ "set.panel", "help.panel", &pg_panel, 0, 0 },
};
MENU(pg_face, "set.face", face_items);

static const struct item settings_items[] = {
	{ "set.av", "help.av", &pg_av, 0, 0 },
	{ "set.net", "help.net", &pg_net, 0, 0 },
	{ "set.locale", "help.locale", &pg_locale, 0, 0 },
	{ "set.face", "help.face", &pg_face, 0, 0 },
	{ "set.recording", "help.recording", &pg_recording, 0, 0 },
	{ "set.power", "help.power", &pg_power, 0, 0 },
	{ "set.system", "help.system", &pg_system, 0, 0 },
};
MENU(pg_settings, "menu.settings", settings_items);

static const struct item apps_items[] = {
	{ "tvp.title", "help.tvp", &pg_tvp, 0, 0 },
	{ "arte.title", "help.arte", &pg_arte, 0, 0 },
	{ "tv.rakuten", "help.rakuten", &pg_rakuten, 0, 0 },
};
MENU(pg_apps, "menu.apps", apps_items);

/* ---- channel lists ------------------------------------------------------------------------------------------- */
static uint8_t marked[CHANNELS / 8];		/* editor: channels ticked */

static struct channel *nth(const struct page *p, int i)
{
	return db_nth(*(const int *)p->data, i);
}

/* left and right: all the channels, then those of each satellite that has some of that kind.  With one satellite there
 * is one list */
static int chan_other(int list, int dir)
{
	int kind = LIST_KIND(list), sat, have = 0;

	if (kind == LIST_FAV)
		return kind;
	for (sat = 0; sat < nsats; sat++)
		have += db_count(LIST_OF_SAT(kind, sat)) > 0;
	if (have < 2)
		return kind;
	sat = LIST_SAT(list);
	do
		sat = (sat + 1 + dir + nsats + 1) % (nsats + 1) - 1;
	while (sat >= 0 && !db_count(LIST_OF_SAT(kind, sat)));
	return LIST_OF_SAT(kind, sat);
}

static int chan_count(const struct page *p)
{
	return db_count(*(const int *)p->data);
}

static const char *chan_name(const struct page *p)
{
	static char text[48];
	int list = *(const int *)p->data, sat = LIST_SAT(list);

	if (sat < 0 || sat >= nsats)
		return NULL;
	snprintf(text, sizeof(text), "%s · %s", LIST_KIND(list) == LIST_RADIO ? "Radio" : "TV", sats[sat].name);
	return text;
}

static void chan_row(const void *page, int i, struct row *r)
{
	int kind = *(const int *)((const struct page *)page)->data;
	const struct channel *c = db_nth(kind, i);

	if (!c)
		return;
	r->logo = c;
	snprintf(r->num, sizeof(r->num), "%d", db_number(kind, c));
	snprintf(r->label, sizeof(r->label), "%s", c->name);
	snprintf(r->value, sizeof(r->value), "%s", c->flags & CH_SCRAMBLED ? "$" : "");
}

static const struct page *shown_page;

/* what is on now, under the list */
#define CHAN_HELP_W 740		/* (draw_side) */
static const char *chan_help(const struct page *p, int i)
{
	static char text[240];
	const struct channel *c = nth(p, i);
	const struct si_event *e;
	const char *sat;
	char a[8];
	size_t n;

	if (!c)
		return T("chan.empty");
	sat = c->tp.sat < nsats ? sats[c->tp.sat].name : "";
	e = tv_event(c, 0);
	if (!e)
		return sat;
	/* the programme on one line, an empty one, the satellite: there is room for three */
	snprintf(text, sizeof(text), "%s  %.160s", ui_clock(e->start, a), e->title);
	db_utf8_cut(text);
	n = strlen(text);
	if (gfx_text_width(GFX_SMALL, text) > CHAN_HELP_W) {
		do {
			while (n && (text[--n] & 0xC0) == 0x80)
				;
			strcpy(text + n, "…");
		} while (n && gfx_text_width(GFX_SMALL, text) > CHAN_HELP_W);
		n = strlen(text);
	}
	snprintf(text + n, sizeof(text) - n, "\n\n%s", sat);
	return text;
}

/* the first channel with the words in its name, from the one after the cursor */
static void chan_find(const char *words)
{
	struct view *v = ui_top();
	int kind = *(const int *)shown_page->data, n = db_count(kind), i, at = page_cursor(v);

	for (i = 1; *words && i <= n; i++) {
		const struct channel *c = db_nth(kind, (at + i) % n);

		if (ui_has_words(c->name, words)) {
			page_goto(v, (at + i) % n);
			return;
		}
	}
	if (*words)
		ui_toast(T("epg.not_found"));
}

static void sorted(int b)
{
	if (b)
		return;
	if (!db_sort(*(const int *)shown_page->data)) {
		ui_toast(T("edit.no_memory"));
		return;
	}
	memset(marked, 0, sizeof(marked));	/* they are by place */
	db_save_channels();
	page_top(ui_top());
	ui_toast(T(db_channels_unsaved() ? "save.failed" : "chan.sorted"));
}

/* the channel watched, where the list has it */
static int chan_start(const struct page *p)
{
	return tv_current ? db_index(*(const int *)p->data, tv_current) : -1;
}

/* digits: the cursor goes to the channel with the number typed so far */
#define TYPED_MS 2000
static void chan_number(struct view *v, const struct page *p, int digit)
{
	static uint32_t at;
	static int typed;
	uint32_t now = gfx_now();
	int kind = *(const int *)p->data;
	struct channel *c;

	typed = now - at < TYPED_MS && typed < 1000 ? typed * 10 + digit : digit;
	at = now;
	c = typed ? db_by_number(kind, typed) : NULL;
	if (c)
		page_goto(v, db_index(kind, c));
	if (typed)
		ui_toast_number(typed, c ? c->name : "—");
}

static int k_all_tv = LIST_TV, k_radio = LIST_RADIO;	/* which list each page shows: left and right change it */

const struct page *ui_list_page(int list)
{
	const struct page *p = LIST_KIND(list) == LIST_FAV ? &pg_favorites :
			       LIST_KIND(list) == LIST_RADIO ? &pg_radio_sat : &pg_channels;

	if (LIST_KIND(list) == LIST_ALL)
		list = LIST_TV;
	if (LIST_SAT(list) >= 0 && !db_count(list))	/* the satellite has no channels any more */
		list = LIST_KIND(list);
	if (p != &pg_favorites)
		*(p == &pg_radio_sat ? &k_radio : &k_all_tv) = list;
	return p;
}

static void chan_key(struct view *v, const struct page *p, int key, int cur)
{
	struct channel *c = nth(p, cur);

	if (key == K_RED) {		/* TV, favourites, radio in turn */
		static const struct page *const next[3] = { &pg_channels, &pg_favorites, &pg_radio_sat };
		int i;

		for (i = 0; i < 3 && next[i] != p; i++)
			;
		page_switch(v, next[(i + 1) % 3]);
		return;
	}
	if (key == K_LIST || (key == K_FAV && p == &pg_favorites)) {	/* the key that opened it closes it */
		ui_close();
		return;
	}
	if (key == K_FAV) {
		page_switch(v, &pg_favorites);
		return;
	}
	shown_page = p;
	if (key == K_TVRADIO) {
		page_switch(v, p == &pg_radio_sat ? &pg_channels : &pg_radio_sat);
		return;
	}
	if (key == K_LEFT || key == K_RIGHT) {
		int list = *(const int *)p->data, next = chan_other(list, key == K_LEFT ? -1 : 1);

		if (next != list)
			page_switch(v, ui_list_page(next));
		return;
	}

	if (!c)
		return;
	if (key >= K_0 && key <= K_9) {
		chan_number(v, p, key - K_0);
	} else if (key == K_OK) {
		ui_zap(c, *(const int *)p->data);
	} else if (key == K_INFO) {
		if (tv_event(c, 0))
			ui_detail(c, tv_event(c, 0), *(const int *)p->data);
		else
			ui_toast(T("epg.none"));
	} else if (key == K_GREEN) {
		ui_dialog("chan.sort", T(p == &pg_favorites ? "chan.sort_fav" : "chan.sort_ask"), "btn.ok", "btn.cancel", sorted);
	} else if (key == K_YELLOW) {
		db_fav_toggle(c);
		db_channels_changed();
		ui_toast(T(c->flags & CH_FAV ? "chan.fav_added" : "chan.fav_removed"));
		page_refresh(v);
	} else if (key == K_BLUE) {
		ui_keyboard("chan.search", "", 0, chan_find);
	}
}

static const int k_fav = LIST_FAV;

const struct page pg_channels = { "tv.channels", LEFT, { "hint.list", "hint.sort", "hint.fav", "hint.find" },
				  chan_count, chan_row, chan_key, chan_help, &k_all_tv, .start = chan_start,
				  .name = chan_name };
const struct page pg_favorites = { "tv.favorites", LEFT, { "hint.list", "hint.sort", "hint.fav", "hint.find" },
				   chan_count, chan_row, chan_key, chan_help, &k_fav, .start = chan_start };
const struct page pg_radio_sat = { "radio.sat", LEFT, { "hint.list", "hint.sort", "hint.fav", "hint.find" },
				   chan_count, chan_row, chan_key, chan_help, &k_radio, .start = chan_start,
				   .name = chan_name };

/* the channel list of what is watched, with the search over it */
void ui_find_channel(int list)
{
	shown_page = ui_list_page(list);
	ui_open(&page_view, shown_page);
	ui_keyboard("chan.search", "", 0, chan_find);
}

static struct channel *edited;
static int moving;		/* the arrows carry the channel */
static int pin_given;		/* for the locks, until the editor is left */
static int leave_key;
static const struct page pg_edit_fav, pg_edit_radio;

static void editor_row(const void *page, int i, struct row *r)
{
	int kind = *(const int *)((const struct page *)page)->data;
	const struct channel *c = db_nth(kind, i);

	if (!c)
		return;
	r->logo = c;
	snprintf(r->num, sizeof(r->num), "%d", db_number(kind, c));
	snprintf(r->label, sizeof(r->label), "%s", c->name);
	r->check = marked[i / 8] >> (i % 8) & 1;
	snprintf(r->value, sizeof(r->value), "%s%s%s", moving && c == edited ? "▲▼  " : "",
		 c->flags & CH_LOCKED ? "PIN  " : "", kind != LIST_FAV && c->flags & CH_FAV ? "★" : "");
}

static const char *editor_help(const struct page *p, int i)
{
	(void)p, (void)i;
	return T("edit.keys");
}

/* before a change */
static int editing(void)
{
	if (!db_edit_begin())
		return 1;
	ui_toast(T("edit.no_memory"));
	return 0;
}

static void chan_renamed(const char *text)
{
	if (edited && *text && strcmp(text, edited->name) && editing()) {
		snprintf(edited->name, sizeof(edited->name), "%s", text);
		edited->flags |= CH_RENAMED;
		page_refresh(ui_top());
	}
}

/* the ticked ones, else the one under the cursor */
static void each_chosen(int kind, void (*act)(int kind, struct channel *c))
{
	int i, n = db_count(kind), any = 0;

	if (!editing())
		return;
	/* from the end, so that positions stay */
	for (i = n - 1; i >= 0; i--)
		if (marked[i / 8] >> (i % 8) & 1) {
			any = 1;
			act(kind, db_nth(kind, i));
		}
	if (!any && edited)
		act(kind, edited);
	memset(marked, 0, sizeof(marked));
}

static void delete_one(int kind, struct channel *c)
{
	if (kind == LIST_FAV)			/* out of the favourites, not out of the list */
		db_fav_toggle(c);
	else if (rec_active() && c == rec_channel())	/* the recording holds on to it */
		ui_toast(T("rec.busy"));
	else
		db_delete(c);
}

static int fav_to;

static void fav_one(int kind, struct channel *c)
{
	(void)kind;
	if ((c->flags & CH_FAV ? 0 : 1) == fav_to)
		db_fav_toggle(c);
}

static int lock_to;

static void lock_one(int kind, struct channel *c)
{
	(void)kind;
	c->flags = lock_to ? c->flags | CH_LOCKED : c->flags & ~CH_LOCKED;
}

static int lock_kind;

static void lock_chosen(void)
{
	if (!edited)
		return;
	lock_to = !(edited->flags & CH_LOCKED);
	each_chosen(lock_kind, lock_one);
	page_refresh(ui_top());
}

static void lock_pin(int ok)
{
	if (!ok) {
		ui_toast(T("pin.bad"));
		return;
	}
	pin_given = 1;
	lock_chosen();
}

static int any_locked(int kind)
{
	int i, n = db_count(kind), any = 0;

	for (i = 0; i < n; i++)
		if (marked[i / 8] >> (i % 8) & 1) {
			any = 1;
			if (db_nth(kind, i)->flags & CH_LOCKED)
				return 1;
		}
	return !any && edited && edited->flags & CH_LOCKED;
}

static void delete_chosen(void)
{
	each_chosen(lock_kind, delete_one);
	page_refresh(ui_top());
}

static void delete_pin(int ok)
{
	if (!ok) {
		ui_toast(T("pin.bad"));
		return;
	}
	pin_given = 1;
	delete_chosen();
}

static void editor_key(struct view *v, const struct page *p, int key, int cur)
{
	int kind = *(const int *)p->data;
	struct channel *c = db_nth(kind, cur);

	if (!moving && key == K_TVRADIO) {
		memset(marked, 0, sizeof(marked));
		page_switch(v, p == &pg_edit_radio ? &pg_editor : &pg_edit_radio);
		return;
	}
	if (!moving && (key == K_LEFT || key == K_RIGHT)) {
		static const struct page *const lists[3] = { &pg_editor, &pg_edit_fav, &pg_edit_radio };
		int i;

		for (i = 0; i < 2 && lists[i] != p; i++)
			;
		memset(marked, 0, sizeof(marked));
		page_switch(v, lists[(i + (key == K_LEFT ? 2 : 1)) % 3]);
		return;
	}
	if (!c)
		return;
	if (moving) {
		int step = key == K_UP ? -1 : key == K_DOWN ? 1 : 0;

		if (step && cur + step >= 0 && cur + step < db_count(kind)) {
			db_move(kind, c, step);
			page_refresh(v);
			page_goto(v, cur + step);
		} else if (key == K_OK || key == K_YELLOW) {
			moving = 0;
			page_refresh(v);
		}
		return;
	}
	edited = c;
	if (key == K_OK) {
		marked[cur / 8] ^= 1 << (cur % 8);
	} else if (key == K_RED) {
		lock_kind = kind;
		/* a locked one deleted would come back from a scan without its lock (out of the favourites is no deletion) */
		if (kind != LIST_FAV && !pin_given && any_locked(kind))
			ui_pin(delete_pin);
		else
			delete_chosen();
		return;
	} else if (key == K_GREEN) {
		ui_keyboard("edit.rename", c->name, 0, chan_renamed);
		return;
	} else if (key == K_YELLOW && editing()) {
		moving = 1;
		memset(marked, 0, sizeof(marked));
	} else if (key == K_BLUE) {
		lock_kind = kind;
		if (pin_given)
			lock_chosen();
		else
			ui_pin(lock_pin);
		return;
	} else if (key == K_FAV) {
		fav_to = !(c->flags & CH_FAV);
		each_chosen(kind, fav_one);
	}
	page_refresh(v);
}

static void editor_close(int keep)
{
	db_edit_end(keep, tv_forget);
	if (keep)			/* the timers of a channel go with it */
		timers_drop_lost();
	ui_relock();
}

static void editor_answer(int b)
{
	if (b < 0)		/* back in the question: on with the editing */
		return;
	editor_close(b == 0);
	if (leave_key == K_MENU)
		ui_picture();
	else
		ui_close();
	if (b == 0 && db_channels_unsaved())
		ui_toast(T("edit.not_saved"));
}

static int editor_leave(int key)
{
	char text[256];

	if (moving) {		/* "back" puts the channel down first */
		moving = 0;
		page_refresh(ui_top());
		return 1;
	}
	if (!db_edit_open())
		return 0;
	if (!db_edit_changed()) {	/* or put back as it was */
		db_edit_drop();
		return 0;
	}
	leave_key = key;
	if (timers_lost())
		snprintf(text, sizeof(text), "%s\n%s %d", T("edit.save_ask"), T("edit.timers"), timers_lost());
	else
		snprintf(text, sizeof(text), "%s", T("edit.save_ask"));
	ui_dialog("inst.editor", text, "btn.save", "btn.discard", editor_answer);
	return 1;
}

/* taken away without an answer (a timer, standby): as it was */
static void editor_left(void)
{
	if (db_edit_open())
		editor_close(0);
	moving = pin_given = 0;
	edited = NULL;
	memset(marked, 0, sizeof(marked));
}

#define EDITOR(title, kind)	{ title, FULL, { "hint.delete", "hint.rename", "hint.move", "hint.lock" }, \
				  chan_count, editor_row, editor_key, editor_help, kind, &moving, 0, editor_leave, editor_left, chan_start }

/* all of the kind, whichever satellite the lists for watching show */
static const int k_edit_tv = LIST_TV, k_edit_radio = LIST_RADIO;
const struct page pg_editor = EDITOR("edit.tv", &k_edit_tv);
static const struct page pg_edit_fav = EDITOR("edit.fav", &k_fav);
static const struct page pg_edit_radio = EDITOR("edit.radio", &k_edit_radio);

/* ---- audio and subtitle tracks of the channel watched --------------------------------------------------------- */
static const char *lang_name(const char *code)
{
	static const struct { char code[4], key[9]; } known[] = {
		{ "pol", "lang.pol" }, { "eng", "lang.eng" }, { "ger", "lang.ger" }, { "deu", "lang.ger" },
		{ "fre", "lang.fre" }, { "fra", "lang.fre" },
	};
	int i;

	for (i = 0; i < N(known); i++)
		if (!strcmp(code, known[i].code))
			return T(known[i].key);
	return code[0] ? code : "?";
}

static int audio_count(const struct page *p)
{
	(void)p;
	return tv_current ? tv_current->es.naudio : 0;
}

static void audio_row(const void *page, int i, struct row *r)
{
	static const char *const kind[5] = { "MPEG", "AAC", "AC-3", "E-AC-3", "DTS" };
	const struct si_track *t;

	(void)page;
	if (!tv_current || i >= tv_current->es.naudio)
		return;
	t = &tv_current->es.audio[i];
	snprintf(r->label, sizeof(r->label), "%s", lang_name(t->lang));
	snprintf(r->value, sizeof(r->value), "%s", kind[t->kind % 5]);
	r->check = tv_audio(tv_current) == i;
}

/* the remote's TEXT, AUDIO and SUBTITLE keys (red, green, yellow) in the lists of tracks: the list's own closes it,
 * the others go straight to theirs */
static void track_key(struct view *v, const struct page *p, int key)
{
	const struct page *to = key == K_GREEN ? &pg_audio : key == K_YELLOW ? &pg_subtitles : NULL;

	if (to == &pg_audio && to != p && !audio_count(to)) {
		ui_toast(T("track.none"));
	} else if (to && to != p) {
		page_switch(v, to);
	} else if (to) {
		ui_close();
	} else if (key == K_RED && ui_has_teletext()) {
		ui_close();
		ui_open(&teletext_view, NULL);
	} else if (key == K_RED && tv_current) {
		ui_toast(T("ttx.none"));
	}
}

static void audio_key(struct view *v, const struct page *p, int key, int cur)
{
	if (key != K_OK) {
		track_key(v, p, key);
		return;
	}
	if (tv_current && cur < tv_current->es.naudio && cur != tv_audio(tv_current)) {
		tv_choose_audio(tv_current, cur);
		tv_replay();
		db_channels_changed();
	}
	ui_close();
}

static int audio_start(const struct page *p)
{
	(void)p;
	return tv_current ? tv_audio(tv_current) : -1;
}

static int sub_count(const struct page *p)
{
	(void)p;
	return tv_current ? 1 + tv_current->es.nsubs : 1;
}

static void sub_row(const void *page, int i, struct row *r)
{
	(void)page;
	r->check = (tv_current ? tv_sub(tv_current) : 0) == i;
	if (!i || !tv_current) {
		snprintf(r->label, sizeof(r->label), "%s", T("val.off"));
	} else {
		const struct si_track *t = &tv_current->es.subs[i - 1];

		snprintf(r->label, sizeof(r->label), "%s", lang_name(t->lang));
		snprintf(r->value, sizeof(r->value), "%s", t->kind ? T("track.ttx") : "DVB");
	}
}

static void sub_key(struct view *v, const struct page *p, int key, int cur)
{
	if (key != K_OK) {
		track_key(v, p, key);
		return;
	}
	if (tv_current && cur != tv_sub(tv_current)) {
		tv_choose_sub(tv_current, cur);
		db_channels_changed();
	}
	ui_close();
}

static int sub_start(const struct page *p)
{
	(void)p;
	return tv_current ? tv_sub(tv_current) : -1;
}

const struct page pg_audio = { "track.audio", RIGHT, { 0 }, audio_count, audio_row, audio_key, 0, 0,
			       .start = audio_start };
const struct page pg_subtitles = { "track.subtitles", RIGHT, { 0 }, sub_count, sub_row, sub_key, 0, 0,
				   .start = sub_start };

/* ---- satellites and transponders ----------------------------------------------------------------------------- */
static int cur_sat;		/* whose transponders are listed */

static int sat_count(const struct page *p)
{
	(void)p;
	return nsats;
}

static void sat_row(const void *page, int i, struct row *r)
{
	(void)page;
	snprintf(r->label, sizeof(r->label), "%s", sats[i].name);
	if (!sats[i].enabled)
		snprintf(r->value, sizeof(r->value), "%s", T("val.off"));
	else if (sats[i].port >= 0)
		snprintf(r->value, sizeof(r->value), "DiSEqC %c", 'A' + sats[i].port);
	else
		snprintf(r->value, sizeof(r->value), "DiSEqC: %s", T("val.none"));
	r->arrows = sats[i].enabled;
}

static const char *sats_help(const struct page *p, int i)
{
	(void)p, (void)i;
	return T("help.sat_keys");
}

static void sats_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)p;
	if (key == K_SAT) {
		ui_close();
	} else if (key == K_OK) {
		cur_sat = cur;
		ui_open(&page_view, &pg_transponders);
	} else if (key == K_YELLOW) {
		sats[cur].enabled = !sats[cur].enabled;
		if (db_save_tps())
			ui_toast(T("save.failed"));
		page_refresh(v);
	} else if ((key == K_LEFT || key == K_RIGHT) && sats[cur].enabled) {	/* the switch port: off, A..D */
		sats[cur].port = (sats[cur].port + 1 + (key == K_RIGHT ? 1 : 4)) % 5 - 1;
		if (db_save_tps())
			ui_toast(T("save.failed"));
		page_refresh(v);
	}
}

const struct page pg_satellites = { "ant.satellites", FULL, { 0, 0, "hint.toggle" }, sat_count, sat_row, sats_key, sats_help,
				    0 };

/* the n'th transponder of the satellite */
static int tp_index(int n)
{
	int i;

	for (i = 0; i < ntps; i++)
		if (tps[i].sat == cur_sat && !n--)
			return i;
	return -1;
}

static int tp_count(const struct page *p)
{
	int i, n = 0;

	(void)p;
	for (i = 0; i < ntps; i++)
		n += tps[i].sat == cur_sat;
	return n;
}

static void tp_row(const void *page, int i, struct row *r)
{
	int t = tp_index(i);

	(void)page;
	if (t < 0)
		return;
	snprintf(r->num, sizeof(r->num), "%d", i + 1);
	snprintf(r->label, sizeof(r->label), "%u %c  %u  %s", tps[t].khz / 1000, tps[t].pol_h ? 'H' : 'V', tps[t].ksym,
		 dvb_fec_name[tps[t].fec & 7]);
	snprintf(r->value, sizeof(r->value), "%s", tps[t].s2 ? "DVB-S2" : "DVB-S");
}

static const char *tps_name(const struct page *p)
{
	(void)p;
	return cur_sat < nsats ? sats[cur_sat].name : NULL;	/* (both do not fit) */
}

static struct tp one_tp;
static const struct scan_job one_job = { &one_tp, 1 };

static void tp_edit_start(int i);
void ui_edit_tp(int index);

static void tp_deleted(int b)
{
	int i;

	if (b)
		return;
	db_tp_delete(tp_index(page_cursor(ui_top())));
	i = db_save_tps();
	page_refresh(ui_top());
	ui_toast(T(i ? "save.failed" : "edit.deleted"));
}

static void tps_key(struct view *v, const struct page *p, int key, int cur)
{
	int t = tp_index(cur);

	(void)v, (void)p;
	if (key == K_GREEN || (key == K_YELLOW && t >= 0)) {
		ui_edit_tp(key == K_GREEN ? -1 : t);
	} else if (t < 0) {
		return;
	} else if ((key == K_OK || key == K_BLUE) && ui_busy()) {
		return;
	} else if (key == K_OK) {
		one_tp = tps[t];
		ui_open(&scan_view, &one_job);
	} else if (key == K_RED) {
		ui_dialog("edit.delete", T("tp.delete_ask"), "btn.delete", "btn.cancel", tp_deleted);
	} else if (key == K_BLUE) {
		one_tp = tps[t];
		ui_open(&signal_view, &one_tp);
	}
}

const struct page pg_transponders = { "ant.transponders", FULL,
				      { "hint.delete", "hint.add", "hint.edit", "hint.signal" },
				      tp_count, tp_row, tps_key, 0, 0, .name = tps_name };

static struct tp edit_tp;
static int edit_index = -1;		/* -1: a new one */
static int e_pol, e_sys, e_mod, e_fec;
static char freq_text[16] = "", rate_text[16] = "";

static void edit_texts(void)
{
	snprintf(freq_text, sizeof(freq_text), "%u MHz", (unsigned)(edit_tp.khz / 1000));
	snprintf(rate_text, sizeof(rate_text), "%u kS/s", (unsigned)edit_tp.ksym);
}

static void tp_edit_start(int i)
{
	edit_index = i;
	edit_tp = i >= 0 ? tps[i] : (struct tp){ cur_sat, 1, 1, 1, 0, 11000000, 27500 };
	e_pol = edit_tp.pol_h, e_sys = !edit_tp.s2, e_mod = edit_tp.mod, e_fec = edit_tp.fec;
	edit_texts();
}

static void freq_done(const char *text)
{
	int mhz = atoi(text);

	if (mhz >= 3000 && mhz <= 13000)
		edit_tp.khz = mhz * 1000;
	else
		ui_toast(T("num.range"));
	edit_texts();
	page_refresh(ui_top());
}

static void rate_done(const char *text)
{
	int k = atoi(text);

	if (k >= 1000 && k <= 45000)
		edit_tp.ksym = k;
	else
		ui_toast(T("num.range"));
	edit_texts();
	page_refresh(ui_top());
}

static void enter_freq(struct view *v)
{
	char now[8];

	(void)v;
	snprintf(now, sizeof(now), "%u", (unsigned)(edit_tp.khz / 1000));
	ui_number("tp.freq", now, 5, freq_done);
}

static void enter_rate(struct view *v)
{
	char now[8];

	(void)v;
	snprintf(now, sizeof(now), "%u", (unsigned)edit_tp.ksym);
	ui_number("tp.rate", now, 5, rate_done);
}

static void tp_save(struct view *v)
{
	int i;

	(void)v;
	edit_tp.pol_h = e_pol, edit_tp.s2 = !e_sys, edit_tp.mod = e_sys ? 0 : e_mod, edit_tp.fec = e_fec;
	for (i = 0; i < ntps; i++)
		if (i != edit_index && tps[i].sat == edit_tp.sat && tps[i].khz == edit_tp.khz && tps[i].pol_h == edit_tp.pol_h) {
			ui_toast(T("tp.exists"));
			return;
		}
	if (edit_index >= 0)
		tps[edit_index] = edit_tp;
	else if (ntps < TPS)
		tps[ntps++] = edit_tp;
	else {
		ui_toast(T("edit.full"));
		return;
	}
	i = db_save_tps();
	ui_close();
	if (edit_index < 0)		/* it is the last one: the cursor on it */
		page_goto(ui_top(), tp_count(NULL) - 1);
	ui_toast(T(i ? "save.failed" : "edit.saved"));
}

/* DVB-S has QPSK only */
static void one_modulation(struct view *v)
{
	(void)v;
	if (e_sys)
		e_mod = 0;
}

static const struct opt tp_opts[] = {
	{ "tp.freq", 0, freq_text, 0, enter_freq }, { "tp.rate", 0, rate_text, 0, enter_rate },
	{ "tp.pol", 0, "V|H", &e_pol, 0 }, { "tp.system", 0, "DVB-S2|DVB-S", &e_sys, one_modulation },
	{ "tp.mod", 0, "QPSK|8PSK|16APSK", &e_mod, one_modulation }, { "tp.fec", 0, "Auto|1/2|2/3|3/4|5/6|7/8|8/9|9/10", &e_fec, 0 },
	{ "tp.save", 0, "", 0, tp_save },
};
OPTIONS(pg_tp_edit, "tp.edit", tp_opts);

void ui_edit_tp(int index)
{
	tp_edit_start(index);
	ui_open(&page_view, &pg_tp_edit);
}

/* ---- timers -------------------------------------------------------------------------------------------------- */
static struct timer draft;
static int draft_ch, draft_list;	/* its channel: the number in the list of its kind */
static struct timer draft_old;		/* the timer being edited */
static int draft_edits;

static void timer_when(const struct timer *t, char *out, int size)
{
	struct tm tm;
	char a[8], b[8], day[8], date[8];
	const char *when = date;

	/* the date of one that comes once; else the days it comes on (both, with the hours, do not fit) */
	localtime_r(&t->start, &tm);
	snprintf(date, sizeof(date), "%02d.%02d", tm.tm_mday % 100, (tm.tm_mon + 1) % 100);
	snprintf(day, sizeof(day), "day.%d", tm.tm_wday % 7);
	if (t->repeat)
		when = T(t->repeat == TM_DAILY ? "val.daily" : t->repeat == TM_WEEKLY ? day : "val.workdays");
	snprintf(out, size, "%s  %s–%s", when, ui_clock(t->start, a), ui_clock(t->end, b));
}

static int timers_count(const struct page *p)
{
	(void)p;
	return ntimers;
}

static void timers_row(const void *page, int i, struct row *r)
{
	const struct timer *t = &timers[i];
	const struct channel *c = timer_channel(t);

	(void)page;
	if (i >= ntimers)
		return;
	snprintf(r->label, sizeof(r->label), "%s%s%.60s", c ? c->name : "?", t->title[0] ? " – " : "", t->title);
	timer_when(t, r->value, sizeof(r->value));
}

static struct timer doomed_timer;	/* the one the question is about: the list may change meanwhile */

static void timer_deleted(int b)
{
	if (b)
		return;
	if (timer_drop(timer_find(&doomed_timer)))
		ui_toast(T("save.failed"));
	page_refresh(ui_top());
}

static const char *timers_help(const struct page *p, int i)
{
	static char text[160];
	const struct channel *c;

	(void)p;
	if (i >= ntimers)
		return ntimers ? NULL : T("chan.empty");
	c = timer_channel(&timers[i]);		/* whole: in the row there is seldom room for the title */
	snprintf(text, sizeof(text), "%s\n%s", c ? c->name : "?", timers[i].title);
	return text;
}

static void new_timer(void)
{
	memset(&draft, 0, sizeof(draft));
	draft_edits = 0;
	draft_list = tv_current && tv_current->flags & CH_RADIO ? LIST_RADIO : LIST_TV;
	draft_ch = tv_current ? db_index(draft_list, tv_current) : 0;
	if (draft_ch < 0)
		draft_ch = 0;
	draft.start = (ui_time() / 300 + 2) * 300;
	draft.end = draft.start + 3600;
	ui_open(&page_view, &pg_timer_edit);
}

static void edit_timer(int i)
{
	const struct channel *c = timer_channel(&timers[i]);

	draft = draft_old = timers[i];
	draft_edits = 1;
	draft_list = c && c->flags & CH_RADIO ? LIST_RADIO : LIST_TV;
	draft_ch = c ? db_index(draft_list, c) : -1;	/* -1: to be chosen */
	ui_open(&page_view, &pg_timer_edit);
}

static void timers_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (key == K_GREEN) {
		new_timer();
	} else if ((key == K_OK || key == K_YELLOW) && cur < ntimers) {
		edit_timer(cur);
	} else if (key == K_RED && cur < ntimers) {
		struct row r = { 0 };
		char text[320];

		doomed_timer = timers[cur];
		timers_row(NULL, cur, &r);
		snprintf(text, sizeof(text), "%s\n%s", r.label, r.value);
		ui_dialog("edit.delete", text, "btn.delete", "btn.cancel", timer_deleted);
	}
}

const struct page pg_timers = { "media.timers", FULL, { "hint.delete", "hint.add", "hint.edit" }, timers_count, timers_row,
				timers_key, timers_help, 0 };

/* a timer, new or edited: left and right change the value */
static int edit_count(const struct page *p)
{
	(void)p;
	return 7;
}

static void edit_row(const void *page, int i, struct row *r)
{
	static const char *const label[7] = { "timer.channel", "timer.date", "timer.from", "timer.to", "timer.repeat",
					      "timer.action", "timer.save" };
	static const char *const rep[4] = { "val.once", "val.daily", "val.weekly", "val.workdays" };
	const struct channel *c = db_nth(draft_list, draft_ch);
	struct tm tm;
	char a[8];

	(void)page;
	snprintf(r->label, sizeof(r->label), "%s", T(label[i]));
	r->arrows = i < 6;
	localtime_r(&draft.start, &tm);
	if (i == 0)
		snprintf(r->value, sizeof(r->value), "%.60s", c ? c->name : "—");
	else if (i == 1)
		snprintf(r->value, sizeof(r->value), "%02d.%02d.%d", tm.tm_mday, tm.tm_mon + 1, tm.tm_year + 1900);
	else if (i == 2)
		snprintf(r->value, sizeof(r->value), "%s", ui_clock(draft.start, a));
	else if (i == 3)
		snprintf(r->value, sizeof(r->value), "%s", ui_clock(draft.end, a));
	else if (i == 4)
		snprintf(r->value, sizeof(r->value), "%s", T(rep[draft.repeat]));
	else if (i == 5)
		snprintf(r->value, sizeof(r->value), "%s", T(draft.action ? "val.switch" : "val.record"));
}

static void draft_save(void)
{
	int old = draft_edits ? timer_find(&draft_old) : -1;	/* (it may have had its turn meanwhile) */
	const char *err;

	if (draft.sid != draft_old.sid || draft.tsid != draft_old.tsid)		/* the title was of the other channel */
		draft.title[0] = 0;
	err = timer_change(old, &draft);
	if (!err)
		ui_close();
	ui_toast(T(err ? err : "timer.saved"));
}

static void draft_pin(int ok)
{
	if (ok)
		draft_save();
	else
		ui_toast(T("pin.bad"));
}

static void typed_channel(const char *text)
{
	struct channel *c = db_by_number(draft_list, atoi(text));

	if (c)
		draft_ch = db_index(draft_list, c);
	else
		ui_toast(T("timer.no_number"));
	page_refresh(page_shown());
}

/* DDMM: the next such day */
static void typed_date(const char *text)
{
	int v = atoi(text), day = v / 100, month = v % 100, i;
	long len = draft.end - draft.start;
	time_t now = ui_time();
	struct tm today, tm;

	localtime_r(&now, &today);
	for (i = 0; i < 9 && strlen(text) == 4; i++) {		/* (the 29th of February: up to eight years) */
		time_t t;

		localtime_r(&draft.start, &tm);
		tm.tm_mday = day, tm.tm_mon = month - 1, tm.tm_year = today.tm_year + i, tm.tm_isdst = -1;
		t = mktime(&tm);
		if (tm.tm_mday != day || tm.tm_mon != month - 1 ||
		    (!i && (month - 1 < today.tm_mon || (month - 1 == today.tm_mon && day < today.tm_mday))))
			continue;
		draft.start = t, draft.end = t + len;
		page_refresh(page_shown());
		return;
	}
	ui_toast(T("num.range"));
}

/* HHMM on the day the timer begins; -1: no such time */
static time_t typed_time(const char *text)
{
	int v = atoi(text);
	struct tm tm;

	if (strlen(text) < 3 || v / 100 > 23 || v % 100 > 59)
		return -1;
	localtime_r(&draft.start, &tm);
	tm.tm_hour = v / 100, tm.tm_min = v % 100, tm.tm_sec = 0, tm.tm_isdst = -1;
	return mktime(&tm);
}

static void typed_from(const char *text)
{
	long len = draft.end - draft.start;
	time_t t = typed_time(text);

	if (t < 0)
		ui_toast(T("num.range"));
	else
		draft.start = t, draft.end = t + len, draft.before = draft.after = 0;
	page_refresh(page_shown());
}

static void typed_to(const char *text)
{
	time_t t = typed_time(text);

	if (t >= 0 && t < draft.start)		/* past midnight */
		t = timer_shift_days(t, 1);
	if (t < 0 || t == draft.start)
		ui_toast(T("num.range"));
	else
		draft.end = t, draft.after = 0;
	page_refresh(page_shown());
}

static const char *edit_help(const struct page *p, int i)
{
	(void)p;
	return i < 4 ? T("help.timer_type") : NULL;
}

static void edit_type(int cur, int key)
{
	static const char *const title[4] = { "timer.type_channel", "timer.type_date", "timer.type_time", "timer.type_time" };
	static void (*const done[4])(const char *) = { typed_channel, typed_date, typed_from, typed_to };
	char now[8] = "", a[8] = "";
	struct tm tm;

	if (cur == 0 && draft_ch >= 0) {
		snprintf(now, sizeof(now), "%d", db_number(draft_list, db_nth(draft_list, draft_ch)));
	} else if (cur == 1) {
		localtime_r(&draft.start, &tm);
		snprintf(now, sizeof(now), "%02d%02d", tm.tm_mday % 100, (tm.tm_mon + 1) % 100);
	} else if (cur > 1) {
		ui_clock(cur == 2 ? draft.start : draft.end, a);
		snprintf(now, sizeof(now), "%.2s%.2s", a, a + 3);
	}
	ui_number(title[cur], now, 4, done[cur]);
	if (key >= K_0 && key <= K_9)		/* the first digit */
		ui_key(key);
}

static void edit_key(struct view *v, const struct page *p, int key, int cur)
{
	int d = key == K_LEFT ? -1 : 1, n = db_count(draft_list);
	long len = draft.end - draft.start;
	const struct channel *c = db_nth(draft_list, draft_ch);

	(void)p;
	if (cur == 6 && key == K_OK) {
		if (!c) {
			ui_toast(T("timer.no_channel"));
			return;
		}
		draft.sat = c->tp.sat, draft.onid = c->onid, draft.tsid = c->tsid, draft.sid = c->sid;
		if (draft.action == TM_RECORD && c->flags & CH_LOCKED)
			ui_pin(draft_pin);	/* the timer itself then needs none */
		else
			draft_save();
		return;
	}
	if (cur < 4 && (key == K_OK || (key >= K_0 && key <= K_9))) {
		edit_type(cur, key);
		return;
	}
	if (key != K_LEFT && key != K_RIGHT && key != K_OK)
		return;
	if (cur == 0 && n)
		draft_ch = draft_ch < 0 ? 0 : (draft_ch + d + n) % n;
	else if (cur == 1)
		draft.start = timer_shift_days(draft.start, d), draft.end = draft.start + len;
	else if (cur == 2)
		draft.start += d * 300, draft.end = draft.start + len, draft.before = draft.after = 0;
	else if (cur == 3)
		draft.end = draft.start + ((len + d * 300 - 300 + 86400) % 86400) + 300, draft.after = 0;
	else if (cur == 4)
		draft.repeat = (draft.repeat + d + 4) % 4;
	else if (cur == 5)
		draft.action = !draft.action;
	page_refresh(v);
}

const struct page pg_timer_edit = { "timer.edit", FULL, { 0 }, edit_count, edit_row, edit_key, edit_help, 0 };

/* ---- recordings ---------------------------------------------------------------------------------------------- */
#define RECS 128
static struct rec_file { char name[200]; long long size; } *recs;
static int nrecs;
static char rec_dir[96], rec_path[300];

static int newest_first(const void *a, const void *b)
{
	return strcmp(((const struct rec_file *)b)->name, ((const struct rec_file *)a)->name);
}

static const char *recs_why;	/* there is no list: the language key */
static char doomed_rec[200];	/* the one the question is about: the list may change meanwhile */

static int recs_count(const struct page *p)
{
	struct dirent *e;
	struct stat sb;
	DIR *d;

	(void)p;
	nrecs = 0;
	if (!recs)
		recs = mem_keep(RECS * sizeof(*recs));
	recs_why = disk_recordings(rec_dir, sizeof(rec_dir), 0);
	if (!recs || recs_why || !(d = opendir(rec_dir)))
		return 0;
	while ((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		int at = nrecs, i;

		if (e->d_name[0] == '.' || n < 4 || n >= sizeof(recs[0].name) || strcmp(e->d_name + n - 3, ".ts"))
			continue;
		if (nrecs == RECS) {		/* full: in place of the oldest, when newer (the names are dates) */
			for (at = 0, i = 1; i < RECS; i++)
				if (strcmp(recs[i].name, recs[at].name) < 0)
					at = i;
			if (strcmp(e->d_name, recs[at].name) < 0)
				continue;
		} else {
			nrecs++;
		}
		snprintf(rec_path, sizeof(rec_path), "%s/%s", rec_dir, e->d_name);
		memcpy(recs[at].name, e->d_name, n + 1);
		recs[at].size = stat(rec_path, &sb) ? 0 : sb.st_size;
	}
	closedir(d);
	qsort(recs, nrecs, sizeof(recs[0]), newest_first);	/* the names begin with date and time */
	return nrecs;
}

static void size_text(char *out, size_t n, long long bytes)
{
	long long mb = bytes >> 20;

	if (mb >= 1024)
		snprintf(out, n, "%lld.%lld GB", mb >> 10, (mb & 1023) * 10 >> 10);
	else if (mb)
		snprintf(out, n, "%lld MB", mb);
	else
		snprintf(out, n, "%lld KB", (bytes + 1023) >> 10);
}

static void recs_row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i >= nrecs)
		return;
	{	/* "2026-12-01 18.05 name.ts" is shown as "01.12 18:05  name" */
		const char *n = recs[i].name;
		int len = strlen(n) - 3;

		if (len > 17 && n[4] == '-' && n[10] == ' ' && n[13] == '.' && n[16] == ' ')
			snprintf(r->label, sizeof(r->label), "%.2s.%.2s %.2s:%.2s  %.*s", n + 8, n + 5, n + 11,
				 n + 14, len - 17, n + 17);
		else
			snprintf(r->label, sizeof(r->label), "%.*s", len, n);
	}
	size_text(r->value, sizeof(r->value), recs[i].size);
}

static void rec_deleted(int b)
{
	char dir[96];

	if (b)
		return;
	snprintf(rec_path, sizeof(rec_path), "%s/%s", rec_dir, doomed_rec);
	if (!strcmp(rec_path, rec_file_path()))
		ui_toast(T("rec.busy"));
	else if (disk_recordings(dir, sizeof(dir), 1) || unlink(rec_path))
		ui_toast(T("disk.ro"));
	else
		ui_toast(T("edit.deleted"));
	page_refresh(ui_top());
}

static void recs_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (cur >= nrecs)
		return;
	if ((key == K_OK || key == K_PLAY) && !ui_busy()) {	/* a file and a recording cannot share the demux */
		snprintf(rec_path, sizeof(rec_path), "%s/%s", rec_dir, recs[cur].name);
		ui_open(&player_view, rec_path);
	} else if (key == K_RED) {
		snprintf(doomed_rec, sizeof(doomed_rec), "%s", recs[cur].name);
		ui_dialog("edit.delete", doomed_rec, "btn.delete", "btn.cancel", rec_deleted);
	}
}

static const char *recs_help(const struct page *p, int i)
{
	(void)p, (void)i;
	return nrecs ? NULL : T(recs_why ? recs_why : "chan.empty");
}

const struct page pg_recordings = { "media.recordings", FULL, { "hint.delete" }, recs_count, recs_row, recs_key, recs_help, 0 };

/* ---- disks and files ----------------------------------------------------------------------------------------- */
#define DISKS 8
#define FILES 300
static struct disk_info disks[DISKS];
static int ndisks;
static struct entry { char name[200]; long long size; uint8_t dir; } *files;
static int nfiles;
static char top_dir[128], cur_dir[512], file_path[720];

/* the lists of this file, ahead of their first use (which tries again when there was no memory here) */
void ui_pages_reserve(void)
{
	job_tp = mem_keep(TPS * sizeof(*job_tp));
	recs = mem_keep(RECS * sizeof(*recs));
	files = mem_keep(FILES * sizeof(*files));
}

static int disks_count(const struct page *p)
{
	(void)p;
	ndisks = disk_list(disks, DISKS);
	return ndisks;
}

static void disks_row(const void *page, int i, struct row *r)
{
	const struct disk_info *d = &disks[i];
	struct statvfs fs;
	char size[24], free_of[24];

	(void)page;
	if (i >= ndisks)
		return;
	snprintf(r->label, sizeof(r->label), "%s  (%s, %s)", d->label[0] && strcmp(d->label, "-") ? d->label : d->dev,
		 d->dev, d->fs);
	size_text(size, sizeof(size), d->size);
	r->dim = !d->mount[0];
	if (d->mount[0] && !statvfs(d->mount, &fs)) {
		size_text(free_of, sizeof(free_of), (long long)fs.f_bavail * fs.f_frsize);
		snprintf(r->value, sizeof(r->value), "%s / %s", free_of, size);
	} else {
		snprintf(r->value, sizeof(r->value), "%s", size);
	}
}

static void disks_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (cur >= ndisks || !disks[cur].mount[0])
		return;
	if (key == K_OK) {
		snprintf(top_dir, sizeof(top_dir), "%s", disks[cur].mount);
		snprintf(cur_dir, sizeof(cur_dir), "%s", top_dir);
		ui_open(&page_view, &pg_files);
	} else if (key == K_RED && !ui_busy()) {
		ui_toast(T(disk_eject(disks[cur].dev) ? "disk.removed" : "disk.busy"));
		page_refresh(ui_top());
	}
}

static const char *disks_help(const struct page *p, int i)
{
	(void)p, (void)i;
	return ndisks ? NULL : T("disk.none");
}

const struct page pg_disks = { "media.browse", FULL, { "hint.eject" }, disks_count, disks_row, disks_key, disks_help, 0 };

static int playable(const char *name)
{
	static const char *const ext[] = { "ts", "m2ts", "mts", "trp", "mp4", "mov", "m4v", "mpg", "mpeg", "vob",
					   "mp3", "wav", "m3u", "m3u8" };
	const char *dot = strrchr(name, '.');
	int i;

	for (i = 0; dot && i < N(ext); i++)
		if (!strcasecmp(dot + 1, ext[i]))
			return 1;
	return 0;
}

static int is_list(const char *name)
{
	const char *dot = strrchr(name, '.');

	return dot && (!strcasecmp(dot, ".m3u") || !strcasecmp(dot, ".m3u8"));
}

static int by_name(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	return x->dir != y->dir ? y->dir - x->dir : strcasecmp(x->name, y->name);
}

/* the directory: the way up, directories, then what can be played */
static int files_count(const struct page *p)
{
	struct dirent *e;
	struct stat sb;
	DIR *d;

	(void)p;
	if (!files)
		files = mem_keep(FILES * sizeof(*files));
	if (!files)
		return nfiles = 0;
	strcpy(files[0].name, "..");
	files[0].dir = 2;
	nfiles = 1;
	d = opendir(cur_dir);
	while (d && (e = readdir(d))) {
		struct entry new, *f = &new;
		size_t n = strlen(e->d_name);
		int at = nfiles, i;

		if (e->d_name[0] == '.' || n >= sizeof(f->name))
			continue;
		snprintf(file_path, sizeof(file_path), "%s/%s", cur_dir, e->d_name);
		if (stat(file_path, &sb) || (!S_ISDIR(sb.st_mode) && !playable(e->d_name)))
			continue;
		memcpy(f->name, e->d_name, n + 1);
		f->dir = S_ISDIR(sb.st_mode) != 0;
		f->size = sb.st_size;
		if (nfiles == FILES) {		/* full: the last in the order gives way to one before it */
			for (at = 1, i = 2; i < FILES; i++)
				if (by_name(&files[i], &files[at]) > 0)
					at = i;
			if (by_name(f, &files[at]) >= 0)
				continue;
		} else {
			nfiles++;
		}
		files[at] = new;
	}
	if (d)
		closedir(d);
	qsort(files + 1, nfiles - 1, sizeof(files[0]), by_name);
	return nfiles;
}

static void files_row(const void *page, int i, struct row *r)
{
	(void)page;
	if (i >= nfiles)
		return;
	if (files[i].dir) {
		snprintf(r->label, sizeof(r->label), "[%.90s]", files[i].name);
	} else {
		snprintf(r->label, sizeof(r->label), "%.95s", files[i].name);
		size_text(r->value, sizeof(r->value), files[i].size);
	}
}

static const char *path_of(int i)
{
	snprintf(file_path, sizeof(file_path), "%s/%s", cur_dir, files[i].name);
	return file_path;
}

const char *ui_next_file(const char *path, int dir)
{
	const char *name = strrchr(path, '/');
	size_t n = strlen(cur_dir);
	int i;

	if (!name || (size_t)(name - path) != n || memcmp(path, cur_dir, n))
		return NULL;		/* not from the browser */
	for (i = 1; i < nfiles; i++)
		if (!files[i].dir && !strcmp(files[i].name, name + 1))
			break;
	for (i += dir; i > 0 && i < nfiles; i += dir)
		if (!files[i].dir && !is_list(files[i].name))
			return path_of(i);
	return NULL;
}

/* the file a dialog is about: by its name, the list may change meanwhile */
static char chosen_file[200];
static int chosen_dir;

static const char *chosen_path(void)
{
	snprintf(file_path, sizeof(file_path), "%s/%s", cur_dir, chosen_file);
	return file_path;
}

static void choose_file(int i)
{
	snprintf(chosen_file, sizeof(chosen_file), "%s", files[i].name);
	chosen_dir = files[i].dir;
}

static void file_deleted(int b)
{
	if (b)
		return;
	if (!disk_writable(top_dir) || unlink(chosen_path()))
		ui_toast(T("disk.ro"));
	else
		ui_toast(T("edit.deleted"));
	page_refresh(ui_top());
}

static void file_renamed(const char *name)
{
	static char to[720];
	const char *dot;

	if (!*name || !strcmp(name, chosen_file))
		return;
	if (strchr(name, '/')) {
		ui_toast(T("file.bad_name"));
		return;
	}
	/* a file keeps its ending: without it the list would not show it any more */
	dot = chosen_dir || playable(name) ? NULL : strrchr(chosen_file, '.');
	if (strlen(name) + (dot ? strlen(dot) : 0) >= sizeof(files[0].name)) {
		ui_toast(T("kb.full"));
		return;
	}
	snprintf(to, sizeof(to), "%s/%s%s", cur_dir, name, dot ? dot : "");
	if (!access(to, F_OK)) {
		if (strcmp(to, chosen_path()))
			ui_toast(T("file.exists"));
		return;
	}
	if (!disk_writable(top_dir) || rename(chosen_path(), to))
		ui_toast(T("disk.ro"));
	page_refresh(ui_top());
}

/* to the directory above, the cursor on the one left */
static void files_up(void)
{
	char was[sizeof(files[0].name)], *slash = strrchr(cur_dir, '/');
	int i;

	snprintf(was, sizeof(was), "%s", slash + 1);
	*slash = 0;
	page_top(ui_top());
	for (i = 1; i < nfiles; i++)
		if (files[i].dir && !strcmp(files[i].name, was)) {
			page_goto(ui_top(), i);
			break;
		}
}

static int files_leave(int key)
{
	if (key != K_EXIT || !strcmp(cur_dir, top_dir))
		return 0;
	files_up();
	return 1;
}

static void files_key(struct view *v, const struct page *p, int key, int cur)
{
	(void)v, (void)p;
	if (cur >= nfiles)
		return;
	if ((key == K_OK || key == K_PLAY) && !cur) {
		if (!strcmp(cur_dir, top_dir)) {
			ui_close();
			return;
		}
		files_up();
	} else if (key == K_OK || key == K_PLAY) {
		if (files[cur].dir) {
			size_t n = strlen(cur_dir);

			if (n + strlen(files[cur].name) + 2 < sizeof(cur_dir)) {
				snprintf(cur_dir + n, sizeof(cur_dir) - n, "/%s", files[cur].name);
				page_top(ui_top());
			}
		} else if (is_list(files[cur].name)) {
			ui_open_m3u(path_of(cur));
		} else if (!ui_busy()) {
			ui_open(&player_view, path_of(cur));
		}
	} else if (cur && !files[cur].dir && (key == K_RED || key == K_GREEN) && !strcmp(path_of(cur), rec_file_path())) {
		ui_busy();		/* what is being recorded stays as it is */
	} else if (cur && files[cur].dir && key == K_RED) {
		ui_toast(T("file.is_dir"));
	} else if (cur && key == K_RED) {
		choose_file(cur);
		ui_dialog("edit.delete", chosen_file, "btn.delete", "btn.cancel", file_deleted);
	} else if (cur && key == K_GREEN) {
		choose_file(cur);
		ui_keyboard_long(sizeof(files[0].name));
		ui_keyboard("edit.rename", chosen_file, 0, file_renamed);
	}
}

const struct page pg_files = { "media.files", FULL, { "hint.delete", "hint.rename" }, files_count, files_row,
			       files_key, 0, 0, .leave = files_leave };

/* ---- programmes found in the guide ----------------------------------------------------------------------------- */
#define FOUND 100
static struct epg_hit found[FOUND];
static int nfound;


static int found_count(const struct page *p)
{
	(void)p;
	return nfound;
}

static void found_row(const void *page, int i, struct row *r)
{
	static struct si_event e;
	const struct channel *c = db_by_sid(found[i].tsid, found[i].sid);
	struct tm tm;

	(void)page;
	if (!epg_at(found[i].tsid, found[i].sid, found[i].start, &e))
		return;
	localtime_r(&e.start, &tm);
	snprintf(r->label, sizeof(r->label), "%02d.%02d %02d:%02d  %.78s", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour,
		 tm.tm_min, e.title);
	snprintf(r->value, sizeof(r->value), "%.63s", c ? c->name : "");
}

static void found_key(struct view *v, const struct page *p, int key, int cur)
{
	static struct si_event e;

	(void)v, (void)p;
	if ((key == K_OK || key == K_INFO) && cur < nfound &&
	    epg_at(found[cur].tsid, found[cur].sid, found[cur].start, &e))
		ui_detail(db_by_sid(found[cur].tsid, found[cur].sid), &e, ui_zap_list());
}

static const struct page pg_found = { "epg.search", FULL, { 0 }, found_count, found_row, found_key, 0, 0 };

void ui_search_events(const char *words)
{
	nfound = epg_search(words, ui_time(), found, FOUND);
	if (nfound)
		ui_open(&page_view, &pg_found);
	else
		ui_toast(T("epg.not_found"));
}
