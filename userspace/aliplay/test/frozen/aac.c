/* aac.c: MPEG-4 AAC decoding (ISO 14496-3 subpart 4), integers only: the ADTS / LOAS-LATM framing, the
   AudioSpecificConfig and program config, the raw data block's elements (SCE, CPE, LFE, CCE and DSE parsed
   and dropped, PCE, FIL carrying SBR), the individual channel streams (sections, scale factors, pulses, TNS,
   Huffman-coded spectra dequantised to s32 at 4 x the standard's scale), M/S, intensity stereo, PNS, TNS
   filtering, the IMDCT (pre-twiddle, 512 / 64-point complex FFT in block floating point, post-twiddle) and
   the windowed overlap-add of FFmpeg's layout (512 un-windowed samples kept a channel).  The channels are
   mixed into a stereo pair (S16 x 256), then SBR (aac_sbr.c) or a plain conversion makes the output.
   See aac.h. */
#include "aac_int.h"
#ifdef AAC_DEBUG
#include <stdio.h>
#include <stdlib.h>
#endif

enum { SCE, CPE, CCE, LFE, DSE, PCE, FIL, END };
enum { ONLY_LONG, LONG_START, EIGHT_SHORT, LONG_STOP };
enum { ZERO_BT = 0, NOISE_BT = 13, INTENSITY_BT2 = 14, INTENSITY_BT = 15 };
enum { R_IGNORE, R_MONO, R_C, R_FRONT, R_SURR, R_SURR_MONO };  /* channel roles in the stereo mix */

#define NSLOT 5                 /* channels decoded at most (5.1 without the LFE) */
#define MAXEL 16


/* ---- configuration ---- */
struct layout {
    int known;
    u8 sce[MAXEL], cpe[MAXEL];  /* roles of the n-th SCE / CPE of a block */
    u8 nsce, ncpe;
};
struct config {
    int valid;
    int aot, sri, chcfg;
    u32 rate;                   /* core rate */
    int sbr;                    /* 1 explicit or seen, 0 explicitly none, -1 unknown */
    int ps;
    struct layout lay;
};
static struct config cfg;

/* LATM's StreamMuxConfig state */
static struct {
    int have, version;
} latm;

/* ---- per channel state ---- */
struct ics {
    int ws, kb;                 /* window sequence, shape (1 KBD) */
    int max_sfb, num_swb, ngroups, nwin, tns_max;
    u8 group_len[8];
    const u16 *swb;
};
static struct chan {
    s32 saved[512];             /* the second half of the last IMDCT, un-windowed, S16 x 256 */
    u8 ws, kb;                  /* the window sequence and shape parsed last */
    u8 pws, pkb;                /* and before: the overlap's (as FFmpeg, kept by a bad frame) */
} slots[NSLOT];

static struct ics ics[2];
static u8 band_type[2][128];    /* [group * max_sfb + sfb] */
static s16 sfac[2][128];        /* scale factors (0..255) / noise energy / intensity position */
static u8 ms_mask[128];
static struct {
    u8 n_filt[8], length[8][3], order[8][3], dir[8][3];
    u8 coef[8][3][12];          /* indices into aac_tns_coef */
    u8 res[8], comp[8][3];
    int present;
} tns[2];
static struct {
    int n;
    u16 pos[4];
    u8 amp[4];
} pulse;

s32 aac_scratch[AAC_SCRATCH_WORDS];  /* spectra, an IMDCT output, the mix; SBR's frame data (< 4096) later */
#define spec ((s32 (*)[1024])aac_scratch)   /* spectra (Q2: 4 x the standard's), then the IMDCT's output */
#define acc ((s32 (*)[1024])(aac_scratch + 3072))  /* the block's stereo mix, S16 x 256: SBR's input */
static u32 rnd = 0x1f2e3d4c;    /* PNS noise, as FFmpeg's */
static int sbr_on;       /* sbr_on: the output is SBR's (twice the core rate) */

/* ---- math ---- */
u32 aac_isqrt64(u64 v)
{
    u64 r = 0, bit = (u64)1 << 62;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else
            r >>= 1;
        bit >>= 2;
    }
    return (u32)r;
}

/* sin(2 pi phase / 2^32), Q31: Taylor series on the first octant in Q32 */
s32 aac_sin(u32 phase)
{
    int quad = phase >> 30, use_cos = 0, neg = quad >= 2;
    u32 f = phase & 0x3fffffff;
    if (quad & 1)
        f = 0x40000000 - f;                     /* sin(pi - x) = sin(x) */
    if (f > 0x20000000) {
        f = 0x40000000 - f;                     /* sin(pi/2 - x) = cos(x) */
        use_cos = 1;
    }
    u64 x = ((u64)f * 26986075409ull) >> 32;    /* radians, Q32 (2 pi x 2^32 = 26986075409) */
    u64 x2 = (x * x) >> 32, term = use_cos ? (u64)1 << 32 : x;
    s64 sum = (s64)term;
    for (int k = use_cos ? 1 : 2, i = 1; i < 10; i++, k += 2) {
        term = ((term * x2) >> 32) / (u64)(k * (k + 1));
        sum += i & 1 ? -(s64)term : (s64)term;
    }
    sum = (sum + 1) >> 1;
    if (sum > 0x7fffffff)
        sum = 0x7fffffff;
    return neg ? -(s32)sum : (s32)sum;
}

/* cos and sin of 2 pi i / 2048, Q31 */
static inline void cs2048(int i, s32 *c, s32 *s)
{
    int j = i & 511;
    switch ((i >> 9) & 3) {
    case 0: *s = aac_qsin[j]; *c = aac_qsin[512 - j]; break;
    case 1: *s = aac_qsin[512 - j]; *c = -aac_qsin[j]; break;
    case 2: *s = -aac_qsin[j]; *c = -aac_qsin[512 - j]; break;
    default: *s = -aac_qsin[512 - j]; *c = aac_qsin[j]; break;
    }
}

/* |q|^(4/3) of a quantised value up to 8191 as mantissa and its fraction bits */
static inline s32 pow43_of(u32 a, int *frac)
{
    if (a < 256) {
        *frac = 17;
        return aac_pow43[a];
    }
    if (a < 2048) {                             /* (a/8)^(4/3) interpolated, x 16 */
        u32 j = a >> 3, r = a & 7;
        *frac = 13;
        return aac_pow43[j] + (s32)(((s64)(aac_pow43[j + 1] - aac_pow43[j]) * r) >> 3);
    }
    u32 j = a >> 6, r = a & 63;                 /* (a/64)^(4/3), x 256 */
    *frac = 9;
    return aac_pow43[j] + (s32)(((s64)(aac_pow43[j + 1] - aac_pow43[j]) * r) >> 6);
}

static const s32 pow2q[4] = {1073741824, 1276901417, 1518500250, 1805811301};   /* 2^(r/4), Q30 */

/* v x 2^-sh, rounded, |result| < 2^30 */
static inline s32 shr_sat(s64 v, int sh)
{
    if (sh >= 63)
        return 0;
    if (sh > 0)
        v = (v + ((s64)1 << (sh - 1))) >> sh;
    else if (sh < 0) {
        if (v == 0)
            return 0;
        if (sh < -30 || v > ((s64)1 << 30) >> -sh || v < -(((s64)1 << 30) >> -sh))
            return v > 0 ? (1 << 30) - 1 : -((1 << 30) - 1);
        v *= (s64)1 << -sh;
    }
    if (v >= (1 << 30))
        return (1 << 30) - 1;
    if (v <= -(1 << 30))
        return -((1 << 30) - 1);
    return (s32)v;
}

