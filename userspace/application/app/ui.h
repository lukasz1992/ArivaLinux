/*
 * ui: screens of the application.  A screen is a "view" on a stack: it adds its layers on open and draws into its
 * own surfaces; closing it removes them.  Everything is laid out for 1920x1080.
 */
#ifndef APPLICATION_UI_H
#define APPLICATION_UI_H

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../gfx/gfx.h"
#include "db.h"

/* ---- keys ---------------------------------------------------------------------------------------------------- */
enum key {
	K_NONE, K_0, K_1, K_2, K_3, K_4, K_5, K_6, K_7, K_8, K_9,
	K_UP, K_DOWN, K_LEFT, K_RIGHT, K_OK, K_MENU, K_EXIT, K_INFO, K_EPG, K_LIST,
	K_RED, K_GREEN, K_YELLOW, K_BLUE, K_CHUP, K_CHDN, K_VOLUP, K_VOLDN, K_MUTE, K_POWER,
	K_TVRADIO, K_FAV, K_SAT, K_SLEEP, K_PLAY, K_PAUSE, K_STOP, K_RECORD, K_FF, K_REW, K_NEXT, K_PREV, K_HDMI, K_ASPECT, K_PVR, K_EDIT,
	K_PGUP, K_PGDN, K_COUNT
};
int key_by_name(const char *name);

/* ---- language ------------------------------------------------------------------------------------------------ */
int lang_load(const char *dir, const char *code);
const char *T(const char *key);		/* the key itself if the file does not have it */

/* ---- theme ----------------------------------------------------------------------------------------------------- */
struct theme {
	uint8_t bg, panel, panel_hi, line, white, grey, dim, accent, accent_hi, track;
	uint8_t red, green, yellow, blue, black;
};
extern struct theme col;
void theme_init(void);

/* ---- time: the clock is set from the satellite (TDT) ---------------------------------------------------------- */
time_t ui_time(void);
const char *ui_clock(time_t t, char out[8]);

/* ---- television (screens.c) ------------------------------------------------------------------------------------ */
void ui_zap(struct channel *c, int list);	/* watch it; list: the one CH+/- and the numbers go through */
int ui_zap_list(void);

/* ---- views --------------------------------------------------------------------------------------------------- */
#define VIEW_SURFS 6

struct view;
struct view_type {
	void (*open)(struct view *v);
	int (*key)(struct view *v, int key);	/* 0: not used */
	void (*tick)(struct view *v, uint32_t now);
	void (*closed)(struct view *v);		/* a view above this one was closed: redraw what may have changed */
	void (*covered)(struct view *v);	/* a view is opening above this one */
	void (*dropped)(struct view *v);	/* it is being closed, in whatever way */
};
struct view {
	const struct view_type *type;
	const void *arg;
	int mark, nsurf;
	struct gfx_surf *surf[VIEW_SURFS];
	struct gfx_layer *layer[VIEW_SURFS];
	int i[8];			/* the view's own state */
	uint32_t t;
};
struct view *ui_open(const struct view_type *type, const void *arg);
void ui_close(void);
void ui_home(void);			/* back to the picture */
void ui_picture(void);
struct view *ui_over_stream(void);
int ui_over_film(void);		/* a file or a stream is played */	/* the network stream on the stack, whose the sound and the demux are, or NULL */			/* the same, but a network stream under the menu stays */
/* the menu down to the list on the screen, kept while a stream plays in its place; then the same screens again, the
 * list on that row */
void ui_path_keep(void);
void ui_path_open(int row);
int ui_is_stream(const struct view *v);	/* web.c */
/* v covers the whole screen: the view below it (a page or the menu's tiles) gives its surfaces and layers back.
 * Its closed() finds nsurf 0 and makes them anew.  Before v has any layer of its own. */
void ui_release_below(struct view *v);
struct view *ui_top(void);
const struct view_type *ui_left(void);	/* inside closed(): the view ui_close() took away, else NULL */
extern uint32_t ui_key_at;	/* gfx_now() of the last key */
void ui_key(int key);
void ui_tick(uint32_t now);
/* a surface of the view with its layer; bank B fades on its own */
struct gfx_surf *ui_surf(struct view *v, int x, int y, int w, int h, uint8_t bank);
struct gfx_layer *ui_layer_of(struct view *v, struct gfx_surf *s);
void ui_changed(struct view *v, struct gfx_surf *s);

/* ---- drawing helpers ----------------------------------------------------------------------------------------- */
void ui_text(struct gfx_surf *s, int x, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg, const char *text);
void ui_text_center(struct gfx_surf *s, int cx, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg,
		    const char *text);
void ui_text_right(struct gfx_surf *s, int rx, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg,
		   const char *text);
int ui_wrap(struct gfx_surf *s, int x, int y, int w, int maxlines, enum gfx_face f, uint8_t fg, uint8_t bg,
	    const char *text);		/* returns the y after the last line */
