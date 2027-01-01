/* mp3.c: MPEG-1 / MPEG-2 / MPEG-2.5 Audio Layer III (MP3) decoding in integer arithmetic, see mp3.h.  Data path:
   the Huffman integers are requantised to Q27 lines (1.0 = 2^27): |x|^(4/3) from a table (Q17, the rest by a
   first-order expansion), 2^(a/4) as a shift times 2^(r/4) (Q30); MS (its 1/sqrt 2 folded into the gains) and
   intensity stereo, the short blocks' reorder, the alias butterflies, the IMDCT (Q27 x Q30 cosines and windows,
   64-bit sums) and the overlap-add; then the polyphase synthesis with the same D window as Layer II (Q16, exact in
   the standard) and V in Q27, out s16 at 2^15 = 1.0 (as mp2).  Q27 keeps the rounding of the whole chain near
   0.003 LSB (Q24 gave 0.02).  The structure follows ISO 11172-3 / 13818-3; the tables are in mp3_tab.c. */
#include <string.h>
#include "mp3.h"
#include "audio_state.h"
#include "dsp_fixed.h"
#include "synth32.h"
#include "mp2_tab.h"            /* window_half: the synthesis window's half, shared with mp2 */

/* ---- the constant tables (mp3_tab.c) ---- */
extern const s32 mp3_cos73[73], mp3_win[3][36], mp3_win12[12];
extern const s32 mp3_aa_cs[8], mp3_aa_ca[8], mp3_pan[7][2], mp3_q4[4];
extern const u8 mp3_pretab[22], mp3_sfb_long[8][23], mp3_sfb_short[8][40], mp3_sfb_mixed[8][40];
extern const u8 mp3_scf_part[3][28], mp3_lsf_mod[24], mp3_count1a[28], mp3_count1b[16], mp3_linbits[32];
extern const s16 mp3_huff[], mp3_hidx[32];
extern const u8 mp3_imdct_idx[18][18];

static const u8 slen1[16] = {0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4};
static const u8 slen2[16] = {0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3};
#define SQRT2_Q30 1518500250LL                /* sqrt(2) x 2^30 */
#define LIM27 0x7fffffffLL                    /* the Q27 lines' saturation */

/* the Q27 lines into +-(2^30 - 1): the cosines are Q28, so 18 or 32 products of these stay below 2^63 */
static inline s32 dsp_sat30(s32 v)
{
    return v > 0x3fffffff ? 0x3fffffff : v < -0x3fffffff ? -0x3fffffff : v;
}

static struct mp3_state *st;                  /* the state of the open source (mp3_attach) */

/* one granule's side information of one channel */
struct gr_info {
    int part23, big, gg, blk, mixed, sbg[3], tsel[3], rc[3], pf, scale, cnt1b, sfc, scfsi;
    int nlong, nshort;                        /* the table entries: long bands, short (band, window) entries */
    const u8 *sfb;                            /* the entries' widths (lines), zero terminated */
};

/* ---- the bit reader: n bits (n <= 25) at bit p of b; b has 4 readable bytes past any p used ---- */
static u32 peek(const u8 *b, u32 p, int n)
{
    const u8 *q = b + (p >> 3);
    u32 v = ((u32)q[0] << 24) | ((u32)q[1] << 16) | ((u32)q[2] << 8) | q[3];

    v <<= (p & 7);
    return n ? v >> (32 - n) : 0;
}

static u32 get(const u8 *b, u32 *p, int n)
{
    u32 v = peek(b, *p, n);

    *p += (u32)n;
    return v;
}