/* ---- IMDCT: FFmpeg's imdct_half layout -- out[0..n/2) = x[n/4 .. 3n/4) of the n-point IMDCT ---- */
static void fft(s32 *z, int n)                  /* n complex points, input bit-reversed; out / n */
{
    for (int len = 1; len < n; len <<= 1) {
        int step = 1024 / len;
        for (int j = 0; j < len; j++) {
            s32 wc, ws;
            cs2048(j * step, &wc, &ws);         /* w = exp(2 pi i j / 2len) = wc + i ws */
            for (int k = j; k < n; k += 2 * len) {
                s32 *a = z + 2 * k, *b = z + 2 * (k + len);
                s32 tr = (s32)(dsp_msub(dsp_mul(b[0], wc), b[1], ws) >> 31);
                s32 ti = (s32)(dsp_madd(dsp_mul(b[1], wc), b[0], ws) >> 31);
                s32 ar = a[0] >> 1, ai = a[1] >> 1;
                tr >>= 1;
                ti >>= 1;
                a[0] = ar + tr;
                a[1] = ai + ti;
                b[0] = ar - tr;
                b[1] = ai - ti;
            }
        }
    }
}

/* in-place bit-reversal permutation of n (a power of 2) complex points: j is the reversed counter */
static void bitrev(s32 *z, int n)
{
    int j = 0;
    for (int i = 0; i < n; i++) {
        if (j > i) {
            s32 t0 = z[2 * i], t1 = z[2 * i + 1];
            z[2 * i] = z[2 * j];
            z[2 * i + 1] = z[2 * j + 1];
            z[2 * j] = t0;
            z[2 * j + 1] = t1;
        }
        int m = n >> 1;                         /* j + 1 in bit-reversed order: clear the top run, set the next */
        while (m && (j & m)) {
            j ^= m;
            m >>= 1;
        }
        j |= m;
    }
}

/* -cos / -sin of 2 pi (k + 1/8) / n: n = 2048 by rotating the 2048-grid angle by 2 pi / 16384 */
static inline void tw(int k, int n, s32 *c, s32 *s)
{
    if (n == 256) {
        cs2048(8 * k + 1, c, s);
    } else {
        s32 c0, s0;
        cs2048(k, &c0, &s0);
        /* cos, sin of 2 pi / 16384 */
        const s32 cd = 2147483490, sd = 823550;
        *c = (s32)(((s64)c0 * cd - (s64)s0 * sd) >> 31);
        *s = (s32)(((s64)s0 * cd + (s64)c0 * sd) >> 31);
    }
    *c = -*c;
    *s = -*s;
}

/* in place: in[n/2] coefficients (Q2) -> out[n/2] samples S16 x 256 */
static void imdct_half(s32 *x, int n)
{
    int n2 = n >> 1, n4 = n >> 2, n8 = n >> 3;
    u32 m = 0;
    for (int i = 0; i < n2; i++)
        m |= (u32)(x[i] < 0 ? -x[i] : x[i]);
    if (!m) {
        return;
    }
    int sh = clz32(m) - 3;                      /* |x| << sh < 2^29 */
    /* pre-rotation, in place by pairs k, n4-1-k: z[k] = (x[n2-1-2k] + i x[2k]) (tcos + i tsin) */
    for (int k = 0; k < n4 / 2; k++) {
        int k2 = n4 - 1 - k;
        s32 a0 = x[2 * k], a1 = x[n2 - 1 - 2 * k], b0 = x[2 * k2], b1 = x[n2 - 1 - 2 * k2];
        s32 c, s;
        if (sh >= 0) {
            a0 = (s32)((u32)a0 << sh); a1 = (s32)((u32)a1 << sh);
            b0 = (s32)((u32)b0 << sh); b1 = (s32)((u32)b1 << sh);
        } else {
            a0 >>= -sh; a1 >>= -sh; b0 >>= -sh; b1 >>= -sh;
        }
        tw(k, n, &c, &s);
        x[2 * k] = (s32)(dsp_msub(dsp_mul(a1, c), a0, s) >> 31);
        x[2 * k + 1] = (s32)(dsp_madd(dsp_mul(a1, s), a0, c) >> 31);
        tw(k2, n, &c, &s);
        x[2 * k2] = (s32)(dsp_msub(dsp_mul(b1, c), b0, s) >> 31);
        x[2 * k2 + 1] = (s32)(dsp_madd(dsp_mul(b1, s), b0, c) >> 31);
    }
    bitrev(x, n4);
    fft(x, n4);
    /* post-rotation */
    int osh = 5 - sh;
    for (int k = 0; k < n8; k++) {
        int a = n8 - k - 1, b = n8 + k;
        s32 c, s;
        s32 ar = x[2 * a], ai = x[2 * a + 1], br = x[2 * b], bi = x[2 * b + 1];
        s64 r0, i0, r1, i1;
        tw(a, n, &c, &s);
        r0 = dsp_msub(dsp_mul(ar, c), ai, s);       /* -CMUL(r0, i1, im, re, tsin, tcos): FFmpeg's sign */
        i1 = -dsp_madd(dsp_mul(ai, c), ar, s);
        tw(b, n, &c, &s);
        r1 = dsp_msub(dsp_mul(br, c), bi, s);
        i0 = -dsp_madd(dsp_mul(bi, c), br, s);
        int t = 31 + osh < 0 ? 0 : 31 - osh;    /* (v >> 31) << osh */
        if (osh > 0) {
            x[2 * a] = sat32(r0 >> t);
            x[2 * a + 1] = sat32(i0 >> t);
            x[2 * b] = sat32(r1 >> t);
            x[2 * b + 1] = sat32(i1 >> t);
        } else {
            s64 rd = (s64)1 << (t - 1);
            x[2 * a] = sat32((r0 + rd) >> t);
            x[2 * a + 1] = sat32((i0 + rd) >> t);
            x[2 * b] = sat32((r1 + rd) >> t);
            x[2 * b + 1] = sat32((i1 + rd) >> t);
        }
    }
}

/* FFmpeg's vector_fmul_window: dst[2 len] from src0[len] (falling), src1[len] (rising), win[2 len] Q31 */
static void fmul_window(s32 *dst, const s32 *src0, const s32 *src1, const s32 *win, int len)
{
    dst += len;
    win += len;
    src0 += len;
    for (int i = -len, j = len - 1; i < 0; i++, j--) {
        s32 s0 = src0[i], s1 = src1[j], wi = win[i], wj = win[j];
        dst[i] = (s32)((dsp_msub(dsp_mul(s0, wj), s1, wi) + (1 << 30)) >> 31);
        dst[j] = (s32)((dsp_madd(dsp_mul(s0, wi), s1, wj) + (1 << 30)) >> 31);
    }
}

/* the window halves of a shape: long and short, the full 2 x n rising window as FFmpeg's tables */
static void win_get(int kb, const s32 **lw, const s32 **sw)
{
    *lw = kb ? aac_kbd_long : aac_sine_long;
    *sw = kb ? aac_kbd_short : aac_sine_short;
}

/* the IMDCT of channel spectrum in (in place) and the overlap with the slot's history: out[1024] */
static void imdct_window(const struct ics *s, struct chan *c, s32 *in, s32 *out)
{
    const s32 *lw, *sw, *lwp, *swp;
    s32 temp[128];
    win_get(s->kb, &lw, &sw);
    win_get(c->pkb, &lwp, &swp);
    if (s->ws == EIGHT_SHORT)
        for (int i = 0; i < 1024; i += 128)
            imdct_half(in + i, 256);
    else
        imdct_half(in, 2048);
    s32 *buf = in, *saved = c->saved;
    if ((c->pws == ONLY_LONG || c->pws == LONG_STOP) && (s->ws == ONLY_LONG || s->ws == LONG_START)) {
        fmul_window(out, saved, buf, lwp, 512);
    } else {
        memcpy(out, saved, 448 * sizeof(s32));
        if (s->ws == EIGHT_SHORT) {
            fmul_window(out + 448 + 0 * 128, saved + 448, buf + 0 * 128, swp, 64);
            fmul_window(out + 448 + 1 * 128, buf + 0 * 128 + 64, buf + 1 * 128, sw, 64);
            fmul_window(out + 448 + 2 * 128, buf + 1 * 128 + 64, buf + 2 * 128, sw, 64);
            fmul_window(out + 448 + 3 * 128, buf + 2 * 128 + 64, buf + 3 * 128, sw, 64);
            fmul_window(temp, buf + 3 * 128 + 64, buf + 4 * 128, sw, 64);
            memcpy(out + 448 + 4 * 128, temp, 64 * sizeof(s32));
        } else {
            fmul_window(out + 448, saved + 448, buf, swp, 64);
            memcpy(out + 576, buf + 64, 448 * sizeof(s32));
        }
    }
    if (s->ws == EIGHT_SHORT) {
        memcpy(saved, temp + 64, 64 * sizeof(s32));
        fmul_window(saved + 64, buf + 4 * 128 + 64, buf + 5 * 128, sw, 64);
        fmul_window(saved + 192, buf + 5 * 128 + 64, buf + 6 * 128, sw, 64);
        fmul_window(saved + 320, buf + 6 * 128 + 64, buf + 7 * 128, sw, 64);
        memcpy(saved + 448, buf + 7 * 128 + 64, 64 * sizeof(s32));
    } else if (s->ws == LONG_START) {
        memcpy(saved, buf + 512, 448 * sizeof(s32));
        memcpy(saved + 448, buf + 7 * 128 + 64, 64 * sizeof(s32));
    } else {
        memcpy(saved, buf + 512, 512 * sizeof(s32));
    }
}

