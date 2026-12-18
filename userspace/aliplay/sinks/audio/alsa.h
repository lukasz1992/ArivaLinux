#ifndef ALIPLAY_SINKS_AUDIO_ALSA_H
#define ALIPLAY_SINKS_AUDIO_ALSA_H

#include <stdint.h>

#include <sound/asound.h>
int pcm_open(int dev, unsigned int period);
void pcm_write(int fd, const int16_t *lr, unsigned int frames);
int64_t pcm_delay(int fd);
/* a mixer control of card 0 by name ("PCM Playback Switch", "PCM Playback Volume"): read into *v / write v; 0 ok, -1 errno */
int mixer_get(const char *name, long *v);
int mixer_set(const char *name, long v);

#endif
