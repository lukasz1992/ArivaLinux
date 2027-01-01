/* widgets.c: the list, pages, dialogs, the on-screen keyboard, the PIN box and short messages. */
#include <stdio.h>
#include <stdlib.h>
#include "ui.h"
#include "db.h"
#include "logo.h"
#include "../svc/netd.h"

/* ---- list ---------------------------------------------------------------------------------------------------- */
static void draw_row(struct list *l, struct gfx_surf *s, int slot, int i, int selected)
{
	uint8_t bg = selected ? col.accent : l->bg, fg, sub;
	int y = slot * ROW_H, ty = y + (ROW_H - gfx_line_height(GFX_NORMAL)) / 2, x = 16, right = s->w - 20;
	struct row r;

	gfx_fill(s, 0, y, s->w, ROW_H, bg);
	if (i >= l->count)
		return;
	memset(&r, 0, sizeof(r));
	l->get(l->ctx, i, &r);
	fg = r.dim ? col.dim : col.white;
	sub = selected ? col.accent_hi : col.grey;
	if (r.num[0]) {
		ui_text_right(s, x + 78, ty, 94, GFX_NORMAL, sub, bg, r.num);
		x += 100;
	}
	if (r.logo && logo_any()) {	/* the names stay in line, with a logo or without */
		logo_draw(s, r.logo, x, y + (ROW_H - LOGO_SMALL_H) / 2, 1);
		x += LOGO_SMALL_W + 12;
	}
	if (r.dot) {
		gfx_round(s, x, y + ROW_H / 2 - 10, 20, 20, 10, r.dot, bg);
		x += 36;
	}
	if (r.check)
		gfx_round(s, right - 24, y + ROW_H / 2 - 12, 24, 24, 12, selected ? col.white : col.accent, bg),
		right -= 40;
	if (r.value[0]) {
		int room = (s->w - x) * 6 / 10, w;

		if (r.arrows && selected) {
			ui_text_right(s, right, ty, 30, GFX_NORMAL, col.white, bg, "▶");
			right -= 34;
		}
		w = gfx_text_width(GFX_NORMAL, r.value);
		w = w < room ? w : room;
		ui_text(s, right - w, ty, room, GFX_NORMAL, sub, bg, r.value);
		if (r.mark_len) {
			char part[sizeof(r.value)];
			int at, mw;

			snprintf(part, sizeof(part), "%.*s", r.mark_at, r.value);
			at = right - w + gfx_text_width(GFX_NORMAL, part);
			snprintf(part, sizeof(part), "%.*s", r.mark_len, r.value + r.mark_at);
			mw = gfx_text_width(GFX_NORMAL, part);
			gfx_fill(s, at - 2, ty, mw + 4, gfx_line_height(GFX_NORMAL), col.panel_hi);
			ui_text(s, at, ty, mw + 2, GFX_NORMAL, col.white, col.panel_hi, part);
		}
		right -= w + 16;
		if (r.arrows && selected) {
			ui_text_right(s, right, ty, 30, GFX_NORMAL, col.white, bg, "◀");
			right -= 30;
		}
		right -= 12;
	}
	ui_text(s, x, ty, right - x, GFX_NORMAL, fg, bg, r.label);
}

/* The selected rendering is two rows only (a whole one is some 800 KiB): the cursor's, and while the lens glides the
 * neighbour it comes from.  This is the row on screen that the first of the two stands for. */
static int sel_base(const struct list *l)
{
	int slot = l->cur - l->top;

	return l->from == slot - 1 ? l->from : slot;
}

static int cursor_only;

void list_draw(struct list *l)
{
	int i, base = sel_base(l), slot = l->cur - l->top;

	if (!cursor_only) {
		for (i = 0; i < l->visible; i++)
			draw_row(l, l->normal, i, l->top + i, 0);
		ui_changed(l->v, l->normal);
	}
	draw_row(l, l->sel, slot - base, l->cur, 1);
	if (l->from == slot - 1 || l->from == slot + 1)
		draw_row(l, l->sel, l->from - base, l->top + l->from, 1);
	ui_changed(l->v, l->sel);
}

void list_init(struct list *l, struct view *v, int x, int y, int w, int visible, uint8_t bg,
	       void (*get)(const void *, int, struct row *), const void *ctx, int count)
{
	memset(l, 0, sizeof(*l));
	l->v = v;
	l->x = x;
	l->y = y;
	l->w = w;
	l->visible = visible;
	l->bg = bg;
	l->get = get;
	l->ctx = ctx;
	l->count = count;
	l->normal = ui_surf(v, x, y, w, visible * ROW_H, 0);
	l->sel = ui_surf(v, x, y, w, 2 * ROW_H, 0);
	l->lnormal = ui_layer_of(v, l->normal);
	l->lsel = ui_layer_of(v, l->sel);
	l->lsel->h = count ? ROW_H : 0;
}

/* the lens (a window into the selected rendering) glides to the current row */
static void place(struct list *l, int ms)
{
	int slot = l->cur - l->top;

	gfx_anim(&l->lens_y, slot * ROW_H, ms, GFX_OUT);
}

void list_select(struct list *l, int i)
{
	int top = l->top, jump, was = l->cur - l->top, slot;

	if (!l->count)
		return;
	i = i < 0 ? 0 : i >= l->count ? l->count - 1 : i;
	jump = abs(i - l->cur) > 1;
	if (i < top)
		top = i;
	if (i >= top + l->visible)
		top = i - l->visible + 1;
	if (top != l->top) {		/* scrolled: the rows move by one, the lens stays */
		l->scroll = jump ? 0 : (top - l->top) * ROW_H;
		gfx_anim(&l->scroll, 0, 140, GFX_OUT);
		l->top = top;
		jump = 1;
	}
	l->cur = i;
	slot = l->cur - l->top;
	l->from = jump ? slot : was;
	if (!jump) {		/* a key while still gliding: the lens stays within the two rows drawn */
		int lo = sel_base(l) * ROW_H, hi = lo + (was == slot ? 0 : ROW_H);

		l->lens_y = l->lens_y < lo ? lo : l->lens_y > hi ? hi : l->lens_y;
	}
	cursor_only &= !jump;
	list_draw(l);
	cursor_only = 0;
	place(l, jump ? 0 : 130);
	list_tick(l);
}

