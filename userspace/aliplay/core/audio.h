#ifndef ALIPLAY_CORE_AUDIO_H
#define ALIPLAY_CORE_AUDIO_H

#include <stdint.h>

struct audio {
	int dmx;
	int type;		/* stream_type */
	int sync;
	char lang[4];		/* ISO 639 language from the PMT, "" unknown (for "event info audio") */
};

void *audio_main(void *arg);

#endif
