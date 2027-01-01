/* db.h: satellites, transponders, channels and settings, kept in CONF_DIR */
#ifndef APPLICATION_DB_H
#define APPLICATION_DB_H

#include <stdio.h>
#include "../dvb/dvb.h"

#define SATS 8
#define TPS 1024
#define CHANNELS 4096

struct sat { char name[32]; uint8_t enabled; int8_t port; };

#define CH_FAV		1
#define CH_HIDDEN	2
#define CH_LOCKED	4
#define CH_RADIO	8
#define CH_SCRAMBLED	16
#define CH_RENAMED	32	/* the name is the user's: a scan leaves it */

struct channel {
	char name[64], provider[24];
	struct tp tp;
	uint16_t onid, tsid, sid, pmt;
	uint8_t flags, audio, sub;	/* sub: 0 off, else 1 + index into es.subs */
	struct si_streams es;
	uint16_t lcn;		/* the operator's number (FastScan), 0: none */
	uint16_t fav;		/* the place among the favourites, 0: after those that have one */
};

/* list kinds: the numbering of a list is its own order */
enum { LIST_TV, LIST_FAV, LIST_RADIO, LIST_ALL };
/* the television or radio channels of one satellite: a list too, wherever a kind is wanted.  The numbers in it are
 * those of the whole list */
#define LIST_OF_SAT(kind, sat)	((kind) | ((sat) + 1) << 4)	/* sat -1: all of them */
#define LIST_KIND(list)		((list) & 15)
#define LIST_SAT(list)		(((list) >> 4) - 1)

extern struct sat sats[SATS];
extern int nsats;
extern struct tp *tps;
extern int ntps;

void db_load(const char *res_dir);
FILE *db_open(const char *name);		/* a file of CONF_DIR, to read */
FILE *db_save_begin(const char *name);		/* written aside, */
int db_save_end(FILE *f, const char *name);	/* then put in place; -1: not written */
void db_conf_path(const char *name, char *out, size_t n);
void db_freeze(void);			/* nothing is saved any more (factory reset) */
int db_frozen(void);
void db_save_channels(void);
int db_channels_unsaved(void);		/* the last save failed: it is tried again by itself */
void db_channels_changed(void);		/* saved in a while (db_tick), or with the settings */
struct channel *db_by_sid(uint16_t tsid, uint16_t sid);
int db_save_tps(void);			/* -1: not written */

int db_count(int kind);
struct channel *db_nth(int kind, int n);
int db_index(int kind, const struct channel *c);	/* -1: not in that list */
/* The number on the screen and on the remote: the operator's, with its gaps (those without one come after the last),
 * else the place in the list.  Favourites are always counted 1, 2, 3 */
int db_number(int kind, const struct channel *c);	/* 0: not in that list */
struct channel *db_by_number(int kind, int number);

void db_delete(struct channel *c);
/* after a scan: of the services that are one programme sent twice (name, transponder, picture and sound PIDs) one
 * stays; gone() is told of each removed one.  How many went */
int db_drop_twins(void (*gone)(struct channel *c, struct channel *kept));
void db_move(int kind, struct channel *a, int delta);	/* among the channels of that list; -1 or 1 */
void db_fav_toggle(struct channel *c);
/* the list as it was, to go back to: taken before the first change, then kept or put back */
int db_edit_begin(void);		/* -1: no memory; again while one is open: nothing */
int db_edit_changed(void);	/* since db_edit_begin() */
void db_edit_drop(void);		/* ends the editing of a list that has not changed */
int db_edit_open(void);
void db_edit_end(int keep, void (*gone)(struct channel *c));	/* gone: each one deleted and kept so */
int db_sort(int kind);
/* the channels that have a number first, in its order; the others after them, as they were */
void db_renumber(int (*number)(const struct channel *c));
struct channel *db_find(const struct channel *like);	/* same satellite, network, stream and service */
struct channel *db_add(const struct channel *c);	/* appends a copy */
void db_tp_delete(int i);
extern int db_diseqc;		/* 0: no DiSEqC commands at all */
int db_port_of(const struct tp *tp);
void db_sids(uint8_t bits[8192]);		/* a bit for each service id of the list */

/* settings: small integers by name */
int db_get(const char *name, int def);
void db_set(const char *name, int value);
void db_save_settings(void);
/* a channel kept in the settings by what it is, not by its place in the list */
void db_remember(const char *what, const struct channel *c);	/* NULL: forget */
struct channel *db_recall(const char *what);
void db_utf8_cut(char *s);		/* drops a character cut off at the end */
void db_tick(uint32_t now_ms);			/* saves changed settings a while after the last change */

#endif
