/* ui.c: theme, language, the view stack, drawing helpers. */
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ui.h"
#include "rec.h"

#define STACK 14		/* the deepest: live, stream, tiles, six pages, a number, a message */
#define STRINGS 500

struct theme col;
int ui_truncated, ui_quit;

void theme_init(void)
{
	col.bg = gfx_color(RGB(10, 14, 24));
	col.panel = gfx_color(ARGB(232, 16, 22, 36));
	col.panel_hi = gfx_color(ARGB(248, 34, 48, 80));
	col.line = gfx_color(RGB(48, 60, 88));
	col.white = gfx_color(RGB(240, 244, 250));
	col.grey = gfx_color(RGB(150, 162, 184));
	col.dim = gfx_color(RGB(90, 100, 122));
	col.accent = gfx_color(RGB(24, 118, 210));
	col.accent_hi = gfx_color(RGB(200, 226, 255));
	col.track = gfx_color(RGB(70, 80, 104));
	col.red = gfx_color(RGB(224, 62, 62));
	col.green = gfx_color(RGB(62, 176, 92));
	col.yellow = gfx_color(RGB(232, 188, 40));
	col.blue = gfx_color(RGB(62, 130, 232));
	col.black = gfx_color(RGB(0, 0, 0));
}

/* ---- keys ---------------------------------------------------------------------------------------------------- */
int key_by_name(const char *name)
{
	static const char *const names[K_COUNT] = {
		"", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "up", "down", "left", "right", "ok", "menu",
		"exit", "info", "epg", "list", "red", "green", "yellow", "blue", "chup", "chdn", "volup", "voldn",
		"mute", "power", "tv", "fav", "sat", "sleep", "play", "pause", "stop", "record", "ff", "rew", "next",
		"prev", "hdmi", "ratio", "pvr", "edit", "pgup", "pgdn",
	};
	int i;

	for (i = 1; i < K_COUNT; i++)
		if (!strcmp(name, names[i]))
			return i;
	return K_NONE;
}

/* ---- language ------------------------------------------------------------------------------------------------ */
static struct { const char *key, *text; } strings[STRINGS];
static int nstrings;
static char *lang_mem[2];		/* English, and the language chosen */
static size_t lang_len[2];

static int by_key(const void *a, const void *b)
{
	return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* "key=text" lines of one file, "\n" in a text is a new line; base: the keys are taken, else only their texts
 * are replaced (a key the base does not have is ignored) */
static int load_strings(const char *dir, const char *code, int base)
{
	char path[256], *p, *end, *eq, *nl, *q, *r;
	struct stat st;
	int fd;
	void *m;

	snprintf(path, sizeof(path), "%s/lang/%s.txt", dir, code);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st)) {
		perror(path);
		if (fd >= 0)
			close(fd);
		return -1;
	}
	m = mmap(NULL, st.st_size + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED || read(fd, m, st.st_size) != st.st_size) {
		if (m != MAP_FAILED)
			munmap(m, st.st_size + 1);
		close(fd);
		return -1;
	}
	close(fd);
	if (lang_mem[!base])
		munmap(lang_mem[!base], lang_len[!base]);
	lang_mem[!base] = m;
	lang_len[!base] = st.st_size + 1;
	for (p = m, end = p + st.st_size; p < end; p = nl + 1) {
		const char *key;
		void *hit;

		nl = memchr(p, '\n', end - p);
		if (!nl)
			nl = end;
		*nl = 0;
		eq = strchr(p, '=');
		if (!eq || *p == '#')
			continue;
		*eq = 0;
		for (q = r = eq + 1; *r; r++)
			if (r[0] == '\\' && r[1] == 'n')
				*q++ = '\n', r++;
			else
				*q++ = *r;
		*q = 0;
		key = p;
		if (base) {
			if (nstrings < STRINGS) {
				strings[nstrings].key = p;
				strings[nstrings++].text = eq + 1;
			}
		} else if ((hit = bsearch(&key, strings, nstrings, sizeof(strings[0]), by_key))) {
			((const char **)hit)[1] = eq + 1;
		}
	}
	if (base)
		qsort(strings, nstrings, sizeof(strings[0]), by_key);
	return 0;
}

