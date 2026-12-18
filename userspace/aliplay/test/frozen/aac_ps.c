/* aac_ps.c: parametric stereo (HE-AAC v2) after ISO 14496-3 8.6.4 and FFmpeg: the mono QMF slots of SBR
   split into hybrid sub-bands, decorrelated, mixed into left and right by the IID / ICC parameters. */
#include "aac_int.h"
#ifdef AAC_DEBUG
#include <stdio.h>
#endif

#define MAX_ENV 5

static struct {
    int start, enable_iid, enable_icc, enable_ext, enable_ipdopd, iid_quant, icc_mode;
    int nr_iid, nr_icc, nr_ipdopd, num_env, num_env_old, frame_class, is34, is34_old;
    int border[MAX_ENV + 2];
    s8 iid[MAX_ENV + 1][34], icc[MAX_ENV + 1][34], ipd[MAX_ENV + 1][17], opd[MAX_ENV + 1][17];
} P;

static const s8 huff_off[10] = {-30, -30, -14, -14, -7, -7, 0, 0, 0, 0};

static int ps_vlc(struct aac_bits *b, int t)
{
    int v = aac_huff(b, aac_huff_ps[t], AAC_HUFF_PS_ROOT);
    return v < 0 ? -1000 : v + huff_off[t];
}

/* one envelope's parameters; kind 0 iid, 1 icc, 2 ipd / opd (mod 8) */
static int read_par(struct aac_bits *b, s8 (*par)[34], int num, int t, int e, int dt, int kind)
{
    int ep = e ? e - 1 : P.num_env_old - 1;
    if (ep < 0)
        ep = 0;
    for (int i = 0, v = 0; i < num; i++) {
        int d = ps_vlc(b, t);
        if (d < -100)
            return -1;
        v = dt ? par[ep][i] + d : v + d;
        if (kind == 2)
            v &= 7;
        if (kind == 0 && (v > 7 + 8 * P.iid_quant || v < -7 - 8 * P.iid_quant))
            return -1;
        if (kind == 1 && (v < 0 || v > 7))
            return -1;
        par[e][i] = (s8)v;
    }
    return 0;
}


