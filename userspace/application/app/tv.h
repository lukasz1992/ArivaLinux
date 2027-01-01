/* tv.h: the channel being watched: tuning, playing, what is on now and next */
#ifndef APPLICATION_TV_H
#define APPLICATION_TV_H

#include "db.h"

extern struct channel *tv_current;	/* NULL: none yet */

void tv_zap(struct channel *c);
void tv_seal(const struct channel *c);	/* c is tuned but not shown; NULL: nothing is sealed */
int tv_is_sealed(const struct channel *c);
void tv_replay(void);			/* the same channel again (another audio track) */
void tv_stop(void);
int tv_logo_turn(void);		/* standby: the guide is done, the tuner stays where the logos are (logo.h) */
void tv_pids(void);		/* the virtual tuner's stream: what is wanted of the channel has changed */
int tv_epg_step(void);		/* standby: gather the guide; 1: done, 2: and it is saved already.  Zapping ends it */
void tv_epg_abort(void);
int tv_held(void);
void tv_hold(int on);		/* 1: stop playing, stay on the channel (timeshift) */			/* nothing is played; the tuner stays */
void tv_standby(void);
void tv_forget(struct channel *c);	/* it is being deleted */
void tv_retune_needed(void);		/* someone else used the tuner (scan, signal screen) */
void tv_tick(uint32_t now_ms);
int tv_no_signal(void);
const struct tp *tv_tuned(void);	/* where the tuner is, once there is a signal; NULL: nowhere */
/* present (0) or following (1) event of a service on the tuned transponder, NULL if not heard yet */
const struct si_event *tv_event(const struct channel *c, int following);
uint32_t tv_event_serial(void);		/* grows when an event arrived */
/* the tracks of a channel: what was chosen on it, else by the preferred languages */
int tv_audio(const struct channel *c);		/* index into es.audio */
int tv_sub(const struct channel *c);		/* 0: off, else 1 + index into es.subs */
void tv_choose_audio(struct channel *c, int i);
void tv_choose_sub(struct channel *c, int i);	/* 0: off */
uint32_t tv_subtitle_serial(void);	/* grows when the DVB subtitle page changes (dvb/sub.h) */
int tv_subtitle_shown(void);

int tv_reserve(void);		/* memory, at start */

/* the whole description of that programme goes to text, once it comes by (text is written until c is NULL) */
void tv_full_text(const struct channel *c, time_t start, char *text, size_t size);
int tv_full_text_got(void);
int tv_ready(const struct channel *c);	/* its PIDs are those sent now (or it is not the one tuned: they are what the list has) */

#endif
