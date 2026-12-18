/* ac3.c: AC-3 (ATSC A/52) and E-AC-3 (A/52 Annex E, ETSI TS 102 366) decoding, integers only.  Per audio
   block: the exponents (D15/D25/D45, reuse), the parametric bit allocation (section 7.2, delta bit
   allocation included), the mantissas (grouped 3/5/11 levels, dither for the unallocated ones; E-AC-3's
   AHT: vector and gain adaptive quantisation, a 6-point inverse DCT across the blocks), coupling (phase
   flags in 2/0), rematrixing, spectral extension (E-AC-3), then the channels mixed down to Lo/Ro in the
   frequency domain (one inverse transform an output channel and block length) and the IMDCT (512 or
   2 x 256, through an N/4-point complex FFT) with the KBD window and overlap-add.

   E-AC-3: independent substream 0 only (dependent substreams and the other programmes are left to the
   caller to skip, ac3_decode() says 1); enhanced coupling refused (-1, not met in DVB-T broadcasts);
   transient pre-noise processing parsed and not applied.

   Number formats: mantissas Q30, gains Q24, transform coefficients Q22 (1.0 = full scale), normalised by a
   block-floating shift before the FFT (max |x| < 2^23: no overflow inside a 128-point FFT), the output
   accumulated in S16 x 256.  The level matches liba52 with A52_STEREO | A52_ADJUST_LEVEL, level 1 (its
   float 1.0 = 32768 here).

   The pieces E-AC-3 (Annex E) shares are kept separate: exponents(), bit_alloc(), mantissa(), the
   coupling gains, imdct_half()/synth(), mix_gains().  See ac3.h. */
#include <string.h>
#include "ac3.h"
#include "mips_asm.h"

typedef int8_t s8;
typedef int64_t s64;
typedef uint64_t u64;

/* the bitstream's dynamic range words (dynrng, "line" mode as liba52's default) applied; 0: off */
#ifndef AC3_DYNRNG
#define AC3_DYNRNG 1
#endif
static int use_dynrng = AC3_DYNRNG;
static int check_crc = 1;           /* frames with a bad crc1/crc2 refused (a test may turn it off) */
static int use_dither = 1;          /* the noise for unallocated mantissas and spectral extension (tests: 0) */

#include "ac3_tab.h"

/* ---- state ---- */

#define CPL 5                   /* the coupling channel's slot */
#define LFE 6
#define MAXBYTES 4096           /* E-AC-3's largest (AC-3: 3840, 640 kbit/s at 32 kHz) */

struct chan {
    u8 exp[256];
    u8 bap[256];
    s8 dba[50];                 /* delta bit allocation by band, 6 dB steps (x128 in the mask) */
    int end;                    /* endmant; the coupling channel: cplendmant */
    int fsnr, fgain;            /* fsnroffst, fgaincod */
    int expok;                  /* exponents seen in this frame */
};

static struct {
    int inited;
    int fscod, acmod, nfch, lfeon, mono;
    int mixkey;                 /* acmod, cmixlev, surmixlev the gains below are for */
    s32 mix[5];                 /* mix gain by channel, Q24 */
    u8 dest[5];                 /* where a channel goes: 1 left, 2 right */
    s32 dyn;                    /* dynrng gain, Q24 */
    int sdecay, fdecay, sgain, dbknee, floor, csnr;
    int cplinu, phsinu, cplbegf, cplstrt, ncplbnd, coordok;
    u8 incpl[5];
    u16 cplbnd_end[18];         /* the bin after each coupling band */
    u8 cm[5][18], ce[5][18];    /* coupling coordinates: mantissa /32, exponent */
    u8 phs[18];
    int cplfleak, cplsleak;
    u8 remat[4];
    u8 blksw[5], dith[5];
    struct chan ch[7];
    u16 lfsr;
    u32 rnd;                    /* the spectral extension's noise */
    s32 delay[2][256];          /* the second half of the last windowed blocks, S16 x 256 */
    u8 cplbndstrc[19];          /* by coupling sub-band (absolute): merged with the previous */
    /* E-AC-3: the frame (audfrm) */
    int eac3, nblk, strmtyp, snrstr, blkswe, dithflage, bamode, fgaine, dbaflde, skipflde;
    u8 cplstre[6], cplinub[6];
    u16 expstr[7];              /* by channel slot: block b's strategy in bits 2b, 2b + 1 */
    u8 aht;                     /* the channel slots coded with AHT */
    u8 firstspx, firstcpl, firstleak;
    s8 spxatt[5];
    u32 ahtpos[7];              /* where a slot's AHT mantissas are (block 0) */
    /* E-AC-3: spectral extension */
    int spxinu, spxbegf, spxbegsub, spxstrt, spxbeg, spxend, nspxbnd;
    u8 inspx[5];
    u8 spxbndstrc[18], spxbndsz[17];
    s32 spxsb[5][17], spxnb[5][17];     /* signal, noise blend x coordinate (Q25 x 4 x mantissa) */
    u8 spxsh[5][17];                    /* and their exponents */
} st;

static u8 buf[MAXBYTES + 8];
static s32 chc[5][256];         /* a block's coefficients by channel, Q22 x the channel's gain */
static s32 bucket[2][2][256];   /* [block length][output] the downmixed coefficients, Q22 */
static s32 ahtm[256];           /* AHT: a slot's mantissas for the block, Q28 */
static u8 gaqg[260];            /* AHT: the gain adaptive quantisation's gains (log2) */
static s32 zbuf[256];           /* the FFT's complex points */
static s32 half_out[256];       /* the inverse transform's half block */

/* tables made at first use */
static u16 crctab[256];
static u16 ditherlut[256];
static u8 rev7[128];
static u8 bin_band[256];
static u16 band_start[51];

static void init(void)
{
    int i, j, b;

    for (i = 0; i < 256; i++) {
        u32 c = (u32)i << 8, d = (u32)i << 8;

        for (j = 0; j < 8; j++) {
            c = (c << 1) ^ (c & 0x8000 ? 0x8005 : 0);       /* CRC-16, x^16 + x^15 + x^2 + 1 */
            d = (d << 1) ^ (d & 0x8000 ? 0xa011 : 0);       /* liba52's dither LFSR, 8 steps */
        }
        crctab[i] = (u16)c;
        ditherlut[i] = (u16)d;
    }
    for (i = 0; i < 128; i++) {
        for (b = 0, j = 0; j < 7; j++)
            b |= ((i >> j) & 1) << (6 - j);
        rev7[i] = (u8)b;
    }
    /* the 50 bit allocation bands: 28 of one bin from 0, then widths 3, 6, 12, 24 (Table 7.13) */
    for (b = 0, i = 0; b < 50; b++) {
        band_start[b] = (u16)i;
        i += b < 28 ? 1 : b < 35 ? 3 : b < 41 ? 6 : b < 45 ? 12 : 24;
    }
    band_start[50] = (u16)i;                                /* 253 */
    for (b = 0, i = 0; i < 256; i++) {
        if (b < 49 && i >= band_start[b + 1])
            b++;
        bin_band[i] = (u8)b;
    }
    st.inited = 1;
}

void ac3_reset(void)
{
    if (!st.inited)
        init();
    memset(st.delay, 0, sizeof(st.delay));
    st.lfsr = 1;
    st.rnd = 1;
    st.mixkey = -1;
}

/* ---- bitstream ---- */

static struct {
    const u8 *p;
    u32 pos, end;
    int err;
} bs;

/* n (1..24) bits; past the end: zeros and bs.err (inline for the mantissas, a call elsewhere) */
static inline u32 getbits(int n)
{
    u32 pos = bs.pos, v;
    const u8 *q;

    if (pos + (u32)n > bs.end) {
        bs.err = 1;
        bs.pos = bs.end;
        return 0;
    }
    q = bs.p + (pos >> 3);
    v = (u32)q[0] << 24 | (u32)q[1] << 16 | (u32)q[2] << 8 | q[3];
    bs.pos = pos + (u32)n;
    return (v << (pos & 7)) >> (32 - n);
}

static __attribute__((noinline)) u32 get(int n)
{
    return getbits(n);
}

static u32 crc16(const u8 *p, size_t n)
{
    u32 c = 0;

    while (n--)
        c = ((c << 8) ^ crctab[((c >> 8) ^ *p++) & 0xff]) & 0xffff;
    return c;
}

