/* audio_dec.h: the audio decoders' state for the one active source.  audio_dec_open() allocates the union of
   all the decoders' state (audio_state.h) on the heap and points the decoders at it; audio_dec_close() frees it.
   The decoders are not usable outside open/close. */
#ifndef TSPLAY_AUDIO_DEC_H
#define TSPLAY_AUDIO_DEC_H

/* 0, or -1 when there is no memory */
int audio_dec_open(void);
void audio_dec_close(void);

#endif