/* ---- the header ---- */
int mp3_header(const u8 *h, struct mp3_header *hd)
{
    static const u16 br1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const u16 br2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const u16 rate1[3] = {44100, 48000, 32000};
    static const u16 rate2[3] = {22050, 24000, 16000};
    static const u16 rate25[3] = {11025, 12000, 8000};
    int ver, idx, sr, pad;

    if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0)
        return 0;
    switch ((h[1] >> 3) & 3) {
    case 3: ver = 1; break;
    case 2: ver = 2; break;
    case 0: ver = 25; break;
    default: return 0;                        /* reserved */
    }
    if (((h[1] >> 1) & 3) != 1)               /* Layer III only */
        return 0;
    idx = h[2] >> 4;
    sr = (h[2] >> 2) & 3;
    if (idx == 0 || idx == 15 || sr == 3)     /* free format is not taken; no bad rates */
        return 0;
    pad = (h[2] >> 1) & 1;
    hd->version = ver;
    hd->bitrate = ver == 1 ? br1[idx] : br2[idx];
    hd->rate = ver == 1 ? rate1[sr] : ver == 2 ? rate2[sr] : rate25[sr];
    hd->bytes = (ver == 1 ? 144000u : 72000u) * hd->bitrate / hd->rate + (u32)pad;
    hd->samples = ver == 1 ? 1152 : 576;
    hd->channels = (h[3] >> 6) == 3 ? 1 : 2;
    hd->padding_unused = pad;
    return 1;
}

/* ---- the state ---- */
void mp3_reset(void)
{
    if (!st)
        return;
    memset(st->overlap, 0, sizeof(st->overlap));
    memset(st->v, 0, sizeof(st->v));
    st->vo[0] = st->vo[1] = 0;
    st->res_len = 0;
}

void mp3_attach(struct mp3_state *s)
{
    st = s;
    /* |x|^(4/3) x 2^17 = x cbrt(x) x 2^17, the cube root by bisection in u64 (no float) */
    s->pow43[0] = 0;
    for (u32 x = 1; x < 1032; x++) {
        u64 target = (u64)x << 51;            /* (cbrt(x) x 2^17)^3 <= x^3 ... x 2^51 */
        u64 lo = 0, hi = (u64)1 << 21;

        while (lo < hi) {
            u64 mid = (lo + hi + 1) / 2;

            if (mid * mid * mid <= target)
                lo = mid;
            else
                hi = mid - 1;
        }
        s->pow43[x] = (s32)(x * lo);
    }
    /* the synthesis window D[0..511] x 2^16 from its half, as mp2 */
    for (int i = 0; i <= 256; i++) {
        s->win[i] = window_half[i];
        if (i && i < 256)
            s->win[512 - i] = (i & 63) ? -window_half[i] : window_half[i];
    }
    mp3_reset();
    s->res_len = 0;
}

/* |x|^(4/3) x 2^17 for |x| up to 8206 (the linbits' range): the table, or 8 y^(4/3) (1 + f)^(4/3) with
   y = x >> 3, f = r / 8y and the first two terms of the expansion */
static int64_t pow43(int x)
{
    int y, r;
    u32 f16, c;

    if (x < 1032)
        return st->pow43[x];
    /* here y >= 129, so f16 = r 2^16 / 8y <= 444 and the square term ((f16 x f16) >> 16) x 2 / 9 is 0: left out */
    y = x >> 3;
    r = x & 7;
    f16 = ((u32)r << 16) / (u32)(8 * y);            /* f, Q16 */
    c = 65536 + (4 * f16) / 3;                      /* (1 + f)^(4/3), Q16 */
    return ((int64_t)st->pow43[y] * 16 * c) >> 16;
}