/* a page on: the rows move under the cursor, which keeps its place on screen until the list ends */
static void list_page(struct list *l, int step)
{
	int last = l->count > l->visible ? l->count - l->visible : 0, top = l->top + step;

	l->top = top < 0 ? 0 : top > last ? last : top;
	list_select(l, l->cur + step);	/* clamps to the list */
}

int list_key(struct list *l, int key)
{
	if (key == K_UP || key == K_DOWN) {
		cursor_only = 1;
		if (key == K_UP)
			list_select(l, l->cur ? l->cur - 1 : l->count - 1);
		else
			list_select(l, l->cur < l->count - 1 ? l->cur + 1 : 0);
		cursor_only = 0;
	}
	else if (key == K_CHUP || key == K_PGUP)
		list_page(l, -l->visible);
	else if (key == K_CHDN || key == K_PGDN)
		list_page(l, l->visible);
	else
		return 0;
	return 1;
}

void list_tick(struct list *l)
{
	int oy = l->scroll;

	/* while scrolling, the rows come in from the side they appear on */
	l->lnormal->y = l->y + (oy > 0 ? oy : 0);
	l->lnormal->h = l->visible * ROW_H - (oy > 0 ? oy : -oy);
	l->lnormal->sy = oy < 0 ? -oy : 0;
	l->lsel->y = l->y + l->lens_y;
	oy = l->lens_y - sel_base(l) * ROW_H;
	l->lsel->sy = oy < 0 ? 0 : oy > ROW_H ? ROW_H : oy;
}

/* ---- pages --------------------------------------------------------------------------------------------------- */
struct page_state {
	struct gfx_surf *hints;		/* the colour keys of a full page */
	const struct page *p;
	struct list list;
	struct gfx_surf *head, *side;
	int panel_x, panel_w;
	int slide, sliding, at[VIEW_SURFS];	/* a full page coming in from the left, and its layers' places */
};

#define PAGES 12			/* open at a time (ui.c: STACK) */
static struct page_state pages[PAGES];
static int npages;

/* half of a 1080-line picture each way: with more the display cannot read it in time (torn pixels on the right) */
#define VIDEO_X 900
#define VIDEO_Y 60
#define VIDEO_W 960
#define VIDEO_H 540

static void draw_head(struct view *v, struct page_state *ps)
{
	const struct page *p = ps->p;
	struct gfx_surf *s = ps->head;
	uint8_t bg = p->layout == FULL ? col.bg : col.panel;

	gfx_fill(s, 0, 0, s->w, s->h, bg);
	ui_text(s, 40, 30, s->w - 80, GFX_TITLE, col.white, bg, p->name && p->name(p) ? p->name(p) : T(p->title));
	gfx_fill(s, 40, 112, s->w - 80, 3, col.accent);
	ui_changed(v, s);
}

/* help of the current row, and the colour keys */
static void draw_side(struct view *v, struct page_state *ps)
{
	const struct page *p = ps->p;
	struct gfx_surf *s = ps->side;
	uint8_t bg = p->layout == FULL ? col.bg : col.panel;
	const char *help = p->help ? p->help(p, ps->list.cur) : NULL;	/* (an empty list says so) */

	gfx_fill(s, 0, 0, s->w, s->h, bg);
	if (help) {
		if (p->layout == FULL)
			ui_wrap(s, 0, 0, s->w, 12, GFX_NORMAL, col.grey, bg, help);
		else
			ui_wrap(s, 40, 0, s->w - 80, 3, GFX_SMALL, col.grey, bg, help);
	}
	if (p->layout != FULL)
		ui_hints(s, 36, s->h - 56, s->w - 56, bg, p->hint);
	ui_changed(v, s);
}

/* the surfaces and layers of a page: when it opens, and again after a page above it has had the screen */
static void page_build(struct view *v, struct page_state *ps, int count)
{
	const struct page *p = ps->p;
	int x, w, visible, i;

	if (p->layout == FULL) {
		/* four rectangles around the picture, which stays on in a corner */
		gfx_layer_fill(col.bg, 0, 0, VIDEO_X, GFX_H);
		gfx_layer_fill(col.bg, VIDEO_X + VIDEO_W, 0, GFX_W - VIDEO_X - VIDEO_W, GFX_H);
		gfx_layer_fill(col.bg, VIDEO_X, 0, VIDEO_W, VIDEO_Y);
		gfx_layer_fill(col.bg, VIDEO_X, VIDEO_Y + VIDEO_H, VIDEO_W, GFX_H - VIDEO_Y - VIDEO_H);
		gfx_video_window(VIDEO_X, VIDEO_Y, VIDEO_W, VIDEO_H);
		x = 60, w = 820, visible = 12;
		ps->head = ui_surf(v, x, 20, w, 120, 0);
		ps->side = ui_surf(v, VIDEO_X, VIDEO_Y + VIDEO_H + 40, VIDEO_W, 380, 0);
		list_init(&ps->list, v, x + 20, 164, w - 40, visible, col.bg, p->row, p, count);
		/* the colour keys run along the bottom */
		{
			struct gfx_surf *h = ui_surf(v, x + 20, GFX_H - 80, w - 40, 50, 0);

			gfx_fill(h, 0, 0, h->w, h->h, col.bg);
			ui_hints(h, 16, 4, h->w - 16, col.bg, p->hint);
			ps->hints = h;
		}
	} else {
		w = p->layout == LEFT ? 820 : 640;
		x = p->layout == LEFT ? 0 : GFX_W - w;
		visible = 11;
		gfx_layer_fill(col.panel, x, 0, w, GFX_H);
		ps->head = ui_surf(v, x, 20, w, 120, 0);
		list_init(&ps->list, v, x + 20, 164, w - 40, visible, col.panel, p->row, p, count);
		ps->side = ui_surf(v, x, 164 + visible * ROW_H + 16, w, 180, 0);
		ps->panel_w = w;
		ps->panel_x = 0;
	}
	for (i = 0; i < v->nsurf; i++)
		ps->at[i] = v->layer[i]->x;
}