int aac_ps_parse(struct aac_bits *hb, int bits)
{
    static const s8 nr_par[6] = {10, 20, 34, 10, 20, 34}, nr_pd[6] = {5, 11, 17, 5, 11, 17};
    static const s8 num_env_tab[2][4] = {{0, 1, 2, 4}, {1, 2, 3, 4}};
    static const u8 iid_tab[4] = {2, 0, 3, 1};
    struct aac_bits b = *hb;
    b.end = hb->pos + (u32)bits < hb->end ? hb->pos + (u32)bits : hb->end;
    int header = (int)aac_get1(&b);
    if (header) {
        if ((P.enable_iid = (int)aac_get1(&b))) {
            int mode = (int)aac_get(&b, 3);
            if (mode > 5)
                goto err;
            P.nr_iid = nr_par[mode];
            P.iid_quant = mode > 2;
            P.nr_ipdopd = nr_pd[mode];
        }
        if ((P.enable_icc = (int)aac_get1(&b))) {
            P.icc_mode = (int)aac_get(&b, 3);
            if (P.icc_mode > 5)
                goto err;
            P.nr_icc = nr_par[P.icc_mode];
        }
        P.enable_ext = (int)aac_get1(&b);
    }
    P.frame_class = (int)aac_get1(&b);
    P.num_env_old = P.num_env;
    P.num_env = num_env_tab[P.frame_class][aac_get(&b, 2)];
    P.border[0] = -1;
    if (P.frame_class) {
        for (int e = 1; e <= P.num_env; e++) {
            P.border[e] = (int)aac_get(&b, 5);
            if (P.border[e] < P.border[e - 1])
                goto err;
        }
    } else
        for (int e = 1; e <= P.num_env; e++)
            P.border[e] = e * 32 / (P.num_env == 3 ? 4 : P.num_env) - 1;   /* >> log2 */
    if (P.enable_iid) {
        for (int e = 0; e < P.num_env; e++) {
            int dt = (int)aac_get1(&b);
            if (read_par(&b, P.iid, P.nr_iid, iid_tab[2 * dt + P.iid_quant], e, dt, 0))
                goto err;
        }
    } else
        memset(P.iid, 0, sizeof(P.iid));
    if (P.enable_icc) {
        for (int e = 0; e < P.num_env; e++) {
            int dt = (int)aac_get1(&b);
            if (read_par(&b, P.icc, P.nr_icc, dt ? 5 : 4, e, dt, 1))
                goto err;
        }
    } else
        memset(P.icc, 0, sizeof(P.icc));
    if (P.enable_ext) {
        int cnt = (int)aac_get(&b, 4);
        if (cnt == 15)
            cnt += (int)aac_get(&b, 8);
        cnt *= 8;
        s8 ipdopd[2][MAX_ENV + 1][34];          /* parsed, not applied */
        memset(ipdopd, 0, sizeof(ipdopd));
        while (cnt > 7) {
            int id = (int)aac_get(&b, 2);
            u32 at = b.pos;
            if (!id) {
                P.enable_ipdopd = (int)aac_get1(&b);
                if (P.enable_ipdopd)
                    for (int e = 0; e < P.num_env; e++) {
                        int dt = (int)aac_get1(&b);
                        if (read_par(&b, ipdopd[0], P.nr_ipdopd, dt ? 7 : 6, e, dt, 2))
                            goto err;
                        dt = (int)aac_get1(&b);
                        if (read_par(&b, ipdopd[1], P.nr_ipdopd, dt ? 9 : 8, e, dt, 2))
                            goto err;
                    }
                aac_get1(&b);
            }
            cnt -= 2 + (int)(b.pos - at);
        }
        if (cnt < 0)
            goto err;
        b.pos += (u32)cnt;
    }
    if (!P.num_env || P.border[P.num_env] < 31) {   /* a fake envelope to the frame's end */
        int src = P.num_env ? P.num_env - 1 : P.num_env_old - 1;
        if (src >= 0 && src != P.num_env) {
            if (P.enable_iid)
                memcpy(P.iid[P.num_env], P.iid[src], 34);
            if (P.enable_icc)
                memcpy(P.icc[P.num_env], P.icc[src], 34);
        }
        if (P.enable_iid)
            for (int i = 0; i < P.nr_iid; i++)
                if (P.iid[P.num_env][i] > 7 + 8 * P.iid_quant || P.iid[P.num_env][i] < -7 - 8 * P.iid_quant)
                    goto err;
        if (P.enable_icc)
            for (int i = 0; i < P.nr_iid; i++)
                if (P.icc[P.num_env][i] < 0 || P.icc[P.num_env][i] > 7)
                    goto err;
        P.num_env++;
        P.border[P.num_env] = 31;
    }
    P.is34_old = P.is34;
    if (P.enable_iid || P.enable_icc)
        P.is34 = (P.enable_iid && P.nr_iid == 34) || (P.enable_icc && P.nr_icc == 34);
    if (header)
        P.start = 1;
#ifdef AAC_DEBUG
    fprintf(stderr, "ps hdr %d iid %d/%d q %d icc %d/%d mode %d ext %d ipd %d env %d class %d\n", header, P.enable_iid, P.nr_iid,
            P.iid_quant, P.enable_icc, P.nr_icc, P.icc_mode, P.enable_ext, P.enable_ipdopd, P.num_env, P.frame_class);
#endif
    if (aac_left(&b) < 0)
        goto err;
    {
        int used = (int)(b.pos - hb->pos);
        hb->pos = b.pos;
        return used;
    }
err:
    P.start = 0;
    hb->pos += (u32)bits;
    memset(P.iid, 0, sizeof(P.iid));
    memset(P.icc, 0, sizeof(P.icc));
    return bits;
}