/* ---- side information (ISO 11172-3 2.4.2.7, 13818-3 2.4.2.7): the bytes sb (zero padded) ---- */
static int side_info(const u8 *sb, int mpeg1, int nch, int srx, struct gr_info gi[2][2], int scfsi[2])
{
    u32 p = 0;
    int ngr = mpeg1 ? 2 : 1, mdb, gr, ch;

    if (mpeg1) {
        mdb = (int)get(sb, &p, 9);
        p += nch == 1 ? 5 : 3;                  /* private bits */
        for (ch = 0; ch < nch; ch++)
            scfsi[ch] = (int)get(sb, &p, 4);
    } else {
        mdb = (int)get(sb, &p, 8);
        p += nch == 1 ? 1 : 2;
        scfsi[0] = scfsi[1] = 0;
    }
    for (gr = 0; gr < ngr; gr++) {
        for (ch = 0; ch < nch; ch++) {
            struct gr_info *g = &gi[gr][ch];

            g->part23 = (int)get(sb, &p, 12);
            g->big = (int)get(sb, &p, 9);
            if (g->big > 288)
                return -1;
            g->gg = (int)get(sb, &p, 8);
            g->sfc = (int)get(sb, &p, mpeg1 ? 4 : 9);
            g->scfsi = (mpeg1 && gr == 1) ? scfsi[ch] : 0;
            g->blk = 0;
            g->mixed = 0;
            g->sbg[0] = g->sbg[1] = g->sbg[2] = 0;
            g->tsel[0] = g->tsel[1] = g->tsel[2] = 0;
            if (get(sb, &p, 1)) {               /* window switching */
                g->blk = (int)get(sb, &p, 2);
                if (!g->blk)
                    return -1;
                g->mixed = (int)get(sb, &p, 1);
                g->tsel[0] = (int)get(sb, &p, 5);
                g->tsel[1] = (int)get(sb, &p, 5);
                g->sbg[0] = (int)get(sb, &p, 3);
                g->sbg[1] = (int)get(sb, &p, 3);
                g->sbg[2] = (int)get(sb, &p, 3);
                g->rc[0] = g->blk == 2 ? (g->mixed ? 7 : 8) : 7;
                g->rc[1] = 255;
            } else {
                g->tsel[0] = (int)get(sb, &p, 5);
                g->tsel[1] = (int)get(sb, &p, 5);
                g->tsel[2] = (int)get(sb, &p, 5);
                g->rc[0] = (int)get(sb, &p, 4);
                g->rc[1] = (int)get(sb, &p, 3);
            }
            g->rc[2] = 255;
            g->pf = mpeg1 ? (int)get(sb, &p, 1) : g->sfc >= 500;
            g->scale = (int)get(sb, &p, 1);
            g->cnt1b = (int)get(sb, &p, 1);
            if (g->blk == 2) {
                g->sfb = g->mixed ? mp3_sfb_mixed[srx] : mp3_sfb_short[srx];
                g->nlong = g->mixed ? (mpeg1 ? 8 : 6) : 0;
                g->nshort = g->mixed ? 30 : 39;
                g->scfsi = 0;
            } else {
                g->sfb = mp3_sfb_long[srx];
                g->nlong = 22;
                g->nshort = 0;
            }
        }
    }
    return mdb;
}

/* ---- scalefactors (ISO 11172-3 2.4.3.4.9, 13818-3 2.4.3.2) by table entry: sf (the values), isp (the
   intensity positions of the second channel, 255 = none) ---- */
static void scalefactors(const u8 *md, u32 *p, const struct gr_info *g, int mpeg1, int is_ch, int *sf, int *isp,
                         const int *prev)
{
    int row = (g->nshort > 0) + (g->nlong == 0);     /* 0 long, 1 mixed, 2 short */
    int cnt[4], size[4], e = 0, gi, i, ne = g->nlong + g->nshort;

    if (mpeg1) {
        for (gi = 0; gi < 4; gi++) {
            cnt[gi] = mp3_scf_part[row][gi];
            size[gi] = gi < 2 ? slen1[g->sfc] : slen2[g->sfc];
        }
    } else {
        int sc = g->sfc >> is_ch, k = 12 * is_ch, modprod;

        while (sc >= 0) {                     /* the group whose range holds sfc */
            for (modprod = 1, i = 3; i >= 0; i--) {
                size[i] = (sc / modprod) % mp3_lsf_mod[k + i];
                modprod *= mp3_lsf_mod[k + i];
            }
            sc -= modprod;
            k += 4;
        }
        for (gi = 0; gi < 4; gi++)
            cnt[gi] = mp3_scf_part[row][k + gi];
    }
    memset(sf, 0, 39 * sizeof(int));
    memset(isp, 0, 39 * sizeof(int));
    for (gi = 0; gi < 4 && cnt[gi]; gi++) {
        int copy = prev && ((g->scfsi >> (3 - gi)) & 1);     /* scfsi: granule 0's values */

        for (i = 0; i < cnt[gi] && e < ne; i++, e++) {
            int v = copy ? prev[e] : size[gi] ? (int)get(md, p, size[gi]) : 0;

            sf[e] = v;
            isp[e] = (!mpeg1 && size[gi] && v == (1 << size[gi]) - 1) ? 255 : v;
        }
    }
}