/* the lines from skip on; returns how many the text has */
int ui_wrap_part(struct gfx_surf *s, int x, int y, int w, int skip, int maxlines, enum gfx_face f, uint8_t fg, uint8_t bg,
		 const char *text);
void ui_hints(struct gfx_surf *s, int x, int y, int w, uint8_t bg, const char *const hint[4]);	/* colour keys */
void ui_bar(struct gfx_surf *s, int x, int y, int w, int h, int permille, uint8_t fg, uint8_t bg);
extern int ui_truncated;		/* texts cut with an ellipsis (the PC build reports them) */

/* ---- the list widget ------------------------------------------------------------------------------------------ */
#define ROW_H 64

struct channel;
struct row {
	char num[12], label[96], value[64];
	uint8_t dim, check, arrows, dot;	/* dot: a colour index */
	uint8_t mark_at, mark_len;	/* a part of value that is being typed: marked */
	const struct channel *logo;	/* its logo between the number and the label */
};
struct list {
	struct view *v;
	struct gfx_surf *normal, *sel;
	struct gfx_layer *lnormal, *lsel;
	int x, y, w, visible, count, cur, top, lens_y, scroll;
	int from;		/* the row (on screen) the lens comes from: the cursor's, or a neighbour of it */
	uint8_t bg;
	void (*get)(const void *ctx, int i, struct row *r);
	const void *ctx;
};
void list_init(struct list *l, struct view *v, int x, int y, int w, int visible, uint8_t bg,
	       void (*get)(const void *, int, struct row *), const void *ctx, int count);
void list_draw(struct list *l);
void list_select(struct list *l, int i);
int list_key(struct list *l, int key);	/* up, down, paging */
void list_tick(struct list *l);

/* ---- pages: a title, a list, help text and colour keys --------------------------------------------------------- */
enum layout { LEFT, RIGHT, FULL };

struct page {
	const char *title;		/* language key */
	enum layout layout;
	const char *hint[4];		/* language keys: red, green, yellow, blue */
	int (*count)(const struct page *p);
	void (*row)(const void *p, int i, struct row *r);
	void (*key)(struct view *v, const struct page *p, int key, int cur);
	const char *(*help)(const struct page *p, int i);	/* text beside (FULL) or under the list */
	const void *data;
	const int *grab;		/* while set: the arrows go to key(), not to the list */
	int entry;			/* what grab holds is being typed: "back" goes to key() too, nothing to save */
	int (*leave)(int key);		/* "back" or menu; 1: the page stays */
	void (*left)(void);		/* it is being taken away, in whatever way */
	int (*start)(const struct page *p);	/* the row to be on when the list comes up; -1: the first */
	const char *(*name)(const struct page *p);	/* in place of the title: which of several lists; NULL: the title */
};
extern const struct view_type page_view;
int ui_has_teletext(void);		/* the channel watched sends it */
const struct page *ui_list_page(int list);	/* the page of a channel list (db.h), set to that list */
struct channel;
struct si_event;
void ui_detail(struct channel *c, const struct si_event *e, int list);	/* the details of a programme */
void ui_search_events(const char *words);
void ui_edit_tp(int index);		/* the transponder editor; -1: a new one */
/* the file played after (dir 1) or before this one in the directory shown; NULL: none */
const char *ui_next_file(const char *path, int dir);
struct view *page_shown(void);		/* the page on the screen, also under a message; or NULL */
void page_refresh(struct view *v);
void page_goto(struct view *v, int i);
void page_switch(struct view *v, const struct page *p);	/* another list of the same layout */
void page_top(struct view *v);			/* refresh and go to the first row */
int page_cursor(struct view *v);
void page_place(const struct view *v, int *cur, int *top);
void page_put(struct view *v, int cur, int top);

/* a layer of the view drawn straight onto the screen (gfx_layer_draw): no memory for a surface */
void ui_draw_layer(struct view *v, int x, int y, int w, int h, uint8_t bank,
		   void (*draw)(struct gfx_surf *screen, void *view));