/* the window of a slot's channel parsed: what the next frame overlaps with */
static void note_window(int slot, const struct ics *s)
{
    if (slot < 0)
        return;
    struct chan *c = &slots[slot];
    c->pws = c->ws;
    c->pkb = c->kb;
    c->ws = (u8)s->ws;
    c->kb = (u8)s->kb;
}

/* ---- the individual channel stream ---- */
static int ics_info(struct aac_bits *b, struct ics *s)
{
    if (aac_get1(b))                            /* reserved */
        return -1;
    s->ws = (int)aac_get(b, 2);
    s->kb = (int)aac_get1(b);
    s->ngroups = 1;
    s->group_len[0] = 1;
    if (s->ws == EIGHT_SHORT) {
        s->max_sfb = (int)aac_get(b, 4);
        for (int i = 0; i < 7; i++) {
            if (aac_get1(b))
                s->group_len[s->ngroups - 1]++;
            else
                s->group_len[s->ngroups++] = 1;
        }
        s->nwin = 8;
        s->swb = aac_swb_short[cfg.sri];
        s->num_swb = aac_num_swb_short[cfg.sri];
        s->tns_max = aac_tns_max_short[cfg.sri];
    } else {
        s->max_sfb = (int)aac_get(b, 6);
        s->nwin = 1;
        s->swb = aac_swb_long[cfg.sri];
        s->num_swb = aac_num_swb_long[cfg.sri];
        s->tns_max = aac_tns_max_long[cfg.sri];
        if (aac_get1(b))                        /* predictor_data_present: Main / LTP only */
            return -1;
    }
    return s->max_sfb > s->num_swb ? -1 : 0;
}

static int section_data(struct aac_bits *b, const struct ics *s, u8 *bt)
{
    int bits = s->ws == EIGHT_SHORT ? 3 : 5, esc = (1 << bits) - 1;
    for (int g = 0; g < s->ngroups; g++) {
        int k = 0;
        while (k < s->max_sfb) {
            int end = k, inc, t = (int)aac_get(b, 4);
            if (t == 12)
                return -1;
            do {
                inc = (int)aac_get(b, bits);
                end += inc;
                if (end > s->max_sfb || aac_left(b) < 0)
                    return -1;
            } while (inc == esc);
            while (k < end)
                bt[g * s->max_sfb + k++] = (u8)t;
        }
    }
    return 0;
}

static int scale_factors(struct aac_bits *b, const struct ics *s, const u8 *bt, s16 *sf, int gain)
{
    int off[3] = {gain, gain - 90, 0}, noise_first = 1;
    for (int g = 0; g < s->ngroups; g++)
        for (int k = 0; k < s->max_sfb; k++) {
            int i = g * s->max_sfb + k, d;
            switch (bt[i]) {
            case ZERO_BT:
                sf[i] = 0;
                break;
            case INTENSITY_BT:
            case INTENSITY_BT2:
                if ((d = aac_huff(b, aac_huff_sf, AAC_HUFF_SF_ROOT)) < 0)
                    return -1;
                off[2] += d - 60;
                if (off[2] < -155 || off[2] > 100)
                    return -1;
                sf[i] = (s16)off[2];
                break;
            case NOISE_BT:
                if (noise_first) {
                    noise_first = 0;
                    off[1] += (int)aac_get(b, 9) - 256;
                } else {
                    if ((d = aac_huff(b, aac_huff_sf, AAC_HUFF_SF_ROOT)) < 0)
                        return -1;
                    off[1] += d - 60;
                }
                if (off[1] < -100 || off[1] > 155)
                    return -1;
                sf[i] = (s16)off[1];
                break;
            default:
                if ((d = aac_huff(b, aac_huff_sf, AAC_HUFF_SF_ROOT)) < 0)
                    return -1;
                off[0] += d - 60;
                if ((unsigned)off[0] > 255)
                    return -1;
                sf[i] = (s16)off[0];
                break;
            }
        }
    return 0;
}

static int tns_data(struct aac_bits *b, const struct ics *s, int ch)
{
    int is8 = s->ws == EIGHT_SHORT, maxo = is8 ? 7 : 12;
    for (int w = 0; w < s->nwin; w++) {
        tns[ch].n_filt[w] = (u8)aac_get(b, 2 - is8);
        if (!tns[ch].n_filt[w])
            continue;
        int res = (int)aac_get1(b);
        tns[ch].res[w] = (u8)res;
        for (int f = 0; f < tns[ch].n_filt[w]; f++) {
            tns[ch].length[w][f] = (u8)aac_get(b, 6 - 2 * is8);
            int order = (int)aac_get(b, 5 - 2 * is8);
            if (order > maxo)
                return -1;
            tns[ch].order[w][f] = (u8)order;
            if (order) {
                tns[ch].dir[w][f] = (u8)aac_get1(b);
                int comp = (int)aac_get1(b), len = res + 3 - comp;
                tns[ch].comp[w][f] = (u8)comp;
                for (int i = 0; i < order; i++)
                    tns[ch].coef[w][f][i] = (u8)((2 * comp + res) * 16 + aac_get(b, len));
            }
        }
    }
    return 0;
}

/* the quantised spectral data into spec (integers), sections of codebook bt */
static int spectral_data(struct aac_bits *b, const struct ics *s, const u8 *bt, s32 *coef)
{
    const u16 *off = s->swb;
    for (int w = 0; w < s->nwin; w++)
        memset(coef + w * 128 + off[s->max_sfb], 0, (size_t)((1024 / s->nwin) - off[s->max_sfb]) * sizeof(s32));
    int idx = 0;
    s32 *gbase = coef;
    for (int g = 0; g < s->ngroups; g++) {
        for (int k = 0; k < s->max_sfb; k++, idx++) {
            int cb = bt[idx], len = off[k + 1] - off[k];
            s32 *cf = gbase + off[k];
            if (cb == ZERO_BT || cb >= NOISE_BT) {
                for (int w = 0; w < s->group_len[g]; w++, cf += 128)
                    memset(cf, 0, (size_t)len * sizeof(s32));
                continue;
            }
            const u16 *t = aac_huff_spec[cb - 1];
            for (int w = 0; w < s->group_len[g]; w++, cf += 128) {
                s32 *p = cf;
                if (cb <= 4) {
                    for (int n = 0; n < len; n += 4, p += 4) {
                        int c = aac_huff(b, t, AAC_HUFF_SPEC_ROOT);
                        if (c < 0)
                            return -1;
                        unsigned u = (unsigned)c;
                        int v[4] = {(int)(u / 27), (int)(u / 9 % 3), (int)(u / 3 % 3), (int)(u % 3)};
                        for (int i = 0; i < 4; i++) {
                            if (cb <= 2)
                                v[i] -= 1;
                            else if (v[i] && aac_get1(b))
                                v[i] = -v[i];
                            p[i] = v[i];
                        }
                    }
                } else {
                    int mod = cb <= 6 ? 9 : cb <= 8 ? 8 : cb <= 10 ? 13 : 17;
                    for (int n = 0; n < len; n += 2, p += 2) {
                        int c = aac_huff(b, t, AAC_HUFF_SPEC_ROOT);
                        if (c < 0)
                            return -1;
                        unsigned u = (unsigned)c;
                        int v[2] = {(int)(u / (unsigned)mod), (int)(u % (unsigned)mod)};
                        if (cb <= 6) {
                            v[0] -= 4;
                            v[1] -= 4;
                        } else {
                            int neg0 = v[0] && aac_get1(b), neg1 = v[1] && aac_get1(b);
                            for (int i = 0; i < 2 && cb == 11; i++) {
                                if (v[i] == 16) {
                                    int nb = 0;
                                    while (aac_get1(b)) {
                                        if (++nb > 8)
                                            return -1;
                                    }
                                    v[i] = (1 << (nb + 4)) + (int)aac_get(b, nb + 4);
                                }
                            }
                            if (neg0)
                                v[0] = -v[0];
                            if (neg1)
                                v[1] = -v[1];
                        }
                        p[0] = v[0];
                        p[1] = v[1];
                    }
                }
            }
            if (aac_left(b) < 0)
                return -1;
        }
        gbase += 128 * s->group_len[g];
    }
    return 0;
}