/* the lines' gain exponents (quarter powers of 2) by table entry: the global gain, MS (1/sqrt 2 = 2^(-2/4)),
   the subblock gains, the scalefactors (scalefac_scale: 2 or 4 quarters a step) and the preflag */
static void exponents(const struct gr_info *g, const int *sf, int ms, int *ea)
{
    int base = g->gg - 210 - (ms ? 2 : 0), e, ne = g->nlong + g->nshort;

    for (e = 0; e < ne; e++) {
        if (e < g->nlong) {
            int v = sf[e] + (g->pf && !g->nshort ? mp3_pretab[e] : 0);

            ea[e] = base - (v << (g->scale + 1));
        } else {
            int w = (e - g->nlong) % 3;

            ea[e] = base - 8 * g->sbg[w] - (sf[e] << (g->scale + 1));
        }
    }
}

/* ---- Huffman (ISO 11172-3 2.4.3.4.7): the pair at bit *pp in table tab; x, y signed ---- */
static void huff_pair(const u8 *md, u32 *pp, int tab, int *xv, int *yv)
{
    const s16 *cb = mp3_huff + mp3_hidx[tab];
    u32 p = *pp;
    int w = 5, leaf = cb[peek(md, p, 5)], lb = mp3_linbits[tab], x, y;

    while (leaf < 0) {                        /* an inner node: the next w bits pick the leaf */
        p += (u32)w;
        w = leaf & 7;
        leaf = cb[peek(md, p, w) - (leaf >> 3)];
    }
    p += (u32)(leaf >> 8);
    x = leaf & 15;
    y = (leaf >> 4) & 15;
    if (x == 15)
        x += (int)get(md, &p, lb);
    if (x && get(md, &p, 1))
        x = -x;
    if (y == 15)
        y += (int)get(md, &p, lb);
    if (y && get(md, &p, 1))
        y = -y;
    *pp = p;
    *xv = x;
    *yv = y;
}

/* the granule-channel's lines into x (the integers), reading to the bit limit; -1 when broken */
static int huffman(s32 *x, const struct gr_info *g, const u8 *md, u32 *pp, u32 limit)
{
    int nval = g->big * 2, line = 0, e = 0, r, k;
    u32 p = *pp;

    memset(x, 0, 576 * sizeof(s32));
    for (r = 0; r < 3 && nval > 0; r++) {
        int ne = r < 2 ? g->rc[r] + 1 : 1000;

        for (k = 0; k < ne && nval > 0; k++, e++) {
            int wd = g->sfb[e], n, j;

            if (!wd)
                return -1;
            n = nval < wd ? nval : wd;
            for (j = 0; j < n; j += 2) {
                int xv, yv;

                if (p > limit || line + 1 >= 576)
                    return -1;
                huff_pair(md, &p, g->tsel[r], &xv, &yv);
                x[line] = xv;
                x[line + 1] = yv;
                line += 2;
            }
            nval -= n;
        }
    }
    /* count1: quadruples of 0, +-1 up to the end of the granule's bits */
    while (line + 4 <= 576 && p <= limit) {
        const u8 *cb = g->cnt1b ? mp3_count1b : mp3_count1a;
        int leaf = cb[peek(md, p, 4)], s;

        if (!(leaf & 8))
            leaf = cb[(leaf >> 3) + peek(md, p + 4, leaf & 3)];
        p += (u32)(leaf & 7);
        if (p > limit)
            break;
        for (s = 0; s < 4; s++)
            if (leaf & (128 >> s))
                x[line + s] = get(md, &p, 1) ? -1 : 1;
        line += 4;
    }
    *pp = limit;
    return 0;
}

