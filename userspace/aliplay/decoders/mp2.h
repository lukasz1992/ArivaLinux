/* mp2.c: an MPEG-1 / MPEG-2 (low sampling frequencies) audio Layer II decoder in integer arithmetic -- the
   sound of DVB broadcasts and of most .ts / .mpg files.  The C3503D's sound engine plays PCM only (or passes
   AC-3 through to HDMI), so MPEG audio is decoded in software, as the original firmware does.

   A frame is decoded whole into interleaved stereo at the stream's own rate (mono: the same on both sides;
   dual channel: one of the two programmes, mp2_dual_second); mp2_resample() brings it to 48 kHz when the
   stream has another rate. */
#ifndef TSPLAY_MP2_H
#define TSPLAY_MP2_H

#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef int32_t s32;


struct mp2_header {
    u32 rate;                   /* samples a second (32000, 44100, 48000; 16000, 22050, 24000) */
    u32 bitrate;                /* kbit/s */
    u32 bytes;                  /* the whole frame's length */
    u32 samples;                /* samples a channel in the frame (1152) */
    int channels;               /* 1, 2 */
    int lsf;                    /* MPEG-2's low sampling frequencies */
    int layer;                  /* 2 */
};

/* the frame header at h (4 bytes): 1 when it is a Layer II header this decoder takes (*hd filled), 0 */
int mp2_header(const u8 *h, struct mp2_header *hd);
/* one whole frame (hd->bytes at frame) into hd->samples stereo frames (2 x 1152 or 2 x 384 values, L R): 0,
   -1 broken */
int mp2_decode(const u8 *frame, const struct mp2_header *hd, s16 *out);
/* dual channel (two programmes in one stream): 0 = the first on both sides (default), 1 = the second */
extern int mp2_dual_second;
/* the synthesis filters' history forgotten (a new stream) */
void mp2_reset(void);
/* n stereo frames (interleaved) at `rate` into 48 kHz (out: room for 2 x (n * 48000 / rate + 2) values, at most
   `max` frames are ever written, any more are dropped): how many frames came out; the fraction carried over from
   call to call */
int mp2_resample(const s16 *in, int n, u32 rate, s16 *out, int max);

#endif