/* ---- dialogs, keyboard, toast ---------------------------------------------------------------------------------- */
struct dialog {
	const char *title, *text, *button[3];	/* language keys (title, buttons), text as it is */
	void (*done)(int button);		/* -1: left with EXIT */
};
void ui_dialog(const char *title, const char *text, const char *ok, const char *cancel, void (*done)(int));
int ui_is_popup(const struct view *v);		/* a question, a PIN, a number or the keyboard */
int ui_dialog_shows(const char *title);		/* that question is on the screen */
int ui_dialog_closed_by(void);	/* the key, inside `done` */
void ui_keyboard(const char *title, const char *initial, int secret, void (*done)(const char *text));
void ui_virtual_tuner(void);		/* the setting is put into use */
void ui_keyboard_long(int max);	/* the next ui_keyboard() takes up to max - 1 bytes (else 63) */
void ui_keyboard_digits(void);	/* the next ui_keyboard() begins with the page of digits and signs */
void ui_toast(const char *text);
void ui_toast_number(int number, const char *name);	/* a channel number being typed: top right */
void ui_number_box(struct gfx_surf *s, int number, const char *name);
int ui_is_toast(const struct view *v);
int ui_opens_toast(const struct view_type *type);
int ui_toast_replaces(void);		/* inside a message's open(): it takes another one's place */
void ui_volume_bar_add(struct view *v, int n);
void ui_volume_bar_key(struct view *v, int n, int key);
void ui_volume_key(int key);		/* the sound keys on a screen without a volume bar of its own */
void ui_keyboard_load(const char *res_dir);
void ui_pin(void (*done)(int ok));
/* what is only digits needs no keyboard: done() is called with the text on OK, not at all on BACK */
void ui_number(const char *title, const char *initial, int digits, void (*done)(const char *text));
int ui_pin_ok(int value);			/* is it the PIN? */
void ui_find_channel(int list);			/* the list with the search keyboard */
void ui_relock(void);				/* the locked channel asks for the PIN again */
void ui_standby(void);
int ui_in_standby(void);
void ui_sleep_tick(uint32_t now);
void ui_sleep_set(int minutes);	/* 0: off */
void ui_sleep_is(int minutes);	/* for the settings page, which shows it */
void ui_sleep_step(void);	/* the sleep timer: off, 30 .. 120 minutes */

/* ---- screens ------------------------------------------------------------------------------------------------- */
extern const struct view_type live_view, tiles_view, epg_view, detail_view, teletext_view, player_view,
	scan_view, signal_view, info_view;
extern const struct page pg_advanced;
extern const struct page pg_channels, pg_favorites, pg_radio_sat, pg_audio, pg_subtitles, pg_tv, pg_radio,
	pg_media, pg_install, pg_scan, pg_antenna, pg_settings, pg_apps, pg_av, pg_net, pg_language, pg_time, pg_panel,
	pg_look, pg_recording, pg_system, pg_satellites, pg_transponders, pg_tp_edit, pg_timers, pg_timer_edit,
	pg_recordings, pg_disks, pg_files, pg_editor, pg_wifi, pg_webradio, pg_iptv, pg_m3u, pg_rakuten, pg_tvp, pg_arte, pg_fastscan;
/* the languages: the files of res/lang */
void ui_languages(const char *res_dir);		/* which there are */
int ui_language_count(void);
const char *ui_language_name(int i);		/* in that language */
int ui_language_current(void);
void ui_next_aspect(void);			/* letterbox, zoom, stretched: the next one */
void ui_language(int i);			/* chosen, kept and loaded */
void ui_language_start(const char *otherwise);	/* the one of the settings, else this code */
const char *ui_language_iso(void);		/* ISO 639-2, as the tracks of a channel are marked */
void ui_net_tick(uint32_t now);	/* the network pages */
void ui_display_tick(uint32_t now);	/* a new HDMI mode waiting to be confirmed */
int ui_cec(void);		/* the television is switched with the receiver */
void ui_panel_tick(uint32_t now);	/* the front panel */
void mem_log(const char *why);		/* a line about free memory in the log */
const char *ui_res_dir(void);
void ui_web_tick(void);	/* lists coming from the internet */
void ui_open_m3u(const char *file);
void ui_play_tvp(int i);	/* entry i of what TVP VOD can play (tvp.h) */
void ui_play_arte(int i);	/* programme i of the ARTE list (arte.h) */
void ui_play_rakuten(int i);	/* the Rakuten TV channel i, from its page */
const char *ui_web_why(const char *err);	/* what a failed fetch means, in the menu's language */
extern int ui_quit;
int ui_timeshift(void);
int ui_banner_ms(void);
int ui_logos(void);		/* the channels' logos are shown, and read from the satellite */
int ui_ntp_fresh(void);		/* the network's time is the newer one: the satellite's is left alone */
int ui_standby_epg(void);
int ui_night(void);		/* the hours for the logos, in standby after the guide */
void ui_epg_save(void);		/* the guide kept over a restart */
void ui_time_tick(uint32_t now);
int ui_ts_gb(void);		/* the longest timeshift buffer */
void ui_first_run(void);	/* no channels yet: offer to search */
int ui_margin(int after);	/* minutes a recording starts early / ends late */
void ui_record_tick(void);	/* timers, and what the recorder says */
int ui_busy(void);		/* a recording holds the tuner: says so and returns 1 */
void ui_settings_load(void);
struct scan_rule;
struct scan_job {
	const struct tp *tp;
	int n;
	const struct scan_rule *numbers;	/* FastScan: where the operator's channel numbers are */
	const char *(*finish)(void);			/* the result is being kept */
};	/* the arg of scan_view */

void ui_pages_reserve(void);		/* lists taken at start (mem.h) */
void ui_web_reserve(void);
void ui_fastscan_reserve(void);

#endif