/* a * b >> 32, and (a b + c d) >> 30 truncated: mips_asm.h (HI/LO with OPTIMIZE_ASSEMBLER) */

/* (a b + c d) / 2^30 for |a|, |c| < 2^29: the operands are doubled twice first, so the high word of the 64-bit
   sum is the result (one mult, madd, mfhi); the imdct's data stays in that range (synth()) */
static inline s32 rot30(s32 a, s32 b, s32 c, s32 d)
{
    return dsp_hi_add((s32)((u32)a << 2), b, (s32)((u32)c << 2), d);
}

/* a mantissa (Q30) x a gain (Q24) / 2^e, rounded: a coefficient, Q22 (truncating would leave a bias that
   the transform gathers into a click mid-block) */
static inline s32 coef(s32 m, s32 g, int e)
{
    s32 v = dsp_hi_add(m, g, 0x40000000, 2);             /* (m g + 2^31) >> 32 */

    return (v + ((1 << e) >> 1)) >> e;
}

/* the same for an AHT mantissa, Q28 (the inverse DCT's output reaches 3) */
static inline s32 coef28(s32 m, s32 g, int e)
{
    s32 v = ac3_dot30(m, g, 0x20000000, 1);

    return (v + ((1 << e) >> 1)) >> e;
}

/* ---- header ---- */

int ac3_header(const u8 *h, size_t avail, struct ac3_header *hd)
{
    unsigned int fscod, code, acmod, n, kbps, bsid;

    if (avail < 8 || h[0] != 0x0B || h[1] != 0x77)
        return 0;
    bsid = h[5] >> 3;
    if (bsid > 10) {                                        /* E-AC-3 (E.1.2.1, E.1.2.2) */
        unsigned int strmtyp = h[2] >> 6, blocks = 6;

        if (bsid > 16 || strmtyp == 3)
            return 0;
        fscod = h[4] >> 6;
        n = (h[4] >> 4) & 3;                                /* numblkscod, or fscod2 */
        if (fscod == 3) {
            if (n == 3)
                return 0;
            hd->rate = n == 0 ? 24000 : n == 1 ? 22050 : 16000;
        } else {
            hd->rate = fscod == 0 ? 48000 : fscod == 1 ? 44100 : 32000;
            blocks = n == 3 ? 6 : n + 1;
        }
        hd->bytes = (((u32)(h[2] & 7) << 8 | h[3]) + 1) * 2;
        hd->samples = 256 * blocks;
        hd->bitrate = hd->bytes * hd->rate / (32000 * blocks);
        acmod = (h[4] >> 1) & 7;
        hd->channels = nfchans_tab[acmod] + (h[4] & 1);
        hd->eac3 = 1;
        hd->substream = (h[2] >> 3) & 7;
        hd->dependent = strmtyp == 1;
        return 1;
    }
    fscod = h[4] >> 6;
    code = h[4] & 63;
    if (fscod == 3 || code >= 38 || bsid > 8)
        return 0;
    acmod = h[6] >> 5;
    n = 3 + ((acmod & 1) && acmod != 1 ? 2 : 0) + (acmod & 4 ? 2 : 0) + (acmod == 2 ? 2 : 0);
    kbps = kbps_tab[code >> 1];
    hd->bitrate = kbps;
    hd->samples = 1536;
    hd->rate = fscod == 0 ? 48000 : fscod == 1 ? 44100 : 32000;
    hd->bytes = fscod == 0 ? kbps * 4 : fscod == 1 ? (320 * kbps / 147 + (code & 1)) * 2 : kbps * 6;
    hd->channels = nfchans_tab[acmod] + (int)((((unsigned int)h[6] << 8 | h[7]) >> (15 - n)) & 1);
    hd->eac3 = 0;
    hd->substream = 0;
    hd->dependent = 0;
    return 1;
}

/* ---- the shared parts (A/52 section 7; E-AC-3 reuses them) ---- */

/* ngrp groups of three differential exponents (strategy 1..3: D15, D25, D45) from the absolute e into dst:
   0, -1 out of range */
static int exponents(int strat, int ngrp, int e, u8 *dst)
{
    int n = 1 << (strat - 1), k, j;

    while (ngrp--) {
        u32 v = get(7);
        int d[3];

        if (v >= 125)
            return -1;
        d[0] = (int)v / 25;
        d[1] = (int)v % 25 / 5;
        d[2] = (int)v % 5;
        for (k = 0; k < 3; k++) {
            e += d[k] - 2;
            if ((unsigned int)e > 24)
                return -1;
            for (j = 0; j < n; j++)
                *dst++ = (u8)e;
        }
    }
    return 0;
}

static inline int logadd(int a, int b)
{
    int c = a - b, i = (c < 0 ? -c : c) >> 1;

    if (i > 255)
        i = 255;
    return (c >= 0 ? a : b) + latab[i];
}

static inline int lowcomp1(int a, int b0, int b1, int c)
{
    if (b0 + 256 == b1)
        return c;
    if (b0 > b1)
        return a - 64 > 0 ? a - 64 : 0;
    return a;
}

/* the parametric bit allocation (7.2.2) of bins start..end-1: fgain, snroffset per channel, dba per band
   (NULL: none), the leak start values (coupling channel only), lfe: the LFE's special case; tab: the bap
   table (baptab, or AHT's hebaptab) */
static void bit_alloc(const u8 *exp, int start, int end, int fgain, int snroffset, const s8 *dba,
                      int fleak, int sleak, int lfe, const u8 *tab, u8 *bap)
{
    static int psd[256], bndpsd[50], excite[50], mask[50];
    int i, j, k, last, bstart, bend, begin, lowcomp = 0, b;

    for (i = start; i < end; i++)
        psd[i] = 3072 - (exp[i] << 7);
    /* integration into bands */
    j = start;
    k = bin_band[start];
    do {
        int v;

        last = band_start[k + 1] < end ? band_start[k + 1] : end;
        v = psd[j++];
        for (; j < last; j++)
            v = logadd(v, psd[j]);
        bndpsd[k++] = v;
    } while (end > last);
    /* excitation */
    bstart = bin_band[start];
    bend = bin_band[end - 1] + 1;
    if (bstart == 0) {
        lowcomp = lowcomp1(0, bndpsd[0], bndpsd[1], 384);
        excite[0] = bndpsd[0] - fgain - lowcomp;
        lowcomp = lowcomp1(lowcomp, bndpsd[1], bndpsd[2], 384);
        excite[1] = bndpsd[1] - fgain - lowcomp;
        begin = 7;
        for (b = 2; b < 7; b++) {
            if (!(lfe && b == 6))
                lowcomp = lowcomp1(lowcomp, bndpsd[b], bndpsd[b + 1], 384);
            fleak = bndpsd[b] - fgain;
            sleak = bndpsd[b] - st.sgain;
            excite[b] = fleak - lowcomp;
            if (!(lfe && b == 6) && bndpsd[b] <= bndpsd[b + 1]) {
                begin = b + 1;
                break;
            }
        }
        for (b = begin; b < (bend < 22 ? bend : 22); b++) {
            int x;

            if (!(lfe && b == 6)) {
                if (b < 20)
                    lowcomp = lowcomp1(lowcomp, bndpsd[b], bndpsd[b + 1], b < 7 ? 384 : 320);
                else
                    lowcomp = lowcomp - 128 > 0 ? lowcomp - 128 : 0;
            }
            fleak -= st.fdecay;
            if (fleak < bndpsd[b] - fgain)
                fleak = bndpsd[b] - fgain;
            sleak -= st.sdecay;
            if (sleak < bndpsd[b] - st.sgain)
                sleak = bndpsd[b] - st.sgain;
            x = fleak - lowcomp;
            excite[b] = x > sleak ? x : sleak;
        }
        begin = 22;
    } else {
        begin = bstart;
    }
    for (b = begin; b < bend; b++) {
        fleak -= st.fdecay;
        if (fleak < bndpsd[b] - fgain)
            fleak = bndpsd[b] - fgain;
        sleak -= st.sdecay;
        if (sleak < bndpsd[b] - st.sgain)
            sleak = bndpsd[b] - st.sgain;
        excite[b] = fleak > sleak ? fleak : sleak;
    }
    /* masking curve, delta bit allocation */
    for (b = bstart; b < bend; b++) {
        int x = excite[b], t = hth[st.fscod][b];

        if (bndpsd[b] < st.dbknee)
            x += (st.dbknee - bndpsd[b]) >> 2;
        mask[b] = (x > t ? x : t) + (dba ? dba[b] * 128 : 0);
    }
    /* bap */
    i = start;
    j = bin_band[start];
    do {
        int m;

        last = band_start[j + 1] < end ? band_start[j + 1] : end;
        m = mask[j] - snroffset - st.floor;
        if (m < 0)
            m = 0;
        m = (m & 0x1fe0) + st.floor;
        for (; i < last; i++) {
            int a = (psd[i] - m) >> 5;

            bap[i] = tab[a < 0 ? 0 : a > 63 ? 63 : a];
        }
        j++;
    } while (end > last);
}