static u32 lcg(void)
{
    rnd = rnd * 1664525u + 1013904223u;
    return rnd;
}

/* the dequantisation of the integers in coef (and PNS noise) */
static void dequant(const struct ics *s, const u8 *bt, const s16 *sf, s32 *coef)
{
    const u16 *off = s->swb;
    int idx = 0;
    s32 *gbase = coef;
    for (int g = 0; g < s->ngroups; g++) {
        for (int k = 0; k < s->max_sfb; k++, idx++) {
            int len = off[k + 1] - off[k];
            s32 *cf = gbase + off[k];
            if (bt[idx] == NOISE_BT) {
                /* noise of energy 2^(nrg / 2) (the standard's scale; x 4 here) */
                int nrg = sf[idx] + 8, e = nrg >> 2;
                s32 gq = pow2q[nrg & 3];
                for (int w = 0; w < s->group_len[g]; w++, cf += 128) {
                    u64 en = 0;
                    for (int i = 0; i < len; i++) {
                        s32 r = (s32)lcg() >> 8;
                        cf[i] = r;
                        en += (u64)((s64)r * r);
                    }
                    u32 rt = aac_isqrt64(en);
                    if (!rt)
                        continue;
                    int s1 = clz32(rt);                 /* rt << s1 in [2^31, 2^32) */
                    u64 nrm = (u64)rt << s1;
                    u32 inv = (u32)(((u64)1 << 62) / nrm);  /* 2^62 / (rt 2^s1), in (2^30, 2^31] */
                    for (int i = 0; i < len; i++) {
                        s64 v = ((s64)cf[i] * inv) >> 24;   /* r / rt x 2^(38 - s1) */
                        v = (v * gq) >> 30;
                        cf[i] = shr_sat(v, 38 - s1 - e);
                    }
                }
                continue;
            }
            if (bt[idx] == ZERO_BT || bt[idx] > NOISE_BT)
                continue;
            int t = sf[idx] - 100 + 8, e = t >> 2;
            s32 gq = pow2q[t & 3];
            for (int w = 0; w < s->group_len[g]; w++, cf += 128)
                for (int i = 0; i < len; i++) {
                    s32 q = cf[i];
                    if (!q)
                        continue;
                    int fr;
                    s32 m = pow43_of((u32)(q < 0 ? -q : q), &fr);
                    s32 v = shr_sat((s64)m * gq, fr + 30 - e);
                    cf[i] = q < 0 ? -v : v;
                }
        }
        gbase += 128 * s->group_len[g];
    }
}

static int ics_decode(struct aac_bits *b, int ch, int common, int slot)
{
    struct ics *s = &ics[ch];
    int gain = (int)aac_get(b, 8);
    if (!common) {
        if (ics_info(b, s))
            return -1;
        note_window(slot, s);
    }
    if (section_data(b, s, band_type[ch]) || scale_factors(b, s, band_type[ch], sfac[ch], gain))
        return -1;
    pulse.n = 0;
    if (aac_get1(b)) {                          /* pulse_data_present */
        if (s->ws == EIGHT_SHORT)
            return -1;
        pulse.n = (int)aac_get(b, 2) + 1;
        int k = (int)aac_get(b, 6);
        if (k >= s->num_swb)
            return -1;
        int pos = s->swb[k];
        for (int i = 0; i < pulse.n; i++) {
            pos += (int)aac_get(b, 5);
            if (pos >= 1024)
                return -1;
            pulse.pos[i] = (u16)pos;
            pulse.amp[i] = (u8)aac_get(b, 4);
        }
    }
    tns[ch].present = (int)aac_get1(b);
    if (tns[ch].present && tns_data(b, s, ch))
        return -1;
    if (aac_get1(b))                            /* gain_control_data_present: SSR only */
        return -1;
    if (spectral_data(b, s, band_type[ch], spec[ch]))
        return -1;
#ifdef AAC_DEBUG
    {
        int pns = 0, is = 0;
        for (int i = 0; i < s->ngroups * s->max_sfb; i++)
            pns |= band_type[ch][i] == NOISE_BT, is |= band_type[ch][i] >= INTENSITY_BT2;
        fprintf(stderr, "ics ws %d tns %d pns %d is %d pulse %d common %d\n", s->ws, tns[ch].present, pns, is,
                pulse.n > 0, common);
    }
#endif
    for (int i = 0; i < pulse.n; i++) {
        int k = 0;
        while (s->swb[k + 1] <= pulse.pos[i])
            k++;
        if (k >= s->max_sfb || band_type[ch][k] == NOISE_BT || band_type[ch][k] == ZERO_BT ||
            band_type[ch][k] >= INTENSITY_BT2)
            continue;
        s32 *c = &spec[ch][pulse.pos[i]];
        *c = *c > 0 ? *c + pulse.amp[i] : *c - pulse.amp[i];
    }
    dequant(s, band_type[ch], sfac[ch], spec[ch]);
    return 0;
}

/* TNS: the all-pole filters on the spectrum (LPC from the reflection coefficients, Q24) */
static void tns_apply(int ch)
{
    const struct ics *s = &ics[ch];
    int mmm = s->tns_max < s->max_sfb ? s->tns_max : s->max_sfb;
    s32 *coef = spec[ch];
    if (!mmm)
        return;
    for (int w = 0; w < s->nwin; w++) {
        int bottom = s->num_swb;
        for (int f = 0; f < tns[ch].n_filt[w]; f++) {
            int top = bottom, order = tns[ch].order[w][f];
            bottom = top - tns[ch].length[w][f];
            if (bottom < 0)
                bottom = 0;
            if (!order)
                continue;
            s32 lpc[12], tmp[12];
            for (int i = 0; i < order; i++) {
                s32 r = -aac_tns_coef[tns[ch].coef[w][f][i]];       /* Q31 */
                lpc[i] = r >> 7;                                     /* Q24 */
                for (int j = 0; j < (i + 1) >> 1; j++) {
                    s32 fj = lpc[j], bj = lpc[i - 1 - j];
                    tmp[j] = sat32(fj + (((s64)r * bj) >> 31));
                    tmp[i - 1 - j] = sat32(bj + (((s64)r * fj) >> 31));
                }
                for (int j = 0; j < (i + 1) >> 1; j++) {
                    lpc[j] = tmp[j];
                    lpc[i - 1 - j] = tmp[i - 1 - j];
                }
            }
            int start = s->swb[bottom < mmm ? bottom : mmm], end = s->swb[top < mmm ? top : mmm];
            int size = end - start, inc = 1;
            if (size <= 0)
                continue;
            if (tns[ch].dir[w][f]) {
                inc = -1;
                start = end - 1;
            }
            s32 *c = coef + w * 128 + start;
            for (int m = 0; m < size; m++, c += inc) {
                s64 a = (s64)*c * (1 << 24);
                int lim = m < order ? m : order;
                for (int i = 1; i <= lim; i++)
                    a -= (s64)c[-i * inc] * lpc[i - 1];
                a >>= 24;
                *c = a > (1 << 29) ? 1 << 29 : a < -(1 << 29) ? -(1 << 29) : (s32)a;
            }
        }
    }
}

