/* ac3.h: an AC-3 (ATSC A/52, Dolby Digital) and E-AC-3 (A/52 Annex E, Dolby Digital Plus) audio decoder in
   integer arithmetic -- the sound of ATSC broadcasts and of many DVB ones (the C3503D's sound engine only
   plays PCM or passes AC-3 through to HDMI: the player decodes it in software, as it does MPEG Layer II with
   mp2.c).

   A sync frame (AC-3: 6 blocks of 256 samples; E-AC-3: 1, 2, 3 or 6 blocks) is decoded whole and mixed
   down to stereo (Lo/Ro, A/52 section 7.8, levels normalised as liba52's A52_STEREO | A52_ADJUST_LEVEL: no
   clipping on full-scale input) at the stream's own rate.  The LFE channel is parsed and dropped.

   E-AC-3: the frames of independent substream 0 are decoded (AHT, spectral extension, standard coupling;
   enhanced coupling is refused as a broken frame, transient pre-noise processing is not applied).  The
   other frames -- dependent substreams (7.1 extensions) and further programmes -- are recognised by
   ac3_header() (their bytes to skip them) and ac3_decode() leaves them alone (1).  E-AC-3 is never a
   valid IEC 61937 AC-3 burst: pass through only frames with eac3 == 0. */
#ifndef TSPLAY_AC3_H
#define TSPLAY_AC3_H

#include <stddef.h>
#include <stdint.h>

/* the same plain typedefs as mp2.h (identical redefinitions are legal C11; skipped when mp2.h came first) */
#if !defined(TSPLAY_MP2_H) && !defined(TSPLAY_INT_TYPES)
#define TSPLAY_INT_TYPES
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef int32_t s32;
#endif

struct ac3_header {
    u32 rate;                   /* samples a second (48000, 44100, 32000; E-AC-3 also 24000, 22050, 16000) */
    u32 bitrate;                /* kbit/s */
    u32 bytes;                  /* the whole frame's length (E-AC-3: up to 4096) */
    u32 samples;                /* samples a channel in the frame: AC-3 1536, E-AC-3 256 x blocks (256..1536) */
    int channels;               /* the coded channels (acmod's) + the LFE */
    int eac3;                   /* 1: E-AC-3 (bsid 11..16) */
    int substream;              /* E-AC-3 substreamid (0..7), AC-3 0 */
    int dependent;              /* E-AC-3 dependent substream (strmtyp 1): channels for the independent one */
};

/* the sync frame header at h (avail bytes there, 8 needed): 1 when it is a frame this decoder knows (AC-3
   bsid <= 8, E-AC-3 bsid 11..16; *hd filled), 0.  A frame with eac3 && (dependent || substream) is not
   decoded: skip its bytes, and count no samples for it. */
int ac3_header(const u8 *h, size_t avail, struct ac3_header *hd);
/* one whole frame (hd->bytes at frame) into hd->samples stereo samples (2 x hd->samples values, L R
   interleaved, at hd->rate): 0; -1 broken (CRC, syntax, enhanced coupling; the output is then silence);
   1 an E-AC-3 frame not decoded (a dependent or another substream: nothing written) */
int ac3_decode(const u8 *frame, const struct ac3_header *hd, s16 *lr);
/* the overlap/delay state forgotten (a new stream) */
void ac3_reset(void);

#endif
