#ifndef ALIPLAY_CORE_AUDIO_H
#define ALIPLAY_CORE_AUDIO_H

#include <stdint.h>

struct audio {
	int dmx;
	int type;		/* stream_type */
	int sync;
	int reserve;		/* live from the network: ms of sound to have before it starts, and again after it ran dry */
	int live;		/* from a tuner: kept at the broadcaster's pace (pace.h) */
	char lang[4];		/* ISO 639 language from the PMT, "" unknown (for "event info audio") */
};

void *audio_main(void *arg);

#endif