static void page_open(struct view *v)
{
	const struct page *p = v->arg;
	struct page_state *ps;
	int count = p->count(p);

	if (npages == PAGES)
		npages = PAGES - 1;
	ps = &pages[npages++];
	memset(ps, 0, sizeof(*ps));
	ps->p = p;
	v->i[7] = npages - 1;

	if (p->layout == FULL)		/* it hides what is below */
		ui_release_below(v);
	page_build(v, ps, count);
	if (p->layout != FULL) {		/* slide in from the edge */
		ps->panel_x = p->layout == LEFT ? -ps->panel_w : ps->panel_w;
		gfx_anim(&ps->panel_x, 0, 180, GFX_OUT);
	}
	if (p->start && p->start(p) > 0)
		list_select(&ps->list, p->start(p));
	draw_head(v, ps);
	list_draw(&ps->list);
	draw_side(v, ps);
	if (p->layout == FULL) {
		int i;

		ps->slide = -160;
		ps->sliding = 1;
		gfx_anim(&ps->slide, 0, 150, GFX_OUT);
		for (i = 0; i < v->nsurf; i++)
			v->layer[i]->x = ps->at[i] + ps->slide;
	}
}

static void page_tick(struct view *v, uint32_t now)
{
	struct page_state *ps = &pages[v->i[7]];
	int i, dx;

	(void)now;
	list_tick(&ps->list);
	if (ps->p->layout == FULL) {
		if (ps->sliding) {
			for (i = 0; i < v->nsurf; i++)
				v->layer[i]->x = ps->at[i] + ps->slide;
			ps->sliding = ps->slide != 0;
		}
		return;
	}
	/* the panel's layers: the fill and every surface, shifted together */
	dx = ps->panel_x;
	gfx_layer_at(v->mark)->x = (ps->p->layout == LEFT ? 0 : GFX_W - ps->panel_w) + dx;
	for (i = 0; i < v->nsurf; i++) {
		struct gfx_layer *l = v->layer[i];
		int base = (ps->p->layout == LEFT ? 0 : GFX_W - ps->panel_w);

		l->x = base + dx + (v->surf[i] == ps->list.normal || v->surf[i] == ps->list.sel ? 20 : 0);
	}
}

/* the page meant by v: a message put on the screen just before (ui_toast) is a view of its own on top of it */
static struct view *page_of(struct view *v)
{
	while (v && v->type != &page_view && ui_is_toast(v))
		v--;		/* the views are a stack in an array */
	return v && v->type == &page_view ? v : NULL;
}

struct view *page_shown(void)
{
	return page_of(ui_top());
}

void page_refresh(struct view *v)
{
	struct page_state *ps;
	int last;

	v = page_of(v);
	if (!v || !v->nsurf)		/* covered: drawn when it comes back */
		return;
	ps = &pages[v->i[7]];
	ps->list.count = ps->p->count(ps->p);
	last = ps->list.count > ps->list.visible ? ps->list.count - ps->list.visible : 0;
	if (ps->p == &pg_wifi && ps->hints) {
		const char *hint[4];
		const struct net_ap *ap;
		int i;

		memcpy(hint, ps->p->hint, sizeof(hint));
		if (netd_scan(&ap) < 0)
			hint[1] = NULL;
		gfx_fill(ps->hints, 0, 0, ps->hints->w, ps->hints->h, col.bg);
		ui_hints(ps->hints, 16, 4, ps->hints->w - 16, col.bg, hint);
		for (i = 0; i < v->nsurf; i++)
			if (v->surf[i] == ps->hints)
				ui_changed(v, ps->hints);
	}
	ps->list.lsel->h = ps->list.count ? ROW_H : 0;
	if (ps->list.cur >= ps->list.count || ps->list.top > last) {	/* it has become shorter */
		ps->list.top = ps->list.top > last ? last : ps->list.top;
		ps->list.cur = ps->list.count ? ps->list.cur : 0;
		list_select(&ps->list, ps->list.cur);
		place(&ps->list, 0);
		list_tick(&ps->list);
	}
	draw_head(v, ps);
	list_draw(&ps->list);
	draw_side(v, ps);
}

void page_top(struct view *v)
{
	struct page_state *ps;

	v = page_of(v);
	if (!v)
		return;
	ps = &pages[v->i[7]];

	ps->list.cur = ps->list.top = 0;
	if (!v->nsurf)
		return;
	page_refresh(v);
	list_select(&ps->list, 0);	/* and the highlight goes back up with it */
}

void page_goto(struct view *v, int i)
{
	struct page_state *ps;

	v = page_of(v);
	if (!v)
		return;
	ps = &pages[v->i[7]];

	if (!v->nsurf) {		/* covered: only where it is to be */
		if (i >= 0 && i < ps->list.count) {
			ps->list.cur = i;
			if (i < ps->list.top || i >= ps->list.top + ps->list.visible)
				ps->list.top = i < ps->list.top ? i : i - ps->list.visible + 1;
		}
		return;
	}
	list_select(&ps->list, i);
	draw_side(v, ps);
}

