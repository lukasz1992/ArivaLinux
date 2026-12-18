/* aac_sbr.c: spectral band replication (HE-AAC v1) after ISO 14496-3 4.6.18, its behaviour taken from
   FFmpeg's float decoder: 32-band QMF analysis of the core's output, HF generation by LPC patching,
   envelope adjustment, 64-band QMF synthesis at twice the core's rate.  SBR units: unit 0 is the primary
   element (mono or stereo, PS), a multichannel layout has one unit per SBR element (aac_int.h).
   Fixed point: the QMF domain holds 8 x the standard's values (16-bit sample units), the synthesis
   buffer 16 x; energies and gains are a mantissa / exponent pair (struct pf). */
#include "aac_int.h"
#include <stddef.h>
#ifdef AAC_DEBUG
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#endif

#define T_HF 8                  /* the X_low row of QMF slot 0 */
#define ADJ 2                   /* ENVELOPE_ADJUSTMENT_OFFSET */

enum { FIXFIX, FIXVAR, VARFIX, VARVAR };

struct spectrum {               /* the header fields whose change rebuilds the tables */
    u8 start_freq, stop_freq, xover, freq_scale, alter_scale, noise_bands;
};

struct sbr_hdr {                /* one SBR unit's header and tables */
    int start, reset, ready, pushed, coupling, nch, ps_allowed, ps_seen;
    u32 rate;                   /* the output rate */
    struct spectrum sp;
    u8 amp_res_hdr, lim_bands, lim_gains, interpol, smoothing;
    int k0, k2, kx[2], m[2], n[2], n_master, n_q, n_lim, num_patches;
    u8 f_master[49], f_high[49], f_low[25], f_noise[6], f_lim[32];
    u8 patch_num[6], patch_start[6];
};
static struct sbr_hdr HDR[AAC_SBR_UNITS];
static int unit_sel;                 /* the selected unit */
#define S (HDR[unit_sel])

struct sbr_ch {
    int num_env, num_noise, frame_class, amp_res, t_env_old, e_a[2];
    u8 freq_res[7], t_env[7], t_q[3], df_env[5], df_noise[2], invf[2][5];
    u8 env_q[6][48], noise_q[3][5];
    u8 add_harm_flag, add_harm[48], s_idx0[48];
    s32 bw[5];                  /* chirp factors, Q30 */
    int noise_idx, sine_idx;
    /* history */
    s32 ana[288];               /* the analysis' input: the last 288 samples */
    s32 xlow[8][32][2];         /* analysis slots 24..31 */
    s32 spill[6][48][2];        /* Y slots 32.. (envelopes reaching into the next frame) */
    u32 ghist[4][48];           /* gains (Q16) and noise levels of the last 4 slots */
    s32 qhist[4][48];
    s16 v[1280];                /* the synthesis' V, a ring; the standard's / 2, saturated */
    int voff;
};
static struct sbr_ch POOL[AAC_SBR_CH];
static int unit_nch, unit_base;             /* the selected unit's channel states: POOL[unit_base ...] */
#define C (POOL + unit_base)
void *const aac_sbr_spare = &POOL[1];
typedef char spare_fits[offsetof(struct sbr_ch, v) >= AAC_SBR_SPARE ? 1 : -1];
int aac_sbr_ps_used;

/* frame scratch, in aac.c's buffer: X_low[40][32][2], gains, noise and sinusoid levels per envelope,
   HF generation's per band coefficients, a QMF row */
#define XLOW ((s32 (*)[32][2])aac_scratch)
#define GAIN ((u32 (*)[48])(aac_scratch + 2560))
#define QLEV ((s32 (*)[48])(aac_scratch + 2560 + 240))
#define SLEV ((s32 (*)[48])(aac_scratch + 2560 + 480))
#define COEF ((s32 (*)[4])(aac_scratch + 2560 + 720))
#define ALPHA ((s32 (*)[4])(aac_scratch + 2560 + 720 + 192))
#define ROW(i) ((s32 (*)[2])(aac_scratch + 2560 + 720 + 192 + 128 + 128 * (i)))   /* 3 x 64 complex */
#if 2560 + 720 + 192 + 128 + 384 > 4096         /* the right channel's input from 4096 on */
#error scratch
#endif

/* ---- small float: m x 2^e, m in [2^30, 2^31) or 0 ---- */
struct pf {
    u32 m;
    int e;
};

static inline int clz64(u64 v)
{
    return (u32)(v >> 32) ? clz32((u32)(v >> 32)) : 32 + clz32((u32)v);
}

static struct pf pf_u64(u64 v, int e)
{
    struct pf r = {0, -2000};
    if (!v)
        return r;
    int n = 63 - clz64(v);
    if (n > 30) {
        v >>= n - 30;
        e += n - 30;
    } else {
        v <<= 30 - n;
        e -= 30 - n;
    }
    r.m = (u32)v;
    r.e = e;
    return r;
}

static inline struct pf pf_mul(struct pf a, struct pf b)
{
    return pf_u64((u64)a.m * b.m, a.e + b.e);
}

static struct pf pf_div(struct pf a, struct pf b)
{
    if (!b.m)
        return pf_u64(a.m ? ~0ull >> 2 : 0, 2000);
    return pf_u64(((u64)a.m << 32) / b.m, a.e - b.e - 32);
}

static struct pf pf_add(struct pf a, struct pf b)
{
    if (!a.m)
        return b;
    if (!b.m)
        return a;
    if (a.e < b.e) {
        struct pf t = a;
        a = b;
        b = t;
    }
    int d = a.e - b.e;
    if (d > 62)
        return a;
    return pf_u64(((u64)a.m << 31) + (((u64)b.m << 31) >> d), a.e - 31);
}

static struct pf pf_sqrt(struct pf a)
{
    if (!a.m)
        return a;
    u64 v = (u64)a.m << 32;
    int e = a.e - 32;
    if (e & 1) {
        v >>= 1;
        e++;
    }
    return pf_u64(aac_isqrt64(v), e / 2);
}

static inline int pf_lt(struct pf a, struct pf b)
{
    if (!a.m || !b.m)
        return !a.m && b.m;
    return a.e != b.e ? a.e < b.e : a.m < b.m;
}

static inline struct pf pf_min(struct pf a, struct pf b)
{
    return pf_lt(b, a) ? b : a;
}

static inline struct pf pf_int(u32 v, int e)
{
    return pf_u64(v, e);
}

/* value x 2^q as an unsigned integer, saturated */
static u32 pf_fix(struct pf a, int q)
{
    int s = a.e + q;
    if (!a.m || s < -31)
        return 0;
    if (s >= 2)
        return 0xffffffffu;
    if (s >= 0)
        return a.m << s;
    return (u32)(((u64)a.m + ((u64)1 << (-s - 1))) >> -s);
}

/* ---- log2 / exp2 for the frequency tables ---- */

static AAC_COLD s32 log2_ratio(u32 a, u32 b)             /* log2(a / b), Q24 */
{
    u64 v = ((u64)a << 32) / b;
    int n = 63 - clz64(v);
    s32 r = (n - 32) * (1 << 24);
    u64 y = n >= 30 ? v >> (n - 30) : v << (30 - n);
    for (int i = 23; i >= 0; i--) {
        y = (y * y) >> 30;
        if (y >= (u64)2 << 30) {
            y >>= 1;
            r += 1 << i;
        }
    }
    return r;
}

static AAC_COLD u64 exp2_q24(s32 x)                      /* 2^(x / 2^24), 0 <= x < 7 x 2^24; Q24 */
{
    u64 r = (u64)1 << 30;
    for (int i = 1; i <= 24; i++)
        if (x & (1 << (24 - i)))
            r = (r * aac_c2pow[i]) >> 30;
    return (r << (x >> 24)) >> 6;
}

static inline int round_q24(s64 v)
{
    return (int)((v + (1 << 23)) >> 24);
}

static void sort_u8(u8 *a, int n)
{
    for (int i = 1; i < n; i++) {
        u8 v = a[i];
        int j = i;
        for (; j > 0 && a[j - 1] > v; j--)
            a[j] = a[j - 1];
        a[j] = v;
    }
}

static AAC_COLD void sort_int(int *a, int n)
{
    for (int i = 1; i < n; i++) {
        int v = a[i], j = i;
        for (; j > 0 && a[j - 1] > v; j--)
            a[j] = a[j - 1];
        a[j] = v;
    }
}

static AAC_COLD void make_bands(int *bands, int start, int stop, int num)
{
    u64 base = exp2_q24(log2_ratio((u32)stop, (u32)start) / num);
    u64 prod = (u64)start << 24;
    int prev = start;
    for (int k = 0; k < num - 1; k++) {
        prod = (prod * base) >> 24;
        int present = (int)((prod + (1 << 23)) >> 24);
        bands[k] = present - prev;
        prev = present;
    }
    bands[num - 1] = stop - prev;
}

/* ---- frequency band tables (14496-3 4.6.18.3) ---- */
static AAC_COLD void make_f_lim(void)
{
    static const u32 warped[3] = {11133010, 9941327, 9394005};     /* 2^(0.49 / {1.2, 2, 3}), Q23 */
    if (S.lim_bands > 0) {
        int pb[7], np = S.num_patches;
        u8 *t = S.f_lim;
        pb[0] = S.kx[1];
        for (int k = 1; k <= np; k++)
            pb[k] = pb[k - 1] + S.patch_num[k - 1];
        memcpy(t, S.f_low, (size_t)S.n[0] + 1);
        for (int k = 1; k < np; k++)
            t[S.n[0] + k] = (u8)pb[k];
        sort_u8(t, np + S.n[0]);
        S.n_lim = S.n[0] + np - 1;
        u8 *in = t + 1, *out = t;
        while (out < t + S.n_lim) {
            int in_pb = 0, out_pb = 0;
            for (int k = 0; k <= np; k++)
                in_pb |= pb[k] == *in, out_pb |= pb[k] == *out;
            if (((u32)*in << 23) >= *out * warped[S.lim_bands - 1])
                *++out = *in++;
            else if (*in == *out || !in_pb) {
                in++;
                S.n_lim--;
            } else if (!out_pb) {
                *out = *in++;
                S.n_lim--;
            } else
                *++out = *in++;
        }
    } else {
        S.f_lim[0] = S.f_low[0];
        S.f_lim[1] = S.f_low[S.n[0]];
        S.n_lim = 1;
    }
}