/* the grouped mantissas left over (they are shared by all the channels of a block) */
struct groups {
    int n1, n2, n4;
    s32 g1[2], g2[2], g4;
};

/* the mantissa (Q30) of a bin with bap b >= 1 */
static inline __attribute__((always_inline)) s32 mantissa(int b, struct groups *g)
{
    u32 v;

    switch (b) {
    case 1:
        if (g->n1)
            return g->g1[--g->n1];
        v = getbits(5);
        if (v > 26)
            break;
        g->g1[1] = q3[v / 3 % 3];
        g->g1[0] = q3[v % 3];
        g->n1 = 2;
        return q3[v / 9];
    case 2:
        if (g->n2)
            return g->g2[--g->n2];
        v = getbits(7);
        if (v > 124)
            break;
        g->g2[1] = q5[v / 5 % 5];
        g->g2[0] = q5[v % 5];
        g->n2 = 2;
        return q5[v / 25];
    case 3:
        v = getbits(3);
        if (v > 6)
            break;
        return q7[v];
    case 4:
        if (g->n4) {
            g->n4 = 0;
            return g->g4;
        }
        v = getbits(7);
        if (v > 120)
            break;
        g->g4 = q11[v % 11];
        g->n4 = 1;
        return q11[v / 11];
    case 5:
        v = getbits(4);
        if (v > 14)
            break;
        return q15[v];
    default:
        v = getbits(qbits[b]);
        return (s32)(v << (32 - qbits[b])) >> 1;
    }
    bs.err = 1;                                             /* a reserved code */
    return 0;
}

/* the next dither value, +-0.707 (Q30): liba52's 16-bit LFSR */
static inline s32 dither(void)
{
    u16 s = st.lfsr;

    if (!use_dither)
        return 0;
    s = (u16)(ditherlut[s >> 8] ^ (u16)(s << 8));
    st.lfsr = s;
    return ((s32)(s16)s * 46341) >> 1;
}

/* uniform noise, s32 (+-1 Q31) */
static inline s32 noise32(void)
{
    st.rnd = st.rnd * 1664525u + 1013904223u;
    return use_dither ? (s32)st.rnd : 0;
}

/* the gains of the fbw channels into Lo/Ro (Q24), liba52's A52_STEREO with A52_ADJUST_LEVEL: Lo = L +
   clev C + slev Ls (2/1, 3/1: -3 dB x slev S into both), all over 1 + clev + slev; mono and dual mono
   (channel 1) on both sides.  cmix, smix: the levels' 3-bit codes (lev_tab) */
static void mix_gains(int acmod, int cmix, int smix)
{
    s32 c = lev_tab[cmix], s = lev_tab[smix], s3 = (s32)(((s64)s * M3DB) >> 24), n = 1 << 24;
    int i;

    st.mono = acmod < 2;
    for (i = 0; i < 5; i++) {
        st.mix[i] = 0;
        st.dest[i] = 0;
    }
    switch (acmod) {
    case 0: case 1:
        st.mix[0] = 1 << 24;
        st.dest[0] = 1;
        return;
    case 2:
        break;
    case 3:
        n = (s32)((1ull << 48) / (u32)((1 << 24) + c));
        st.mix[1] = (s32)(((s64)c * n) >> 24);
        st.dest[1] = 3;
        break;
    case 4:
        n = (s32)((1ull << 48) / (u32)((1 << 24) + s3));
        st.mix[2] = (s32)(((s64)s3 * n) >> 24);
        st.dest[2] = 3;
        break;
    case 5:
        n = (s32)((1ull << 48) / (u32)((1 << 24) + c + s3));
        st.mix[1] = (s32)(((s64)c * n) >> 24);
        st.dest[1] = 3;
        st.mix[3] = (s32)(((s64)s3 * n) >> 24);
        st.dest[3] = 3;
        break;
    case 6:
        n = (s32)((1ull << 48) / (u32)((1 << 24) + s));
        st.mix[2] = st.mix[3] = (s32)(((s64)s * n) >> 24);
        st.dest[2] = 1;
        st.dest[3] = 2;
        break;
    default:
        n = (s32)((1ull << 48) / (u32)((1 << 24) + c + s));
        st.mix[1] = (s32)(((s64)c * n) >> 24);
        st.dest[1] = 3;
        st.mix[3] = st.mix[4] = (s32)(((s64)s * n) >> 24);
        st.dest[3] = 1;
        st.dest[4] = 2;
        break;
    }
    /* the left and right fronts */
    i = acmod == 2 || acmod == 4 || acmod == 6 ? 1 : 2;
    st.mix[0] = st.mix[i] = n;
    st.dest[0] = 1;
    st.dest[i] = 2;
}

/* the inverse transform's middle half: h[i] = -sum_k x[k] cos(pi / M (i + M + 1/2)(k + 1/2)), i < M, of M
   (256 or 128) coefficients a stride apart (Q22 << sh), via an M/2-point complex FFT */
static void imdct_half(const s32 *x, int stride, int M, int sh, s32 *h)
{
    int n4 = M / 2, n8 = M / 4, k, i, half, rs = M == 256 ? 0 : 1;
    const s32 *rot = M == 256 ? rot512 : rot256;
    s32 *z = zbuf;

    /* pre-rotation, into bit-reversed order */
    for (k = 0; k < n4; k++) {
        s32 a = x[(M - 1 - 2 * k) * stride], b = x[2 * k * stride], tc = rot[2 * k], ts = rot[2 * k + 1];
        int r = rev7[k] >> rs;

        if (sh >= 0) {
            a *= 1 << sh;
            b *= 1 << sh;
        } else {
            a >>= -sh;
            b >>= -sh;
        }
        z[2 * r] = rot30(a, tc, b, -ts);
        z[2 * r + 1] = rot30(a, ts, b, tc);
    }
    /* the inverse FFT: two stages without multiplications, then radix 2 */
    for (i = 0; i < 2 * n4; i += 8) {
        s32 r0 = z[i] + z[i + 2], i0 = z[i + 1] + z[i + 3], r1 = z[i] - z[i + 2], i1 = z[i + 1] - z[i + 3];
        s32 r2 = z[i + 4] + z[i + 6], i2 = z[i + 5] + z[i + 7], r3 = z[i + 4] - z[i + 6];
        s32 i3 = z[i + 5] - z[i + 7];

        z[i] = r0 + r2;
        z[i + 1] = i0 + i2;
        z[i + 4] = r0 - r2;
        z[i + 5] = i0 - i2;
        z[i + 2] = r1 - i3;                                 /* x (r3 + j i3) * j */
        z[i + 3] = i1 + r3;
        z[i + 6] = r1 + i3;
        z[i + 7] = i1 - r3;
    }
    for (half = 4; half < n4; half <<= 1) {
        int step = 64 / half, j;

        for (i = 0; i < 2 * n4; i += 4 * half) {            /* w = 1 */
            s32 *a = z + i, *b = a + 2 * half, br = b[0], bi = b[1];

            b[0] = a[0] - br;
            b[1] = a[1] - bi;
            a[0] += br;
            a[1] += bi;
        }
        for (j = 1; j < half; j++) {
            s32 wr = fft_cos[j * step], wi = fft_sin[j * step];

            for (i = 2 * j; i < 2 * n4; i += 4 * half) {
                s32 *a = z + i, *b = a + 2 * half, br = rot30(b[0], wr, b[1], -wi), bi = rot30(b[0], wi, b[1], wr);

                b[0] = a[0] - br;
                b[1] = a[1] - bi;
                a[0] += br;
                a[1] += bi;
            }
        }
    }
    /* post-rotation and reordering */
    for (k = 0; k < n8; k++) {
        int p = n8 - k - 1, q = n8 + k;
        s32 ar = z[2 * p], ai = z[2 * p + 1], br = z[2 * q], bi = z[2 * q + 1];

        h[2 * p] = rot30(ai, rot[2 * p + 1], ar, -rot[2 * p]);
        h[2 * q + 1] = rot30(ai, rot[2 * p], ar, rot[2 * p + 1]);
        h[2 * q] = rot30(bi, rot[2 * q + 1], br, -rot[2 * q]);
        h[2 * p + 1] = rot30(bi, rot[2 * q], br, rot[2 * q + 1]);
    }
}