void page_switch(struct view *v, const struct page *p)
{
	struct page_state *ps;

	v = page_of(v);
	if (!v)
		return;
	ps = &pages[v->i[7]];

	ps->p = p;
	ps->list.get = p->row;
	ps->list.ctx = p;
	page_top(v);
	if (p->start && p->start(p) > 0)
		page_goto(v, p->start(p));
}

int page_cursor(struct view *v)
{
	v = page_of(v);
	return v ? pages[v->i[7]].list.cur : 0;
}

/* where the cursor of a page is; a page put back there without being drawn (page_closed() draws it) */
void page_place(const struct view *v, int *cur, int *top)
{
	*cur = pages[v->i[7]].list.cur;
	*top = pages[v->i[7]].list.top;
}

void page_put(struct view *v, int cur, int top)
{
	struct page_state *ps;

	if (npages == PAGES)
		npages = PAGES - 1;
	ps = &pages[npages++];
	memset(ps, 0, sizeof(*ps));
	ps->p = v->arg;
	ps->list.cur = cur;
	ps->list.top = top;
	v->i[7] = npages - 1;
}

static void page_dropped(struct view *v)
{
	struct page_state *ps = &pages[v->i[7]];

	/* left while the arrows carried a channel: the new order is kept */
	if (ps->p->grab && *ps->p->grab) {
		*(int *)ps->p->grab = 0;
		if (!ps->p->entry && !ps->p->left)	/* (an editor's left() puts the old order back) */
			db_save_channels();
	}
	if (ps->p->left)
		ps->p->left();
	npages = v->i[7];
}

static void page_closed(struct view *v)
{
	npages = v->i[7] + 1;
	if (pages[v->i[7]].p->layout == FULL)
		gfx_video_window(VIDEO_X, VIDEO_Y, VIDEO_W, VIDEO_H);
	if (!v->nsurf) {	/* given back while a page covered the screen: anew, the cursor where it was */
		struct page_state *ps = &pages[v->i[7]];
		int cur = ps->list.cur, top = ps->list.top;

		page_build(v, ps, ps->list.count);
		ps->list.cur = cur;
		ps->list.top = top;
		ps->list.from = cur - top;
		ps->list.lens_y = (cur - top) * ROW_H;
		list_tick(&ps->list);
	}
	page_refresh(v);
	if (pages[v->i[7]].p->layout == FULL && ui_left() == &page_view) {
		struct page_state *ps = &pages[v->i[7]];
		int i;

		ps->slide = -160;
		ps->sliding = 1;
		gfx_anim(&ps->slide, 0, 150, GFX_OUT);
		for (i = 0; i < v->nsurf; i++)
			v->layer[i]->x = ps->at[i] + ps->slide;
	}
}

static int sound_key(int key)		/* these work on every screen */
{
	return key == K_VOLUP || key == K_VOLDN || key == K_MUTE;
}

static int page_key(struct view *v, int key)
{
	struct page_state *ps = &pages[v->i[7]];
	const struct page *p = ps->p;
	int cur = ps->list.cur;

	if (sound_key(key))
		return 0;
	if (!(p->grab && *p->grab) && list_key(&ps->list, key)) {
		draw_side(v, ps);
		return 1;
	}
	if ((key == K_EXIT || key == K_MENU) && !(p->entry && *p->grab)) {
		if (p->leave && p->leave(key))
			return 1;
		npages = v->i[7];
		return 0;
	}
	if (!(p->grab && *p->grab) &&
	    (key == K_PVR || key == K_EDIT || key == K_ASPECT))
		return 0;	/* as on every screen */
	if (p->key)
		p->key(v, p, key, cur);
	return 1;
}

const struct view_type page_view = { page_open, page_key, page_tick, page_closed, NULL, page_dropped };

/* ---- dialogs ------------------------------------------------------------------------------------------------- */
static struct dialog dlg;

static char dlg_text[256];

static void popup_open(struct view *v, struct gfx_surf **s, int w, int h)
{
	*s = ui_surf(v, (GFX_W - w) / 2, (GFX_H - h) / 2, w, h, GFX_BANK_B);
	ui_layer_of(v, *s)->key = 1;
	gfx_round(*s, 0, 0, w, h, 24, col.panel_hi, 0);
	gfx_anim_fade(GFX_BANK_B, 0, 255, 180);
}

static void popup_drawn(struct view *v, int w, int h, void (*draw)(struct gfx_surf *, void *))
{
	ui_draw_layer(v, (GFX_W - w) / 2, (GFX_H - h) / 2, w, h, GFX_BANK_B, draw);
	gfx_anim_fade(GFX_BANK_B, 0, 255, 180);
}

static void dialog_draw(struct view *v)
{
	struct gfx_surf *s = v->surf[0];
	int i, n = 0, x, bw;

	for (i = 0; i < 3; i++)
		n += dlg.button[i] != NULL;
	bw = n > 2 ? 240 : 360;
	x = (s->w - n * bw - (n - 1) * 30) / 2;
	for (i = 0; i < n; i++, x += bw + 30) {
		uint8_t c = i == v->i[0] ? col.accent : col.track;

		gfx_round(s, x, s->h - 100, bw, 64, 12, c, col.panel_hi);
		ui_text_center(s, x + bw / 2, s->h - 90, bw - 16, GFX_NORMAL, col.white, c, T(dlg.button[i]));
	}
	ui_changed(v, s);
}

static void dialog_open(struct view *v)
{
	struct gfx_surf *s;

	popup_open(v, &s, 900, 400);
	/* what cannot be taken back starts on the other button */
	if (dlg.button[1] && (!strcmp(dlg.button[0], "btn.delete") || !strcmp(dlg.button[0], "btn.erase") ||
			      !strcmp(dlg.button[0], "power.off") || !strcmp(dlg.button[0], "power.restart") ||
			      !strcmp(dlg.button[0], "rec.stop") || !strcmp(dlg.button[0], "btn.install") ||
			      !strcmp(dlg.button[0], "btn.restore") || !strcmp(dlg.title, "chan.sort")))
		v->i[0] = 1;
	ui_text(s, 48, 32, 804, GFX_TITLE, col.white, col.panel_hi, T(dlg.title));
	ui_wrap(s, 48, 124, 804, 4, GFX_NORMAL, col.white, col.panel_hi, dlg_text);
	dialog_draw(v);
}