static AAC_COLD int make_f_master(void)
{
    static const u8 offrate[6] = {0, 1, 2, 3, 4, 5};
    int idx, tmp, max_qmf;
    switch (S.rate) {
    case 16000: idx = 0; break;
    case 22050: idx = 1; break;
    case 24000: idx = 2; break;
    case 32000: idx = 3; break;
    case 44100: case 48000: case 64000: idx = 4; break;
    case 88200: case 96000: idx = 5; break;
    default: return -1;
    }
    tmp = S.rate < 32000 ? 3000 : S.rate < 64000 ? 4000 : 5000;
    int start_min = (int)(((u32)tmp * 128 + S.rate / 2) / S.rate);
    int stop_min = (int)(((u32)tmp * 256 + S.rate / 2) / S.rate);
    S.k0 = start_min + aac_sbr_offset[offrate[idx] * 16 + S.sp.start_freq];
    if (S.sp.stop_freq < 14) {
        int dk[13];
        S.k2 = stop_min;
        make_bands(dk, stop_min, 64, 13);
        sort_int(dk, 13);
        for (int k = 0; k < S.sp.stop_freq; k++)
            S.k2 += dk[k];
    } else
        S.k2 = (S.sp.stop_freq == 14 ? 2 : 3) * S.k0;
    if (S.k2 > 64)
        S.k2 = 64;
    max_qmf = S.rate <= 32000 ? 48 : S.rate == 44100 ? 35 : 32;
    if (S.k2 - S.k0 > max_qmf || S.k0 <= 0 || S.k2 <= S.k0)
        return -1;
    if (!S.sp.freq_scale) {
        int dk = S.sp.alter_scale + 1, k2diff;
        S.n_master = ((S.k2 - S.k0 + (dk & 2)) >> dk) << 1;
        if (S.n_master <= 0 || S.sp.xover >= S.n_master || S.n_master > 48)
            return -1;
        int fm[49];
        for (int k = 1; k <= S.n_master; k++)
            fm[k] = dk;
        k2diff = S.k2 - S.k0 - S.n_master * dk;
        if (k2diff < 0) {
            fm[1]--;
            fm[2] -= k2diff < -1;
        } else if (k2diff)
            fm[S.n_master]++;
        fm[0] = S.k0;
        for (int k = 1; k <= S.n_master; k++)
            fm[k] += fm[k - 1];
        for (int k = 0; k <= S.n_master; k++) {
            if (fm[k] < 0 || fm[k] > 64)
                return -1;
            S.f_master[k] = (u8)fm[k];
        }
    } else {
        int half = 7 - S.sp.freq_scale, two, nb0, k1;
        int vk0[50], vk1[50];
        if (49 * S.k2 > 110 * S.k0) {
            two = 1;
            k1 = 2 * S.k0;
        } else {
            two = 0;
            k1 = S.k2;
        }
        nb0 = round_q24((s64)half * log2_ratio((u32)k1, (u32)S.k0)) * 2;
        if (nb0 <= 0 || nb0 > 48)
            return -1;
        make_bands(vk0 + 1, S.k0, k1, nb0);
        sort_int(vk0 + 1, nb0);
        int vdk0_max = vk0[nb0];
        vk0[0] = S.k0;
        for (int k = 1; k <= nb0; k++) {
            if (vk0[k] <= 0)
                return -1;
            vk0[k] += vk0[k - 1];
        }
        if (two) {
            s64 t = (s64)half * log2_ratio((u32)S.k2, (u32)k1);
            if (S.sp.alter_scale)
                t = t * 10 / 13;                /* 1 / 1.3 */
            int nb1 = round_q24(t) * 2;
            if (nb1 <= 0 || nb0 + nb1 > 48)
                return -1;
            make_bands(vk1 + 1, k1, S.k2, nb1);
            int vdk1_min = vk1[1];
            for (int k = 2; k <= nb1; k++)
                if (vk1[k] < vdk1_min)
                    vdk1_min = vk1[k];
            if (vdk1_min < vdk0_max) {
                sort_int(vk1 + 1, nb1);
                int change = vdk0_max - vk1[1], h = (vk1[nb1] - vk1[1]) >> 1;
                if (h < change)
                    change = h;
                vk1[1] += change;
                vk1[nb1] -= change;
            }
            sort_int(vk1 + 1, nb1);
            vk1[0] = k1;
            for (int k = 1; k <= nb1; k++) {
                if (vk1[k] <= 0)
                    return -1;
                vk1[k] += vk1[k - 1];
            }
            S.n_master = nb0 + nb1;
            if (S.sp.xover >= S.n_master)
                return -1;
            for (int k = 0; k <= nb0; k++)
                S.f_master[k] = (u8)vk0[k];
            for (int k = 1; k <= nb1; k++)
                S.f_master[nb0 + k] = (u8)vk1[k];
        } else {
            S.n_master = nb0;
            if (S.sp.xover >= S.n_master)
                return -1;
            for (int k = 0; k <= nb0; k++)
                S.f_master[k] = (u8)vk0[k];
        }
        for (int k = 0; k <= S.n_master; k++)
            if (S.f_master[k] > 64)
                return -1;
    }
    return 0;
}

static int calc_patches(void)
{
    int last_k = -1, last_msb = -1, sb = 0, k, msb = S.k0, usb = S.kx[1];
    int goal = (int)((2048000u + S.rate / 2) / S.rate);
    S.num_patches = 0;
    if (goal < S.kx[1] + S.m[1]) {
        for (k = 0; S.f_master[k] < goal; k++)
            ;
    } else
        k = S.n_master;
    do {
        int odd = 0;
        if (k == last_k && msb == last_msb)
            return -1;
        last_k = k;
        last_msb = msb;
        for (int i = k; i == k || sb > S.k0 - 1 + msb - odd; i--) {
            if (i < 0)
                return -1;
            sb = S.f_master[i];
            odd = (sb + S.k0) & 1;
        }
        if (S.num_patches > 5)
            return -1;
        int n = sb - usb > 0 ? sb - usb : 0;
        S.patch_num[S.num_patches] = (u8)n;
        S.patch_start[S.num_patches] = (u8)(S.k0 - odd - n);
        if (S.k0 - odd - n < 0)
            return -1;
        if (n > 0) {
            usb = sb;
            msb = sb;
            S.num_patches++;
        } else
            msb = S.kx[1];
        if (S.f_master[k] - sb < 3)
            k = S.n_master;
    } while (sb != S.kx[1] + S.m[1]);
    if (S.num_patches > 1 && S.patch_num[S.num_patches - 1] < 3)
        S.num_patches--;
    return 0;
}

static AAC_COLD int make_f_derived(void)
{
    S.n[1] = S.n_master - S.sp.xover;
    S.n[0] = (S.n[1] + 1) >> 1;
    memcpy(S.f_high, S.f_master + S.sp.xover, (size_t)S.n[1] + 1);
    S.m[1] = S.f_high[S.n[1]] - S.f_high[0];
    S.kx[1] = S.f_high[0];
    if (S.kx[1] + S.m[1] > 64 || S.kx[1] > 32 || S.m[1] <= 0 || S.m[1] > 48 || S.kx[1] < S.k0)
        return -1;
    int odd = S.n[1] & 1;
    S.f_low[0] = S.f_high[0];
    for (int k = 1; k <= S.n[0]; k++)
        S.f_low[k] = S.f_high[2 * k - odd];
    S.n_q = round_q24((s64)S.sp.noise_bands * log2_ratio((u32)S.k2, (u32)S.kx[1]));
    if (S.n_q < 1)
        S.n_q = 1;
    if (S.n_q > 5) {
        S.n_q = 1;
        return -1;
    }
    S.f_noise[0] = S.f_low[0];
    for (int k = 1, t = 0; k <= S.n_q; k++) {
        t += (S.n[0] - t) / (S.n_q + 1 - k);
        S.f_noise[k] = S.f_low[t];
    }
    if (calc_patches())
        return -1;
    make_f_lim();
    C[0].noise_idx = C[1].noise_idx = 0;
#ifdef AAC_DEBUG
    {
        char *e = getenv("NOISE_OFF");
        if (e)
            C[0].noise_idx = C[1].noise_idx = atoi(e) & 511;
        e = getenv("SINE_OFF");
        if (e)
            C[0].sine_idx = C[1].sine_idx = atoi(e) & 3;
    }
#endif
#ifdef AAC_DEBUG
    fprintf(stderr, "sbr tables: rate %u sp %d %d %d %d %d %d k0 %d k2 %d kx %d m %d n %d %d nq %d nlim %d patches %d master",
            S.rate, S.sp.start_freq, S.sp.stop_freq, S.sp.xover, S.sp.freq_scale, S.sp.alter_scale, S.sp.noise_bands,
            S.k0, S.k2, S.kx[1], S.m[1], S.n[0], S.n[1], S.n_q, S.n_lim, S.num_patches);
    for (int i = 0; i <= S.n_master; i++)
        fprintf(stderr, " %d", S.f_master[i]);
    fprintf(stderr, "\n");
#endif
    return 0;
}

