/* websub.h: the subtitles of an internet stream (websub.c) */
#ifndef APPLICATION_WEBSUB_H
#define APPLICATION_WEBSUB_H

void websub_start(const char *master);	/* the stream's HLS master playlist: the subtitles it has on by default */
void websub_stop(void);
/* from the main loop; the words for this moment of the stream, "" for none, lines apart by '\n' */
const char *websub_text(int pos_ms);

void utf8_compose(char *s);

#endif