static int closed_by;

int ui_dialog_closed_by(void)
{
	return closed_by;
}

static int dialog_key(struct view *v, int key)
{
	int n = (dlg.button[1] != NULL) + (dlg.button[2] != NULL) + 1;
	void (*done)(int) = dlg.done;
	int b = v->i[0];

	if (sound_key(key))
		return 0;
	if (key == K_LEFT || key == K_RIGHT) {
		v->i[0] = (b + (key == K_RIGHT ? 1 : n - 1)) % n;
		dialog_draw(v);
	} else if (key == K_OK || key == K_EXIT || key == K_MENU) {
		ui_close();
		closed_by = key;
		if (done)
			done(key == K_OK ? b : -1);
	}
	return 1;
}

static const struct view_type dialog_view = { dialog_open, dialog_key, NULL, NULL };

void ui_dialog(const char *title, const char *text, const char *ok, const char *cancel, void (*done)(int))
{
	/* there is one dialog at a time: a new one takes the place of the one on the screen, also under a message */
	while (ui_is_toast(ui_top()))
		ui_close();
	if (ui_top()->type == &dialog_view)
		ui_close();
	dlg = (struct dialog){ title, dlg_text, { ok, cancel, NULL }, done };
	snprintf(dlg_text, sizeof(dlg_text), "%s", text);
	ui_open(&dialog_view, NULL);
}

int ui_dialog_shows(const char *title)
{
	const struct view *v = ui_top();

	if (ui_is_toast(v))
		v--;
	return v->type == &dialog_view && !strcmp(dlg.title, title);
}

/* ---- PIN ----------------------------------------------------------------------------------------------------- */
static void (*pin_done)(int ok);
static char pin[5];

int ui_pin_ok(int value)
{
	return value == db_get("pin", 0);
}

static void pin_draw(struct gfx_surf *s, void *view)
{
	const struct view *v = view;
	int i;

	gfx_round(s, 0, 0, s->w, s->h, 24, col.panel_hi, 0);
	ui_text_center(s, 360, 32, 660, GFX_TITLE, col.white, col.panel_hi, T("pin.title"));
	for (i = 0; i < 4; i++) {
		int x = 150 + i * 110;

		gfx_round(s, x, 130, 90, 90, 14, col.track, col.panel_hi);
		if (i < v->i[0])
			ui_text_center(s, x + 45, 152, 80, GFX_TITLE, col.white, col.track, "*");
	}
}

static void pin_open(struct view *v)
{
	popup_drawn(v, 720, 280, pin_draw);
}

static int pin_key(struct view *v, int key)
{
	if (sound_key(key))
		return 0;
	if (key >= K_0 && key <= K_9) {
		pin[v->i[0]++] = '0' + key - K_0;
		gfx_layer_changed(v->layer[0]);
		if (v->i[0] == 4) {
			void (*done)(int) = pin_done;

			pin[4] = 0;
			ui_close();
			done(ui_pin_ok(atoi(pin)));
		}
	} else if (key == K_EXIT || key == K_MENU) {
		ui_close();
	}
	return 1;
}

static const struct view_type pin_view = { pin_open, pin_key, NULL, NULL };

void ui_pin(void (*done)(int ok))
{
	pin_done = done;
	ui_open(&pin_view, NULL);
}

/* ---- a number: only digits, no keyboard ----------------------------------------------------- */
static void (*entry_done)(const char *text);
static const char *entry_title;
static char number[12];
static int number_max;

static void number_draw(struct gfx_surf *s, void *view)
{
	const struct view *v = view;

	gfx_round(s, 0, 0, s->w, s->h, 24, col.panel_hi, 0);
	ui_text_center(s, 360, 32, 660, GFX_TITLE, col.white, col.panel_hi, T(entry_title));
	gfx_round(s, 160, 120, 400, 90, 14, col.track, col.panel_hi);
	ui_text_center(s, 360, 142, 380, GFX_TITLE, v->i[0] ? col.white : col.grey, col.track, number);
	ui_text_center(s, 360, 232, 680, GFX_SMALL, col.grey, col.panel_hi, T("help.number"));
}

static void number_open(struct view *v)
{
	popup_drawn(v, 720, 290, number_draw);
}

static int number_key(struct view *v, int key)
{
	int n = (int)strlen(number);

	if (sound_key(key))
		return 0;
	if (key >= K_0 && key <= K_9) {
		if (!v->i[0])
			n = 0;		/* the first digit starts a new number */
		if (n < number_max) {
			number[n] = (char)('0' + key - K_0);
			number[n + 1] = 0;
		}
		v->i[0] = 1;
	} else if (key == K_LEFT) {
		if (n)
			number[n - 1] = 0;
		v->i[0] = 1;
	} else if (key == K_OK) {
		void (*done)(const char *) = entry_done;

		ui_close();
		done(number);
		return 1;
	} else if (key == K_EXIT || key == K_MENU) {
		ui_close();
		return 1;
	}
	gfx_layer_changed(v->layer[0]);
	return 1;
}

static const struct view_type number_view = { number_open, number_key, NULL, NULL };

void ui_number(const char *title, const char *initial, int digits, void (*done)(const char *text))
{
	entry_title = title;
	entry_done = done;
	number_max = digits < (int)sizeof(number) - 1 ? digits : (int)sizeof(number) - 1;
	snprintf(number, sizeof(number), "%.*s", number_max, initial);
	ui_open(&number_view, NULL);
}

