/* mips_asm.h: the 64-bit multiply-accumulate helpers of the window sums (mp2.c).
   Default: plain C with a 64-bit accumulator.  With -DOPTIMIZE_ASSEMBLER (MIPS32 R1 only: mult, madd, mflo,
   mfhi, no R2 instructions) the accumulator lives in HI/LO.  Both give the same bits.
   All inline assembler is in this file. */
#ifndef TSPLAY_MIPS_ASM_H
#define TSPLAY_MIPS_ASM_H

#include <stdint.h>

#if defined(OPTIMIZE_ASSEMBLER) && defined(__mips__) && !defined(__mips16)

/* acc = a x b (HI:LO) */
static inline void dsp_mac_set(int32_t a, int32_t b)
{
    __asm__ volatile("mult %0,%1" : : "r"(a), "r"(b) : "hi", "lo");
}

/* acc += a x b */
static inline void dsp_mac_add(int32_t a, int32_t b)
{
    __asm__ volatile("madd %0,%1" : : "r"(a), "r"(b) : "hi", "lo");
}

/* (acc >> 25) truncated to 32 bits */
static inline int32_t dsp_mac_shift25(void)
{
    uint32_t lo, hi;
    __asm__ volatile("mflo %0\n\tmfhi %1" : "=r"(lo), "=r"(hi));
    return (int32_t)((hi << 7) | (lo >> 25));
}

#else

static int64_t dsp_acc;                 /* the accumulator (portable C) */

static inline void dsp_mac_set(int32_t a, int32_t b)
{
    dsp_acc = (int64_t)a * b;
}

static inline void dsp_mac_add(int32_t a, int32_t b)
{
    dsp_acc += (int64_t)a * b;
}

static inline int32_t dsp_mac_shift25(void)
{
    return (int32_t)(dsp_acc >> 25);
}

#endif


/* ---- AAC: 64-bit multiply-accumulate chains (aac.c, aac_sbr.c).  Both branches give the same bits: exact
   modulo 2^64, as the C expressions they replace.  The assembler branch keeps the 64-bit value in HI/LO
   ("x" constraint) across the calls of a chain (MIPS32 R1 mult, madd, msub, multu, maddu, mfhi). ---- */
#if defined(OPTIMIZE_ASSEMBLER) && defined(__mips__) && !defined(__mips16)

/* a x b */
static inline int64_t dsp_mul(int32_t a, int32_t b)
{
    int64_t r;
    __asm__("mult %1,%2" : "=x"(r) : "r"(a), "r"(b));
    return r;
}
/* r + a x b */
static inline int64_t dsp_madd(int64_t r, int32_t a, int32_t b)
{
    __asm__("madd %1,%2" : "+x"(r) : "r"(a), "r"(b));
    return r;
}
/* r - a x b */
static inline int64_t dsp_msub(int64_t r, int32_t a, int32_t b)
{
    __asm__("msub %1,%2" : "+x"(r) : "r"(a), "r"(b));
    return r;
}
/* unsigned a x b */
static inline uint64_t dsp_mulu(uint32_t a, uint32_t b)
{
    uint64_t r;
    __asm__("multu %1,%2" : "=x"(r) : "r"(a), "r"(b));
    return r;
}
/* r + a x b, unsigned */
static inline uint64_t dsp_maddu(uint64_t r, uint32_t a, uint32_t b)
{
    __asm__("maddu %1,%2" : "+x"(r) : "r"(a), "r"(b));
    return r;
}
/* the high word of a x b - c x d, i.e. (a b - c d) >> 32 */
static inline int32_t dsp_hi_sub(int32_t a, int32_t b, int32_t c, int32_t d)
{
    int32_t h;
    __asm__("mult %1,%2\n\tmsub %3,%4\n\tmfhi %0" : "=r"(h) : "r"(a), "r"(b), "r"(c), "r"(d) : "hi", "lo");
    return h;
}
/* the high word of a x b + c x d */
static inline int32_t dsp_hi_add(int32_t a, int32_t b, int32_t c, int32_t d)
{
    int32_t h;
    __asm__("mult %1,%2\n\tmadd %3,%4\n\tmfhi %0" : "=r"(h) : "r"(a), "r"(b), "r"(c), "r"(d) : "hi", "lo");
    return h;
}

#else

static inline int64_t dsp_mul(int32_t a, int32_t b) { return (int64_t)a * b; }
static inline int64_t dsp_madd(int64_t r, int32_t a, int32_t b) { return r + (int64_t)a * b; }
static inline int64_t dsp_msub(int64_t r, int32_t a, int32_t b) { return r - (int64_t)a * b; }
static inline uint64_t dsp_mulu(uint32_t a, uint32_t b) { return (uint64_t)a * b; }
static inline uint64_t dsp_maddu(uint64_t r, uint32_t a, uint32_t b) { return r + (uint64_t)a * b; }
static inline int32_t dsp_hi_sub(int32_t a, int32_t b, int32_t c, int32_t d)
{
    return (int32_t)(((int64_t)a * b - (int64_t)c * d) >> 32);
}
static inline int32_t dsp_hi_add(int32_t a, int32_t b, int32_t c, int32_t d)
{
    return (int32_t)(((int64_t)a * b + (int64_t)c * d) >> 32);
}

#endif

/* ---- AC-3 / E-AC-3 (ac3.c): the Q30 rotations and products of the transform.  Both branches give the same
   bits: the assembler's HI/LO words are the C 64-bit sum's halves. ---- */
#if defined(OPTIMIZE_ASSEMBLER) && defined(__mips__) && !defined(__mips16)

/* a x b >> 32 */
static inline int32_t ac3_mulhi(int32_t a, int32_t b)
{
    int32_t h;
    __asm__("mult %1,%2\n\tmfhi %0" : "=r"(h) : "r"(a), "r"(b) : "hi", "lo");
    return h;
}
/* (a x b + c x d) >> 30, truncated to 32 bits */
static inline int32_t ac3_dot30(int32_t a, int32_t b, int32_t c, int32_t d)
{
    uint32_t hi, lo;
    __asm__("mult %2,%3\n\tmadd %4,%5\n\tmfhi %0\n\tmflo %1"
            : "=r"(hi), "=r"(lo) : "r"(a), "r"(b), "r"(c), "r"(d) : "hi", "lo");
    return (int32_t)((hi << 2) | (lo >> 30));
}

#else

static inline int32_t ac3_mulhi(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * b) >> 32);
}
static inline int32_t ac3_dot30(int32_t a, int32_t b, int32_t c, int32_t d)
{
    return (int32_t)(((int64_t)a * b + (int64_t)c * d) >> 30);
}

#endif

#endif