static void turnoff(void)
{
    S.start = 0;
    S.ready = 0;
    S.kx[1] = 32;
    S.m[1] = 0;
    C[0].e_a[1] = -1;
    if (unit_nch == 2)
        C[1].e_a[1] = -1;
    memset(&S.sp, 0xff, sizeof(S.sp));
}

void aac_sbr_select(int unit, int nch, int base)
{
    unit_sel = unit >= 0 && unit < AAC_SBR_UNITS ? unit : 0;
    unit_nch = nch == 1 ? 1 : 2;
    unit_base = base >= 0 && base + unit_nch <= AAC_SBR_CH ? base : 0;
}

AAC_COLD void aac_sbr_reset(int ch)
{
    (void)ch;
    memset(HDR, 0, sizeof(HDR));
    memset(POOL, 0, sizeof(POOL));
    aac_sbr_select(0, 2, 0);
    aac_ps_reset();                             /* before turnoff(): its state is in POOL[1] */
    for (int k = 0; k < AAC_SBR_CH; k++)
        POOL[k].e_a[1] = -1;
    for (int u = 0; u < AAC_SBR_UNITS; u++) {
        aac_sbr_select(u, 2, 0);
        turnoff();
        S.kx[0] = S.kx[1];
    }
    aac_sbr_select(0, 2, 0);
    aac_sbr_ps_used = 0;
}

/* ---- bitstream ---- */
static const s8 huff_off[10] = {-60, -60, -24, -24, -31, -31, -12, -12, -31, -12};

static int sbr_vlc(struct aac_bits *b, int t)
{
    int v = aac_huff(b, aac_huff_sbr[t], AAC_HUFF_SBR_ROOT);
    return v < 0 ? -1000 : v + huff_off[t];
}

static AAC_COLD void read_header(struct aac_bits *b)
{
    struct spectrum old = S.sp;
    int old_lim = S.lim_bands;
    S.start = 1;
    S.ready = 0;
    S.amp_res_hdr = (u8)aac_get1(b);
    S.sp.start_freq = (u8)aac_get(b, 4);
    S.sp.stop_freq = (u8)aac_get(b, 4);
    S.sp.xover = (u8)aac_get(b, 3);
    aac_get(b, 2);
    int x1 = (int)aac_get1(b), x2 = (int)aac_get1(b);
    if (x1) {
        S.sp.freq_scale = (u8)aac_get(b, 2);
        S.sp.alter_scale = (u8)aac_get1(b);
        S.sp.noise_bands = (u8)aac_get(b, 2);
    } else {
        S.sp.freq_scale = 2;
        S.sp.alter_scale = 1;
        S.sp.noise_bands = 2;
    }
    if (memcmp(&old, &S.sp, sizeof(old)))
        S.reset = 1;
    if (x2) {
        S.lim_bands = (u8)aac_get(b, 2);
        S.lim_gains = (u8)aac_get(b, 2);
        S.interpol = (u8)aac_get1(b);
        S.smoothing = (u8)aac_get1(b);
    } else {
        S.lim_bands = 2;
        S.lim_gains = 2;
        S.interpol = 1;
        S.smoothing = 1;
    }
    if (S.lim_bands != old_lim && !S.reset && S.n[0])
        make_f_lim();
}

static int read_grid(struct aac_bits *b, struct sbr_ch *c)
{
    static const u8 ceil_log2[6] = {0, 1, 2, 2, 3, 3};
    int ptr = 0, trail = 16, nlead, ntrail, n, old = c->num_env;
    c->freq_res[0] = c->freq_res[c->num_env];
    c->amp_res = S.amp_res_hdr;
    c->t_env_old = c->t_env[old];
    int cls = (int)aac_get(b, 2);
    switch (cls) {
    case FIXFIX:
        n = 1 << aac_get(b, 2);
        if (n > 5)
            return -1;
        c->num_env = n;
        if (n == 1)
            c->amp_res = 0;
        c->t_env[0] = 0;
        c->t_env[n] = 16;
        trail = (16 + (n >> 1)) / n;
        for (int i = 0; i < n - 1; i++)
            c->t_env[i + 1] = (u8)(c->t_env[i] + trail);
        c->freq_res[1] = (u8)aac_get1(b);
        for (int i = 1; i < n; i++)
            c->freq_res[i + 1] = c->freq_res[1];
        break;
    case FIXVAR:
        trail += (int)aac_get(b, 2);
        ntrail = (int)aac_get(b, 2);
        n = c->num_env = ntrail + 1;
        c->t_env[0] = 0;
        c->t_env[n] = (u8)trail;
        for (int i = ntrail; i > 0; i--)
            c->t_env[i] = (u8)(c->t_env[i + 1] - 2 * (int)aac_get(b, 2) - 2);
        ptr = (int)aac_get(b, ceil_log2[n]);
        for (int i = 0; i < n; i++)
            c->freq_res[n - i] = (u8)aac_get1(b);
        break;
    case VARFIX:
        c->t_env[0] = (u8)aac_get(b, 2);
        nlead = (int)aac_get(b, 2);
        n = c->num_env = nlead + 1;
        c->t_env[n] = 16;
        for (int i = 0; i < nlead; i++)
            c->t_env[i + 1] = (u8)(c->t_env[i] + 2 * (int)aac_get(b, 2) + 2);
        ptr = (int)aac_get(b, ceil_log2[n]);
        for (int i = 1; i <= n; i++)
            c->freq_res[i] = (u8)aac_get1(b);
        break;
    default:
        c->t_env[0] = (u8)aac_get(b, 2);
        trail += (int)aac_get(b, 2);
        nlead = (int)aac_get(b, 2);
        ntrail = (int)aac_get(b, 2);
        n = nlead + ntrail + 1;
        if (n > 5)
            return -1;
        c->num_env = n;
        c->t_env[n] = (u8)trail;
        for (int i = 0; i < nlead; i++)
            c->t_env[i + 1] = (u8)(c->t_env[i] + 2 * (int)aac_get(b, 2) + 2);
        for (int i = n - 1; i >= n - ntrail; i--)
            c->t_env[i] = (u8)(c->t_env[i + 1] - 2 * (int)aac_get(b, 2) - 2);
        ptr = (int)aac_get(b, ceil_log2[n]);
        for (int i = 1; i <= n; i++)
            c->freq_res[i] = (u8)aac_get1(b);
        break;
    }
    c->frame_class = cls;
    if (ptr > n + 1)
        return -1;
    for (int i = 1; i <= n; i++)
        if (c->t_env[i - 1] >= c->t_env[i] || c->t_env[i] > 32)
            return -1;
    c->num_noise = (n > 1) + 1;
    c->t_q[0] = c->t_env[0];
    c->t_q[c->num_noise] = c->t_env[n];
    if (c->num_noise > 1) {
        int idx;
        if (cls == FIXFIX)
            idx = n >> 1;
        else if (cls & 1)
            idx = n - (ptr - 1 > 1 ? ptr - 1 : 1);
        else
            idx = !ptr ? 1 : ptr == 1 ? n - 1 : ptr - 1;
        if (idx < 0 || idx > n)
            return -1;
        c->t_q[1] = c->t_env[idx];
    }
    c->e_a[0] = -(c->e_a[1] != old);
    c->e_a[1] = -1;
    if ((cls & 1) && ptr)
        c->e_a[1] = n + 1 - ptr;
    else if (cls == VARFIX && ptr > 1)
        c->e_a[1] = ptr - 1;
    return 0;
}

static void copy_grid(struct sbr_ch *d, const struct sbr_ch *s)
{
    d->freq_res[0] = d->freq_res[d->num_env];
    d->t_env_old = d->t_env[d->num_env];
    d->e_a[0] = -(d->e_a[1] != d->num_env);
    memcpy(d->freq_res + 1, s->freq_res + 1, sizeof(d->freq_res) - 1);
    memcpy(d->t_env, s->t_env, sizeof(d->t_env));
    memcpy(d->t_q, s->t_q, sizeof(d->t_q));
    d->num_env = s->num_env;
    d->amp_res = s->amp_res;
    d->num_noise = s->num_noise;
    d->frame_class = s->frame_class;
    d->e_a[1] = s->e_a[1];
}

static void read_dtdf(struct aac_bits *b, struct sbr_ch *c)
{
    for (int i = 0; i < c->num_env; i++)
        c->df_env[i] = (u8)aac_get1(b);
    for (int i = 0; i < c->num_noise; i++)
        c->df_noise[i] = (u8)aac_get1(b);
}

static void read_invf(struct aac_bits *b, struct sbr_ch *c)
{
    memcpy(c->invf[1], c->invf[0], 5);
    for (int i = 0; i < S.n_q; i++)
        c->invf[0][i] = (u8)aac_get(b, 2);
}

static int read_envelope(struct aac_bits *b, struct sbr_ch *c, int ch)
{
    int delta = (ch == 1 && S.coupling) + 1, odd = S.n[1] & 1, bits, th, fh;
    if (S.coupling && ch) {
        bits = c->amp_res ? 5 : 6;
        th = c->amp_res ? 6 : 2;
        fh = c->amp_res ? 7 : 3;
    } else {
        bits = c->amp_res ? 6 : 7;
        th = c->amp_res ? 4 : 0;
        fh = c->amp_res ? 5 : 1;
    }
    for (int i = 0; i < c->num_env; i++) {
        int res = c->freq_res[i + 1], nb = S.n[res];
        u8 *cur = c->env_q[i + 1], *prev = c->env_q[i];
        if (c->df_env[i]) {
            for (int j = 0; j < nb; j++) {
                int k = res == c->freq_res[i] ? j : res ? (j + odd) >> 1 : (j ? 2 * j - odd : 0);
                int v = prev[k] + delta * sbr_vlc(b, th);
                if (v < 0 || v > 127)
                    return -1;
                cur[j] = (u8)v;
            }
        } else {
            int v = delta * (int)aac_get(b, bits);
            cur[0] = (u8)v;
            for (int j = 1; j < nb; j++) {
                v += delta * sbr_vlc(b, fh);
                if (v < 0 || v > 127)
                    return -1;
                cur[j] = (u8)v;
            }
        }
    }
    memcpy(c->env_q[0], c->env_q[c->num_env], sizeof(c->env_q[0]));
    return 0;
}

