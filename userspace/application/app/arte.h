/* arte.h: ARTE's free programmes (arte.c); played by web.c, their subtitles by websub.c */
#ifndef APPLICATION_ARTE_H
#define APPLICATION_ARTE_H

#include <stddef.h>

int arte_entries(void);			/* what can be played of the list the choice was made in */
int arte_row(int i);			/* its row in that list, where the series are too */
const char *arte_name(int i);
void arte_request(int i, char *url, size_t n);		/* the request for the address of programme i */
int arte_stream(const char *file, char *url, size_t n);	/* from the reply; 0: found */
void arte_tick(void);					/* a list on its way; from the main loop */

#endif
