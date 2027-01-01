/* tvp.h: TVP VOD (tvp.c): the free films, series and live channels of vod.tvp.pl; played by web.c */
#ifndef APPLICATION_TVP_H
#define APPLICATION_TVP_H

#include <stddef.h>

/* what can be played of the list the choice was made in: for channel up and down */
int tvp_entries(void);
int tvp_row(int i);		/* the row of its list */
const char *tvp_name(int i);
/* the request for the address of stream i; returns 1: a live channel */
int tvp_request(int i, char *url, size_t n);
int tvp_stream(const char *file, char *url, size_t n);	/* from the reply; 0: found, -1: none, or protected (DRM) */
void tvp_tick(void);					/* a list on its way; from the main loop */

#endif