static int read_noise(struct aac_bits *b, struct sbr_ch *c, int ch)
{
    int delta = (ch == 1 && S.coupling) + 1;
    int th = S.coupling && ch ? 9 : 8, fh = S.coupling && ch ? 7 : 5;
    for (int i = 0; i < c->num_noise; i++) {
        u8 *cur = c->noise_q[i + 1], *prev = c->noise_q[i];
        if (c->df_noise[i]) {
            for (int j = 0; j < S.n_q; j++) {
                int v = prev[j] + delta * sbr_vlc(b, th);
                if (v < 0 || v > 30)
                    return -1;
                cur[j] = (u8)v;
            }
        } else {
            int v = delta * (int)aac_get(b, 5);
            cur[0] = (u8)v;
            for (int j = 1; j < S.n_q; j++) {
                v += delta * sbr_vlc(b, fh);
                if (v < 0 || v > 30)
                    return -1;
                cur[j] = (u8)v;
            }
        }
    }
    memcpy(c->noise_q[0], c->noise_q[c->num_noise], sizeof(c->noise_q[0]));
    return 0;
}

static void read_harmonic(struct aac_bits *b, struct sbr_ch *c)
{
    if ((c->add_harm_flag = (u8)aac_get1(b)))
        for (int i = 0; i < S.n[1]; i++)
            c->add_harm[i] = (u8)aac_get1(b);
}

static int read_data(struct aac_bits *b, int nch)
{
    S.ready = 1;
    if (nch == 1) {
        if (aac_get1(b))
            aac_get(b, 4);
        if (read_grid(b, &C[0]))
            return -1;
        read_dtdf(b, &C[0]);
        read_invf(b, &C[0]);
        if (read_envelope(b, &C[0], 0) || read_noise(b, &C[0], 0))
            return -1;
        read_harmonic(b, &C[0]);
    } else {
        if (aac_get1(b))
            aac_get(b, 8);
        if ((S.coupling = (int)aac_get1(b))) {
            if (read_grid(b, &C[0]))
                return -1;
            copy_grid(&C[1], &C[0]);
            read_dtdf(b, &C[0]);
            read_dtdf(b, &C[1]);
            read_invf(b, &C[0]);
            memcpy(C[1].invf[1], C[1].invf[0], 5);
            memcpy(C[1].invf[0], C[0].invf[0], 5);
            if (read_envelope(b, &C[0], 0) || read_noise(b, &C[0], 0) ||
                read_envelope(b, &C[1], 1) || read_noise(b, &C[1], 1))
                return -1;
        } else {
            if (read_grid(b, &C[0]) || read_grid(b, &C[1]))
                return -1;
            read_dtdf(b, &C[0]);
            read_dtdf(b, &C[1]);
            read_invf(b, &C[0]);
            read_invf(b, &C[1]);
            if (read_envelope(b, &C[0], 0) || read_envelope(b, &C[1], 1) ||
                read_noise(b, &C[0], 0) || read_noise(b, &C[1], 1))
                return -1;
        }
        read_harmonic(b, &C[0]);
        read_harmonic(b, &C[1]);
    }
    if (aac_get1(b)) {                          /* bs_extended_data */
        int left = (int)aac_get(b, 4);
        if (left == 15)
            left += (int)aac_get(b, 8);
        left *= 8;
        while (left > 7) {
            int id = (int)aac_get(b, 2);
            left -= 2;
            if (id == 2 && S.ps_allowed && nch == 1) {
                left -= aac_ps_parse(b, left);
                aac_sbr_ps_used = 1;
            } else {
                b->pos += (u32)left;
                left = 0;
            }
        }
        if (left > 0)
            b->pos += (u32)left;
    }
    return aac_left(b) < 0 ? -1 : 0;
}


int aac_sbr_parse(struct aac_bits *hb, int cnt, int crc, int nch, u32 core_rate, int ps_allowed)
{
    struct aac_bits b = *hb;
    u32 end = hb->pos + (u32)cnt * 8 - 4;
    if (end < b.end)
        b.end = end;
    if (!S.rate)
        S.rate = core_rate * 2;
    S.ps_allowed = ps_allowed;
    S.reset = 0;
    if (nch == 2 && S.ps_seen) {                /* back to a stereo element: the spare (PS state) is C[1] again */
        memset(&C[1], 0, offsetof(struct sbr_ch, v));
        C[1].e_a[1] = -1;
        S.ps_seen = 0;
    }
    if (crc)
        aac_get(&b, 10);
    S.kx[0] = S.kx[1];
    S.m[0] = S.m[1];
    S.pushed = 1;
    if (aac_get1(&b))
        read_header(&b);
    if (aac_left(&b) < 0) {
        turnoff();
        return -1;
    }
    if (S.reset && (make_f_master() || make_f_derived())) {
#ifdef AAC_DEBUG
        fprintf(stderr, "sbr tables failed rate %u k0 %d k2 %d sp %d %d %d %d %d %d\n", (unsigned)S.rate, S.k0, S.k2, S.sp.start_freq, S.sp.stop_freq, S.sp.xover, S.sp.freq_scale, S.sp.alter_scale, S.sp.noise_bands);
#endif
        turnoff();
        return -1;
    }
    if (S.start) {
        S.nch = nch;
        if (read_data(&b, nch)) {
#ifdef AAC_DEBUG
            fprintf(stderr, "sbr data failed\n");
#endif
            turnoff();
            return -1;
        }
#ifdef AAC_DEBUG
        fprintf(stderr, "sbr nch=%d coupling=%d interpol=%d smoothing=%d limb=%d limg=%d amp=%d class=%d nenv=%d harm=%d ea=%d reset=%d fs=%d alt=%d nb=%d nq=%d\n",
                nch, S.coupling, S.interpol, S.smoothing, S.lim_bands, S.lim_gains, C[0].amp_res, C[0].frame_class,
                C[0].num_env, C[0].add_harm_flag, C[0].e_a[1], S.reset, S.sp.freq_scale, S.sp.alter_scale, S.sp.noise_bands, S.n_q);
        if (getenv("QDBG"))
            for (int ch = 0; ch < nch; ch++)
                for (int e = 1; e <= C[ch].num_env; e++) {
                    fprintf(stderr, "  ch %d env %d t %d-%d res %d df %d:", ch, e, C[ch].t_env[e - 1], C[ch].t_env[e], C[ch].freq_res[e], C[ch].df_env[e - 1]);
                    for (int i = 0; i < S.n[C[ch].freq_res[e]]; i++)
                        fprintf(stderr, " %d", C[ch].env_q[e][i]);
                    fprintf(stderr, " | noise %d %d\n", C[ch].noise_q[1][0], C[ch].noise_q[1][1]);
                }
#endif
    }
    return 0;
}

/* ---- QMF banks ---- */
/* 32-point forward complex FFT in place, natural order in and out, the result / 32 */
static void fft32(s32 (*z)[2])
{
    for (int i = 0; i < 32; i++) {
        int j = aac_rev5[i];
        if (j > i) {
            s32 t0 = z[i][0], t1 = z[i][1];
            z[i][0] = z[j][0];
            z[i][1] = z[j][1];
            z[j][0] = t0;
            z[j][1] = t1;
        }
    }
    for (int half = 1, step = 16; half < 32; half <<= 1, step >>= 1) {
        for (int i = 0; i < 32; i += 2 * half) {
            for (int j = 0; j < half; j++) {
                s32 *a = z[i + j], *b = z[i + j + half];
                s32 wr = aac_tw32[j * step][0], wi = aac_tw32[j * step][1];
                s32 br = dsp_hi_sub(b[0], wr, b[1], wi);
                s32 bi = dsp_hi_add(b[0], wi, b[1], wr);
                s32 ar = a[0] >> 1, ai = a[1] >> 1;
                a[0] = ar + br;
                a[1] = ai + bi;
                b[0] = ar - br;
                b[1] = ai - bi;
            }
        }
    }
}

