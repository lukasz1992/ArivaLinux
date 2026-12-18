/* aac_int.h: what aac.c, aac_sbr.c, aac_ps.c and aac_tab.c share -- the bit reader, the Huffman tables'
   decoder, fixed-point helpers, the SBR interface.  Not part of the API (see aac.h). */
#ifndef TSPLAY_AAC_INT_H
#define TSPLAY_AAC_INT_H

#include <string.h>
#include "aac.h"
#include "mips_asm.h"

typedef int64_t s64;
typedef uint64_t u64;
typedef int8_t s8;

/* ---- bit reader: never reads a byte at or past (end + 7) / 8, bits past end read as 0 ---- */
struct aac_bits {
    const u8 *buf;
    u32 pos, end;               /* in bits */
};

static inline u32 aac_word(const struct aac_bits *b, u32 byte)     /* 4 bytes at byte, big-endian */
{
    u32 lim = (b->end + 7) >> 3;
    if (byte + 4 <= lim)
        return (u32)b->buf[byte] << 24 | (u32)b->buf[byte + 1] << 16 | (u32)b->buf[byte + 2] << 8 | b->buf[byte + 3];
    u32 w = 0;
    for (int i = 0; i < 4; i++)
        w = w << 8 | (byte + i < lim ? b->buf[byte + i] : 0);
    return w;
}

/* the next n bits (1..25) without consuming them */
static inline u32 aac_show(const struct aac_bits *b, int n)
{
    u32 w = aac_word(b, b->pos >> 3) << (b->pos & 7);
    return w >> (32 - n);
}

static inline u32 aac_get(struct aac_bits *b, int n)               /* n 0..25 */
{
    if (!n)
        return 0;
    u32 v = aac_show(b, n);
    b->pos += n;
    return v;
}

static inline u32 aac_get1(struct aac_bits *b)
{
    u32 lim = (b->end + 7) >> 3, byte = b->pos >> 3;
    u32 v = byte < lim ? (b->buf[byte] >> (7 - (b->pos & 7))) & 1 : 0;
    b->pos++;
    return v;
}

static inline u32 aac_get32(struct aac_bits *b, int n)             /* n 0..32 */
{
    if (n > 16) {
        u32 hi = aac_get(b, n - 16);
        return hi << 16 | aac_get(b, 16);
    }
    return aac_get(b, n);
}

static inline int aac_left(const struct aac_bits *b)
{
    return (int)b->end - (int)b->pos;
}

/* Huffman tables (aac_tab.c): entries of a lookup on `root` bits; leaf = length << 10 | symbol, pointer =
   0x8000 | bits << 11 | offset of the next level, 0 = no code.  The symbol, or -1 for a bad code. */
static inline int aac_huff(struct aac_bits *b, const u16 *t, int root)
{
    u32 e = t[aac_show(b, root)];
    while (e & 0x8000) {
        b->pos += root;
        root = (e >> 11) & 15;
        e = t[(e & 0x7ff) + aac_show(b, root)];
    }
    if (!e)
        return -1;
    b->pos += e >> 10;
    return (int)(e & 0x3ff);
}

/* ---- fixed point ---- */
static inline s32 mulh(s32 a, s32 b)        /* (a x b) >> 32 */
{
    return (s32)(((s64)a * b) >> 32);
}
static inline s32 mul31(s32 a, s32 b)       /* (a x b) >> 31, b a Q31 factor */
{
    return (s32)(((s64)a * b) >> 31);
}
static inline s32 mul30(s32 a, s32 b)
{
    return (s32)(((s64)a * b) >> 30);
}
static inline s32 sat32(s64 v)
{
    return v > 0x7fffffff ? 0x7fffffff : v < -0x7fffffff ? -0x7fffffff : (s32)v;
}

#define AAC_COLD __attribute__((cold))      /* set-up and header parsing: optimised for size */

static inline int clz32(u32 v)
{
    return v ? __builtin_clz(v) : 32;
}
u32 aac_isqrt64(u64 v);                     /* floor(sqrt(v)) */
s32 aac_sin(u32 phase);                     /* sin(2 pi phase / 2^32), Q31 */
static inline s32 aac_cos(u32 phase)
{
    return aac_sin(phase + 0x40000000u);
}