/* ---- on-screen keyboard -------------------------------------------------------------------------------------- */
/*
 * A grid moved over with the arrows, and the digit keys as on a telephone (another press within 1 s gives the next
 * character).  Red deletes, green switches abc/ABC, yellow the page of special characters, blue accepts.
 */
#define KB_COLS 10
#define KB_ROWS 4
#define KB_W 1400
#define KB_H 600

/* the layouts, from res/keyboard.txt: three pages of KB_ROWS rows, then what the digits 0..9 type */
#define KB_LINES (3 * KB_ROWS + 10)
static const char *kb_line[KB_LINES];
#define kb_page(p, y)	kb_line[(p) * KB_ROWS + (y)]
#define kb_multi(d)	kb_line[3 * KB_ROWS + (d)]

void ui_keyboard_load(const char *res_dir)
{
	static char text[1024];
	char path[256], *p = text;
	FILE *f;
	int i;

	snprintf(path, sizeof(path), "%s/keyboard.txt", res_dir);
	f = fopen(path, "r");
	if (f) {
		text[fread(text, 1, sizeof(text) - 1, f)] = 0;
		fclose(f);
	}
	for (i = 0; i < KB_LINES; i++) {
		size_t n = strcspn(p, "\n");

		kb_line[i] = n ? p : " ";	/* a short file: blank keys */
		if (p[n])
			p[n++] = 0;
		p += n;
	}
}
static void (*kb_done)(const char *);
#define KB_TEXT 64		/* bytes, unless ui_keyboard_long() says more */
static char kb_text[512], kb_title[64];
static int kb_max = KB_TEXT, kb_long;
static int kb_secret, kb_cursor, kb_pending = -1, kb_index;
static int kb_shown = -1;	/* the end of the character just typed, shown for a moment in a password */
static uint32_t kb_time, kb_shown_at;
/* the mark glides over to another key by colour alone: the key it leaves fades out, the new one in */
static uint8_t kb_in, kb_out;
static int kb_glow = 256, kb_old_x = -1, kb_old_y;

static uint32_t kb_blend(int t)		/* 0: the colour of a key, 256: of the marked one */
{
	const unsigned int a[3] = { 16, 22, 36 }, b[3] = { 24, 118, 210 };	/* col.panel, col.accent */
	unsigned int c[3], i;

	for (i = 0; i < 3; i++)
		c[i] = (a[i] * (256 - t) + b[i] * t) >> 8;
	return 0xF9000000u | c[0] << 16 | c[1] << 8 | c[2];
}

/* a space among what a digit can type: an empty square (the font has no sign for it) */
static void kb_space_draw(struct gfx_surf *s, int cx, int cy, uint8_t bg)
{
	gfx_round(s, cx - 14, cy - 14, 28, 28, 4, col.white, bg);
	gfx_round(s, cx - 11, cy - 11, 22, 22, 2, bg, col.white);
}

static int utf8_len(const char *p)
{
	unsigned char c = *p;
	int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : c ? 1 : 0, k;

	/* a character cut off does not reach past the end of the string */
	for (k = 1; k < n && (p[k] & 0xC0) == 0x80; k++)
		;
	return n ? k : 0;
}

/* the i'th character of s as a string */
static const char *utf8_at(const char *s, int i, char out[5])
{
	int n;

	while (i-- && *s)
		s += utf8_len(s);
	n = utf8_len(s);
	memcpy(out, s, n);
	out[n] = 0;
	return out;
}

static int utf8_count(const char *s)
{
	int n = 0;

	for (; *s; s += utf8_len(s))
		n++;
	return n;
}

static void kb_delete(void)
{
	int p = kb_cursor, n = kb_cursor;

	if (!p)
		return;
	do
		p--;
	while (p && (kb_text[p] & 0xC0) == 0x80);
	memmove(kb_text + p, kb_text + n, strlen(kb_text + n) + 1);
	kb_cursor = p;
}

/* the capital of a letter: ASCII, Latin-1 and Latin Extended-A, which is what the digit keys hold */
static void kb_upper(char *c)
{
	unsigned char *u = (unsigned char *)c;
	unsigned int cp;

	if (u[0] >= 'a' && u[0] <= 'z' && !u[1]) {
		u[0] -= 32;
		return;
	}
	if (u[0] < 0xC3 || u[0] > 0xC5 || !u[1])
		return;
	cp = (u[0] & 0x1F) << 6 | (u[1] & 0x3F);
	if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)
		cp -= 32;
	else if (cp == 0xFF)
		cp = 0x178;
	else if (((cp >= 0x100 && cp <= 0x137) || (cp >= 0x14A && cp <= 0x177)) && (cp & 1))
		cp--;
	else if (((cp >= 0x139 && cp <= 0x148) || (cp >= 0x179 && cp <= 0x17E)) && !(cp & 1))
		cp--;
	u[0] = 0xC0 | cp >> 6;
	u[1] = 0x80 | (cp & 0x3F);
}

static void kb_insert(const char *c)
{
	int n = strlen(c);

	if ((int)strlen(kb_text) + n >= kb_max) {
		ui_toast(T("kb.full"));
		return;
	}
	memmove(kb_text + kb_cursor + n, kb_text + kb_cursor, strlen(kb_text + kb_cursor) + 1);
	memcpy(kb_text + kb_cursor, c, n);
	kb_cursor += n;
	kb_shown = kb_cursor;
	kb_shown_at = gfx_now();
}

/* i[0], i[1]: the key under the arrows; i[2]: the page */
static void kb_key_draw(struct gfx_surf *s, const struct view *v, int x, int y)
{
	int sel = x == v->i[0] && y == v->i[1];
	int old = x == kb_old_x && y == kb_old_y && kb_glow < 256;
	uint8_t c = sel ? col.accent : col.panel, fill = sel ? kb_in : old ? kb_out : col.panel;
	char ch[5];

	utf8_at(kb_page(v->i[2], y), x, ch);
	gfx_round(s, 55 + x * 130, 210 + y * 78, 118, 68, 10, fill, col.panel_hi);
	if (ch[0] != ' ')		/* the space's key is an empty one */
		ui_text_center(s, 114 + x * 130, 222 + y * 78, 100, GFX_NORMAL, col.white, c, ch);
}