/* ---- the channel layout and the stereo mix ---- */
static s32 out_gain = 1 << 30;                  /* the mix's level after SBR, Q30 */

static AAC_COLD void layout_default(struct layout *l, int chcfg)
{
    static const u8 ns[8] = {0, 1, 0, 1, 2, 1, 1, 1}, nc[8] = {0, 0, 1, 1, 1, 2, 2, 3};
    memset(l, 0, sizeof(*l));
    if (chcfg < 1 || chcfg > 7)
        return;
    l->known = 1;
    l->nsce = ns[chcfg];
    l->ncpe = nc[chcfg];
    memcpy(l->sce, aac_lay_sce[chcfg], 2);
    memcpy(l->cpe, aac_lay_cpe[chcfg], 3);
}

/* program_config_element (b at its start, after the element id); align: the byte alignment's origin */
static AAC_COLD int pce_parse(struct aac_bits *b, struct layout *l, int *sri, u32 align)
{
    int nf, ns, nb, nl, na, nc, fs = 0, fc = 0;
    struct { u8 cpe, tag; } el[48];
    aac_get(b, 4 + 2);                          /* tag, object type */
    *sri = (int)aac_get(b, 4);
    nf = (int)aac_get(b, 4);
    ns = (int)aac_get(b, 4);
    nb = (int)aac_get(b, 4);
    nl = (int)aac_get(b, 2);
    na = (int)aac_get(b, 3);
    nc = (int)aac_get(b, 4);
    if (aac_get1(b))
        aac_get(b, 4);
    if (aac_get1(b))
        aac_get(b, 4);
    if (aac_get1(b))
        aac_get(b, 3);
    for (int i = 0; i < nf + ns + nb; i++) {
        el[i].cpe = (u8)aac_get1(b);
        el[i].tag = (u8)aac_get(b, 4);
    }
    b->pos += (u32)(4 * nl + 4 * na + 5 * nc);   /* LFE, data and coupling elements */
    b->pos += (8 - ((b->pos - align) & 7)) & 7;
    int cm = (int)aac_get(b, 8);
    b->pos += 8 * (u32)cm;
    if (aac_left(b) < 0)
        return -1;
    memset(l, 0, sizeof(*l));
    l->known = 1;
    for (int i = 0; i < nf; i++)
        fs += !el[i].cpe, fc += el[i].cpe;
    for (int i = 0; i < nf + ns + nb && l->nsce < MAXEL && l->ncpe < MAXEL; i++) {
        int front = i < nf;
        if (el[i].cpe)
            l->cpe[l->ncpe++] = front ? R_FRONT : R_SURR;
        else if (front) {
            int first = l->nsce == 0;
            if (!fc && fs == 2 && !ns && !nb)   /* dual mono: the first on both sides */
                l->sce[l->nsce++] = first ? R_MONO : R_IGNORE;
            else if (!fc && fs == 1 && !ns && !nb)
                l->sce[l->nsce++] = R_MONO;
            else
                l->sce[l->nsce++] = first && (fs & 1) ? R_C : R_IGNORE;
        } else
            l->sce[l->nsce++] = R_SURR_MONO;
    }
    return 0;
}

/* the gains of a role into L and R (Q30): Lo = (L + 0.707 C + 0.707 Ls) / (1 + 0.707 + 0.707) as ac3.c */
/* the SBR shape of the layout: 0 no centre or surround (one SBR unit: the stereo mix), 1 multichannel with at
   most AAC_SBR_UNITS elements of at most AAC_SBR_CH channels (one SBR unit per element, each element's SBR on
   its own channels, then mixed to Lo/Ro), 2 multichannel beyond that (defined fallback: the core upsampled
   alone) */
static int sbr_shape(void)
{
    const struct layout *l = &cfg.lay;
    int mc = 0;
    for (int i = 0; i < l->nsce; i++)
        mc |= l->sce[i] == R_C || l->sce[i] == R_SURR_MONO;
    for (int i = 0; i < l->ncpe; i++)
        mc |= l->cpe[i] == R_SURR;
    if (!mc)
        return 0;
    return l->nsce + l->ncpe <= AAC_SBR_UNITS && l->nsce + 2 * l->ncpe <= AAC_SBR_CH ? 1 : 2;
}

/* shape 1: each SBR element's unscaled core output (1024 a channel) waits for block_out() in its unit's slot */
static s32 ebuf[AAC_SBR_UNITS][2][1024];
static struct { int role, nch, base; } mel[AAC_SBR_UNITS];
static int mel_n;                           /* the units of this block */
static int blk_shape;                       /* sbr_shape() when the block began (a PCE may change it) */
static s16 msbr[2 * 2048];                  /* one element's SBR output, S16 stereo */

static void role_gains(const struct layout *l, int role, s32 *gl, s32 *gr)
{
    int has_c = 0, has_s = 0, n = 0;
    for (int i = 0; i < l->nsce; i++)
        has_c |= l->sce[i] == R_C, has_s |= l->sce[i] == R_SURR_MONO;
    for (int i = 0; i < l->ncpe; i++)
        has_s |= l->cpe[i] == R_SURR;
    const s32 one = 1 << 30, m3 = 759250125;    /* 0.7071 */
    s32 c = has_c ? m3 : 0, s = has_s ? m3 : 0;
    s32 norm = (s32)(((s64)one << 30) / ((s64)one + c + s));
    (void)n;
    out_gain = one;
    if (sbr_on && (has_c || has_s)) {           /* SBR runs on the mix: unnormalised, scaled after */
        out_gain = norm;
        norm = one;
    }
    *gl = *gr = 0;
#ifdef AAC_DEBUG
    if (getenv("GAINDBG"))
        fprintf(stderr, "role %d has_c %d has_s %d out_gain %d norm %d sbr_on %d\n", role, has_c, has_s, out_gain, norm, sbr_on);
#endif
    switch (role) {
    case R_MONO: *gl = *gr = one; break;
    case R_FRONT: *gl = norm; *gr = norm; break;    /* ch0 -> L, ch1 -> R */
    case R_C: *gl = *gr = mul30(c, norm); break;
    case R_SURR: *gl = *gr = mul30(s, norm); break;
    case R_SURR_MONO: *gl = *gr = mul30(mul30(s, m3), norm); break;
    }
#ifdef AAC_DEBUG
    if (getenv("SOLO")) {                       /* one role alone at unit gain: per channel checks */
        out_gain = one;
        *gl = *gr = role == atoi(getenv("SOLO")) ? one : 0;
    }
#endif
}

/* ---- frame decoding ---- */
struct blockstate {
    int nsce, ncpe, slot, primary_done;
    int pend_n, pend_slot, pend_role;           /* the last element's channels, output at the next one / END */
    int last_primary, last_nch;                 /* the element just decoded: SBR may follow in a FIL */
    int sbr_parsed, mono;
    int multi;                                  /* SBR shape 1: an SBR unit per element */
    int nunit, nbase;                           /* shape 1: units and channel states taken so far */
    int pend_unit, pend_base, last_unit;        /* the pending element's unit and states; last_unit -1: none */
};

/* the SBR unit of an element just decoded (shape 1: the next unit and its channel states; else unit 0) */
static void take_unit(struct blockstate *st, int nch)
{
    st->last_unit = st->pend_unit = st->multi ? st->nunit++ : 0;
    st->pend_base = st->multi ? st->nbase : 0;
    if (st->multi)
        st->nbase += nch;
}

/* channel side of an element with role (gains gl, gr) mixed into acc */
static void mix_core(const s32 *out, int role, int side, s32 gl, s32 gr)
{
    if (role == R_FRONT || role == R_SURR) {
        s32 g = side ? gr : gl, *a = acc[side];
        for (int i = 0; i < 1024; i++)
            a[i] = sat32((s64)a[i] + mul30(out[i], g));
    } else {
        for (int i = 0; i < 1024; i++) {
            acc[0][i] = sat32((s64)acc[0][i] + mul30(out[i], gl));
            acc[1][i] = sat32((s64)acc[1][i] + mul30(out[i], gr));
        }
    }
}