/* ---- requantisation: each line Q24 = sign x |x|^(4/3) x 2^(a/4) ---- */
static void requant(s32 *x, const struct gr_info *g, const int *ea)
{
    int e, ne = g->nlong + g->nshort;

    for (e = 0; e < ne; e++) {
        int a = ea[e], ex = a >> 2, n;
        int64_t gq = mp3_q4[a & 3];

        for (n = g->sfb[e]; n > 0; n--, x++) {
            int v = *x, neg = v < 0;
            int64_t q;

            if (!v)
                continue;
            q = (pow43(neg ? -v : v) * (gq >> 10)) >> 10;    /* Q27: x^(4/3) Q17 times 2^(r/4) Q20 */
            if (ex > 0)
                q = q > (LIM27 >> ex) ? LIM27 : q << ex;
            else
                q = -ex > 40 ? 0 : q >> -ex;
            if (q > LIM27)
                q = LIM27;
            *x = (s32)(neg ? -q : q);
        }
    }
}

/* 2^(-q/4) x 2^30 (mp3_q4 is 2^(r/4) x 2^30) */
static int64_t pow2m_q4(int q)
{
    int e = (q + 3) >> 2, r = 4 * e - q;      /* 2^(-q/4) = 2^(r/4) 2^(-e) */

    return (int64_t)mp3_q4[r] >> e;
}

/* ---- stereo (ISO 11172-3 2.4.3.4.9.3, 13818-3 2.4.3.4.9.3); l, r: the two channels' lines ---- */
static void midside(s32 *l, s32 *r, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        int64_t a = l[i], b = r[i];

        l[i] = dsp_sat32(a + b);
        r[i] = dsp_sat32(a - b);
    }
}

static void stereo(const struct gr_info *g, int mpeg1, int ms, int is, int mpeg2_sh, int *isp)
{
    s32 *l = st->xr[0], *r = st->xr[1];
    int ne = g->nlong + g->nshort, nmax = g->nshort ? 3 : 1, e, i, mb[3], itop, prev;

    if (!is) {
        if (ms)
            midside(l, r, 576);
        return;
    }
    /* the top band with lines in the right channel: above it, intensity stereo (if the position is legal) */
    mb[0] = mb[1] = mb[2] = -1;
    {
        const s32 *rr = r;

        for (e = 0; e < ne; e++) {
            int wd = g->sfb[e];

            for (i = 0; i < wd; i += 2)
                if (rr[i] || rr[i + 1]) {
                    mb[e % 3] = e;
                    break;
                }
            rr += wd;
        }
    }
    if (g->nlong) {
        int m = mb[0] > mb[1] ? mb[0] : mb[1];

        m = m > mb[2] ? m : mb[2];
        mb[0] = mb[1] = mb[2] = m;
    }
    for (i = 0; i < nmax; i++) {
        itop = ne - nmax + i;
        prev = itop - nmax;
        isp[itop] = mb[i] >= prev ? (mpeg1 ? 3 : 0) : isp[prev];
    }
    for (e = 0; e < ne; e++) {
        int wd = g->sfb[e], ipos = isp[e], maxpos = mpeg1 ? 7 : 64;

        if (e > mb[e % 3] && ipos < maxpos) {
            int64_t kl, kr, sc = ms ? SQRT2_Q30 : (1LL << 30);

            if (mpeg1) {
                kl = mp3_pan[ipos][0];
                kr = mp3_pan[ipos][1];
            } else {
                kl = 1LL << 30;
                kr = pow2m_q4(((ipos + 1) >> 1) << mpeg2_sh);
                if (ipos & 1) {
                    kl = kr;
                    kr = 1LL << 30;
                }
            }
            kl = (kl * sc) >> 30;
            kr = (kr * sc) >> 30;
            for (i = 0; i < wd; i++, l++, r++) {
                int64_t v = *l;

                *r = dsp_sat32((v * kr) >> 30);
                *l = dsp_sat32((v * kl) >> 30);
            }
        } else {
            if (ms)
                midside(l, r, wd);
            l += wd;
            r += wd;
        }
    }
}