static void kb_draw_text(struct gfx_surf *s)
{
	static char show[sizeof(kb_text)], head[sizeof(kb_text)];
	int i, len, n = 0, at = 0, x;

	gfx_round(s, 55, 108, KB_W - 110, 76, 12, col.bg, col.panel_hi);
	/* a password is stars, but for the character just typed; "at": where the cursor falls in what is shown */
	for (i = 0; kb_text[i]; i += len) {
		len = utf8_len(kb_text + i);
		if (kb_secret && i + len != kb_shown) {
			show[n++] = '*';
		} else {
			memcpy(show + n, kb_text + i, len);
			n += len;
		}
		if (i + len == kb_cursor)
			at = n;
	}
	show[n] = 0;
	/* longer than the field: the beginning goes out of it, the cursor stays in */
	for (i = 0; at - i > 200; i += utf8_len(show + i))	/* (never so many in the field: not worth measuring) */
		;
	for (;; i += utf8_len(show + i)) {
		snprintf(head, sizeof(head), "%.*s", at - i, show + i);
		x = gfx_text_width(GFX_NORMAL, head);
		if (i >= at || x <= KB_W - 200)
			break;
	}
	ui_text(s, 75, 124, KB_W - 160, GFX_NORMAL, col.white, col.bg, show + i);
	x += 75;
	gfx_fill(s, x, 122, 3, 46, col.accent_hi);
}

/* what the digit being pressed can type, the one it would type now marked */
static void kb_choice_draw(struct gfx_surf *s)
{
	const char *set = kb_multi(kb_pending - K_0);
	int i, n = utf8_count(set), w = (KB_W - 150) / (n ? n : 1), x;
	char ch[5];

	w = w < 64 ? w : 64;
	x = (KB_W - n * w) / 2;
	gfx_round(s, x - 26, 292, n * w + 52, 116, 18, col.accent_hi, col.panel_hi);
	gfx_round(s, x - 22, 296, n * w + 44, 108, 15, col.bg, col.accent_hi);
	for (i = 0; i < n; i++, x += w) {
		uint8_t c = i == kb_index ? col.accent : col.bg;

		utf8_at(set, i, ch);
		if (i == kb_index)
			gfx_round(s, x, 316, w, 68, 8, c, col.bg);
		if (ch[0] == ' ')
			kb_space_draw(s, x + w / 2, 350, c);
		else
			ui_text_center(s, x + w / 2, 328, w, GFX_NORMAL, col.white, c, ch);
	}
}

static void kb_draw(struct gfx_surf *s, void *view)
{
	static const char *const hint[4] = { "kb.delete", "kb.shift", "kb.special", "kb.accept" };
	const struct view *v = view;
	int x, y;

	gfx_fill(s, 0, 0, KB_W, KB_H, col.panel_hi);
	ui_text(s, 55, 30, KB_W - 110, GFX_TITLE, col.white, col.panel_hi, T(kb_title));
	ui_hints(s, 55, KB_H - 58, KB_W - 110, col.panel_hi, hint);
	for (y = 0; y < KB_ROWS; y++)
		for (x = 0; x < KB_COLS; x++)
			kb_key_draw(s, v, x, y);
	kb_draw_text(s);
	if (kb_pending >= 0)
		kb_choice_draw(s);
}

static int kb_digits;

void ui_keyboard_digits(void)
{
	kb_digits = 1;
}

/* the next ui_keyboard() takes up to max - 1 bytes */
void ui_keyboard_long(int max)
{
	kb_long = max;
}

static void kb_open(struct view *v)
{
	v->i[1] = 1;
	if (kb_digits)			/* the mark on the full stop: OK writes it, the digit keys the rest */
		v->i[0] = 6, v->i[1] = 2, v->i[2] = 2;
	kb_digits = 0;
	if (!kb_in) {
		kb_in = gfx_color_own(kb_blend(256) ^ 0x01000000u);
		kb_out = gfx_color_own(kb_blend(0) ^ 0x01000000u);
	}
	kb_glow = 256, kb_old_x = -1;
	gfx_recolor(kb_in, kb_blend(256));
	popup_drawn(v, KB_W, KB_H, kb_draw);
	if (v->nsurf)
		v->layer[0]->solid = 1;
}

/* the choice of a digit key and the letter shown in a password do not stay */
static void kb_tick(struct view *v, uint32_t now)
{
	int changed = 0;

	gfx_recolor(kb_in, kb_blend(kb_glow));
	gfx_recolor(kb_out, kb_blend(256 - kb_glow));
	if (kb_pending >= 0 && now - kb_time >= 1000)
		kb_pending = -1, changed = 1;
	if (kb_shown >= 0 && now - kb_shown_at >= 1500)
		kb_shown = -1, changed = 1;
	if (changed)
		gfx_layer_changed(v->layer[0]);
}

