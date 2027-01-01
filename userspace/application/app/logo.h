/* logo.h: the channels' logos: /usr/share/logos/<tsid>_<sid>.lg, which a thread of this (../logo/)
 * reads from the satellite */
#ifndef APPLICATION_LOGO_H
#define APPLICATION_LOGO_H

#include "db.h"
#include "../gfx/gfx.h"

#define LOGO_W		160
#define LOGO_H		120
#define LOGO_SMALL_W	80
#define LOGO_SMALL_H	60

void logo_reserve(void);	/* memory, at start */
void logo_open(void);		/* the colours, before the screens take theirs; and which logos there are */
int logo_any(void);		/* some, and they are to be shown */
int logo_count(void);
int logo_fetching(void);	/* 0: nothing is missing, 1: when the tuner is there, 2: now */
int logo_has(const struct channel *c);
/* over what is there; 0: nothing drawn, there is none (of that size) */
int logo_draw(struct gfx_surf *s, const struct channel *c, int x, int y, int small);
int logo_draw_large(struct gfx_surf *s, const struct channel *c, int x, int y, uint32_t behind);	/* behind: RGB */

/* they are sent on one transponder only, a round takes 11 minutes: read at night in standby, after the guide
 * (tv_epg_step), or when asked for in the menu while the tuner is there; never during a recording */
void logo_now(void);
int logo_night(const struct tp *tp);	/* it is night, some are missing and they are sent there */
void logo_wanted(void);				/* a FastScan is through: look again */
int logo_pids(const struct tp *tp, uint16_t *pid);	/* what is to be in the stream for them: 0 or 2 PIDs */
void logo_tick(uint32_t now);

#endif
