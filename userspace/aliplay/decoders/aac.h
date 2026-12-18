/* aac.h: an MPEG-4 AAC audio decoder in integer arithmetic -- AAC-LC, HE-AAC (SBR) and HE-AAC v2 (baseline
   parametric stereo), in ADTS or LOAS/LATM framing: the sound of DVB-T2 / ISDB / most HD broadcasts (the
   C3503D's sound engine only plays PCM, so the player decodes it in software as it does mp2.c and ac3.c).

   A frame is decoded whole into interleaved stereo at the stream's output rate (SBR: twice the core rate).
   Mono comes out on both sides, dual mono (two front SCEs) as the first channel on both sides, 5.1 is mixed
   down to Lo/Ro (L + -3 dB C + -3 dB Ls, over 1 + 2 x 0.707 as ac3.c does; the LFE is dropped).

   The rate and the frame length can only be known for sure once a frame has been decoded (HE-AAC is usually
   signalled implicitly: the SBR data just shows up in the frames), so aac_decode() updates *hd: take
   hd->rate and hd->samples after it.  aac_sync() guesses (from what the previous frames showed; a first
   ADTS frame at <= 24 kHz is taken for HE-AAC).  Not reentrant: one stream at a time. */
#ifndef TSPLAY_AAC_H
#define TSPLAY_AAC_H

#include <stddef.h>
#include <stdint.h>

/* the same plain typedefs as mp2.h / ac3.h */
#if !defined(TSPLAY_MP2_H) && !defined(TSPLAY_INT_TYPES)
#define TSPLAY_INT_TYPES
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef int32_t s32;
#endif

/* the most stereo frames one aac_decode() can produce: 2048 a raw data block (SBR), up to 4 blocks in one
   ADTS frame (broadcasts have 1) */
#define AAC_MAX_SAMPLES 8192

struct aac_header {
    u32 rate;                   /* output samples a second (SBR: twice the core rate) */
    u32 bytes;                  /* this frame's whole length (ADTS header, or the 3-byte LOAS header, on) */
    u32 samples;                /* output frames a channel in this frame: 1024 (LC) or 2048 (SBR), x blocks */
    int channels;               /* coded channels (PS: 2) */
    int latm;                   /* LOAS/LATM (1) or ADTS (0) */
};

/* ADTS (latm = 0: sync 0xFFF) or LOAS AudioMuxElement (latm = 1: sync 0x2B7) at p, avail bytes there (7 / 3
   needed): 1 = a frame starts here and hd->bytes is its full length (avail may be shorter: wait for more),
   0 = no frame here */
int aac_sync(const u8 *p, size_t avail, int latm, struct aac_header *hd);
/* one whole frame (hd->bytes at frame, as aac_sync() found it) into hd->samples stereo S16 frames (L R
   interleaved, room for AAC_MAX_SAMPLES): 0 = decoded, 1 = no output (LATM before its StreamMuxConfig),
   -1 = broken (the output is then hd->samples frames of silence).  hd->rate, samples, channels are set
   from what the frame really was. */
int aac_decode(const u8 *frame, struct aac_header *hd, s16 *lr);
/* all state forgotten (a new stream) */
void aac_reset(void);
/* what the frames decoded so far were (for reporting only): 0 AAC LC, 1 HE-AAC (SBR), 2 HE-AAC v2 (SBR + PS) */
int aac_profile(void);

#endif