/* channel ch of an element (spectrum in spec[ch]): TNS, IMDCT into the slot's history, mix */
static void channel_out(int ch, int slot, int role, int side)
{
    if (tns[ch].present)
        tns_apply(ch);
    s32 *out = aac_scratch + 2048;
    imdct_window(&ics[ch], &slots[slot], spec[ch], out);
    s32 gl, gr;
    role_gains(&cfg.lay, role, &gl, &gr);
    mix_core(out, role, side, gl, gr);
}

/* the pending element's IMDCT and mix: deferred so that a bad frame leaves the history as it was.  Shape 1:
   the IMDCT only, into the element's unit (mixed in block_out) */
static void flush(struct blockstate *st)
{
    if (st->multi) {
        for (int i = 0; i < st->pend_n; i++) {
            if (tns[i].present)
                tns_apply(i);
            imdct_window(&ics[i], &slots[st->pend_slot + i], spec[i], ebuf[st->pend_unit][i]);
        }
        if (st->pend_n) {
            mel[st->pend_unit].role = st->pend_role;
            mel[st->pend_unit].nch = st->pend_n;
            mel[st->pend_unit].base = st->pend_base;
            mel_n = st->pend_unit + 1;
        }
    } else
        for (int i = 0; i < st->pend_n; i++)
            channel_out(i, st->pend_slot + i, st->pend_role, i);
    st->pend_n = 0;
}

/* the role of the next element of a type, -1: not in the layout (FFmpeg fails such frames) */
static int role_of(struct blockstate *st, int type)
{
    struct layout *l = &cfg.lay;
    if (!l->known) {                            /* no config: the first element as mono / stereo */
        if (st->nsce + st->ncpe)
            return R_IGNORE;
        return type == SCE ? R_MONO : R_FRONT;
    }
    if (cfg.chcfg == 0)                         /* PCE: elements past it ignored */
        return type == SCE ? (st->nsce < l->nsce ? l->sce[st->nsce] : R_IGNORE)
                           : (st->ncpe < l->ncpe ? l->cpe[st->ncpe] : R_IGNORE);
    if (type == LFE)
        return cfg.chcfg >= 4 ? R_IGNORE : -1;
    if (type == SCE) {
        if (st->nsce < l->nsce)
            return l->sce[st->nsce];
        return cfg.chcfg >= 4 && st->nsce == l->nsce ? R_IGNORE : -1;     /* an LFE coded as SCE */
    }
    if (cfg.chcfg == 1 && !st->nsce && !st->ncpe)
        return R_FRONT;                         /* stereo signalled as mono */
    return st->ncpe < l->ncpe ? l->cpe[st->ncpe] : -1;
}

static int element_sce(struct aac_bits *b, struct blockstate *st, int lfe)
{
    aac_get(b, 4);
    int role = role_of(st, lfe ? LFE : SCE);
    if (role < 0)
        return -1;
    flush(st);
    if (ics_decode(b, 0, 0, role != R_IGNORE && st->slot < NSLOT ? st->slot : -1))
        return -1;
    if (!lfe)
        st->nsce++;
    st->last_primary = 0;
    st->last_nch = 1;
    st->last_unit = -1;
    if (role != R_IGNORE && st->slot < NSLOT) {
        if (role == R_MONO && !st->primary_done) {
            st->primary_done = 1;
            st->last_primary = 1;
            st->mono = 1;
        }
        st->pend_n = 1;
        st->pend_slot = st->slot++;
        st->pend_role = role;
        take_unit(st, 1);
    }
    return 0;
}

static void ms_is(int ms_present)
{
    const struct ics *s = &ics[0];
    const u16 *off = s->swb;
    s32 *c0 = spec[0], *c1 = spec[1];
    for (int g = 0, idx = 0; g < s->ngroups; g++) {
        for (int k = 0; k < s->max_sfb; k++, idx++) {
            int t0 = band_type[0][idx], t1 = band_type[1][idx];
            if (ms_present && ms_mask[idx] && t0 < NOISE_BT && t1 < NOISE_BT)
                for (int w = 0; w < s->group_len[g]; w++)
                    for (int i = off[k] + w * 128; i < off[k + 1] + w * 128; i++) {
                        s32 a = c0[i], d = c1[i];
                        c0[i] = a + d;
                        c1[i] = a - d;
                    }
            if (t1 == INTENSITY_BT || t1 == INTENSITY_BT2) {
                int c = t1 == INTENSITY_BT ? 1 : -1;
                if (ms_present && ms_mask[idx])
                    c = -c;
                int pos = -sfac[1][idx];        /* gain 2^(pos / 4) */
                s32 gq = pow2q[pos & 3];
                int e = pos >> 2;
                for (int w = 0; w < s->group_len[g]; w++)
                    for (int i = off[k] + w * 128; i < off[k + 1] + w * 128; i++) {
                        s32 v = shr_sat((s64)c0[i] * gq, 30 - e);
                        c1[i] = c > 0 ? v : -v;
                    }
            }
        }
        c0 += 128 * s->group_len[g];
        c1 += 128 * s->group_len[g];
    }
}

static int element_cpe(struct aac_bits *b, struct blockstate *st)
{
    int common, ms_present = 0;
    aac_get(b, 4);
    int role = role_of(st, CPE), slot = role > R_IGNORE && st->slot + 1 < NSLOT ? st->slot : -1;
    if (role < 0)
        return -1;
    flush(st);
    common = (int)aac_get1(b);
    if (common) {
        if (ics_info(b, &ics[0]))
            return -1;
        ics[1] = ics[0];
        note_window(slot, &ics[0]);
        note_window(slot < 0 ? -1 : slot + 1, &ics[0]);
        ms_present = (int)aac_get(b, 2);
        if (ms_present == 3)
            return -1;
        int n = ics[0].ngroups * ics[0].max_sfb;
        for (int i = 0; i < n; i++)
            ms_mask[i] = ms_present == 2 ? 1 : ms_present == 1 ? (u8)aac_get1(b) : 0;
    }
    if (ics_decode(b, 0, common, slot) || ics_decode(b, 1, common, slot < 0 ? -1 : slot + 1))
        return -1;
    if (common)
        ms_is(ms_present);
    else                                        /* intensity stereo needs a common window */
        for (int i = 0; i < ics[1].ngroups * ics[1].max_sfb; i++)
            if (band_type[1][i] >= INTENSITY_BT2)
                return -1;
    st->ncpe++;
    st->last_primary = 0;
    st->last_nch = 2;
    st->last_unit = -1;
    if (role != R_IGNORE && st->slot + 1 < NSLOT) {
        if (role == R_FRONT && !st->primary_done) {
            st->primary_done = 1;
            st->last_primary = 1;
        }
        st->pend_n = 2;
        st->pend_slot = st->slot;
        st->pend_role = role;
        st->slot += 2;
        take_unit(st, 2);
    }
    return 0;
}

static int element_cce(struct aac_bits *b)
{
    int num_coupled, num_gain = 0, point, cge;
    aac_get(b, 4);
    point = 2 * (int)aac_get1(b);
    num_coupled = (int)aac_get(b, 3);
    for (int c = 0; c <= num_coupled; c++) {
        num_gain++;
        if (aac_get1(b)) {
            aac_get(b, 4);
            if (aac_get(b, 2) == 3)
                num_gain++;
        } else
            aac_get(b, 4);
    }
    point += (int)aac_get1(b) || (point >> 1);
    aac_get(b, 1 + 2);                          /* gain_element_sign, scale */
    if (ics_decode(b, 1, 0, -1))
        return -1;
    for (int c = 1; c < num_gain; c++) {
        cge = point == 3 ? 1 : (int)aac_get1(b);    /* after the IMDCT: one common gain */
        if (cge) {
            if (aac_huff(b, aac_huff_sf, AAC_HUFF_SF_ROOT) < 0)
                return -1;
        } else
            for (int i = 0; i < ics[1].ngroups * ics[1].max_sfb; i++)
                if (band_type[1][i] != ZERO_BT && aac_huff(b, aac_huff_sf, AAC_HUFF_SF_ROOT) < 0)
                    return -1;
    }
    return 0;
}