#define OUTLIM (1 << 28)

/* t * 2^s within +-OUTLIM */
static inline s32 scale(s32 t, int s)
{
    if (s <= 0)
        return t >> -s;
    if (t >= (OUTLIM >> s))
        return OUTLIM;
    if (t <= -(OUTLIM >> s))
        return -OUTLIM;
    return t * (1 << s);
}

/* the 256 coefficients x (Q22) of one block length through the inverse transform and the window, added
   to out (this block's first half) and next (the delay), S16 x 256 */
static void synth(const s32 *x, int shortblk, s32 *out, s32 *next)
{
    s32 *h = half_out, m = 0;
    int i, sh, s;

    for (i = 0; i < 256; i++) {
        s32 a = x[i] < 0 ? -x[i] : x[i];

        m |= a;
    }
    if (!m)
        return;
    sh = __builtin_clz((u32)m) - 11;                        /* max |x| << sh < 2^21 (the FFT stays < 2^28) */
    if (shortblk) {
        imdct_half(x, 2, 128, sh, h);
        imdct_half(x + 1, 2, 128, sh, h + 128);
    } else {
        imdct_half(x, 1, 256, sh, h);
    }
    /* y = -h[127 - n] | h[n - 128] now, h[128 + n] | h[383 - n] next; S16 x 256 = 2^24 x y x w */
    s = 3 - sh;
    if (s <= 0) {                                           /* no saturation: a shift only */
        int r = -s;

        for (i = 0; i < 128; i++) {
            out[i] += ac3_mulhi(window[i], -h[127 - i]) >> r;
            out[128 + i] += ac3_mulhi(window[128 + i], h[i]) >> r;
            next[i] += ac3_mulhi(window[255 - i], h[128 + i]) >> r;
            next[128 + i] += ac3_mulhi(window[127 - i], h[255 - i]) >> r;
        }
    } else {
        for (i = 0; i < 128; i++) {
            out[i] += scale(ac3_mulhi(window[i], -h[127 - i]), s);
            out[128 + i] += scale(ac3_mulhi(window[128 + i], h[i]), s);
            next[i] += scale(ac3_mulhi(window[255 - i], h[128 + i]), s);
            next[128 + i] += scale(ac3_mulhi(window[127 - i], h[255 - i]), s);
        }
    }
}

/* ---- the frame ---- */

static int frame_bsi(int *cmix, int *smix)
{
    int i, n;

    bs.pos = 32;                                            /* syncword, crc1 */
    st.fscod = (int)get(2);
    st.nblk = 6;
    st.strmtyp = 0;
    get(6);                                                 /* frmsizecod */
    get(5);                                                 /* bsid */
    get(3);                                                 /* bsmod */
    st.acmod = (int)get(3);
    st.nfch = nfchans_tab[st.acmod];
    *cmix = cmix_code[(st.acmod & 1) && st.acmod != 1 ? get(2) : 0];
    *smix = smix_code[st.acmod & 4 ? get(2) : 0];
    if (st.acmod == 2)
        get(2);                                             /* dsurmod */
    st.lfeon = (int)get(1);
    for (i = 0; i <= (st.acmod == 0); i++) {
        get(5);                                             /* dialnorm */
        if (get(1))
            get(8);                                         /* compr */
        if (get(1))
            get(8);                                         /* langcod */
        if (get(1))
            get(7);                                         /* mixlevel, roomtyp */
    }
    get(2);                                                 /* copyrightb, origbs */
    if (get(1))
        get(14);                                            /* timecod1 (bsid 6: xbsi1) */
    if (get(1))
        get(14);                                            /* timecod2 (bsid 6: xbsi2) */
    if (get(1))
        for (n = (int)get(6) + 1; n > 0; n--)               /* addbsi */
            get(8);
    return bs.err ? -1 : 0;
}

static int parse_dba(s8 *dba)
{
    int n = (int)get(3) + 1, band = 0;

    memset(dba, 0, 50);
    while (n--) {
        int len, v;

        band += (int)get(5);
        len = (int)get(4);
        v = (int)get(3);
        if (band + len > 50)
            return -1;
        while (len--)
            dba[band++] = (s8)(v >= 4 ? v - 3 : v - 4);
    }
    return 0;
}

/* ---- E-AC-3 (Annex E) ---- */

/* bsi (E.1.2.2): the 3-bit Lo/Ro mix level codes in *cmix, *smix (-4.5, -6 dB when not sent) */
static int frame_bsi_e(int *cmix, int *smix)
{
    int i, n, fscod, nbc, a;

    bs.pos = 16;
    st.strmtyp = (int)get(2);
    get(14);                                                /* substreamid, frmsiz */
    fscod = (int)get(2);
    nbc = (int)get(2);
    if (fscod == 3) {                                       /* reduced rates: fscod2, 6 blocks */
        st.fscod = nbc;
        nbc = 3;
    } else {
        st.fscod = fscod;
    }
    st.nblk = nbc == 3 ? 6 : nbc + 1;
    a = st.acmod = (int)get(3);
    st.nfch = nfchans_tab[a];
    st.lfeon = (int)get(1);
    get(5);                                                 /* bsid */
    *cmix = 5;
    *smix = 6;
    for (i = 0; i <= (a == 0); i++) {
        get(5);                                             /* dialnorm */
        if (get(1))
            get(8);                                         /* compr */
    }
    if (st.strmtyp == 1 && get(1))
        get(16);                                            /* chanmap */
    if (get(1)) {                                           /* mixmdate */
        if (a > 2)
            get(2);                                         /* dmixmod */
        if ((a & 1) && a > 2) {
            get(3);                                         /* ltrtcmixlev */
            *cmix = (int)get(3);                            /* lorocmixlev */
        }
        if (a & 4) {
            get(3);
            n = (int)get(3);                                /* lorosurmixlev: 0..2 reserved */
            *smix = n < 3 ? 3 : n;
        }
        if (st.lfeon && get(1))
            get(5);                                         /* lfemixlevcod */
        if (st.strmtyp == 0) {
            if (get(1))
                get(6);                                     /* pgmscl */
            if (a == 0 && get(1))
                get(6);
            if (get(1))
                get(6);                                     /* extpgmscl */
            switch (get(2)) {                               /* mixdef */
            case 1: get(5); break;
            case 2: get(12); break;
            case 3:
                for (n = (int)get(5) + 2; n > 0; n--)       /* mixdeflen */
                    get(8);
                break;
            }
            if (a < 2) {
                if (get(1))
                    get(14);                                /* panmean, paninfo */
                if (a == 0 && get(1))
                    get(14);
            }
            if (get(1)) {                                   /* frmmixcfginfoe */
                if (nbc == 0)
                    get(5);
                else
                    for (i = 0; i < st.nblk; i++)
                        if (get(1))
                            get(5);
            }
        }
    }
    if (get(1)) {                                           /* infomdate */
        get(5);                                             /* bsmod, copyrightb, origbs */
        if (a == 2)
            get(4);
        if (a >= 6)
            get(2);
        if (get(1))
            get(8);
        if (a == 0 && get(1))
            get(8);
        if (fscod < 3)
            get(1);
    }
    if (st.strmtyp == 0 && nbc != 3)
        get(1);                                             /* convsync */
    if (st.strmtyp == 2 && (nbc == 3 || get(1)))
        get(6);                                             /* frmsizecod */
    if (get(1))
        for (n = (int)get(6) + 1; n > 0; n--)               /* addbsi */
            get(8);
    return bs.err ? -1 : 0;
}