/* English first: what a language does not translate is shown in it */
int lang_load(const char *dir, const char *code)
{
	int old = nstrings;

	nstrings = 0;
	if (load_strings(dir, "en", 1)) {
		nstrings = old;		/* no memory for the file: what there was */
		return -1;
	}
	return strcmp(code, "en") ? load_strings(dir, code, 0) : 0;
}

const char *T(const char *key)
{
	const void *hit;

	if (!key || !*key)
		return "";
	hit = bsearch(&key, strings, nstrings, sizeof(strings[0]), by_key);
	if (hit)
		return ((const char *const *)hit)[1];
#ifdef GFX_HOST
	if (strchr(key, '.') && !strchr(key, ' '))
		fprintf(stderr, "lang: no text for %s\n", key);
#endif
	return key;
}

time_t ui_time(void)
{
#ifdef GFX_HOST
	const char *e = getenv("APP_NOW");	/* a fixed clock for the screen shots */

	if (e)
		return (time_t)atol(e);
#endif
	return time(NULL);
}

const char *ui_clock(time_t t, char out[8])
{
	struct tm tm;

	if (t < 1700000000) {		/* the clock is not set yet: no time is shown */
		out[0] = 0;
		return out;
	}

	localtime_r(&t, &tm);
	snprintf(out, 8, "%02d:%02d", tm.tm_hour, tm.tm_min);
	return out;
}

/* ---- views --------------------------------------------------------------------------------------------------- */
static struct view stack[STACK];
static int depth;
static int dropping;		/* a view is being taken off: its place is not free yet */
static const struct view_type *left;	/* what ui_close() has just taken away */

const struct view_type *ui_left(void)
{
	return left;
}

struct view *ui_top(void)
{
	return depth ? &stack[depth - 1] : NULL;
}

static void drop(void);
/* what a view gets to draw into when there is no memory for its surface: nothing of it is seen, and the view is taken
 * away again before the next frame (ui_open, revive) */
static struct gfx_surf nowhere = { .strip = 1 };
static int refused;

static void surf_free(struct gfx_surf *s)
{
	if (s != &nowhere)
		gfx_surf_free(s);
}

static void revive(void);

/* the topmost view could not be drawn: back to the one below, which says why */
static void give_back(void)
{
	static int saying;

	refused = 0;
	if (depth <= 1)
		exit(1);	/* the picture itself: initd starts the program again */
	drop();
	revive();
	if (!saying) {
		saying = 1;
		ui_toast(T("edit.no_memory"));
		saying = 0;
	}
}

static int replaced;

int ui_toast_replaces(void)
{
	return replaced;
}

struct view *ui_open(const struct view_type *type, const void *arg)
{
	struct view *v;

	if (dropping)
		return NULL;
	/* a message is only ever on top: whatever opens takes its place */
	replaced = depth > 1 && ui_is_toast(&stack[depth - 1]);
	if (replaced)
		drop();
	if (depth == STACK)
		return NULL;
	if (depth && type->open && !ui_opens_toast(type) && stack[depth - 1].type->covered)
		stack[depth - 1].type->covered(&stack[depth - 1]);
	v = &stack[depth++];
	memset(v, 0, sizeof(*v));
	v->type = type;
	v->arg = arg;
	v->mark = gfx_layers_mark();
	v->t = gfx_now();
	type->open(v);
	if (refused) {
		give_back();
		return NULL;
	}
	return v;
}

void ui_release_below(struct view *v)
{
	struct view *b = v - 1;
	int i;

	if (v == stack || (b->type != &page_view && b->type != &tiles_view) || !b->nsurf)
		return;
	gfx_layers_pop(b->mark);
	for (i = 0; i < b->nsurf; i++)
		surf_free(b->surf[i]);
	b->nsurf = 0;
	v->mark = gfx_layers_mark();
}