/* ---- processing: 20 stereo bands over 71 hybrid bands, mixing by table HA; IPD / OPD and the 34-band
   configuration are not implemented (34-band parameters are mapped onto 20 bands) ---- */
#define NB 71                   /* hybrid bands: 6 + 2 + 2 from QMF bands 0..2, then QMF bands 3..63 */
#define NAP 30                  /* bands through the all-pass chain */
#define NSD 42                  /* the first band with a one slot delay; NAP.. NSD: 14 slots */
#define NPAR 20

struct ps_state {
    s32 hist[6][3][2];          /* the hybrid filters' input: X_low rows 28..33 of the last frame */
    s32 d2[NAP][2][2];          /* all-pass bands: the input of the last 2 slots */
    s32 d14[NSD - NAP][14][2];
    s32 d1[NB - NSD][2];
    s32 ap[NAP][3][5][2];       /* the links' delay lines, 3, 4 and 5 slots */
    int p2, p14, p5;
    s64 peak[NPAR], psm[NPAR], pds[NPAR];   /* transient detection */
    s32 hold[NPAR][4];          /* H of the last frame's last envelope, Q30 */
    s32 h[NPAR][4], step[NPAR][4];
    int env, top;
};
#define Q (*(struct ps_state *)aac_sbr_spare)
typedef char state_fits[sizeof(struct ps_state) <= AAC_SBR_SPARE ? 1 : -1];

AAC_COLD void aac_ps_clear(void)
{
    memset(&Q, 0, sizeof(Q));
}

AAC_COLD void aac_ps_reset(void)
{
    memset(&P, 0, sizeof(P));
    aac_ps_clear();
}

/* the envelope's iid or icc parameters on 20 bands */
static void map20(s8 *out, const s8 *par, int nr)
{
    if (nr == 10) {
        for (int b = 0; b < 20; b++)
            out[b] = par[b >> 1];
    } else if (nr == 34) {
        static const u8 at[] = {4, 5, 8, 9, 14, 15, 16, 17, 19};
        out[0] = (s8)((2 * par[0] + par[1]) / 3);
        out[1] = (s8)((par[1] + 2 * par[2]) / 3);
        out[2] = (s8)((2 * par[3] + par[4]) / 3);
        out[3] = (s8)((par[4] + 2 * par[5]) / 3);
        for (int i = 0; i < 9; i++)
            out[at[i]] = (s8)((par[aac_ps_pairs[2 * i]] + par[aac_ps_pairs[2 * i + 1]]) / 2);
        out[6] = par[10];
        out[7] = par[11];
        out[10] = par[16];
        out[11] = par[17];
        out[12] = par[18];
        out[13] = par[19];
        out[18] = (s8)((par[28] + par[29] + par[30] + par[31]) / 4);
    } else
        memcpy(out, par, 20);
}

/* H of envelope e (the parameters of e - 1; 0: the last frame's) */
static void env_h(int e, s32 (*h)[4])
{
    if (!e) {
        memcpy(h, Q.hold, sizeof(Q.hold));
        return;
    }
    s8 iid[34], icc[34];
    map20(iid, P.iid[e - 1], P.nr_iid);
    map20(icc, P.icc[e - 1], P.nr_icc);
    for (int b = 0; b < NPAR; b++) {
        int i = iid[b] < 0 ? -iid[b] : iid[b], c = icc[b];
        if (i > 7 + 8 * P.iid_quant)
            i = 0;
        if (c < 0 || c > 7)
            c = 0;
        const s32 *t = aac_ps_ha + 32 * (i + 8 * P.iid_quant) + 4 * c;
        if (iid[b] >= 0)
            memcpy(h[b], t, 4 * sizeof(s32));
        else {                                  /* the mirror image: (h12, h11, -h22, -h21) */
            h[b][0] = t[1];
            h[b][1] = t[0];
            h[b][2] = -t[3];
            h[b][3] = -t[2];
        }
    }
}

