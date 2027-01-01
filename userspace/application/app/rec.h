/* rec.h: recording (pvrd) and timers.  One recording at a time; while it runs the tuner stays on its transponder. */
#ifndef APPLICATION_REC_H
#define APPLICATION_REC_H

#include <stddef.h>
#include <time.h>
#include "db.h"

#define TIMERS 32

enum { TM_ONCE, TM_DAILY, TM_WEEKLY, TM_WORKDAYS };
enum { TM_RECORD, TM_SWITCH };

struct timer {
	uint8_t sat, repeat, action;
	uint16_t onid, tsid, sid;
	time_t start, end;	/* with the spare minutes */
	uint8_t before, after;	/* of them: before the programme and after it */
	char title[64];
	uint8_t told;		/* that it cannot start: said once */
	uint8_t warned;		/* the viewer was told a minute before */
};

extern struct timer timers[TIMERS];
extern int ntimers;

void rec_load(void);				/* timers, and a recording left running by the last run */
/* NULL: asked for; else the language key of why not.  until 0: until stopped; spare: the seconds of it after the
 * programme, given up when a timer is due */
const char *rec_start(struct channel *c, time_t until, int spare, const char *title);
void rec_stop(void);
const char *rec_new_file(char *file, size_t size, const char *channel, const char *title);
int rec_active(void);
struct channel *rec_channel(void);
const char *rec_file_path(void);		/* the file being recorded; "": none, or not known */
int rec_blocks(const struct channel *c);	/* watching it would take the tuner from the recording */

struct channel *timer_channel(const struct timer *t);
const char *timer_add(const struct timer *t);	/* NULL, or why not; kept sorted by start */
const char *timer_change(int old, const struct timer *t);	/* the same, in the place of timers[old] */
void timer_skip(const struct timer *t);
struct timer *timer_soon(int seconds);	/* one that is due by then and not "warned"; or NULL */
int timer_find(const struct timer *t);	/* its place in timers[], or -1 */
int timer_drop(int i);			/* -1: not written, it is still there */
int timers_lost(void);			/* how many are for channels that are not in the list */
void timers_drop_lost(void);
void timers_follow(const struct channel *gone, const struct channel *to);	/* gone was a copy of it */
time_t timer_shift_days(time_t t, int days);	/* the same time of the clock */

/* Timeshift: the channel watched is written to a hidden file of the recordings' disk, which is played when the viewer
 * pauses or goes back.  It is not a recording: it gives way to one, and to whatever takes the tuner */
const char *shift_start(struct channel *c);	/* NULL, or why not */
int shift_running(void);			/* being written (or being ended) */
uint32_t shift_length(void);			/* ms written so far */
void shift_stop(void);				/* end the writing; the file is complete when shift_running() is 0 */
void shift_abort(void);				/* being written: end it, the file goes */
void shift_delete(void);			/* the file goes, written or not */
const char *shift_path(void);

/* what happened since the last call (a language key, or a text of the daemon); NULL: nothing */
const char *rec_tick(void (*zap)(struct channel *c, int record));

#endif
