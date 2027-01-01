#ifndef ALIPLAY_SOURCES_ES_FEED_H
#define ALIPLAY_SOURCES_ES_FEED_H

struct tsrc;

struct es_feed {
	struct tsrc *src;	/* a source that tsrc_es_next() takes */
	int audio;		/* the pipe to the audio thread (the feeder closes it), -1: none */
};

void *es_feeder_main(void *arg);

#endif