int aac_ps_frame(int top)
{
    if (!P.start)
        return 0;
    top += NB - 64;                             /* hybrid band of the SBR's top */
    if (top < 0)
        top = 0;
    for (int k = top; k < NB; k++) {            /* nothing above the top: drop the delay lines */
        if (k < NAP) {
            memset(Q.d2[k], 0, sizeof(Q.d2[k]));
            memset(Q.ap[k], 0, sizeof(Q.ap[k]));
        } else if (k < NSD)
            memset(Q.d14[k - NAP], 0, sizeof(Q.d14[k - NAP]));
        else
            memset(Q.d1[k - NSD], 0, sizeof(Q.d1[k - NSD]));
    }
    Q.env = -1;
    return 1;
}

static inline s32 cmul_re(s32 ar, s32 ai, s32 br, s32 bi, int sh)
{
    return (s32)(dsp_msub(dsp_mul(ar, br), ai, bi) >> sh);
}

static inline s32 cmul_im(s32 ar, s32 ai, s32 br, s32 bi, int sh)
{
    return (s32)(dsp_madd(dsp_mul(ar, bi), ai, br) >> sh);
}

static inline s64 mul_q31_64(s64 a, s32 f)     /* a x f / 2^31, a >= 0 */
{
    return (a >> 31) * f + (((a & 0x7fffffff) * f) >> 31);
}

static inline int clz64s(u64 v)
{
    return (u32)(v >> 32) ? clz32((u32)(v >> 32)) : 32 + clz32((u32)v);
}