/* one raw_data_block: the stereo mix into acc, SBR data handed to aac_sbr.c */
static int raw_block(struct aac_bits *b, u32 align)
{
    struct blockstate st;
    memset(&st, 0, sizeof(st));
    blk_shape = sbr_shape();
    st.multi = blk_shape == 1;
    st.last_unit = -1;
    mel_n = 0;
    memset(acc, 0, 2 * 1024 * sizeof(s32));
    for (;;) {
        if (aac_left(b) < 3)
            return -1;
        int id = (int)aac_get(b, 3), r = 0;
#ifdef AAC_DEBUG
        if (getenv("EDBG"))
            fprintf(stderr, "el %d at %u\n", id, (unsigned)b->pos);
#endif
        if (id == CCE) {                        /* only a PCE layout has room for coupling channels */
            if (cfg.chcfg)
                return -1;
            flush(&st);
        }
        switch (id) {
        case SCE:
        case LFE:
            r = element_sce(b, &st, id == LFE);
            break;
        case CPE:
            r = element_cpe(b, &st);
            break;
        case CCE:
            r = element_cce(b);
            st.last_primary = 0;
            st.last_unit = -1;
            break;
        case DSE: {
            aac_get(b, 4);
            int al = (int)aac_get1(b), n = (int)aac_get(b, 8);
            if (n == 255)
                n += (int)aac_get(b, 8);
            if (al)
                b->pos += (8 - ((b->pos - align) & 7)) & 7;
            b->pos += 8 * (u32)n;
            break;
        }
        case PCE: {
            struct layout l;
            int sri;
            r = pce_parse(b, &l, &sri, align);
            if (!r && cfg.chcfg == 0 && !cfg.lay.known)
                cfg.lay = l;
            break;
        }
        case FIL: {
            int n = (int)aac_get(b, 4);
            if (n == 15)
                n += (int)aac_get(b, 8) - 1;
            if (n > 0) {
                u32 start = b->pos;
                int type = (int)aac_get(b, 4);
#ifdef AAC_DEBUG
                if (getenv("EDBG"))
                    fprintf(stderr, "fil type %d n %d\n", type, n);
#endif
                if ((type == 13 || type == 14) && cfg.aot == 2 && cfg.sbr != 0) {
                    if (st.multi && st.last_unit >= 0) {        /* the element's own unit; no PS */
                        if (cfg.sbr < 0)
                            cfg.sbr = 1;
                        aac_sbr_select(st.pend_unit, st.last_nch, st.pend_base);
                        aac_sbr_parse(b, n, type == 14, st.last_nch, cfg.rate, 0);
                        st.sbr_parsed = 1;
                    } else if (!st.multi && st.last_primary) {
                        if (cfg.sbr < 0)
                            cfg.sbr = 1;
                        aac_sbr_select(0, 2, 0);
                        aac_sbr_parse(b, n, type == 14, st.mono ? 1 : st.last_nch, cfg.rate, cfg.ps != 0);
                        st.sbr_parsed = 1;
                    }
                }
                b->pos = start + 8 * (u32)n;
            }
            break;
        }
        case END:
            if (aac_left(b) < 0)
                return -1;
            if (!st.nsce && !st.ncpe)
                return -1;
            flush(&st);
            b->pos += (8 - ((b->pos - align) & 7)) & 7;
            return st.mono ? 1 : 2;
        }
        if (r || aac_left(b) < 0) {
#ifdef AAC_DEBUG
            fprintf(stderr, "element %d failed r %d left %d\n", id, r, aac_left(b));
#endif
            return -1;
        }
    }
}

/* ---- configuration parsing ---- */
static u32 latm_value(struct aac_bits *b)
{
    int n = (int)aac_get(b, 2);
    u32 v = 0;
    for (int i = 0; i <= n; i++)
        v = v << 8 | aac_get(b, 8);
    return v;
}

static AAC_COLD int get_aot(struct aac_bits *b)
{
    int a = (int)aac_get(b, 5);
    return a == 31 ? 32 + (int)aac_get(b, 6) : a;
}

static AAC_COLD int get_sri(struct aac_bits *b)
{
    int i = (int)aac_get(b, 4);
    if (i == 15) {
        u32 r = aac_get(b, 24);
        for (i = 0; i < 13 && aac_rates[i] != r; i++)
            ;
    }
    return i;
}

/* AudioSpecificConfig into c; len: its length in bits if known (sync extensions read), else 0 */
static AAC_COLD int asc_parse(struct aac_bits *b, struct config *c, int len)
{
    u32 start = b->pos;
    memset(c, 0, sizeof(*c));
    c->sbr = c->ps = -1;
    c->aot = get_aot(b);
    c->sri = get_sri(b);
    c->chcfg = (int)aac_get(b, 4);
    if (c->aot == 5 || c->aot == 29) {
        c->sbr = 1;
        c->ps = c->aot == 29 ? 1 : -1;      /* AOT 5 leaves PS open, as FFmpeg */
        get_sri(b);                             /* the extension (output) rate: twice the core's */
        c->aot = get_aot(b);
    }
    if (c->aot != 2 || c->sri > 12)
        return -1;
    c->rate = aac_rates[c->sri];
    if (aac_get1(b))                            /* frameLengthFlag: 960 not taken */
        return -1;
    if (aac_get1(b))                            /* dependsOnCoreCoder */
        aac_get(b, 14);
    aac_get1(b);                                /* extensionFlag */
    if (c->chcfg == 0) {
        int sri;
        if (pce_parse(b, &c->lay, &sri, start))
            return -1;
    } else
        layout_default(&c->lay, c->chcfg);
    if (len && c->sbr < 0 && (int)(start + (u32)len - b->pos) >= 16 && aac_show(b, 11) == 0x2b7) {
        aac_get(b, 11);
        if (get_aot(b) == 5) {
            c->sbr = (int)aac_get1(b);
            if (c->sbr) {
                get_sri(b);
                if ((int)(start + (u32)len - b->pos) >= 12 && aac_get(b, 11) == 0x548)
                    c->ps = (int)aac_get1(b);
            }
        }
    }
    if (c->chcfg > 7)
        return -1;
    c->valid = 1;
    return aac_left(b) < 0 ? -1 : 0;
}

/* a configuration taking over: the state goes when it differs */
static AAC_COLD void config_set(const struct config *c)
{
    if (!cfg.valid || c->aot != cfg.aot || c->sri != cfg.sri || c->chcfg != cfg.chcfg ||
        (c->sbr >= 0 && c->sbr != cfg.sbr) || (c->ps >= 0 && c->ps != cfg.ps) ||
        memcmp(&c->lay, &cfg.lay, sizeof(c->lay))) {
#ifdef AAC_DEBUG
        fprintf(stderr, "config: aot %d sri %d chcfg %d sbr %d ps %d\n", c->aot, c->sri, c->chcfg, c->sbr, c->ps);
#endif
        aac_reset();
        latm.have = 1;
        cfg = *c;
    }
}

static AAC_COLD int stream_mux_config(struct aac_bits *b)
{
    struct config c;
    int version = (int)aac_get1(b);
    if (version && aac_get1(b))                 /* audioMuxVersionA */
        return -1;
    if (version)
        latm_value(b);                          /* taraBufferFullness */
    aac_get1(b);                                /* allStreamsSameTimeFraming */
    if (aac_get(b, 6) || aac_get(b, 4) || aac_get(b, 3))    /* numSubFrames, numProgram, numLayer */
        return -1;
    if (version) {
        int len = (int)latm_value(b);
        u32 start = b->pos;
        if (len > aac_left(b) || asc_parse(b, &c, len))
            return -1;
        b->pos = start + (u32)len;
    } else if (asc_parse(b, &c, 0))
        return -1;
    if (aac_get(b, 3))                          /* frameLengthType: only 0 */
        return -1;
    aac_get(b, 8);                              /* latmBufferFullness */
    if (aac_get1(b)) {                          /* otherDataPresent */
        if (version)
            latm_value(b);
        else
            while (aac_get1(b) && aac_left(b) > 0)
                aac_get(b, 8);
        if (!version)
            aac_get(b, 8);
    }
    if (aac_get1(b))                            /* crcCheckPresent */
        aac_get(b, 8);
    if (aac_left(b) < 0)
        return -1;
    latm.version = version;
    config_set(&c);
    return 0;
}