/* ---- short blocks: the bitstream's (band, window) order into the IMDCT's order (line 3 f + w) from line l0 ---- */
static void reorder(s32 *x, const struct gr_info *g, int l0)
{
    s32 *d = st->scratch + l0, *s = x + l0;
    int e, i, w;

    for (e = g->nlong; g->sfb[e]; e += 3) {
        int wd = g->sfb[e];

        for (i = 0; i < wd; i++)
            for (w = 0; w < 3; w++)
                *d++ = s[w * wd + i];
        s += 3 * wd;
    }
    memcpy(x + l0, st->scratch + l0, (576 - l0) * sizeof(s32));
}

/* ---- alias reduction (ISO 11172-3 2.4.3.4.8) at the nb first subband boundaries ---- */
static void antialias(s32 *x, int nb)
{
    int sb, i;

    for (sb = 1; sb <= nb; sb++) {
        s32 *lo = x + 18 * sb - 1, *hi = x + 18 * sb;

        for (i = 0; i < 8; i++) {
            int64_t a = lo[-i], b = hi[i];

            lo[-i] = dsp_sat32((a * mp3_aa_cs[i] - b * mp3_aa_ca[i]) >> 30);
            hi[i] = dsp_sat32((b * mp3_aa_cs[i] + a * mp3_aa_ca[i]) >> 30);
        }
    }
}

/* ---- IMDCT and overlap-add (ISO 11172-3 2.4.3.4.10) of the 32 subbands of one channel: subband sb's sample t
   goes to x[18 sb + t] (the inputs are the lines x[18 sb + k]) ---- */
static void imdct(s32 *x, s32 (*ov)[18], int blk, int nlong_lines)
{
    int sb, t, i, k;

    for (sb = 0; sb < 32; sb++) {
        s32 *xs = x + 18 * sb, *o = ov[sb];
        s32 X[18], z[36];
        int shortsb = blk == 2 && sb >= nlong_lines / 18, any = 0;

        for (k = 0; k < 18; k++)
            any |= X[k] = dsp_sat30(xs[k]);
        if (!any) {                           /* a silent subband (the top of the spectrum): the IMDCT is 0 */
            memset(z, 0, sizeof(z));
        } else if (!shortsb) {
            int wt = blk == 2 ? 0 : blk == 3 ? 2 : blk, xv[36], j;     /* the window row: 0 normal, 1 start, 2 stop */

            /* x[i] = sum_k X[k] cos(pi (2i + 19)(2k + 1) / 72): only the 18 values i = 0..8 and 18..26 are summed,
               x[17 - i] = -x[i] and x[53 - i] = x[i] (the cosines' symmetries) */
            for (j = 0; j < 18; j++) {
                static const u8 ui[18] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 18, 19, 20, 21, 22, 23, 24, 25, 26};
                const u8 *ci = mp3_imdct_idx[j];
                int64_t sum = 0;

                for (k = 0; k < 18; k++)
                    sum += (int64_t)X[k] * mp3_cos73[ci[k]];
                xv[ui[j]] = dsp_sat32(sum >> 28);
            }
            for (i = 0; i < 9; i++)
                xv[17 - i] = -xv[i];
            for (i = 18; i <= 26; i++)
                xv[53 - i] = xv[i];
            for (i = 0; i < 36; i++)
                z[i] = dsp_sat32((dsp_sat32(xv[i]) * (int64_t)mp3_win[wt][i]) >> 30);
        } else {
            memset(z, 0, sizeof(z));
            for (int w = 0; w < 3; w++)
                for (i = 0; i < 12; i++) {
                    int n = (3 * (2 * i + 7)) % 144, step = (6 * (2 * i + 7)) % 144;
                    int64_t sum = 0;

                    for (k = 0; k < 6; k++) {
                        sum += (int64_t)X[3 * k + w] * mp3_cos73[n > 72 ? 144 - n : n];
                        n += step;
                        if (n >= 144)
                            n -= 144;
                    }
                    z[6 + 6 * w + i] = dsp_sat32((int64_t)z[6 + 6 * w + i] +
                                                 ((dsp_sat32(sum >> 28) * (int64_t)mp3_win12[i]) >> 30));
                }
        }
        for (t = 0; t < 18; t++) {
            xs[t] = dsp_sat32((int64_t)z[t] + o[t]);
            o[t] = z[18 + t];
        }
        if (sb & 1)                           /* the frequency inversion */
            for (t = 1; t < 18; t += 2)
                xs[t] = -xs[t];
    }
}

