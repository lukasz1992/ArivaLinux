/* mp3.h: an MPEG-1 / MPEG-2 / MPEG-2.5 Audio Layer III (MP3) decoder in integer arithmetic (mp3.c): no float,
   no double.  The frame is decoded whole into interleaved stereo s16 (mono: the same sample on both sides).  The
   bit reservoir and the synthesis history run from frame to frame: mp3_reset() when the stream changes. */
#ifndef TSPLAY_MP3_H
#define TSPLAY_MP3_H

#include "mp2.h"

struct mp3_header {
    u32 rate;                   /* samples a second */
    u32 bitrate;                /* kbit/s */
    u32 bytes;                  /* the whole frame's length */
    u32 samples;                /* samples a channel in the frame (1152 for MPEG-1, 576 for MPEG-2 and 2.5) */
    int channels;               /* 1, 2 */
    int version;                /* 1 = MPEG-1, 2 = MPEG-2 (LSF), 25 = MPEG-2.5 */
    int padding_unused;         /* the padding bit (informative: the frame's length already includes it) */
};

/* 1 if h (4 bytes) is a valid LAYER III frame header (sync, version != reserved, layer III, bitrate index not 0/15,
   sample-rate index != 3); fills *hd. bytes = whole frame length, samples = samples per channel (1152 for MPEG-1,
   576 for MPEG-2/2.5), channels 1 or 2. Free-format (bitrate index 0) is not supported -> return 0. */
int mp3_header(const u8 *h, struct mp3_header *hd);
/* decode one whole frame (hd->bytes at frame) into hd->samples stereo frames: interleaved s16 L R (mono: same sample
   on both). returns 0, or -1 if broken (then the output is silence and the bit reservoir is reset). The bit
   reservoir (main_data_begin) is kept between calls, so frames must be given in order. */
int mp3_decode(const u8 *frame, const struct mp3_header *hd, s16 *out);
/* forget the reservoir, overlap and synthesis history (new stream / after a seek) */
void mp3_reset(void);

#endif