/* ---- output ---- */
static void to_s16(const s32 *in, s16 *out, int n, s32 g)
{
    for (int i = 0; i < n; i++) {
        s64 v = g == 1 << 30 ? in[i] : mul30(in[i], g);
        v = (v + (1 << (AAC_TIME_SHIFT - 1))) >> AAC_TIME_SHIFT;
        out[2 * i] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

static inline s16 add_s16(s16 a, s32 g, s16 x)  /* a + g x, g Q30, rounded, saturated */
{
    s32 v = a + (s32)(((s64)g * x + (1 << 29)) >> 30);
    return (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

/* shape 1: the units' cores mixed to Lo/Ro. Without SBR: at core rate through acc, as channel_out does; with
   SBR: each unit's own SBR at unit gain, then the role's gain times the normalisation, added in S16 */
static void block_out_multi(s16 *out)
{
    if (!sbr_on) {
        for (int u = 0; u < mel_n; u++)
            for (int i = 0; i < mel[u].nch; i++) {
                s32 gl, gr;
                role_gains(&cfg.lay, mel[u].role, &gl, &gr);
                mix_core(ebuf[u][i], mel[u].role, i, gl, gr);
            }
        to_s16(acc[0], out, 1024, out_gain);
        to_s16(acc[1], out + 1, 1024, out_gain);
        return;
    }
    memset(out, 0, 2 * 2048 * sizeof(s16));
    for (int u = 0; u < mel_n; u++) {
        aac_sbr_select(u, mel[u].nch, mel[u].base);
        aac_sbr_apply_unit(mel[u].nch, ebuf[u][0], ebuf[u][1], msbr);
        s32 gl, gr;
        role_gains(&cfg.lay, mel[u].role, &gl, &gr);      /* unnormalised with SBR: out_gain scales the sum */
        gl = mul30(gl, out_gain);
        gr = mul30(gr, out_gain);
        for (int i = 0; i < 2048; i++) {
            out[2 * i] = add_s16(out[2 * i], gl, msbr[2 * i]);
            out[2 * i + 1] = add_s16(out[2 * i + 1], gr, msbr[2 * i + 1]);
        }
    }
    aac_sbr_select(0, 2, 0);
}

/* the block's mix (nch: 1 mono layout, 2) into out: 1024 or 2048 stereo frames */
static void block_out(int nch, s16 *out)
{
    if (blk_shape == 1) {
        block_out_multi(out);
        return;
    }
    if (sbr_on && blk_shape == 2)
        aac_sbr_passthrough();                  /* no SBR on a multichannel mix: the core upsampled alone */
    if (sbr_on) {
        aac_sbr_select(0, 2, 0);
        aac_sbr_apply(nch, acc[0], acc[1], out, out_gain);
    } else {
        to_s16(acc[0], out, 1024, out_gain);
        to_s16(acc[1], out + 1, 1024, out_gain);
    }
}

static int decoded_any;

static void fill_header(struct aac_header *hd, int blocks)
{
    int sbr = cfg.sbr == 1 || (cfg.sbr < 0 && !decoded_any && cfg.rate <= 24000);
    hd->rate = cfg.rate << sbr;
    hd->samples = (u32)(1024 << sbr) * (u32)blocks;
    hd->channels = aac_sbr_ps_used || cfg.ps == 1 ? 2 : cfg.chcfg == 7 ? 8 : cfg.chcfg == 0 ? 2 : cfg.chcfg;
}

int aac_sync(const u8 *p, size_t avail, int latm_mode, struct aac_header *hd)
{
    memset(hd, 0, sizeof(*hd));
    hd->latm = latm_mode;
    if (latm_mode) {
        if (avail < 3 || p[0] != 0x56 || (p[1] & 0xe0) != 0xe0)
            return 0;
        hd->bytes = 3 + ((u32)(p[1] & 0x1f) << 8 | p[2]);
        if (cfg.valid)
            fill_header(hd, 1);
        else {
            hd->rate = 48000;
            hd->samples = 1024;
            hd->channels = 2;
        }
        return 1;
    }
    if (avail < 7 || p[0] != 0xff || (p[1] & 0xf6) != 0xf0)
        return 0;
    int profile = p[2] >> 6, sri = (p[2] >> 2) & 15, chcfg = (p[2] & 1) << 2 | p[3] >> 6;
    u32 len = (u32)(p[3] & 3) << 11 | (u32)p[4] << 3 | p[5] >> 5;
    int crc = !(p[1] & 1), blocks = (p[6] & 3) + 1;
    if (profile != 1 || sri > 12 || len < (u32)(7 + 2 * crc + 2))
        return 0;
    hd->bytes = len;
    if (cfg.valid && cfg.sri == sri && cfg.chcfg == chcfg)
        fill_header(hd, blocks);
    else {
        int sbr = aac_rates[sri] <= 24000;
        hd->rate = aac_rates[sri] << sbr;
        hd->samples = (u32)(1024 << sbr) * (u32)blocks;
        hd->channels = chcfg ? (chcfg == 7 ? 8 : chcfg) : 2;
    }
    return 1;
}

AAC_COLD void aac_reset(void)
{
    memset(slots, 0, sizeof(slots));
    memset(&cfg, 0, sizeof(cfg));
    memset(&latm, 0, sizeof(latm));
    rnd = 0x1f2e3d4c;
    sbr_on = 0;
    decoded_any = 0;
    aac_sbr_reset(0);
}

int aac_decode(const u8 *frame, struct aac_header *hd, s16 *lr)
{
    struct aac_bits b;
    int blocks = 1, crc = 0, err = 0;
    b.buf = frame;
    b.pos = 0;
    b.end = hd->bytes * 8;
    if (hd->latm) {
        if (hd->bytes < 4)
            goto bad;
        b.pos = 24;
        if (!aac_get1(&b)) {                    /* useSameStreamMux */
            if (stream_mux_config(&b))
                goto bad;
        } else if (!latm.have)
            return 1;
        if (!cfg.valid)
            return 1;
        u32 n = 0, t;
        do {
            t = aac_get(&b, 8);
            n += t;
        } while (t == 255 && aac_left(&b) > 0);
        if ((int)(n * 8) > aac_left(&b))
            goto bad;
        b.end = b.pos + n * 8;
    } else {
        if (hd->bytes < 9 || frame[0] != 0xff || (frame[1] & 0xf6) != 0xf0)
            goto bad;
        struct config c;
        memset(&c, 0, sizeof(c));
        c.aot = (frame[2] >> 6) + 1;
        c.sri = (frame[2] >> 2) & 15;
        c.chcfg = (frame[2] & 1) << 2 | frame[3] >> 6;
        if (c.aot != 2 || c.sri > 12)
            goto bad;
        c.rate = aac_rates[c.sri];
        c.sbr = c.ps = -1;
        c.valid = 1;
        if (cfg.valid && cfg.aot == c.aot && cfg.sri == c.sri && cfg.chcfg == c.chcfg)
            ;
        else {
            layout_default(&c.lay, c.chcfg);
            config_set(&c);
        }
        crc = !(frame[1] & 1);
        blocks = (frame[6] & 3) + 1;
        b.pos = 56;
        if (crc)
            b.pos += 16 * (u32)blocks;          /* raw_data_block_position[], crc_check */
    }
    if (cfg.sbr == 1)
        sbr_on = 1;
    for (int i = 0; i < blocks; i++) {
        int r = raw_block(&b, b.pos);
        if (cfg.sbr == 1)
            sbr_on = 1;                         /* from the block SBR data first shows up in */
        if (r < 0) {
            err = 1;
            break;
        }
        if (!decoded_any && !sbr_on && cfg.sbr < 0)
            cfg.sbr = 0;                        /* implicit SBR shows up in the first frame or never */
        decoded_any = 1;
        block_out(r, lr + (size_t)i * (sbr_on ? 4096 : 2048));
        if (crc && blocks > 1)
            b.pos += 16;
    }
    fill_header(hd, blocks);
    if (!err)
        return 0;
bad:
    if (cfg.valid)
        fill_header(hd, blocks);
    memset(lr, 0, (size_t)hd->samples * 2 * sizeof(s16));
    return -1;
}