/* audfrm (E.1.2.3): the frame's strategies */
static int audfrm(int bytes)
{
    int nf = st.nfch, n = st.nblk, b, ch, expstre = 1, ahte = 0, ncpl = 0, transproce, spxattene;

    if (n == 6) {
        expstre = (int)get(1);
        ahte = (int)get(1);
    }
    st.snrstr = (int)get(2);
    transproce = (int)get(1);
    st.blkswe = (int)get(1);
    st.dithflage = (int)get(1);
    st.bamode = (int)get(1);
    st.fgaine = (int)get(1);
    st.dbaflde = (int)get(1);
    st.skipflde = (int)get(1);
    spxattene = (int)get(1);
    memset(st.cplstre, 0, sizeof(st.cplstre));
    memset(st.cplinub, 0, sizeof(st.cplinub));
    if (st.acmod > 1) {
        st.cplstre[0] = 1;
        st.cplinub[0] = (u8)get(1);
        for (b = 1; b < n; b++) {
            st.cplstre[b] = (u8)get(1);
            st.cplinub[b] = st.cplstre[b] ? (u8)get(1) : st.cplinub[b - 1];
        }
    }
    for (b = 0; b < n; b++)
        ncpl += st.cplinub[b];
    memset(st.expstr, 0, sizeof(st.expstr));
    if (expstre) {
        for (b = 0; b < n; b++) {
            if (st.cplinub[b])
                st.expstr[CPL] |= (u16)(get(2) << 2 * b);
            for (ch = 0; ch < nf; ch++)
                st.expstr[ch] |= (u16)(get(2) << 2 * b);
        }
    } else {
        if (st.acmod > 1 && ncpl)
            st.expstr[CPL] = frmexpstr[get(5)];
        for (ch = 0; ch < nf; ch++)
            st.expstr[ch] = frmexpstr[get(5)];
    }
    if (st.lfeon)
        for (b = 0; b < n; b++)
            st.expstr[LFE] |= (u16)(get(1) << 2 * b);
    if (st.strmtyp == 0 && (n == 6 || get(1)))
        for (ch = 0; ch < nf; ch++)
            get(5);                                         /* convexpstr */
    st.aht = 0;
    if (ahte) {
        /* a slot's exponents sent once a frame (and the coupling strategy once) */
        static const u8 order[7] = {CPL, 0, 1, 2, 3, 4, LFE};
        int k;

        for (k = 0; k < 7; k++) {
            int regs = 0;

            ch = order[k];
            if ((ch >= nf && ch < CPL) || (ch == CPL && ncpl != 6) || (ch == LFE && !st.lfeon))
                continue;
            for (b = 0; b < 6; b++)
                regs += ((st.expstr[ch] >> 2 * b) & 3) || (ch == CPL && st.cplstre[b]);
            if (regs == 1 && get(1))
                st.aht |= (u8)(1 << ch);
        }
    }
    if (st.snrstr == 0) {
        st.csnr = (int)get(6);
        b = (int)get(4);
        for (ch = 0; ch < 7; ch++)
            st.ch[ch].fsnr = b;
    }
    if (transproce)
        for (ch = 0; ch < nf; ch++)
            if (get(1))
                get(18);                                    /* transprocloc, transproclen: not applied */
    for (ch = 0; ch < nf; ch++)
        st.spxatt[ch] = (s8)(spxattene && get(1) ? (int)get(5) : -1);
    if (n > 1 && get(1)) {                                  /* blkstrtinfo */
        int k = 0;

        while ((1 << k) < bytes / 2)
            k++;
        for (k = (n - 1) * (4 + k); k > 0; k -= 16)
            get(k < 16 ? k : 16);
    }
    st.firstspx = st.firstcpl = 0x1f;
    st.firstleak = 1;
    memcpy(st.cplbndstrc, cpl_bndstrc_def, sizeof(st.cplbndstrc));
    memcpy(st.spxbndstrc, spx_bndstrc_def, sizeof(st.spxbndstrc));
    if (!st.bamode) {
        st.sdecay = slowdec[2];
        st.fdecay = fastdec[1];
        st.sgain = slowgain[1];
        st.dbknee = dbpbtab[2];
        st.floor = floortab[7];
    }
    for (ch = 0; ch < 7; ch++)
        st.ch[ch].fgain = fastgain[4];
    return bs.err ? -1 : 0;
}

/* floor(sqrt(x)) */
static u32 isqrt64(u64 x)
{
    u64 r = 0, bit = 1ull << 62;

    while (bit > x)
        bit >>= 2;
    for (; bit; bit >>= 2) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    }
    return (u32)r;
}

static u32 isqrt32(u32 x)
{
    u32 r = 0, bit = 1u << 30;

    while (bit > x)
        bit >>= 2;
    for (; bit; bit >>= 2) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    }
    return r;
}

/* sqrt(num / den), Q25 (num <= 3 den, den < 2^14) */
static s32 sqrt_ratio(u32 num, u32 den)
{
    u32 q = (num << 16) / den, r = (num << 16) % den;

    return (s32)isqrt64((u64)((q << 14) + (r << 14) / den) << 20);
}

/* spectral extension strategy and coordinates (E.1.2.4, E.2.6.2, E.2.6.3, E.2.6.4.2.1) */
static int spx_parse(int blk)
{
    int nf = st.nfch, ch, b, i;

    if (blk == 0 || get(1)) {                               /* spxstre */
        st.spxinu = (int)get(1);
        if (st.spxinu) {
            int strtf, begf, endf, bsub, esub;

            for (ch = 0; ch < nf; ch++)
                st.inspx[ch] = (u8)(st.acmod == 1 ? 1 : get(1));
            strtf = (int)get(2);
            begf = (int)get(3);
            endf = (int)get(3);
            bsub = begf < 6 ? begf + 2 : begf * 2 - 3;
            esub = endf < 3 ? endf + 5 : endf * 2 + 3;
            st.spxbegf = begf;
            st.spxbegsub = bsub;
            st.spxstrt = 25 + 12 * strtf;                   /* the copy's start */
            st.spxbeg = 25 + 12 * bsub;                     /* the extension's start and end */
            st.spxend = 25 + 12 * esub;
            if (bsub >= esub || st.spxstrt >= st.spxbeg)
                return -1;
            if (get(1))                                     /* spxbndstrce */
                for (i = bsub + 1; i < esub; i++)
                    st.spxbndstrc[i] = (u8)get(1);
            st.nspxbnd = 1;
            st.spxbndsz[0] = 12;
            for (i = bsub + 1; i < esub; i++) {
                if (st.spxbndstrc[i])
                    st.spxbndsz[st.nspxbnd - 1] += 12;
                else
                    st.spxbndsz[st.nspxbnd++] = 12;
            }
        } else {
            memset(st.inspx, 0, sizeof(st.inspx));
            st.firstspx = 0x1f;
        }
    }
    if (!st.spxinu)
        return 0;
    for (ch = 0; ch < nf; ch++) {
        int blend, mstr, bin;
        u32 den = 32 * (u32)st.spxend;

        if (!st.inspx[ch]) {
            st.firstspx |= (u8)(1 << ch);
            continue;
        }
        if (!(st.firstspx & (1 << ch)) && !get(1))          /* spxcoe */
            continue;
        st.firstspx &= (u8)~(1 << ch);
        blend = (int)get(5);
        mstr = 3 * (int)get(2);
        for (b = 0, bin = st.spxbeg; b < st.nspxbnd; b++) {
            int e = (int)get(4), m = (int)get(2), sz = st.spxbndsz[b];
            s32 n = 32 * (bin + sz / 2) - blend * st.spxend, sb, nb;

            /* noise ratio (the band's middle / the end - blend / 32), signal sqrt(1 - r), noise
               sqrt(3 r) (uniform noise of unit variance); the coordinate m / 8 2^-e x 32 */
            n = n < 0 ? 0 : n > (s32)den ? (s32)den : n;
            sb = sqrt_ratio(den - (u32)n, den);
            nb = sqrt_ratio(3 * (u32)n, den);
            m = e == 15 ? m << 1 : m + 4;
            st.spxsb[ch][b] = sb * 4 * m;
            st.spxnb[ch][b] = nb * 4 * m;
            st.spxsh[ch][b] = (u8)(e + mstr);
            bin += sz;
        }
    }
    return 0;
}

#define COEFLIM (1 << 30)

/* the extension band of channel ch's coefficients (E.2.6.4): copies of the low ones, the notch at the
   seams, blended with noise of their energy, scaled by the coordinates */