static void drop(void)
{
	struct view *v = &stack[--depth];
	int i;

	if (v->type->dropped) {
		dropping = 1;
		v->type->dropped(v);
		dropping = 0;
	}
	gfx_layers_pop(v->mark);
	for (i = 0; i < v->nsurf; i++)
		surf_free(v->surf[i]);
}

/* the video window of the topmost view that has one */
static void revive(void)
{
	struct view *v = ui_top();

	gfx_video_window(0, 0, 0, 0);
	if (v && v->type->closed)
		v->type->closed(v);
	if (refused)
		give_back();
}

void ui_close(void)
{
	if (depth > 1) {
		int toast = ui_is_toast(&stack[depth - 1]);

		left = stack[depth - 1].type;
		drop();
		if (!toast)		/* (nothing below was disturbed by it) */
			revive();
		left = NULL;
	}
}

void ui_home(void)
{
	if (depth > 1) {
		while (depth > 1)
			drop();
		revive();
	}
}

struct view *ui_over_stream(void)
{
	int i;

	for (i = 1; i < depth; i++)
		if (ui_is_stream(&stack[i]))
			return &stack[i];
	return NULL;
}

int ui_over_film(void)
{
	int i;

	for (i = 1; i < depth; i++)
		if (stack[i].type == &player_view)
			return 1;
	return ui_over_stream() != NULL;
}

void ui_picture(void)
{
	int base;

	for (base = depth - 1; base > 0 && !ui_is_stream(&stack[base]); base--)
		;
	if (base <= 0) {
		ui_home();
		return;
	}
	if (depth > base + 1) {
		while (depth > base + 1)
			drop();
		revive();
	}
}

/* ---- the way back into the menu after a stream --------------------------------------------------------------- */
static struct { const struct view_type *type; const void *arg; int cur, top; } path[STACK];
static int npath;

void ui_path_keep(void)
{
	int i;

	npath = 0;
	for (i = 1; i < depth; i++) {
		struct view *v = &stack[i];

		if (ui_is_stream(v)) {		/* over another stream, which ends now */
			npath = 0;
			continue;
		}
		if (v->type != &page_view && v->type != &tiles_view)
			continue;
		path[npath].type = v->type;
		path[npath].arg = v->arg;
		path[npath].cur = v->i[0];
		path[npath].top = 0;
		if (v->type == &page_view)
			page_place(v, &path[npath].cur, &path[npath].top);
		npath++;
	}
}

/* only the last one is drawn: those under it are as if they had given their surfaces back (ui_release_below) */
void ui_path_open(int row)
{
	int i;

	if (!npath || depth != 1)
		return;
	if (npath > 1 && stack[0].type->covered)
		stack[0].type->covered(&stack[0]);
	for (i = 0; i < npath - 1; i++) {
		struct view *v = &stack[depth++];

		memset(v, 0, sizeof(*v));
		v->type = path[i].type;
		v->arg = path[i].arg;
		v->mark = gfx_layers_mark();
		v->t = gfx_now();
		if (v->type == &page_view)
			page_put(v, path[i].cur, path[i].top);
		else
			v->i[0] = path[i].cur;
	}
	page_goto(ui_open(path[i].type, path[i].arg), row);
}

uint32_t ui_key_at;

void ui_key(int key)
{
	struct view *v = ui_top();

	ui_key_at = gfx_now();

#ifndef GFX_HOST
	fprintf(stderr, "application: key %d, %d views\n", key, depth);
#endif
	if (ui_in_standby()) {
		v->type->key(v, key);
		return;
	}
	if (key == K_POWER) {
		if (rec_active())
			ui_toast(T("rec.no_standby"));
		else
			ui_standby();
		return;
	}
	if (key == K_SLEEP) {
		ui_sleep_step();
		return;
	}
	if (!v || (v->type->key && v->type->key(v, key)))
		return;
	/* keys of the remote that mean the same on every screen */
	if (key == K_VOLUP || key == K_VOLDN || key == K_MUTE) {
		ui_volume_key(key);
		return;
	}
	if (key == K_PVR || key == K_EDIT) {
		const struct page *to = key == K_PVR ? &pg_recordings : &pg_editor;

		int i;

		for (i = 0; key == K_EDIT && i < depth; i++)	/* there is one editor: not another over it */
			if (&stack[i] != v && stack[i].type == &page_view && stack[i].arg == to)
				return;
		if (v->type != &page_view || v->arg != to)
			ui_open(&page_view, to);
		else if (!v->type->key(v, K_EXIT))	/* the key that opened it closes it */
			ui_close();
		return;
	}
	if (key == K_ASPECT) {
		ui_next_aspect();
		return;
	}
	if (key == K_EXIT)
		ui_close();
	else if (key == K_MENU)
		ui_picture();
}