static int kb_key(struct view *v, int key)
{
	char c[5];
	int i;

	if (sound_key(key))
		return 0;
	if (key >= K_0 && key <= K_9 && v->i[2] == 2) {		/* the page of digits and signs: the digit itself */
		c[0] = '0' + key - K_0, c[1] = 0;
		kb_insert(c);
		gfx_layer_changed(v->layer[0]);
		return 1;
	}
	if (key >= K_0 && key <= K_9) {
		const char *set = kb_multi(key - K_0);

		int again = kb_pending == key && gfx_now() - kb_time < 1000;

		kb_index = again ? (kb_index + 1) % utf8_count(set) : 0;
		kb_pending = key;
		kb_time = gfx_now();
		utf8_at(set, kb_index, c);
		if (v->i[2] == 1)
			kb_upper(c);
		if (again) {		/* the one before goes only if the next one fits in its place */
			int p = kb_cursor;

			while (p && (kb_text[--p] & 0xC0) == 0x80)
				;
			if ((int)(strlen(kb_text) - (kb_cursor - p) + strlen(c)) >= kb_max)
				return 1;
			kb_delete();
		}
		kb_insert(c);
		gfx_layer_changed(v->layer[0]);
		return 1;
	}
	kb_pending = -1;
	if (key == K_LEFT || key == K_RIGHT || key == K_UP || key == K_DOWN) {
		kb_old_x = v->i[0], kb_old_y = v->i[1];
		kb_glow = 0;
		gfx_anim(&kb_glow, 256, 160, GFX_OUT);
		gfx_recolor(kb_in, kb_blend(0));
		gfx_recolor(kb_out, kb_blend(256));
	}
	switch (key) {
	case K_LEFT: v->i[0] = (v->i[0] + KB_COLS - 1) % KB_COLS; break;
	case K_RIGHT: v->i[0] = (v->i[0] + 1) % KB_COLS; break;
	case K_UP: v->i[1] = (v->i[1] + KB_ROWS - 1) % KB_ROWS; break;
	case K_DOWN: v->i[1] = (v->i[1] + 1) % KB_ROWS; break;
	case K_OK: kb_insert(utf8_at(kb_page(v->i[2], v->i[1]), v->i[0], c)); break;
	case K_RED: kb_delete(); break;
	case K_GREEN: v->i[2] = v->i[2] == 1 ? 0 : 1; break;
	case K_YELLOW: v->i[2] = v->i[2] == 2 ? 0 : 2; break;
	case K_REW:
		for (i = kb_cursor; i > 0 && (kb_text[--i] & 0xC0) == 0x80;)
			;
		kb_cursor = i;
		break;
	case K_FF: kb_cursor += utf8_len(kb_text + kb_cursor); break;
	case K_BLUE: {
		void (*done)(const char *) = kb_done;

		ui_close();
		if (done)
			done(kb_text);
		return 1;
	}
	case K_EXIT:
	case K_MENU:
		ui_close();
		return 1;
	default:
		return 1;
	}
	gfx_layer_changed(v->layer[0]);
	return 1;
}

static const struct view_type keyboard_view = { kb_open, kb_key, kb_tick, NULL };

void ui_keyboard(const char *title, const char *initial, int secret, void (*done)(const char *text))
{
	snprintf(kb_title, sizeof(kb_title), "%s", title);
	kb_max = kb_long ? kb_long : KB_TEXT;
	kb_max = kb_max > (int)sizeof(kb_text) ? (int)sizeof(kb_text) : kb_max;
	kb_long = 0;
	snprintf(kb_text, sizeof(kb_text), "%s", initial);
	kb_cursor = strlen(kb_text);
	kb_secret = secret;
	kb_done = done;
	kb_pending = kb_shown = -1;
	ui_open(&keyboard_view, NULL);
}

/* ---- short messages ------------------------------------------------------------------------------------------ */
static char toast_text[128];
static int toast_number;		/* > 0: a channel number typed, top right as over the picture; toast_text: its name */

/* a channel number being typed and the channel it is, on a surface of 500x140 */
void ui_number_box(struct gfx_surf *s, int number, const char *name)
{
	char text[16];

	gfx_round(s, 0, 0, s->w, s->h, 16, col.panel, 0);
	snprintf(text, sizeof(text), "%d", number);
	ui_text_right(s, s->w - 30, 12, 200, GFX_TITLE, col.white, col.panel, text);
	ui_text_right(s, s->w - 30, 84, s->w - 60, GFX_SMALL, col.grey, col.panel, name);
}

int ui_is_popup(const struct view *v)
{
	return v->type == &dialog_view || v->type == &pin_view || v->type == &number_view || v->type == &keyboard_view;
}

static void toast_open(struct view *v)
{
	int w = gfx_text_width(GFX_NORMAL, toast_text) + 100;
	struct gfx_surf *s;

	w = w > 1600 ? 1600 : w;
	if (toast_number) {
		s = ui_surf(v, GFX_W - 560, 60, 500, 140, GFX_BANK_B);
		ui_number_box(s, toast_number, toast_text);
	} else {
		s = ui_surf(v, (GFX_W - w) / 2, 60, w, 80, GFX_BANK_B);
		gfx_round(s, 0, 0, w, 80, 40, col.panel_hi, 0);
		ui_text(s, 50, 18, w - 100, GFX_NORMAL, col.white, col.panel_hi, toast_text);
	}
	ui_layer_of(v, s)->key = 1;
	/* one after another, as with the volume: no fading in again; nor over a question, which is in the same bank */
	if (!ui_toast_replaces() && !ui_is_popup(v - 1))
		gfx_anim_fade(GFX_BANK_B, 0, 255, 150);
}

static void toast_tick(struct view *v, uint32_t now)
{
	if (now - v->t > 2000)
		ui_close();
}

/* any key closes it and goes to the screen below */
static int toast_key(struct view *v, int key)
{
	(void)v;
	ui_close();
	ui_key(key);
	return 1;
}

static const struct view_type toast_view = { toast_open, toast_key, toast_tick, NULL };

int ui_is_toast(const struct view *v)
{
	return v->type == &toast_view;
}

int ui_opens_toast(const struct view_type *type)
{
	return type == &toast_view;
}

static void toast(const char *text, int number)
{
	if (ui_in_standby())		/* over the dark screen it would only take the keys */
		return;
	toast_number = number;
	snprintf(toast_text, sizeof(toast_text), "%s", text);
	ui_open(&toast_view, NULL);
}

void ui_toast(const char *text)
{
	toast(text, 0);
}

void ui_toast_number(int number, const char *name)
{
	toast(name, number);
}