static void spx_apply(int ch)
{
    s32 *x = chc[ch];
    int b, i, nb = st.nspxbnd, copy = st.spxstrt, ins = st.spxbeg;
    u8 wrap[17];
    u32 rms[17];

    for (b = 0; b < nb; b++) {
        int sz = st.spxbndsz[b];

        wrap[b] = b == 0;
        if (copy + sz > st.spxbeg) {
            copy = st.spxstrt;
            wrap[b] = 1;
        }
        for (i = 0; i < sz; i++) {
            if (copy == st.spxbeg)
                copy = st.spxstrt;
            x[ins++] = x[copy++];
        }
    }
    for (b = 0, ins = st.spxbeg; b < nb; b++) {
        int sz = st.spxbndsz[b], k = 0;
        u64 acc = 0;

        for (i = 0; i < sz; i++, ins++)
            acc += (u64)((s64)x[ins] * x[ins]);
        while (acc >> k >> 32)
            k += 2;
        rms[b] = isqrt32((u32)(acc >> k) / (u32)sz) << (k >> 1);
    }
    if (st.spxatt[ch] >= 0) {
        int c = st.spxatt[ch] + 1, bin = st.spxbeg - 2;
        s32 at[5];

        for (i = 0; i < 3; i++) {
            int e = (i + 1) * c;

            at[i] = at[4 - i] = pow15[e % 15] >> (e / 15);
        }
        for (b = 0; b < nb; b++) {
            if (wrap[b])
                for (i = 0; i < 5; i++)
                    x[bin + i] = (s32)(((s64)x[bin + i] * at[i] + (1 << 29)) >> 30);
            bin += st.spxbndsz[b];
        }
    }
    for (b = 0, ins = st.spxbeg; b < nb; b++) {
        int sz = st.spxbndsz[b], sh = 25 + st.spxsh[ch][b];
        s64 sb = st.spxsb[ch][b], r = (s64)1 << (sh - 1);
        u64 amp = ((u64)rms[b] * (u32)st.spxnb[ch][b]) >> sh;

        if (amp > 0x7fffffff)
            amp = 0x7fffffff;
        for (i = 0; i < sz; i++, ins++) {
            s64 v = (x[ins] * sb + r) >> sh;

            v += ((s64)noise32() * (s32)amp) >> 31;
            x[ins] = (s32)(v > COEFLIM ? COEFLIM : v < -COEFLIM ? -COEFLIM : v);
        }
    }
}

/* n (1..16) bits, two's complement */
static inline s32 sgetbits(int n)
{
    return (s32)(getbits(n) << (32 - n)) >> (32 - n);
}

/* AHT (E.2.4): a slot's mantissas for block blk (Q28, ahtm[start..end-1]) from the six of each bin sent
   in block 0 (read again each block: no room to keep them) through the inverse DCT */
static void aht(int slot, int start, int end, int blk)
{
    const u8 *hb = st.ch[slot].bap;
    const s32 *t = idct6t[blk];
    u32 save = bs.pos;
    int mode, endbap, i, j, n = 0;

    if (blk)
        bs.pos = st.ahtpos[slot];
    else
        st.ahtpos[slot] = bs.pos;
    mode = (int)get(2);                                     /* gaqmod */
    endbap = mode < 2 ? 12 : 17;
    if (mode == 1 || mode == 2) {
        for (i = start; i < end; i++)
            if (hb[i] > 7 && hb[i] < endbap)
                gaqg[n++] = (u8)(get(1) << (mode - 1));
    } else if (mode == 3) {
        int gc = 2;

        for (i = start; i < end; i++)
            if (hb[i] > 7 && hb[i] < 17 && gc++ == 2) {
                u32 v = get(5);

                if (v > 26)
                    v = 26;
                gaqg[n++] = (u8)(v / 9);
                gaqg[n++] = (u8)(v % 9 / 3);
                gaqg[n++] = (u8)(v % 3);
                gc = 0;
            }
    }
    for (n = 0, i = start; i < end; i++) {
        int h = hb[i], bits = hebits[h];
        s32 p[6];
        s64 acc;

        if (!h) {                                           /* noise, of the inverse DCT's spread */
            ahtm[i] = (s32)(((s64)noise32() * 40132) >> 18);
            continue;
        }
        if (h < 8) {                                        /* a vector, Q15 */
            const s16 *v = vq_tab[vq_off[h - 1] + getbits(bits)];

            for (j = 0; j < 6; j++)
                p[j] = v[j] * 256;
        } else {                                            /* GAQ, Q23 (as TS 102 366 E.2.4.4.2) */
            int lg = mode && h < endbap ? gaqg[n++] : 0, gb = bits - lg;

            for (j = 0; j < 6; j++) {
                s32 m = sgetbits(gb);

                if (lg && m == -(1 << (gb - 1))) {          /* the tag: a large mantissa follows */
                    int mb = bits - 2 + lg;

                    m = (s32)((u32)sgetbits(mb) << (24 - mb));
                    m += (s32)(((s64)gaq_a24[h - 8][lg - 1] * m) >> 15) +
                         (m >= 0 ? 1 << (23 - lg) : gaq_b24[h - 8][lg - 1] * 256);
                } else {
                    m *= 1 << (24 - bits);
                    if (!lg)
                        m += (s32)(((s64)gaq_a1[h - 8] * m) >> 15);
                }
                p[j] = m;
            }
        }
        /* the 6-term sum in HI/LO (mips_asm.h), then (acc + 2^24) >> 25 */
        acc = dsp_mul(p[0], 1 << 30);
        for (j = 1; j < 6; j++)
            acc = dsp_madd(acc, p[j], t[j - 1]);
        acc = dsp_madd(acc, 1, 1 << 24);
        acc >>= 25;
        ahtm[i] = (s32)(acc > 0x7fffffff ? 0x7fffffff : acc < -0x7fffffff ? -0x7fffffff : acc);
    }
    if (blk)
        bs.pos = save;
}

/* ---- the block, the frame ---- */

/* one audio block (5.4.3; E-AC-3: E.1.2.4) into the buckets; the lengths used in *used ([block length]
   bits by output) */