/* ---- polyphase synthesis (ISO 11172-3 2.4.3.4.10.2): 32 subband samples S (Q27) into 32 s16 at o, stride 2: the
   shared synth32.c (Q22 in, rounded) ---- */
static void synth(int ch, const s32 *S, s16 *o)
{
    s32 x[32];
    int vo = (st->vo[ch] - 64) & 1023;

    st->vo[ch] = vo;
    for (int i = 0; i < 32; i++) {          /* (+-4.0 at most: the DCT's sums and c * 4 stay inside 32 bits) */
        int64_t t = ((int64_t)S[i] + 16) >> 5;

        x[i] = (s32)(t > (1 << 24) - 1 ? (1 << 24) - 1 : t < -((1 << 24) - 1) ? -((1 << 24) - 1) : t);
    }
    synth32(x, st->v[ch], (unsigned int)vo, st->win, (int64_t)1 << 24, o);
}

/* the reservoir: this frame's main data after the old tail (the newest MP3_RESV bytes) */
static void keep(const u8 *mainp, int fm)
{
    if (fm >= MP3_RESV) {
        memcpy(st->res, mainp + fm - MP3_RESV, MP3_RESV);
        st->res_len = MP3_RESV;
    } else {
        int old = st->res_len < MP3_RESV - fm ? st->res_len : MP3_RESV - fm;

        memmove(st->res, st->res + st->res_len - old, (size_t)old);
        memcpy(st->res + old, mainp, (size_t)fm);
        st->res_len = old + fm;
    }
}

