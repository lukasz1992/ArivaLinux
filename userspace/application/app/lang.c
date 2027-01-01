/*
 * lang.c: which language the menus are in.  Each file of res/lang is one language: its two-letter code is the file's
 * name, "lang.name" and "lang.iso" inside say what to call it and how the channels' tracks are marked.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "ui.h"

#define LANGUAGES 24

static struct language { char code[3], iso[4], name[24]; } languages[LANGUAGES];
static int nlanguages, current;
static const char *dir;

static int code_key(const char *code)
{
	return (unsigned char)code[0] << 8 | (unsigned char)code[1];
}

static int by_code(const void *a, const void *b)
{
	return strcmp(((const struct language *)a)->code, ((const struct language *)b)->code);
}

void ui_languages(const char *res_dir)
{
	char path[256], line[128];
	struct dirent *e;
	DIR *d;

	dir = res_dir;
	snprintf(path, sizeof(path), "%s/lang", res_dir);
	d = opendir(path);
	while (d && nlanguages < LANGUAGES && (e = readdir(d))) {
		struct language *l = &languages[nlanguages];
		FILE *f;

		if (strlen(e->d_name) != 6 || strcmp(e->d_name + 2, ".txt"))
			continue;
		memcpy(l->code, e->d_name, 2);
		memcpy(l->name, l->code, sizeof(l->code));	/* until the file says */
		snprintf(l->iso, sizeof(l->iso), "eng");
		snprintf(path, sizeof(path), "%s/lang/%s", res_dir, e->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = 0;
			if (!strncmp(line, "lang.name=", 10)) {
				snprintf(l->name, sizeof(l->name), "%.23s", line + 10);
				db_utf8_cut(l->name);
			} else if (!strncmp(line, "lang.iso=", 9)) {
				snprintf(l->iso, sizeof(l->iso), "%.3s", line + 9);
			}
		}
		fclose(f);
		nlanguages++;
	}
	if (d)
		closedir(d);
	qsort(languages, nlanguages, sizeof(languages[0]), by_code);
}

int ui_language_count(void)
{
	return nlanguages;
}

const char *ui_language_name(int i)
{
	return i >= 0 && i < nlanguages ? languages[i].name : "";
}

int ui_language_current(void)
{
	return current;
}

const char *ui_language_iso(void)
{
	return nlanguages ? languages[current].iso : "eng";
}

void ui_language(int i)
{
	if (i < 0 || i >= nlanguages)
		return;
	current = i;
	db_set("uilang", code_key(languages[i].code));
	lang_load(dir, languages[i].code);
}

void ui_language_start(const char *otherwise)
{
	/* "english" is what was kept before there were more than two */
	int old = db_get("english", -1), i;
	int want = db_get("uilang", code_key(old < 0 ? otherwise : old ? "en" : "pl"));

	for (i = 0; i < nlanguages; i++)
		if (code_key(languages[i].code) == want) {
			current = i;
			lang_load(dir, languages[i].code);
			return;
		}
	/* the one kept is not there: the menu names what is on the screen */
	for (i = 0; i < nlanguages; i++)
		if (!strcmp(languages[i].code, otherwise))
			current = i;
}