void ui_tick(uint32_t now)
{
	struct view *v = ui_top();

	if (v && ui_is_toast(v) && v - stack > 0 && v[-1].type->tick) {	/* the screen goes on under a message */
		v[-1].type->tick(v - 1, now);
		if (ui_top() != v)
			return;
	}
	if (v && v->type->tick)
		v->type->tick(v, now);
}

struct gfx_surf *ui_surf(struct view *v, int x, int y, int w, int h, uint8_t bank)
{
	struct gfx_surf *s;
	struct gfx_layer *l;

	if (v->nsurf >= VIEW_SURFS) {
		fprintf(stderr, "application: too many surfaces\n");
		exit(1);
	}
	s = gfx_surf_new(w, h, bank);
#ifdef GFX_HOST
	{	/* APP_NOMEM=N: the Nth surface is refused (a test) */
		static int nth;

		if (getenv("APP_NOMEM") && ++nth == atoi(getenv("APP_NOMEM"))) {
			gfx_surf_free(s);
			s = NULL;
		}
	}
#endif
	if (!s) {
		fprintf(stderr, "application: no memory for a %dx%d surface\n", w, h);
		mem_log("refused");
		refused = 1;
		s = &nowhere;
	}
	l = gfx_layer_add(s, x, y, w, h);
	if (!l) {
		fprintf(stderr, "application: too many layers\n");
		exit(1);
	}
	v->surf[v->nsurf] = s;
	v->layer[v->nsurf++] = l;
	return s;
}

void ui_draw_layer(struct view *v, int x, int y, int w, int h, uint8_t bank,
		   void (*draw)(struct gfx_surf *screen, void *view))
{
	if (v->nsurf >= VIEW_SURFS)
		return;
	v->surf[v->nsurf] = NULL;
	v->layer[v->nsurf++] = gfx_layer_draw(x, y, w, h, bank, draw, v);
}

struct gfx_layer *ui_layer_of(struct view *v, struct gfx_surf *s)
{
	int i;

	for (i = 0; i < v->nsurf; i++)
		if (v->surf[i] == s)
			return v->layer[i];
	return NULL;
}

void ui_changed(struct view *v, struct gfx_surf *s)
{
	gfx_layer_changed(ui_layer_of(v, s));
}

/* ---- drawing helpers ----------------------------------------------------------------------------------------- */
void ui_text(struct gfx_surf *s, int x, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg, const char *text)
{
	if (maxw <= 0 || !*text)
		return;
	if (gfx_text_width(f, text) > maxw) {
		ui_truncated++;
#ifdef GFX_HOST
		fprintf(stderr, "cut to %d px: %s\n", maxw, text);
#endif
	}
	gfx_text(s, x, y, maxw, f, fg, bg, text);
}

void ui_text_center(struct gfx_surf *s, int cx, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg,
		    const char *text)
{
	int w = gfx_text_width(f, text);

	ui_text(s, cx - (w < maxw ? w : maxw) / 2, y, maxw, f, fg, bg, text);
}

void ui_text_right(struct gfx_surf *s, int rx, int y, int maxw, enum gfx_face f, uint8_t fg, uint8_t bg,
		   const char *text)
{
	int w = gfx_text_width(f, text);

	ui_text(s, rx - (w < maxw ? w : maxw), y, maxw, f, fg, bg, text);
}