static inline s16 sat16(s32 v)
{
    return (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

static inline s32 rshift_round(s32 v, int sh)
{
    if (sh > 0)
        return (s32)(((s64)v + ((s64)1 << (sh - 1))) >> sh);
    return (s32)((u32)v << -sh);
}

/* the block-floating shift putting max |x| at or under 2^28 */
static int norm_shift(u32 mx)
{
    if (!mx)
        return 0;
    return clz32(mx) - 3;
}

/* one analysis slot: 32 new samples (in, S16 x 256, or NULL: from the history) into X[32][2] */
static void qmf_analysis(struct sbr_ch *c, const s32 *in, int slot, s32 (*X)[2])
{
    s32 u[64];
    const s32 *w = aac_qmf_window;
    int t0 = 32 * slot + 31;                    /* the time of x(0) */
    u32 mx = 0;
    for (int n = 0; n < 64; n++) {
        s64 acc = 0;
        #pragma GCC unroll 5
        for (int j = 0; j < 5; j++) {
            int i = n + 64 * j, t = t0 - i;
            s32 x = t >= 0 ? in[t] : c->ana[288 + t];
            acc = dsp_madd(acc, x, w[2 * i]);
        }
        u[n] = (s32)(acc >> 31);
        mx |= (u32)(u[n] < 0 ? -u[n] : u[n]);
    }
    int sh = norm_shift(mx);
    s32 z[32][2];
    for (int m = 0; m < 32; m++) {
        s32 a = rshift_round(u[2 * m], -sh), b = rshift_round(u[2 * m + 1], -sh);
        /* conj: the inverse DFT as conj(FFT(conj)) */
        z[m][0] = (s32)(dsp_msub(dsp_mul(a, aac_ana_tw[m][0]), b, aac_ana_tw[m][1]) >> 31);
        z[m][1] = -(s32)(dsp_madd(dsp_mul(a, aac_ana_tw[m][1]), b, aac_ana_tw[m][0]) >> 31);
    }
    fft32(z);
    for (int k = 0; k < 32; k++) {
        s32 cr = z[k][0], ci = -z[k][1];        /* C[k] */
        s32 dr = z[31 - k][0], di = z[31 - k][1];   /* conj(C[31 - k]) */
        s32 pr = cr + dr, pi = ci + di, mr = cr - dr, mi = ci - di;
        const s32 (*e)[2] = aac_ana_post[k];
        /* X = e^(-i th) P - i e^(3 i th) M */
        /* -i (tr + i ti) = ti - i tr, tr = mr e10 - mi e11, ti = mr e11 + mi e10: folded into the chains */
        s64 xr = dsp_msub(dsp_mul(pr, e[0][0]), pi, e[0][1]);
        s64 xi = dsp_madd(dsp_mul(pr, e[0][1]), pi, e[0][0]);
        xr = dsp_madd(xr, mr, e[1][1]);
        xr = dsp_madd(xr, mi, e[1][0]);
        xi = dsp_msub(xi, mr, e[1][0]);
        xi = dsp_madd(xi, mi, e[1][1]);
        X[k][0] = rshift_round((s32)(xr >> 31), sh);
        X[k][1] = rshift_round((s32)(xi >> 31), sh);
    }
}

/* DCT-IV of 64 real values (in at stride 2) into out[64] / 32 */
static void dct4_64(const s32 *in, int rev, s32 *out, int sh)
{
    s32 z[32][2];
    for (int m = 0; m < 32; m++) {
        s32 a = in[2 * (rev ? 63 - 2 * m : 2 * m)], b = in[2 * (rev ? 2 * m : 63 - 2 * m)];
        a = rshift_round(a, -sh);
        b = rshift_round(b, -sh);
        z[m][0] = (s32)(dsp_msub(dsp_mul(a, aac_dct_pre[m][0]), b, aac_dct_pre[m][1]) >> 31);
        z[m][1] = (s32)(dsp_madd(dsp_mul(a, aac_dct_pre[m][1]), b, aac_dct_pre[m][0]) >> 31);
    }
    fft32(z);
    for (int k = 0; k < 32; k++) {
        s32 yr = (s32)(dsp_msub(dsp_mul(z[k][0], aac_dct_post[k][0]), z[k][1], aac_dct_post[k][1]) >> 31);
        s32 yi = (s32)(dsp_madd(dsp_mul(z[k][0], aac_dct_post[k][1]), z[k][1], aac_dct_post[k][0]) >> 31);
        out[2 * k] = yr;
        out[63 - 2 * k] = -yi;
    }
}

/* one synthesis slot: X[64][2] (8 x standard) into 64 samples at out (stride 2), S16 */
static void qmf_synthesis(struct sbr_ch *c, s32 (*X)[2], s16 *out, s32 gain)
{
    s32 cr[64], sr[64];
    u32 mx = 0;
    for (int k = 0; k < 64; k++)
        mx |= (u32)(X[k][0] < 0 ? -X[k][0] : X[k][0]) | (u32)(X[k][1] < 0 ? -X[k][1] : X[k][1]);
    int sh = norm_shift(mx);
    dct4_64(&X[0][0], 0, cr, sh);
    dct4_64(&X[0][1], 1, sr, sh);
    c->voff = c->voff >= 128 ? c->voff - 128 : 1280 - 128;
    s16 *v = c->v + c->voff;
    for (int n = 0; n < 64; n++) {
        s32 s = n & 1 ? -sr[n] : sr[n];
        v[n] = sat16(rshift_round(s - cr[n], sh + 5));
        v[127 - n] = sat16(rshift_round(cr[n] + s, sh + 5));
    }
    const s32 *w = aac_qmf_window;
    const s16 *seg[10];
    for (int i = 0; i < 5; i++) {
        int p0 = c->voff + 256 * i, p1 = p0 + 192;
        if (p0 >= 1280)
            p0 -= 1280;
        if (p1 >= 1280)
            p1 -= 1280;
        seg[2 * i] = c->v + p0;
        seg[2 * i + 1] = c->v + p1;
    }
    for (int n = 0; n < 64; n++) {
        s64 acc = 0;
        #pragma GCC unroll 10
        for (int j = 0; j < 10; j++)
            acc = dsp_madd(acc, seg[j][n], w[64 * j + n]);
        s32 y = (s32)(acc >> 29);               /* 2 x */
        if (gain != 1 << 30)
            y = mul30(y, gain);
        y = (y + 1) >> 1;
        out[2 * n] = (s16)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
    }
}

/* ---- HF generation (4.6.18.6) ---- */
static u8 src_band[48];                         /* the X_low band a high band copies, 255: none */

/* the LPC predictors of the low bands k < k0: ALPHA[k] = a0, a1 (Q29) */
static void inverse_filter(void)
{
    s32 (*X)[32][2] = XLOW;
    for (int k = 0; k < S.k0; k++) {
        /* the band's 40 values scaled to |x| < 2^26: the sums of products then fit in 64 bits */
        s32 x[40][2];
        u32 am = 0;
        for (int i = 0; i < 40; i++)
            am |= (u32)(X[i][k][0] < 0 ? -X[i][k][0] : X[i][k][0]) | (u32)(X[i][k][1] < 0 ? -X[i][k][1] : X[i][k][1]);
        int xs = 6 - clz32(am);
        if (xs < 0)
            xs = 0;
        for (int i = 0; i < 40; i++) {
            x[i][0] = X[i][k][0] >> xs;
            x[i][1] = X[i][k][1] >> xs;
        }
        s64 s0 = 0, s1r = 0, s1i = 0, s2r, s2i;
        s2r = (s64)x[0][0] * x[2][0] + (s64)x[0][1] * x[2][1];
        s2i = (s64)x[0][0] * x[2][1] - (s64)x[0][1] * x[2][0];
        for (int i = 1; i < 38; i++) {
            s64 xr = x[i][0], xi = x[i][1];
            s0 += xr * xr + xi * xi;
            s1r += xr * x[i + 1][0] + xi * x[i + 1][1];
            s1i += xr * x[i + 1][1] - xi * x[i + 1][0];
            s2r += xr * x[i + 2][0] + xi * x[i + 2][1];
            s2i += xr * x[i + 2][1] - xi * x[i + 2][0];
        }
        s64 p[8];                               /* p01 re im, p02 re im, p11, p12 re im, p22 */
        p[0] = s1r + (s64)x[38][0] * x[39][0] + (s64)x[38][1] * x[39][1];
        p[1] = s1i + (s64)x[38][0] * x[39][1] - (s64)x[38][1] * x[39][0];
        p[2] = s2r;
        p[3] = s2i;
        p[4] = s0 + (s64)x[38][0] * x[38][0] + (s64)x[38][1] * x[38][1];
        p[5] = s1r + (s64)x[0][0] * x[1][0] + (s64)x[0][1] * x[1][1];
        p[6] = s1i + (s64)x[0][0] * x[1][1] - (s64)x[0][1] * x[1][0];
        p[7] = s0 + (s64)x[0][0] * x[0][0] + (s64)x[0][1] * x[0][1];
        u64 mx = 0;
        for (int i = 0; i < 8; i++)
            mx |= (u64)(p[i] < 0 ? -p[i] : p[i]);
        int sh = 64 - clz64(mx) - 30;
        s32 q[8];
        for (int i = 0; i < 8; i++)
            q[i] = (s32)(sh > 0 ? p[i] >> sh : p[i]);
        s32 a1r = 0, a1i = 0, a0r = 0, a0i = 0;
        int bad = 0;
        s64 c2 = (s64)q[5] * q[5] + (s64)q[6] * q[6];
        s64 dk = (s64)q[7] * q[4] - (c2 - (c2 >> 20));
        if (dk) {
            s64 tr = (s64)q[0] * q[5] - (s64)q[1] * q[6] - (s64)q[2] * q[4];
            s64 ti = (s64)q[0] * q[6] + (s64)q[1] * q[5] - (s64)q[3] * q[4];
            s64 ad = dk < 0 ? -dk : dk;
            int s2 = 64 - clz64((u64)ad) - 31;
            if (s2 > 0) {
                dk >>= s2;
                tr >>= s2;
                ti >>= s2;
                ad >>= s2;
            }
            if ((tr < 0 ? -tr : tr) >= 4 * ad || (ti < 0 ? -ti : ti) >= 4 * ad)
                bad = 1;
            else {
                a1r = (s32)((tr * (1 << 29)) / dk);
                a1i = (s32)((ti * (1 << 29)) / dk);
            }
        }
        if (!bad && q[4]) {
            s64 tr = (s64)q[0] + (((s64)a1r * q[5] + (s64)a1i * q[6]) >> 29);
            s64 ti = (s64)q[1] + (((s64)a1i * q[5] - (s64)a1r * q[6]) >> 29);
            if ((tr < 0 ? -tr : tr) >= 4 * (s64)q[4] || (ti < 0 ? -ti : ti) >= 4 * (s64)q[4])
                bad = 1;
            else {
                a0r = (s32)(-(tr * (1 << 29)) / q[4]);
                a0i = (s32)(-(ti * (1 << 29)) / q[4]);
            }
        }
        const u64 lim = (u64)1 << 62;           /* |a|^2 >= 16 */
        if (bad || (u64)((s64)a1r * a1r) + (u64)((s64)a1i * a1i) >= lim ||
            (u64)((s64)a0r * a0r) + (u64)((s64)a0i * a0i) >= lim)
            a0r = a0i = a1r = a1i = 0;
        ALPHA[k][0] = a0r;
        ALPHA[k][1] = a0i;
        ALPHA[k][2] = a1r;
        ALPHA[k][3] = a1i;
#ifdef AAC_DEBUG
        if (getenv("LDBG")) {
            double x[40][2], phi[3][2][2], a0[2], a1[2];
            for (int i = 0; i < 40; i++)
                x[i][0] = X[i][k][0], x[i][1] = X[i][k][1];
            double rs2 = x[0][0] * x[2][0] + x[0][1] * x[2][1], is2 = x[0][0] * x[2][1] - x[0][1] * x[2][0];
            double rs1 = 0, is1 = 0, rs0 = 0;
            for (int i = 1; i < 38; i++) {
                rs0 += x[i][0] * x[i][0] + x[i][1] * x[i][1];
                rs1 += x[i][0] * x[i + 1][0] + x[i][1] * x[i + 1][1];
                is1 += x[i][0] * x[i + 1][1] - x[i][1] * x[i + 1][0];
                rs2 += x[i][0] * x[i + 2][0] + x[i][1] * x[i + 2][1];
                is2 += x[i][0] * x[i + 2][1] - x[i][1] * x[i + 2][0];
            }
            phi[0][1][0] = rs2; phi[0][1][1] = is2;
            phi[2][1][0] = rs0 + x[0][0] * x[0][0] + x[0][1] * x[0][1];
            phi[1][0][0] = rs0 + x[38][0] * x[38][0] + x[38][1] * x[38][1];
            phi[1][1][0] = rs1 + x[0][0] * x[1][0] + x[0][1] * x[1][1];
            phi[1][1][1] = is1 + x[0][0] * x[1][1] - x[0][1] * x[1][0];
            phi[0][0][0] = rs1 + x[38][0] * x[39][0] + x[38][1] * x[39][1];
            phi[0][0][1] = is1 + x[38][0] * x[39][1] - x[38][1] * x[39][0];
            double dk = phi[2][1][0] * phi[1][0][0] - (phi[1][1][0] * phi[1][1][0] + phi[1][1][1] * phi[1][1][1]) / 1.000001;
            if (!dk) a1[0] = a1[1] = 0;
            else {
                a1[0] = (phi[0][0][0] * phi[1][1][0] - phi[0][0][1] * phi[1][1][1] - phi[0][1][0] * phi[1][0][0]) / dk;
                a1[1] = (phi[0][0][0] * phi[1][1][1] + phi[0][0][1] * phi[1][1][0] - phi[0][1][1] * phi[1][0][0]) / dk;
            }
            if (!phi[1][0][0]) a0[0] = a0[1] = 0;
            else {
                a0[0] = -(phi[0][0][0] + a1[0] * phi[1][1][0] + a1[1] * phi[1][1][1]) / phi[1][0][0];
                a0[1] = -(phi[0][0][1] + a1[1] * phi[1][1][0] - a1[0] * phi[1][1][1]) / phi[1][0][0];
            }
            if (a1[0] * a1[0] + a1[1] * a1[1] >= 16 || a0[0] * a0[0] + a0[1] * a0[1] >= 16)
                a0[0] = a0[1] = a1[0] = a1[1] = 0;
            double d = fabs(a0[0] - a0r / 536870912.0) + fabs(a0[1] - a0i / 536870912.0) +
                       fabs(a1[0] - a1r / 536870912.0) + fabs(a1[1] - a1i / 536870912.0);
            if (d > 1e-3)
                fprintf(stderr, "lpc k %d: ref %.4f %.4f %.4f %.4f mine %.4f %.4f %.4f %.4f\n", k, a0[0], a0[1], a1[0], a1[1],
                        a0r / 536870912.0, a0i / 536870912.0, a1r / 536870912.0, a1i / 536870912.0);
        }
#endif
    }
}

static void chirp(struct sbr_ch *c)
{
    static const s32 tab[4] = {0, 805306368, 966367642, 1052266988};   /* 0, .75, .9, .98 (Q30) */
    for (int i = 0; i < S.n_q; i++) {
        s64 nb = c->invf[0][i] + c->invf[1][i] == 1 ? 644245094 : tab[c->invf[0][i]];
        if (nb < c->bw[i])
            nb = (3 * nb + c->bw[i]) >> 2;
        else
            nb = (29 * nb + 3 * (s64)c->bw[i]) >> 5;
        c->bw[i] = nb < (1 << 24) ? 0 : (s32)nb;
    }
}

/* the patches' source bands and the HF generator's coefficients per high band */
static void hf_setup(struct sbr_ch *c)
{
    int k = S.kx[1], g = 0;
    memset(src_band, 255, sizeof(src_band));
    for (int j = 0; j < S.num_patches; j++)
        for (int x = 0; x < S.patch_num[j] && k - S.kx[1] < 48; x++, k++) {
            int p = S.patch_start[j] + x;
            while (g <= S.n_q && k >= S.f_noise[g])
                g++;
            g--;
            if (g < 0)
                g = 0;
            s32 bw = c->bw[g], bw2 = mul30(bw, bw);
            s32 *co = COEF[k - S.kx[1]];
            co[0] = mul30(ALPHA[p][2], bw2);
            co[1] = mul30(ALPHA[p][3], bw2);
            co[2] = mul30(ALPHA[p][0], bw);
            co[3] = mul30(ALPHA[p][1], bw);
            src_band[k - S.kx[1]] = (u8)p;
        }
}

#ifdef AAC_DEBUG
static long clip_hits;
#endif
static inline s32 clip30(s64 v)
{
#ifdef AAC_DEBUG
    if (v > 0x3fffffff || v < -0x3fffffff)
        if (!(clip_hits++ & 1023))
            fprintf(stderr, "clip30 %ld\n", clip_hits);
#endif
    return v > 0x3fffffff ? 0x3fffffff : v < -0x3fffffff ? -0x3fffffff : (s32)v;
}

/* X_high of high band m (0..) at X_low row i */
static inline void x_high(int m, int i, s32 *re, s32 *im)
{
    int p = src_band[m];
    if (p == 255) {
        *re = *im = 0;
        return;
    }
    const s32 (*X)[32][2] = XLOW, *co = COEF[m];
    const s32 *x0 = X[i][p], *x1 = X[i - 1][p], *x2 = X[i - 2][p];
    s64 r = dsp_mul(co[0], x2[0]);
    r = dsp_msub(r, co[1], x2[1]);
    r = dsp_madd(r, co[2], x1[0]);
    r = dsp_msub(r, co[3], x1[1]);
    s64 m2 = dsp_mul(co[0], x2[1]);
    m2 = dsp_madd(m2, co[1], x2[0]);
    m2 = dsp_madd(m2, co[2], x1[1]);
    m2 = dsp_madd(m2, co[3], x1[0]);
    *re = clip30(x0[0] + (r >> 29));
    *im = clip30(x0[1] + (m2 >> 29));
}

/* ---- HF adjustment (4.6.18.7) ---- */
static inline struct pf pf_exp2h(int n, int half)     /* 2^(n + half / 2) */
{
    struct pf r = {half ? 1518500250u : 1u << 30, n - 30};
    return r;
}

static struct pf env_orig(int ch, int e, int i)       /* E_orig of envelope e (1..) band i, standard units */
{
    struct sbr_ch *c0 = &C[0];
    if (S.coupling && S.nch == 2) {
        int ar = c0->amp_res, pan = ar ? 12 : 24, q0 = c0->env_q[e][i], q1 = C[1].env_q[e][i];
        struct pf t1 = ar ? pf_exp2h(q0 + 7, 0) : pf_exp2h((q0 >> 1) + 7, q0 & 1);
        struct pf t2 = ar ? pf_exp2h(pan - q1, 0) : pf_exp2h((pan - q1) >> 1, (pan - q1) & 1);
        if (t1.e > 66 - 30)
            t1 = pf_int(1, 0);
        struct pf fac = pf_div(t1, pf_add(pf_int(1, 0), t2));
        return ch ? pf_mul(fac, t2) : fac;
    }
    struct sbr_ch *c = &C[ch];
    int q = c->env_q[e][i];
    struct pf r = c->amp_res ? pf_exp2h(q + 6, 0) : pf_exp2h((q >> 1) + 6, q & 1);
    if (r.e > 66 - 30)
        r = pf_int(1, 0);
    return r;
}

static struct pf noise_lev(int ch, int e, int i)
{
    if (S.coupling && S.nch == 2) {
        struct pf t1 = pf_exp2h(7 - C[0].noise_q[e][i], 0), t2 = pf_exp2h(12 - C[1].noise_q[e][i], 0);
        struct pf fac = pf_div(t1, pf_add(pf_int(1, 0), t2));
        return ch ? pf_mul(fac, t2) : fac;
    }
    return pf_exp2h(6 - C[ch].noise_q[e][i], 0);
}

/* gains, noise and sinusoid levels of each envelope into GAIN, QLEV, SLEV */
static void gain_calc(int ch)
{
    static const struct pf limgain[4] = {{1520301996u, -31}, {1u << 30, -30}, {1516744476u, -30},
                                         {1250000000u, 3}};     /* .70795, 1, 1.41254, 1e10 */
    const struct pf eps = {1u << 30, -53}, one = {1u << 30, -30}, gmax_cap = {1638400000u, -14};
    const struct pf boost_cap = {1701796355u, -30};             /* 1.584893192 */
    struct sbr_ch *c = &C[ch];
    int kx = S.kx[1], mm = S.m[1];
    struct pf eo[48], ec[48], qm[48], g[48], q[48], sm[48];
    u8 sidx[48], smap[48];
    memset(ec, 0, sizeof(ec));
    for (int e = 0; e < c->num_env; e++) {
        int res = c->freq_res[e + 1], nb = S.n[res];
        const u8 *tab = res ? S.f_high : S.f_low;
        int ilb = 2 * c->t_env[e] + ADJ, iub = 2 * c->t_env[e + 1] + ADJ;
        int delta = !(e == c->e_a[1] || e == c->e_a[0]);
        /* mapping */
        for (int i = 0; i < nb; i++) {
            struct pf v = env_orig(ch, e + 1, i);
            for (int m = tab[i]; m < tab[i + 1]; m++)
                eo[m - kx] = v;
        }
        int kq = c->num_noise > 1 && c->t_env[e] >= c->t_q[1];
        for (int i = 0; i < S.n_q; i++) {
            struct pf v = noise_lev(ch, kq + 1, i);
            for (int m = S.f_noise[i]; m < S.f_noise[i + 1]; m++)
                qm[m - kx] = v;
        }
        memset(sidx, 0, sizeof(sidx));
        if (c->add_harm_flag)
            for (int i = 0; i < S.n[1]; i++) {
                int mid = ((S.f_high[i] + S.f_high[i + 1]) >> 1) - kx;
                sidx[mid] = c->add_harm[i] && (e >= c->e_a[1] || c->s_idx0[mid] == 1);
            }
        for (int i = 0; i < nb; i++) {
            int any = 0;
            for (int m = tab[i]; m < tab[i + 1]; m++)
                any |= sidx[m - kx];
            for (int m = tab[i]; m < tab[i + 1]; m++)
                smap[m - kx] = (u8)any;
        }
        if (e == c->num_env - 1)
            memcpy(c->s_idx0, sidx, sizeof(sidx));
        /* the current envelope */
        if (ilb < 40) {
            if (iub > 40)
                iub = 40;
            if (S.interpol) {
                for (int m = 0; m < mm; m++) {
                    u64 sum = 0;
                    for (int i = ilb; i < iub; i++) {
                        s32 re, im;
                        x_high(m, i, &re, &im);
                        sum += (u64)(((s64)re * re + (s64)im * im) >> 8);
                    }
                    ec[m] = pf_div(pf_u64(sum, 2), pf_int((u32)(iub - ilb), 0));
                }
            } else {
                for (int p = 0; p < nb; p++) {
                    u64 sum = 0;
                    for (int k = tab[p]; k < tab[p + 1]; k++)
                        for (int i = ilb; i < iub; i++) {
                            s32 re, im;
                            x_high(k - kx, i, &re, &im);
                            sum += (u64)(((s64)re * re + (s64)im * im) >> 8);
                        }
                    struct pf v = pf_div(pf_u64(sum, 2), pf_int((u32)((iub - ilb) * (tab[p + 1] - tab[p])), 0));
                    for (int k = tab[p]; k < tab[p + 1]; k++)
                        ec[k - kx] = v;
                }
            }
        }
        /* gains per limiter band */
        for (int k = 0; k < S.n_lim; k++) {
            int m0 = S.f_lim[k] - kx, m1 = S.f_lim[k + 1] - kx;
            struct pf s0 = eps, s1 = eps;
            for (int m = m0; m < m1; m++) {
                struct pf qp1 = pf_add(one, qm[m]);
                struct pf t = pf_div(eo[m], qp1);
                q[m] = pf_sqrt(pf_mul(t, qm[m]));
                sm[m] = sidx[m] ? pf_sqrt(t) : pf_int(0, 0);
                struct pf den = pf_add(one, ec[m]);
                if (!smap[m])
                    g[m] = pf_sqrt(pf_div(eo[m], delta ? pf_mul(den, qp1) : den));
                else
                    g[m] = pf_sqrt(pf_div(pf_mul(eo[m], qm[m]), pf_mul(den, qp1)));
                s0 = pf_add(s0, eo[m]);
                s1 = pf_add(s1, ec[m]);
            }
            struct pf gmax = pf_mul(limgain[S.lim_gains], pf_sqrt(pf_div(s0, s1)));
            gmax = pf_min(gmax, gmax_cap);
            for (int m = m0; m < m1; m++) {
                if (pf_lt(gmax, g[m])) {
                    q[m] = pf_min(q[m], pf_div(pf_mul(q[m], gmax), g[m]));
                    g[m] = gmax;
                }
            }
            s0 = eps;
            s1 = eps;
            for (int m = m0; m < m1; m++) {
                s0 = pf_add(s0, eo[m]);
                s1 = pf_add(s1, pf_mul(ec[m], pf_mul(g[m], g[m])));
                if (sm[m].m)
                    s1 = pf_add(s1, pf_mul(sm[m], sm[m]));
                else if (delta)
                    s1 = pf_add(s1, pf_mul(q[m], q[m]));
            }
            struct pf boost = pf_min(pf_sqrt(pf_div(s0, s1)), boost_cap);
#ifdef AAC_DEBUG
            if (getenv("GDBG")) {
                static int fr;
                if (k == 0 && e == 0 && ch == 0)
                    fr++;
                if (fr < 4 && ch == 0)
                    for (int m = m0; m < m1; m++)
                        fprintf(stderr, "fr %d e %d m %d eo %.3g ec %.3g q %.3g g %.3g boost %.3g sm %d\n", fr, e, m,
                                eo[m].m * pow(2, eo[m].e), ec[m].m * pow(2, ec[m].e), qm[m].m * pow(2, qm[m].e),
                                g[m].m * pow(2, g[m].e), boost.m * pow(2, boost.e), smap[m]);
            }
#endif
#ifdef AAC_DEBUG
            if (getenv("GCHK")) {
                double D[48], G[48], Qm[48], Sm[48], s0d = 0, s1d = 0;
#define F(x) ((x).m * pow(2, (x).e))
                for (int m = m0; m < m1; m++) {
                    double t = F(eo[m]) / (1 + F(qm[m]));
                    Qm[m] = sqrt(t * F(qm[m]));
                    Sm[m] = sqrt(t * sidx[m]);
                    if (!smap[m])
                        G[m] = sqrt(F(eo[m]) / ((1 + F(ec[m])) * (1 + F(qm[m]) * delta)));
                    else
                        G[m] = sqrt(F(eo[m]) * F(qm[m]) / ((1 + F(ec[m])) * (1 + F(qm[m]))));
                    s0d += F(eo[m]);
                    s1d += F(ec[m]);
                }
                static const double lg[4] = {0.70795, 1.0, 1.41254, 1e10};
                double gm = lg[S.lim_gains] * sqrt((1.19e-7 + s0d) / (1.19e-7 + s1d));
                if (gm > 1e5) gm = 1e5;
                for (int m = m0; m < m1; m++) {
                    double qmax = Qm[m] * gm / G[m];
                    if (qmax < Qm[m]) Qm[m] = qmax;
                    if (gm < G[m]) G[m] = gm;
                }
                s0d = s1d = 0;
                for (int m = m0; m < m1; m++) {
                    s0d += F(eo[m]);
                    s1d += F(ec[m]) * G[m] * G[m] + Sm[m] * Sm[m] + (delta && !Sm[m]) * Qm[m] * Qm[m];
                }
                double bo = sqrt((1.19e-7 + s0d) / (1.19e-7 + s1d));
                if (bo > 1.584893192) bo = 1.584893192;
                for (int m = m0; m < m1; m++) {
                    D[m] = G[m] * bo;
                    double mine = F(pf_mul(g[m], boost)), mq = F(pf_mul(q[m], boost));
                    if (fabs(mine - D[m]) > 1e-4 * D[m] + 1e-9 || fabs(mq - Qm[m] * bo) > 1e-4 * Qm[m] * bo + 1e-9)
                        fprintf(stderr, "gain e %d m %d: ref g %.6g q %.6g mine g %.6g q %.6g\n", e, m, D[m], Qm[m] * bo, mine, mq);
                }
            }
#endif
            for (int m = m0; m < m1; m++) {
                GAIN[e][m] = pf_fix(pf_mul(g[m], boost), 16);
                u32 v = pf_fix(pf_mul(q[m], boost), 3);
                QLEV[e][m] = (s32)(v > 0x7fffffff ? 0x7fffffff : v);
                v = pf_fix(pf_mul(sm[m], boost), 3);
                SLEV[e][m] = (s32)(v > 0x7fffffff ? 0x7fffffff : v);
            }
        }
    }
}

static const s32 h_smooth[5] = {715827883, 647472218, 468507069, 247314838, 68355121};   /* Q31 */

struct assemble {
    int hsl, e, kx, mm;
    u8 env_of[40];
};

static const u32 *g_at(const struct sbr_ch *c, const struct assemble *a, int idx)
{
    int s = idx - a->hsl;
    if (s < 2 * c->t_env[0])
        return c->ghist[(idx - 2 * c->t_env[0]) & 3];
    return GAIN[a->env_of[s]];
}

static const s32 *q_at(const struct sbr_ch *c, const struct assemble *a, int idx)
{
    int s = idx - a->hsl;
    if (s < 2 * c->t_env[0])
        return c->qhist[(idx - 2 * c->t_env[0]) & 3];
    return QLEV[a->env_of[s]];
}

/* Y of slot i (2 t_env[0] <= i < 2 t_env[num_env]) into y[m] */
static void assemble_slot(struct sbr_ch *c, const struct assemble *a, int i, s32 (*y)[2])
{
    int e = a->env_of[i], mm = a->mm, kx = a->kx;
    int trans = e == c->e_a[0] || e == c->e_a[1];
    u32 gf[48];
    s32 qf[48];
    const s32 *qv;
    if (a->hsl && !trans) {
        const u32 *gp[5];
        const s32 *qp[5];
        for (int j = 0; j <= 4; j++) {
            gp[j] = g_at(c, a, i + 4 - j);
            qp[j] = q_at(c, a, i + 4 - j);
        }
        for (int m = 0; m < mm; m++) {
            u64 gs = 0;
            s64 qs = 0;
            #pragma GCC unroll 5
            for (int j = 0; j <= 4; j++) {
                gs = dsp_maddu(gs, gp[j][m], (u32)h_smooth[j]);
                qs = dsp_madd(qs, qp[j][m], h_smooth[j]);
            }
            gf[m] = (u32)(gs >> 31);
            qf[m] = (s32)(qs >> 31);
        }
        qv = qf;
    } else {
        const u32 *gp = g_at(c, a, i + a->hsl);
        memcpy(gf, gp, (size_t)mm * sizeof(u32));
        qv = q_at(c, a, i);
    }
    for (int m = 0; m < mm; m++) {
        s32 re, im;
        x_high(m, i + ADJ, &re, &im);
        y[m][0] = clip30(((s64)re * gf[m]) >> 16);
        y[m][1] = clip30(((s64)im * gf[m]) >> 16);
    }
    const s32 *sm = SLEV[e];
    int noise = c->noise_idx, isin = c->sine_idx;
    if (!trans) {
        int s0 = isin == 0 ? 1 : isin == 2 ? -1 : 0;
        int s1 = isin & 1 ? (isin == 1 ? 1 : -1) * (1 - 2 * (kx & 1)) : 0;
        for (int m = 0; m < mm; m++) {
            noise = (noise + 1) & 511;
            if (sm[m]) {
                y[m][0] = clip30((s64)y[m][0] + (s64)sm[m] * s0);
                y[m][1] = clip30((s64)y[m][1] + (s64)sm[m] * s1);
            } else {
                y[m][0] = clip30(y[m][0] + (((s64)qv[m] * aac_sbr_noise[2 * noise]) >> 15));
                y[m][1] = clip30(y[m][1] + (((s64)qv[m] * aac_sbr_noise[2 * noise + 1]) >> 15));
            }
            s1 = -s1;
        }
    } else {
        int idx = isin & 1, A = 1 - ((isin + (kx & 1)) & 2), B = idx ? -A : A;
        for (int m = 0; m < mm; m++)
            y[m][idx] = clip30((s64)y[m][idx] + (s64)sm[m] * (m & 1 ? B : A));
    }
    c->noise_idx = (c->noise_idx + mm) & 511;
    c->sine_idx = (isin + 1) & 3;
}

/* ---- one frame ---- */
static void sbr_channel(int ch, const s32 *in, s16 *out, s32 gain, int ps)
{
    struct sbr_ch *c = &C[ch];
    s32 (*X)[32][2] = XLOW;
    struct assemble a;
    for (int l = 0; l < 32; l++)
        qmf_analysis(c, in, l, X[T_HF + l]);
    memcpy(c->ana, in + 1024 - 288, sizeof(c->ana));
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 32; k++) {
            X[i][k][0] = k < S.kx[0] ? c->xlow[i][k][0] : 0;
            X[i][k][1] = k < S.kx[0] ? c->xlow[i][k][1] : 0;
        }
    memcpy(c->xlow, X[32], sizeof(c->xlow));
    int start = S.start, t0 = 0, tn = 0;
    a.hsl = S.smoothing ? 0 : 4;
    a.kx = S.kx[1];
    a.mm = start ? S.m[1] : 0;
    if (start) {
        inverse_filter();
        chirp(c);
        hf_setup(c);
        gain_calc(ch);
        t0 = 2 * c->t_env[0];
        tn = 2 * c->t_env[c->num_env];
        for (int e = 0; e < c->num_env; e++)
            for (int i = 2 * c->t_env[e]; i < 2 * c->t_env[e + 1] && i < 40; i++)
                a.env_of[i] = (u8)e;
        if (S.reset) {
            for (int i = 0; i < 4; i++) {
                memcpy(c->ghist[i], GAIN[0], sizeof(c->ghist[i]));
                memcpy(c->qhist[i], QLEV[0], sizeof(c->qhist[i]));
            }
        }
    }
    int itemp = 2 * c->t_env_old - 32;
    if (itemp < 0)
        itemp = 0;
    if (itemp > 6)
        itemp = 6;
    s32 (*row)[2] = ROW(0), y[48][2];
    for (int i = 0; i < 32; i++) {
        int kxl = i < itemp ? S.kx[0] : S.kx[1];
        memset(row, 0, 64 * 2 * sizeof(s32));
        for (int k = 0; k < kxl; k++) {
            row[k][0] = X[i + ADJ][k][0];
            row[k][1] = X[i + ADJ][k][1];
        }
        if (start && i >= t0 && i < tn) {
            assemble_slot(c, &a, i, y);
#ifdef AAC_DEBUG
            if (getenv("YDBG") && ch == 0) {
                static int fr = 0, last = -1;
                if (i == t0) fr++;
                if (fr < 6) {
                    double ey = 0;
                    for (int m = 0; m < a.mm; m++)
                        ey += ((double)y[m][0] * y[m][0] + (double)y[m][1] * y[m][1]) / 64.0;
                    if (a.env_of[i] != last || i == t0)
                        fprintf(stderr, "\nfr %d env %d:", fr, a.env_of[i]);
                    last = a.env_of[i];
                    fprintf(stderr, " %.2g", ey / a.mm);
                }
            }
#endif
            if (i >= itemp)
                memcpy(row + a.kx, y, (size_t)a.mm * sizeof(y[0]));
        }
        if (i < itemp)
            for (int m = 0; m < S.m[0] && S.kx[0] + m < 64 && m < 48; m++) {
                row[S.kx[0] + m][0] = c->spill[i][m][0];
                row[S.kx[0] + m][1] = c->spill[i][m][1];
            }
        if (ps > 1) {
            aac_ps_slot(i, row, (const s32 (*)[32][2])X, ROW(1), ROW(2));
            qmf_synthesis(&C[0], ROW(1), out + 64 * 2 * i, gain);
            qmf_synthesis(&C[1], ROW(2), out + 64 * 2 * i + 1, gain);
        } else if (ps) {                        /* PS signalled, not started: both sides the same */
            qmf_synthesis(&C[1], row, out + 64 * 2 * i + 1, gain);
            qmf_synthesis(&C[0], row, out + 64 * 2 * i, gain);
        } else
            qmf_synthesis(c, row, out + 64 * 2 * i, gain);
    }
    if (start) {
        for (int i = 32; i < tn; i++) {
            assemble_slot(c, &a, i, y);
            memcpy(c->spill[i - 32], y, (size_t)a.mm * sizeof(y[0]));
        }
        for (int n = 0; n < 4; n++) {
            int s = tn - 4 + n;
            memcpy(c->ghist[n], GAIN[a.env_of[s]], sizeof(c->ghist[n]));
            memcpy(c->qhist[n], QLEV[a.env_of[s]], sizeof(c->qhist[n]));
        }
    }
}

void aac_sbr_passthrough(void)
{
    aac_sbr_select(0, 2, 0);
    turnoff();                                  /* apply() then runs the QMF analysis + synthesis alone */
}

static void apply(int nch, s32 *l, s32 *r, s16 *out, s32 gain, int ps_ok)
{
#ifdef AAC_DEBUG
    if (getenv("ADBG"))
        fprintf(stderr, "apply nch %d start %d ready %d snch %d kx %d m %d\n", nch, S.start, S.ready, S.nch, S.kx[1], S.m[1]);
#endif
    if (S.start && (nch != S.nch || !S.ready))
        turnoff();
    if (!S.pushed) {
        S.kx[0] = S.kx[1];
        S.m[0] = S.m[1];
    } else
        S.pushed = 0;
    S.ready = 0;
    int ps = ps_ok && nch == 1 && aac_sbr_ps_used;      /* 1: PS signalled, 2: and running */
    if (ps && !S.ps_seen) {                     /* the right side's synthesis so far was the left's */
        memcpy(C[1].v, C[0].v, sizeof(C[1].v));
        C[1].voff = C[0].voff;
        aac_ps_clear();
        C[1].e_a[1] = -1;
    }
    S.ps_seen = ps;
    if (ps)
        ps += aac_ps_frame(S.kx[1] + S.m[1]);
    sbr_channel(0, l, out, gain, ps);
    if (nch == 2)
        sbr_channel(1, r, out + 1, gain, 0);
    else if (!ps)
        for (int i = 0; i < 2048; i++)
            out[2 * i + 1] = out[2 * i];
}

void aac_sbr_apply(int nch, s32 *l, s32 *r, s16 *out, s32 gain)
{
    apply(nch, l, r, out, gain, 1);
}

void aac_sbr_apply_unit(int nch, s32 *l, s32 *r, s16 *out)
{
    apply(nch, l, r, out, 1 << 30, 0);
}
