/* audio_dec.c: the one block of audio decoder state, heap-allocated per source (see audio_dec.h).  Only one of
   MPEG audio, AC-3 / E-AC-3 and AAC is active for a source, so the decoders share the memory as a union. */
#include <stdlib.h>
#include "audio_dec.h"
#include "audio_state.h"
#include "pages.h"

union audio_dec_state {
    struct mp2_state mp2;
    struct mp3_state mp3;
    struct ac3_state ac3;
    struct aac_state aac;
};

static union audio_dec_state *state;

int audio_dec_open(void)
{
    if (state)
        return 0;
    state = pages_alloc(sizeof(*state));	/* (some 115 KiB, zeroed: core/pool.c) */
    if (!state)
        return -1;
    mp2_attach(&state->mp2);
    mp3_attach(&state->mp3);
    ac3_attach(&state->ac3);
    aac_attach(&state->aac);
    return 0;
}

void audio_dec_close(void)
{
    pages_free(state, sizeof(*state));
    state = NULL;
}