void aac_ps_slot(int n, s32 (*x)[2], const s32 (*xlow)[32][2], s32 (*l)[2], s32 (*r)[2])
{
    static const s32 ap_a[3] = {1398954365, 1212727657, 1051288368};   /* 0.6514.., 0.5647.., 0.4895.. Q31 */
    static const s32 g1[3] = {40791223, -156618208, 657066213};        /* taps 1, 3, 5 of g1_Q2, Q31 */
    s32 s[NB][2], d[NB][2];
    u32 gain[NPAR];
    /* hybrid analysis: QMF bands 0..2 by 13-tap filters centred on slot n */
    {
        s32 in[3][13][2];
        for (int t = 0; t < 13; t++) {
            int row = n - 4 + t;
            const s32 (*src)[2] = row < 2 ? Q.hist[row + 4] : xlow[row];  /* as FFmpeg: rows 0, 1 too */
            for (int i = 0; i < 3; i++) {
                in[i][t][0] = src[i][0];
                in[i][t][1] = src[i][1];
            }
        }
        s64 re0[6], re1[6], im0[6], im1[6];
        for (int j = 0; j < 6; j++) {
            re0[j] = (s64)in[0][j][0] + in[0][12 - j][0];
            re1[j] = (s64)in[0][j][1] - in[0][12 - j][1];
            im0[j] = (s64)in[0][j][1] + in[0][12 - j][1];
            im1[j] = (s64)in[0][j][0] - in[0][12 - j][0];
        }
        s32 t8[8][2];
        for (int q = 0; q < 8; q++) {
            const s32 *f = aac_ps_f20 + 14 * q;
            s64 sr = (s64)f[12] * in[0][6][0], si = (s64)f[12] * in[0][6][1];
            for (int j = 0; j < 6; j++) {
                sr += f[2 * j] * re0[j] - f[2 * j + 1] * re1[j];
                si += f[2 * j] * im0[j] + f[2 * j + 1] * im1[j];
            }
            t8[q][0] = (s32)((sr + 0x40000000) >> 31);
            t8[q][1] = (s32)((si + 0x40000000) >> 31);
        }
        static const u8 pick[6][2] = {{6, 8}, {7, 8}, {0, 8}, {1, 8}, {2, 5}, {3, 4}};
        for (int k = 0; k < 6; k++)
            for (int c = 0; c < 2; c++)
                s[k][c] = t8[pick[k][0]][c] + (pick[k][1] < 8 ? t8[pick[k][1]][c] : 0);
        for (int i = 1; i < 3; i++)
            for (int c = 0; c < 2; c++) {
                s64 op = (s64)g1[0] * ((s64)in[i][1][c] + in[i][11][c]) + (s64)g1[1] * ((s64)in[i][3][c] + in[i][9][c]) +
                         (s64)g1[2] * ((s64)in[i][5][c] + in[i][7][c]);
                s32 o = (s32)((op + 0x40000000) >> 31), m = in[i][6][c] >> 1;
                s[4 + 2 * i][c] = i == 1 ? m - o : m + o;
                s[5 + 2 * i][c] = i == 1 ? m + o : m - o;
            }
        if (n == 31)
            for (int t = 0; t < 6; t++)
                for (int i = 0; i < 3; i++) {
                    Q.hist[t][i][0] = xlow[28 + t][i][0];
                    Q.hist[t][i][1] = xlow[28 + t][i][1];
                }
    }
    for (int k = 3; k < 64; k++) {
        s[k + 7][0] = x[k][0];
        s[k + 7][1] = x[k][1];
    }
    /* transient detection: the decorrelated signal's gain per stereo band, Q16 */
    {
        s64 pw[NPAR];
        memset(pw, 0, sizeof(pw));
        for (int k = 0; k < NB; k++)
            pw[aac_ps_k_to_i_20[k]] += ((s64)s[k][0] * s[k][0] + (s64)s[k][1] * s[k][1]) >> 8;
        for (int b = 0; b < NPAR; b++) {
            s64 pk = mul_q31_64(Q.peak[b], 1644813433);     /* 0.76592833836465 */
            Q.peak[b] = pk > pw[b] ? pk : pw[b];
            Q.psm[b] += (pw[b] - Q.psm[b]) >> 2;
            Q.pds[b] += (Q.peak[b] - pw[b] - Q.pds[b]) >> 2;
            s64 den = Q.pds[b] + (Q.pds[b] >> 1), num = Q.psm[b];
            gain[b] = 1u << 16;
            if (den > num) {
                int sh = 33 - clz64s((u64)den);         /* den >> sh in [2^30, 2^31) */
                u32 dn = (u32)(sh >= 0 ? den >> sh : den << -sh);
                u32 nm = (u32)(sh >= 0 ? num >> sh : num << -sh);
                gain[b] = nm / (dn >> 16);
            }
        }
    }
    /* decorrelation */
    for (int k = 0; k < NAP; k++) {
        const s32 *fr = aac_ps_fract20 + 8 * k;
        s32 *x2 = Q.d2[k][Q.p2];
        s32 ir = cmul_re(x2[0], x2[1], fr[6], fr[7], 30), ii = cmul_im(x2[0], x2[1], fr[6], fr[7], 30);
        x2[0] = s[k][0];
        x2[1] = s[k][1];
        s32 slope = k <= 10 ? 1 << 30 : (1 << 30) - 53687091 * (k - 10);  /* 1 - 0.05 (k - 10), Q30 */
        for (int m = 0; m < 3; m++) {
            s32 ag = (s32)(((s64)ap_a[m] * slope) >> 30);                   /* Q31 */
            s32 *ld = Q.ap[k][m][(Q.p5 + 2 - m + 5) % 5], *wr = Q.ap[k][m][Q.p5];
            s32 ar = (s32)(dsp_mul(ag, ir) >> 31), ai = (s32)(dsp_mul(ag, ii) >> 31);
            s32 pr = ir, pi = ii;
            ir = cmul_re(ld[0], ld[1], fr[2 * m], fr[2 * m + 1], 30) - ar;
            ii = cmul_im(ld[0], ld[1], fr[2 * m], fr[2 * m + 1], 30) - ai;
            wr[0] = pr + (s32)(dsp_mul(ag, ir) >> 31);
            wr[1] = pi + (s32)(dsp_mul(ag, ii) >> 31);
        }
        u32 g = gain[aac_ps_k_to_i_20[k]];
        d[k][0] = (s32)(((s64)ir * g) >> 16);
        d[k][1] = (s32)(((s64)ii * g) >> 16);
    }
    for (int k = NAP; k < NSD; k++) {
        s32 *x14 = Q.d14[k - NAP][Q.p14];
        u32 g = gain[aac_ps_k_to_i_20[k]];
        d[k][0] = (s32)(((s64)x14[0] * g) >> 16);
        d[k][1] = (s32)(((s64)x14[1] * g) >> 16);
        x14[0] = s[k][0];
        x14[1] = s[k][1];
    }
    for (int k = NSD; k < NB; k++) {
        s32 *x1 = Q.d1[k - NSD];
        u32 g = gain[aac_ps_k_to_i_20[k]];
        d[k][0] = (s32)(((s64)x1[0] * g) >> 16);
        d[k][1] = (s32)(((s64)x1[1] * g) >> 16);
        x1[0] = s[k][0];
        x1[1] = s[k][1];
    }
    Q.p2 ^= 1;
    Q.p14 = Q.p14 == 13 ? 0 : Q.p14 + 1;
    Q.p5 = Q.p5 == 4 ? 0 : Q.p5 + 1;
    /* mixing, H interpolated across the envelope */
    {
        int e = Q.env < 0 ? 0 : Q.env;
        while (e < P.num_env - 1 && P.border[e + 1] < n)
            e++;
        if (e != Q.env) {
            s32 h1[NPAR][4];
            int len = P.border[e + 1] - P.border[e];
            env_h(e, Q.h);
            env_h(e + 1, h1);
            for (int b = 0; b < NPAR; b++)
                for (int i = 0; i < 4; i++)
                    Q.step[b][i] = len > 0 ? (h1[b][i] - Q.h[b][i]) / len : 0;
            Q.env = e;
        }
        for (int b = 0; b < NPAR; b++)
            for (int i = 0; i < 4; i++)
                Q.h[b][i] += Q.step[b][i];
        if (n == 31)
            env_h(P.num_env, Q.hold);
    }
    for (int k = 0; k < NB; k++) {
        const s32 *h = Q.h[aac_ps_k_to_i_20[k]];
        s32 sr = s[k][0], si = s[k][1], dr = d[k][0], di = d[k][1];
        s[k][0] = (s32)(dsp_madd(dsp_mul(h[0], sr), h[2], dr) >> 30);
        s[k][1] = (s32)(dsp_madd(dsp_mul(h[0], si), h[2], di) >> 30);
        d[k][0] = (s32)(dsp_madd(dsp_mul(h[1], sr), h[3], dr) >> 30);
        d[k][1] = (s32)(dsp_madd(dsp_mul(h[1], si), h[3], di) >> 30);
    }
    /* hybrid synthesis */
    for (int c = 0; c < 2; c++) {
        l[0][c] = s[0][c] + s[1][c] + s[2][c] + s[3][c] + s[4][c] + s[5][c];
        r[0][c] = d[0][c] + d[1][c] + d[2][c] + d[3][c] + d[4][c] + d[5][c];
        l[1][c] = s[6][c] + s[7][c];
        r[1][c] = d[6][c] + d[7][c];
        l[2][c] = s[8][c] + s[9][c];
        r[2][c] = d[8][c] + d[9][c];
    }
    for (int k = 3; k < 64; k++) {
        l[k][0] = s[k + 7][0];
        l[k][1] = s[k + 7][1];
        r[k][0] = d[k + 7][0];
        r[k][1] = d[k + 7][1];
    }
}