static int audblk(int blk, int *used)
{
    int nf = st.nfch, ch, i, b, chexp[5], cplexp = 0, lfeexp = 0, all = blk == 0, redo[7] = {0};
    int eac3 = st.eac3;
    s32 gain[5], gc[5][18];
    struct groups g = {0, 0, 0, {0, 0}, {0, 0}, 0};
    int gotcpl = 0;

    for (ch = 0; ch < nf; ch++)
        st.blksw[ch] = (u8)(!eac3 || st.blkswe ? get(1) : 0);
    for (ch = 0; ch < nf; ch++)
        st.dith[ch] = (u8)(!eac3 || st.dithflage ? get(1) : 1);
    if (get(1)) {                                           /* dynrnge */
        u32 d = get(8);
        int e = (int)(d >> 5) - (d & 0x80 ? 8 : 0);

        st.dyn = (s32)((32 + (d & 31)) << (19 + e));
    } else if (blk == 0) {
        st.dyn = 1 << 24;
    }
    if (st.acmod == 0 && get(1))
        get(8);                                             /* dynrng2: channel 2 is not heard */
    if (eac3 && spx_parse(blk))
        return -1;

    /* coupling strategy, coordinates */
    if (eac3 ? st.cplstre[blk] : get(1)) {
        int was = st.cplinu;

        st.cplinu = eac3 ? st.cplinub[blk] : (int)get(1);
        if (st.cplinu && !was) {                            /* coupling starts: new coordinates due */
            st.coordok = 0;
            memset(st.phs, 0, sizeof(st.phs));
        }
        if (st.cplinu) {
            int endsub;

            if (st.acmod < 2)
                return -1;
            if (eac3 && get(1)) {                           /* ecplinu: enhanced coupling, not taken */
                return -1;
            }
            for (ch = 0; ch < nf; ch++)
                st.incpl[ch] = (u8)(eac3 && st.acmod == 2 ? 1 : get(1));
            st.phsinu = st.acmod == 2 ? (int)get(1) : 0;
            st.cplbegf = (int)get(4);
            /* the sub-band after the last (bins 37 + 12 n): to the extension's start with SPX */
            endsub = eac3 && st.spxinu ? st.spxbegsub - 1 : (int)get(4) + 3;
            if (endsub <= st.cplbegf)
                return -1;
            st.cplstrt = 37 + 12 * st.cplbegf;
            st.ch[CPL].end = 37 + 12 * endsub;
            if (!eac3 || get(1))                            /* cplbndstrc (E-AC-3: when sent) */
                for (i = st.cplbegf + 1; i < endsub; i++)
                    st.cplbndstrc[i] = (u8)get(1);
            st.ncplbnd = 0;
            for (i = st.cplbegf; i < endsub; i++) {
                if (i == st.cplbegf || !st.cplbndstrc[i])
                    st.ncplbnd++;
                st.cplbnd_end[st.ncplbnd - 1] = (u16)(37 + 12 * (i + 1));
            }
        } else {
            memset(st.incpl, 0, sizeof(st.incpl));
            st.firstcpl = 0x1f;
            st.firstleak = 1;
            st.phsinu = 0;
        }
    } else if (blk == 0 && !eac3) {
        return -1;
    }
    if (st.cplinu) {
        int any = 0;

        for (ch = 0; ch < nf; ch++) {
            if (!st.incpl[ch]) {
                st.firstcpl |= (u8)(1 << ch);
                continue;
            }
            if ((eac3 && (st.firstcpl & (1 << ch))) || get(1)) {   /* cplcoe */
                int mstr = 3 * (int)get(2);

                st.firstcpl &= (u8)~(1 << ch);
                for (b = 0; b < st.ncplbnd; b++) {
                    int e = (int)get(4), m = (int)get(4);

                    st.ce[ch][b] = (u8)(e + mstr);
                    st.cm[ch][b] = (u8)(e == 15 ? m << 1 : m | 16);
                }
                st.coordok |= 1 << ch;
                any = 1;
            } else if (!(st.coordok & (1 << ch))) {
                return -1;
            }
        }
        if (st.acmod == 2 && any)
            for (b = 0; b < st.ncplbnd; b++)
                st.phs[b] = (u8)(st.phsinu ? get(1) : 0);
    }
    /* rematrixing */
    if (st.acmod == 2) {
        if ((eac3 && blk == 0) || get(1)) {
            int n = st.cplinu ? (st.cplbegf > 2 ? 4 : st.cplbegf > 0 ? 3 : 2) :
                    st.spxinu && st.spxbegf < 2 ? 3 : 4;

            for (i = 0; i < 4; i++)
                st.remat[i] = (u8)(i < n ? get(1) : 0);
        } else if (blk == 0) {
            return -1;
        }
    }
    /* exponent strategies, bandwidths, exponents */
    if (eac3) {
        if (st.cplinu)
            cplexp = (st.expstr[CPL] >> 2 * blk) & 3;
        for (ch = 0; ch < nf; ch++)
            chexp[ch] = (st.expstr[ch] >> 2 * blk) & 3;
        lfeexp = (st.expstr[LFE] >> 2 * blk) & 3;
    } else {
        if (st.cplinu)
            cplexp = (int)get(2);
        for (ch = 0; ch < nf; ch++)
            chexp[ch] = (int)get(2);
        if (st.lfeon)
            lfeexp = (int)get(1);
    }
    for (ch = 0; ch < nf; ch++) {
        if (!chexp[ch])
            continue;
        if (st.cplinu && st.incpl[ch]) {
            st.ch[ch].end = st.cplstrt;
        } else if (st.spxinu && st.inspx[ch]) {
            st.ch[ch].end = st.spxbeg;
        } else {
            u32 bw = get(6);

            if (bw > 60)
                return -1;
            st.ch[ch].end = 73 + 3 * (int)bw;
        }
    }
    if (st.cplinu) {
        struct chan *c = &st.ch[CPL];

        if (cplexp) {
            int ngrp = (c->end - st.cplstrt) / (3 << (cplexp - 1));

            if (exponents(cplexp, ngrp, (int)get(4) << 1, c->exp + st.cplstrt))
                return -1;
            c->expok = redo[CPL] = 1;
        } else if (!c->expok) {
            return -1;
        }
    }
    for (ch = 0; ch < nf; ch++) {
        struct chan *c = &st.ch[ch];

        if (chexp[ch]) {
            int gs = 3 << (chexp[ch] - 1);

            c->exp[0] = (u8)get(4);
            if (c->exp[0] > 24 || exponents(chexp[ch], (c->end + gs - 4) / gs, c->exp[0], c->exp + 1))
                return -1;
            get(2);                                         /* gainrng */
            c->expok = redo[ch] = 1;
        } else if (!c->expok) {
            return -1;
        }
    }
    if (st.lfeon) {
        struct chan *c = &st.ch[LFE];

        if (lfeexp) {
            c->exp[0] = (u8)get(4);
            if (c->exp[0] > 24 || exponents(1, 2, c->exp[0], c->exp + 1))
                return -1;
            c->end = 7;
            c->expok = redo[LFE] = 1;
        } else if (!c->expok) {
            return -1;
        }
    }

    /* bit allocation parameters */
    if (!eac3 || st.bamode) {
        if (get(1)) {                                       /* baie */
            st.sdecay = slowdec[get(2)];
            st.fdecay = fastdec[get(2)];
            st.sgain = slowgain[get(2)];
            st.dbknee = dbpbtab[get(2)];
            st.floor = floortab[get(3)];
            all = 1;
        } else if (blk == 0) {
            return -1;
        }
    }
    if (!eac3) {
        if (get(1)) {                                       /* snroffste */
            st.csnr = (int)get(6);
            if (st.cplinu) {
                st.ch[CPL].fsnr = (int)get(4);
                st.ch[CPL].fgain = fastgain[get(3)];
            }
            for (ch = 0; ch < nf; ch++) {
                st.ch[ch].fsnr = (int)get(4);
                st.ch[ch].fgain = fastgain[get(3)];
            }
            if (st.lfeon) {
                st.ch[LFE].fsnr = (int)get(4);
                st.ch[LFE].fgain = fastgain[get(3)];
            }
            all = 1;
        } else if (blk == 0) {
            return -1;
        }
    } else {
        int fg;

        if (st.snrstr && (blk == 0 || get(1))) {            /* snroffste */
            st.csnr = (int)get(6);
            if (st.snrstr == 1) {
                b = (int)get(4);
                for (ch = 0; ch < 7; ch++)
                    st.ch[ch].fsnr = b;
            } else {
                if (st.cplinu)
                    st.ch[CPL].fsnr = (int)get(4);
                for (ch = 0; ch < nf; ch++)
                    st.ch[ch].fsnr = (int)get(4);
                if (st.lfeon)
                    st.ch[LFE].fsnr = (int)get(4);
            }
            all = 1;
        }
        /* fast gains: sent, or the default (code 4) */
        fg = st.fgaine && get(1);
        for (i = 0; i <= nf + 1; i++) {
            int v;

            ch = i == 0 ? CPL : i <= nf ? i - 1 : LFE;
            if ((ch == CPL && !st.cplinu) || (ch == LFE && !st.lfeon))
                continue;
            v = fastgain[fg ? get(3) : 4];
            if (v != st.ch[ch].fgain) {
                st.ch[ch].fgain = v;
                redo[ch] = 1;
            }
        }
        if (st.strmtyp == 0 && get(1))
            get(10);                                        /* convsnroffst */
    }
    if (st.cplinu) {
        if ((eac3 && st.firstleak) || get(1)) {             /* cplleake */
            st.cplfleak = ((int)get(3) << 8) + 768;
            st.cplsleak = ((int)get(3) << 8) + 768;
            redo[CPL] = 1;
        }
        st.firstleak = 0;
    }
    if (blk == 0)
        for (ch = 0; ch < 6; ch++)
            memset(st.ch[ch].dba, 0, 50);
    if ((!eac3 || st.dbaflde) && get(1)) {                  /* deltbaie */
        int mode[6];

        for (ch = 0; ch < 6; ch++)
            mode[ch] = 0;
        if (st.cplinu)
            mode[CPL] = (int)get(2);
        for (ch = 0; ch < nf; ch++)
            mode[ch] = (int)get(2);
        for (i = 0; i <= nf; i++) {
            ch = i == 0 ? CPL : i - 1;                      /* the coupling channel's first */
            if (ch == CPL && !st.cplinu)
                continue;
            if (mode[ch] == 3)
                return -1;
            if (mode[ch] == 1 && parse_dba(st.ch[ch].dba))
                return -1;
            if (mode[ch] == 2)
                memset(st.ch[ch].dba, 0, 50);
        }
        all = 1;
    }
    if ((!eac3 || st.skipflde) && get(1)) {                 /* skiple */
        u32 n = get(9) * 8;

        if (bs.pos + n > bs.end)
            return -1;
        bs.pos += n;
    }
    if (bs.err)
        return -1;

    /* bit allocation (an AHT slot's is block 0's for the frame) */
    {
        int zero = st.csnr == 0;

        if (st.cplinu && st.ch[CPL].fsnr)
            zero = 0;
        if (st.lfeon && st.ch[LFE].fsnr)
            zero = 0;
        for (ch = 0; ch < nf; ch++)
            if (st.ch[ch].fsnr)
                zero = 0;
        for (ch = 0; ch < 7; ch++) {
            struct chan *c = &st.ch[ch];
            int start = 0, a = st.aht >> ch & 1;

            if (!(all || redo[ch]) || (ch >= nf && ch < CPL) || (ch == CPL && !st.cplinu) ||
                (ch == LFE && !st.lfeon) || (a && blk))
                continue;
            if (ch == CPL)
                start = st.cplstrt;
            if (zero) {
                memset(c->bap, 0, sizeof(c->bap));
                continue;
            }
            bit_alloc(c->exp, start, c->end, c->fgain, ((st.csnr - 15) * 16 + c->fsnr) * 4,
                      ch == LFE ? NULL : c->dba, st.cplfleak, st.cplsleak, ch == LFE, a ? hebaptab : baptab,
                      c->bap);
        }
    }

    /* gains: the mix, the dynamic range; the coupled bands' with the coordinates (x 8) */
    for (ch = 0; ch < nf; ch++)
        gain[ch] = (s32)(((s64)st.mix[ch] * (use_dynrng ? st.dyn : 1 << 24)) >> 24);
    if (st.cplinu)
        for (ch = 0; ch < nf; ch++)
            if (st.incpl[ch])
                for (b = 0; b < st.ncplbnd; b++) {
                    s32 v = (s32)(((s64)gain[ch] * st.cm[ch][b]) >> (2 + st.ce[ch][b]));

                    gc[ch][b] = st.acmod == 2 && ch == 1 && st.phs[b] ? -v : v;
                }

    /* mantissas: the fbw channels, the coupling channel after the first coupled one, the LFE */
    for (ch = 0; ch < nf; ch++) {
        struct chan *c = &st.ch[ch];
        int end = c->end;
        s32 G = gain[ch], *o = chc[ch];

        if (st.aht & (1 << ch)) {
            aht(ch, 0, end, blk);
            for (i = 0; i < end; i++)
                o[i] = ahtm[i] ? coef28(ahtm[i], G, c->exp[i]) : 0;
        } else {
            for (i = 0; i < end; i++) {
                int bp = c->bap[i];
                s32 m = bp ? mantissa(bp, &g) : st.dith[ch] ? dither() : 0;

                o[i] = m ? coef(m, G, c->exp[i]) : 0;
            }
        }
        if (st.cplinu && st.incpl[ch] && !gotcpl) {
            struct chan *cp = &st.ch[CPL];
            int a = st.aht >> CPL & 1;

            gotcpl = 1;
            if (a)
                aht(CPL, st.cplstrt, cp->end, blk);
            for (b = 0, i = st.cplstrt; b < st.ncplbnd; b++) {
                for (; i < st.cplbnd_end[b]; i++) {
                    int bp = cp->bap[i], e = cp->exp[i], k;
                    s32 m = a ? ahtm[i] : bp ? mantissa(bp, &g) : 0;

                    for (k = 0; k < nf; k++) {
                        s32 mm = m;

                        if (!st.incpl[k])
                            continue;
                        if (!bp)                            /* AHT: the slot's noise, or none */
                            mm = st.dith[k] ? (a ? m : dither()) : 0;
                        chc[k][i] = !mm ? 0 : a ? coef28(mm, gc[k][b], e) : coef(mm, gc[k][b], e);
                    }
                }
            }
        }
    }
    if (st.lfeon) {
        if (st.aht & (1 << LFE)) {
            if (blk == 0)
                aht(LFE, 0, 7, 0);
        } else {
            for (i = 0; i < 7; i++)
                if (st.ch[LFE].bap[i])
                    mantissa(st.ch[LFE].bap[i], &g);
        }
    }
    if (bs.err)
        return -1;
    for (ch = 0; ch < nf; ch++) {
        i = st.cplinu && st.incpl[ch] ? st.ch[CPL].end : st.ch[ch].end;
        memset(chc[ch] + i, 0, (256 - (size_t)i) * sizeof(s32));
    }

    /* rematrixing (2/0) */
    if (st.acmod == 2) {
        static const u8 rband[5] = {13, 25, 37, 61, 253};
        s32 *l = chc[0], *r = chc[1];
        int end = st.ch[0].end < st.ch[1].end ? st.ch[0].end : st.ch[1].end;

        for (b = 0; b < 4; b++) {
            int e = rband[b + 1] < end ? rband[b + 1] : end;

            if (!st.remat[b])
                continue;
            for (i = rband[b]; i < e; i++) {
                s32 a = l[i], c = r[i];

                l[i] = a + c;
                r[i] = a - c;
            }
        }
    }
    if (st.spxinu)
        for (ch = 0; ch < nf; ch++)
            if (st.inspx[ch])
                spx_apply(ch);

    /* into the buckets */
    used[0] = used[1] = 0;
    for (ch = 0; ch < nf; ch++) {
        int t = st.blksw[ch], o;

        for (o = 0; o < 2; o++) {
            s32 *k = bucket[t][o], *x = chc[ch];

            if (!(st.dest[ch] & (1 << o)))
                continue;
            if (used[t] & (1 << o)) {
                for (i = 0; i < 256; i++)
                    k[i] += x[i];
            } else {
                memcpy(k, x, sizeof(bucket[0][0]));
                used[t] |= 1 << o;
            }
        }
    }
    return 0;
}

