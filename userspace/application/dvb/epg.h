/* epg.h: the programme schedule heard so far: the times in memory, the texts in flash (epg.c) */
#ifndef APPLICATION_EPG_H
#define APPLICATION_EPG_H

#include <stdio.h>
#include "dvb.h"

struct epg_hit { time_t start; uint16_t tsid, sid; };

void epg_reserve(void);		/* its 384 KiB, when the program starts */
int epg_favourite(uint16_t tsid, uint16_t sid);	/* the program's: its guide reaches further */
void epg_put(uint16_t tsid, uint16_t sid, const struct si_event *e, time_t now);
/* the programme that covers "at", else the first after it; 0: none known */
int epg_at(uint16_t tsid, uint16_t sid, time_t at, struct si_event *out);
/* the last one that begins before "start" */
int epg_before(uint16_t tsid, uint16_t sid, time_t start, struct si_event *out);
/* programmes not yet ended whose title or text has the words, the soonest first */
int epg_search(const char *q, time_t now, struct epg_hit *hit, int max);
int ui_has_words(const char *s, const char *words);	/* without regard to case */
/* the files with the texts, NAME.PART: opened once the clock is right.  epg_step(): in every pass, adds one part's when the memory is full and it is quiet;
 * epg_save(): all that waits, now */
void epg_file(const char *name, time_t now);
void epg_forget(const char *name);	/* removes them */
void epg_step(time_t now, int quiet);
int epg_hungry(void);		/* 0: no room for more until that has happened */
void epg_save(time_t now);
uint32_t epg_serial(void);		/* grows when something changed */

#endif
