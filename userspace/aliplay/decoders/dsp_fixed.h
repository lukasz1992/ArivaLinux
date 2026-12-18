/* dsp_fixed.h: the fixed-point helpers of the audio decoders (mp2, ac3, aac, aac_sbr, aac_ps), one copy each.
   Plain C: GCC 16 emits mult/madd/msub/mfhi/mflo from these at -O2.  (The MIPS inline assembler variants that were
   here behind OPTIMIZE_ASSEMBLER compiled to the same instructions - mp2 83 madd either way, ac3/aac/aac_sbr within
   3 - and were removed on 2026-12-16.)  Same names and bits in every decoder. */
#ifndef ALIPLAY_DSP_FIXED_H
#define ALIPLAY_DSP_FIXED_H

#include <stdint.h>

/* 64-bit multiply-accumulate chains (mp2 window sums, aac, aac_sbr), exact modulo 2^64: the caller keeps the sum
   in a local; GCC holds it in HI/LO (mult, madd, msub) */
static inline int64_t dsp_mul(int32_t a, int32_t b) { return (int64_t)a * b; }
static inline int64_t dsp_madd(int64_t r, int32_t a, int32_t b) { return r + (int64_t)a * b; }
static inline int64_t dsp_msub(int64_t r, int32_t a, int32_t b) { return r - (int64_t)a * b; }
static inline uint64_t dsp_mulu(uint32_t a, uint32_t b) { return (uint64_t)a * b; }
static inline uint64_t dsp_maddu(uint64_t r, uint32_t a, uint32_t b) { return r + (uint64_t)a * b; }

static inline int32_t dsp_hi_sub(int32_t a, int32_t b, int32_t c, int32_t d)	/* (a b - c d) >> 32 */
{
    return (int32_t)(((int64_t)a * b - (int64_t)c * d) >> 32);
}

static inline int32_t dsp_hi_add(int32_t a, int32_t b, int32_t c, int32_t d)	/* (a b + c d) >> 32 */
{
    return (int32_t)(((int64_t)a * b + (int64_t)c * d) >> 32);
}

/* the Q30 dot product of the AC-3 transform: (a b + c d) >> 30, truncated to 32 bits */
static inline int32_t ac3_dot30(int32_t a, int32_t b, int32_t c, int32_t d)
{
    return (int32_t)(((int64_t)a * b + (int64_t)c * d) >> 30);
}

static inline int32_t dsp_mulh(int32_t a, int32_t b)     /* (a x b) >> 32 */
{
    return (int32_t)(((int64_t)a * b) >> 32);
}

static inline int32_t dsp_mul31(int32_t a, int32_t b)    /* (a x b) >> 31, b a Q31 factor */
{
    return (int32_t)(((int64_t)a * b) >> 31);
}

static inline int32_t dsp_mul30(int32_t a, int32_t b)    /* (a x b) >> 30, b a Q30 factor */
{
    return (int32_t)(((int64_t)a * b) >> 30);
}

static inline int32_t dsp_mulsh(int32_t a, int32_t b, int sh)   /* (a x b) >> sh, truncated to 32 bits; sh constant */
{
    return (int32_t)(((int64_t)a * b) >> sh);
}

static inline int32_t dsp_sat32(int64_t v)               /* to +-(2^31 - 1) */
{
    return v > 0x7fffffff ? 0x7fffffff : v < -0x7fffffff ? -0x7fffffff : (int32_t)v;
}

static inline int16_t dsp_sat16(int32_t v)               /* to the S16 range */
{
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

static inline int32_t dsp_clip30(int64_t v)              /* to +-(2^30 - 1) */
{
    return v > 0x3fffffff ? 0x3fffffff : v < -0x3fffffff ? -0x3fffffff : (int32_t)v;
}

static inline int32_t dsp_rshift_round(int32_t v, int sh) /* v >> sh rounded (sh > 0); v << -sh for sh <= 0 */
{
    if (sh > 0)
        return (int32_t)(((int64_t)v + ((int64_t)1 << (sh - 1))) >> sh);
    return (int32_t)((uint32_t)v << -sh);
}

static inline int dsp_clz32(uint32_t v)                  /* 32 for v = 0 */
{
    return v ? __builtin_clz(v) : 32;
}

static inline int dsp_clz64(uint64_t v)                  /* 64-bit count of leading zeros, 64 for v = 0 */
{
    return (uint32_t)(v >> 32) ? dsp_clz32((uint32_t)(v >> 32)) : 32 + dsp_clz32((uint32_t)v);
}

#endif