/* ---- the frame ---- */
int mp3_decode(const u8 *frame, const struct mp3_header *hd, s16 *out)
{
    struct mp3_header h;
    struct gr_info gi[2][2];
    u8 sb[48];
    int scfsi[2] = {0, 0}, sfv[2][39], sfp[2][39], isp[2][39], ea[2][39];
    int mdb, mpeg1, mono, nch, ngr, srx, ms, is, crc, off, side, fm, gr, ch, t, k, n;
    u32 p = 0, start = 0, md_bits;
    const u8 *mainp;

    if (!st || !hd || hd->samples > 1152)
        return -1;
    if (hd->bytes < 4)                     /* the header itself is not there */
        goto broken;
    if (!mp3_header(frame, &h) || h.bytes > MP3_MAXFRAME || hd->bytes < h.bytes)
        goto broken;
    memset(out, 0, hd->samples * 2 * sizeof(s16));
    mpeg1 = h.version == 1;
    mono = h.channels == 1;
    nch = mono ? 1 : 2;
    ngr = mpeg1 ? 2 : 1;
    srx = ((frame[2] >> 2) & 3) + (mpeg1 ? 6 : h.version == 2 ? 3 : 0);
    srx -= srx != 0;
    ms = (frame[3] & 0xc0) == 0x40 && (frame[3] & 0x20);       /* joint stereo, MS */
    is = (frame[3] & 0xc0) == 0x40 && (frame[3] & 0x10);       /* joint stereo, intensity */
    crc = !(frame[1] & 1);
    off = 4 + (crc ? 2 : 0);
    side = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
    if (h.bytes < (u32)(off + side))
        goto broken;
    memset(sb, 0, sizeof(sb));
    memcpy(sb, frame + off, (size_t)side);
    mdb = side_info(sb, mpeg1, nch, srx, gi, scfsi);
    if (mdb < 0)
        goto broken;
    mainp = frame + off + side;
    fm = (int)h.bytes - off - side;
    if (mdb > st->res_len) {    /* joined in the middle of a stream: silence, but the reservoir has to fill */
        keep(mainp, fm);
        return -1;
    }
    memcpy(st->md, st->res + st->res_len - mdb, (size_t)mdb);
    memcpy(st->md + mdb, mainp, (size_t)fm);
    memset(st->md + mdb + fm, 0, 64);
    md_bits = (u32)(mdb + fm) * 8;

    for (gr = 0; gr < ngr; gr++) {
        for (ch = 0; ch < nch; ch++) {
            struct gr_info *g = &gi[gr][ch];
            u32 limit = start + (u32)g->part23;

            if (g->part23 < 0 || limit > md_bits)
                goto broken;
            p = start;
            scalefactors(st->md, &p, g, mpeg1, is && ch, sfv[ch], isp[ch], (gr == 1 && g->scfsi) ? sfp[ch] : NULL);
            if (huffman(st->xr[ch], g, st->md, &p, limit))
                goto broken;
            start = limit;
            if (gr == 0)
                memcpy(sfp[ch], sfv[ch], sizeof(sfp[ch]));
        }
        for (ch = 0; ch < nch; ch++) {
            exponents(&gi[gr][ch], sfv[ch], ms, ea[ch]);
            requant(st->xr[ch], &gi[gr][ch], ea[ch]);
        }
        if (nch == 2)
            stereo(&gi[gr][0], mpeg1, ms, is, gi[gr][1].sfc & 1, isp[1]);
        for (ch = 0; ch < nch; ch++) {
            struct gr_info *g = &gi[gr][ch];
            int l0 = 0, aa = 31, e;

            if (g->blk == 2) {
                for (e = 0; e < g->nlong; e++)
                    l0 += g->sfb[e];
                if (g->mixed) {
                    aa = l0 / 18 - 1;
                } else {
                    aa = -1;
                }
                reorder(st->xr[ch], g, l0);
            }
            antialias(st->xr[ch], aa);
            imdct(st->xr[ch], st->overlap[ch], g->blk, l0);
        }
        for (ch = 0; ch < nch; ch++) {
            s16 *o = out + (size_t)gr * 576 * 2 + ch;

            for (t = 0; t < 18; t++) {
                s32 S[32];

                for (k = 0; k < 32; k++)            /* the inputs below 2^30: the sums below 2^63 */
                    S[k] = dsp_sat30(st->xr[ch][18 * k + t]);
                synth(ch, S, o + (size_t)t * 64);
            }
        }
    }
    if (mono)
        for (n = 0; n < ngr * 576; n++)
            out[2 * n + 1] = out[2 * n];
    keep(mainp, fm);
    return 0;

broken:
    if (hd && hd->samples <= 1152)
        memset(out, 0, hd->samples * 2 * sizeof(s16));
    st->res_len = 0;
    return -1;
}