int ac3_decode(const u8 *frame, const struct ac3_header *hd, s16 *lr)
{
    struct ac3_header h;
    int blk, cmix, smix, i, o;
    u32 samples = hd->samples < 1536 ? hd->samples : 1536;

    if (!st.inited)
        ac3_reset();
    if (!ac3_header(frame, hd->bytes, &h) || h.bytes != hd->bytes || h.bytes > MAXBYTES || h.bytes < 8)
        goto bad;
    if (h.eac3 && (h.dependent || h.substream))
        return 1;
    samples = h.samples;
    memcpy(buf, frame, h.bytes);
    memset(buf + h.bytes, 0, 8);
    if (check_crc) {
        u32 words = h.bytes / 2, f58 = 2 * ((words >> 1) + (words >> 3));

        if (h.eac3 ? crc16(buf + 2, h.bytes - 2) != 0 : crc16(buf + 2, f58 - 2) || crc16(buf + f58, h.bytes - f58))
            goto bad;
    }
    bs.p = buf;
    bs.end = (h.bytes - 2) * 8;                             /* up to crc2 */
    bs.err = 0;
    st.eac3 = h.eac3;
    if (h.eac3 ? frame_bsi_e(&cmix, &smix) || audfrm((int)h.bytes) : frame_bsi(&cmix, &smix))
        goto bad;
    if (st.mixkey != (st.acmod << 6 | cmix << 3 | smix)) {
        st.mixkey = st.acmod << 6 | cmix << 3 | smix;
        mix_gains(st.acmod, cmix, smix);
    }
    for (i = 0; i < 7; i++)
        st.ch[i].expok = 0;
    st.cplinu = 0;
    st.coordok = 0;
    st.spxinu = 0;
    memset(st.inspx, 0, sizeof(st.inspx));
    for (blk = 0; blk < st.nblk; blk++) {
        int used[2];
        s16 *p = lr + blk * 512;

        if (audblk(blk, used))
            goto bad;
        for (o = 0; o < 2 - st.mono; o++) {
            static s32 acc[256];

            memcpy(acc, st.delay[o], sizeof(acc));
            memset(st.delay[o], 0, sizeof(st.delay[o]));
            for (i = 0; i < 2; i++)
                if (used[i] & (1 << o))
                    synth(bucket[i][o], i, acc, st.delay[o]);
            for (i = 0; i < 256; i++) {
                s32 v = (acc[i] + 128) >> 8;

                p[2 * i + o] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
        }
        if (st.mono)
            for (i = 0; i < 256; i++)
                p[2 * i + 1] = p[2 * i];
    }
    return 0;
bad:
    memset(lr, 0, samples * 2 * sizeof(*lr));
    memset(st.delay, 0, sizeof(st.delay));
    return -1;
}