/* lines skip .. skip + maxlines - 1 of the text; total: how many there are (else it ends with the last one drawn) */
static int wrap(struct gfx_surf *s, int x, int y, int w, int skip, int maxlines, enum gfx_face f, uint8_t fg, uint8_t bg,
		const char *text, int *total)
{
	char line[256];
	int n = 0;

	while (*text && (total || n < maxlines)) {
		const char *p = text, *cut = NULL;
		int len;

		for (;;) {
			const char *e = p;

			while (*e && *e != ' ' && *e != '\n')
				e++;
			len = e - text;
			if (len >= (int)sizeof(line))
				break;
			memcpy(line, text, len);
			line[len] = 0;
			if (gfx_text_width(f, line) > w)
				break;
			cut = e;
			if (*e != ' ')
				break;
			p = e + 1;
		}
		if (!cut)			/* one word wider than the box: it alone, cut by gfx_text */
			cut = text + strcspn(text, " \n");
		len = cut - text;
		if (len >= (int)sizeof(line))
			len = sizeof(line) - 1;
		memcpy(line, text, len);
		line[len] = 0;
		if (!total && n == maxlines - 1 && *cut)		/* more text than room: show it */
			snprintf(line + len, sizeof(line) - len, "%s", "…");
		if (n >= skip && n < skip + maxlines) {
			gfx_text(s, x, y, w, f, fg, bg, line);
			y += gfx_line_height(f);
		}
		n++;
		text = *cut ? cut + 1 : cut;
	}
	if (total)
		*total = n;
	return y;
}

int ui_wrap(struct gfx_surf *s, int x, int y, int w, int maxlines, enum gfx_face f, uint8_t fg, uint8_t bg,
	    const char *text)
{
	return wrap(s, x, y, w, 0, maxlines, f, fg, bg, text, NULL);
}

int ui_wrap_part(struct gfx_surf *s, int x, int y, int w, int skip, int maxlines, enum gfx_face f, uint8_t fg, uint8_t bg,
		 const char *text)
{
	int total;

	wrap(s, x, y, w, skip, maxlines, f, fg, bg, text, &total);
	return total;
}

void ui_hints(struct gfx_surf *s, int x, int y, int w, uint8_t bg, const char *const hint[4])
{
	const uint8_t c[] = { col.red, col.green, col.yellow, col.blue };
	int i, n = 0, step, k = 0, all = 0, wide = 0, gap = 0;

	for (i = 0; i < 4; i++)
		if (hint[i]) {
			int tw = 28 + gfx_text_width(GFX_SMALL, T(hint[i]));

			n++;
			all += tw;
			wide = tw > wide ? tw : wide;
		}
	if (!n)
		return;
	step = w / n;
	if (wide > step - 8 && n > 1 && all + (n - 1) * 8 <= w) {	/* a long one: each as wide as it is */
		gap = (w - all) / (n - 1);
		gap = gap > 40 ? 40 : gap;
	}
	for (i = 0; i < 4; i++) {
		if (!hint[i])
			continue;
		if (gap) {
			int tw = gfx_text_width(GFX_SMALL, T(hint[i]));

			gfx_round(s, x, y + 8, 20, 20, 10, c[i], bg);
			ui_text(s, x + 28, y, tw, GFX_SMALL, col.grey, bg, T(hint[i]));
			x += 28 + tw + gap;
			continue;
		}
		gfx_round(s, x + k * step, y + 8, 20, 20, 10, c[i], bg);
		ui_text(s, x + k * step + 28, y, step - 36, GFX_SMALL, col.grey, bg, T(hint[i]));
		k++;
	}
}

void ui_bar(struct gfx_surf *s, int x, int y, int w, int h, int permille, uint8_t fg, uint8_t bg)
{
	int f = w * (permille < 0 ? 0 : permille > 1000 ? 1000 : permille) / 1000;

	gfx_round(s, x, y, w, h, h / 2, col.track, bg);
	if (f >= h)
		gfx_round(s, x, y, f, h, h / 2, fg, col.track);
}