/* ---- tables (aac_tab.c) ---- */
#define AAC_HUFF_SF_ROOT 7                  /* the first level's bits of each table (gen_tab.py) */
#define AAC_HUFF_SPEC_ROOT 6
#define AAC_HUFF_SBR_ROOT 5
#define AAC_HUFF_PS_ROOT 4
extern const u16 aac_huff_sf[];
extern const u16 *const aac_huff_spec[11];
extern const u16 *const aac_huff_sbr[10];
extern const u16 *const aac_huff_ps[10];
extern const u16 *const aac_swb_long[13];
extern const u16 *const aac_swb_short[13];
extern const u8 aac_num_swb_long[13], aac_num_swb_short[13], aac_tns_max_long[13], aac_tns_max_short[13];
extern const s32 aac_tns_coef[64];
extern const s32 aac_kbd_long[1024], aac_kbd_short[128], aac_sine_long[1024], aac_sine_short[128];
extern const s8 aac_sbr_offset[96];
extern const s32 aac_qmf_window[640];
extern const s16 aac_sbr_noise[1024];
extern const s32 aac_ps_ha[24 * 8 * 4];          /* PS mixing H11 H12 H21 H22 by [|iid|][icc], Q30 */
extern const s32 aac_ps_f20[8 * 7 * 2];          /* the 8-band hybrid filter's first 7 taps, Q31 */
extern const s32 aac_ps_fract20[30 * 4 * 2];     /* all-pass: Q_fract of 3 links, phi_fract; Q30 */
extern const s8 aac_ps_k_to_i_20[71];

/* the tables the code files used to compute or declare (aac_tab.c) */
extern const u32 aac_rates[16];
extern const u8 aac_lay_sce[8][2], aac_lay_cpe[8][3];
extern const u8 aac_ps_pairs[18];
extern const s32 aac_qsin[513];                  /* sin(2 pi i / 2048), Q31 */
extern const s32 aac_pow43[257];                 /* i^(4/3), Q17 */
extern const u32 aac_c2pow[25];                  /* 2^(2^-i), Q30 */
extern const s32 aac_tw32[16][2];                /* e^(-2 pi i k / 32), Q31 */
extern const s32 aac_ana_tw[32][2];              /* e^(i pi m / 32) */
extern const s32 aac_ana_post[32][2][2];
extern const s32 aac_dct_pre[32][2];
extern const s32 aac_dct_post[32][2];
extern const u8 aac_rev5[32];

/* ---- the QMF domain (aac_sbr.c / aac_ps.c) ---- */
/* the core's output: per channel 1024 samples, S16 x 256 */
#define AAC_TIME_SHIFT 8

/* scratch shared by the core (spectra) and SBR (X_low and friends), aac.c */
#define AAC_SCRATCH_WORDS 5120              /* words 3072.. hold the core's mix, SBR's input: SBR stays < 4096 */
extern s32 aac_scratch[AAC_SCRATCH_WORDS];

/* aac_sbr.c: SBR state in units: unit 0 is the primary element (mono, stereo, PS); a multichannel layout has
   one unit per SBR element (SCE or CPE), at most AAC_SBR_UNITS of them, each with its own header and its
   channel states (the nch states from pool position base on, AAC_SBR_CH in all).  The functions below work
   on the selected unit. */
#define AAC_SBR_UNITS 3
#define AAC_SBR_CH 5                        /* channel states: 5.1 = SCE + CPE + CPE */
extern int aac_sbr_ps_used;                 /* a PS extension was seen: mono SBR comes out as stereo */
void aac_sbr_reset(int ch);
/* the unit the next parse / apply / passthrough works on: its header, and its nch channel states at pool
   position base (unit 0 of a stereo / mono / PS stream: 2 at 0) */
void aac_sbr_select(int unit, int nch, int base);
/* the SBR extension payload of FIL (cnt bytes including the 4 extension type bits, b just after them)
   of the primary element of nch channels; b is not moved */
int aac_sbr_parse(struct aac_bits *b, int cnt, int crc, int nch, u32 core_rate, int ps_allowed);
/* the frame's SBR (nch 1: l only, 2: l and r, 1024 samples S16 x 256 each) into out, 2048 stereo frames;
   gain: Q30 output gain */
void aac_sbr_apply(int nch, s32 *l, s32 *r, s16 *out, s32 gain);
/* one SBR element of a multichannel layout: as aac_sbr_apply with unit gain and no PS, out = the element's
   2048 stereo frames of S16 (unscaled) */
void aac_sbr_apply_unit(int nch, s32 *l, s32 *r, s16 *out);
void aac_sbr_passthrough(void);             /* no SBR data for this frame: S16 x 2 by the filterbank alone */

/* mono SBR with PS leaves the second channel's state free but for its synthesis buffer: aac_ps.c keeps its
   processing state there (AAC_SBR_SPARE bytes) */
#define AAC_SBR_SPARE 7360
extern void *const aac_sbr_spare;          /* unit 0's channel 1 state */

/* aac_ps.c: parametric stereo on the QMF slots of mono SBR */
int aac_ps_parse(struct aac_bits *b, int bits);     /* the bits it took */
void aac_ps_reset(void);                            /* all of it */
void aac_ps_clear(void);                            /* the processing state (PS starts in the spare) */
int aac_ps_frame(int top);                          /* before slot 0; top: the SBR's top band; 0: no PS */
/* QMF slot n of the mono signal x[64][2] into l and r; xlow: SBR's X_low (row n + 2 = slot n) for
   the hybrid filters' look-ahead */
void aac_ps_slot(int n, s32 (*x)[2], const s32 (*xlow)[32][2], s32 (*l)[2], s32 (*r)[2]);

#endif
