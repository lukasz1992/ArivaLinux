/* mp2.c: MPEG audio Layer II decoding (ISO 11172-3 and 13818-3's low sampling frequencies), integers
   only: the frame's bit allocation, scale factors and samples requantised (Q28), then per channel the
   standard's polyphase synthesis (matrixing into the 1024-sample V buffer, the 512-tap window D) for 32
   samples at a time.  See mp2.h. */
#include "mp2.h"
#include "audio_state.h"

#include "dsp_fixed.h"
#include "mp2_tab.h"
#include "synth32.h"

/* ---- state ---- */
static s32 *window;                 /* D[i] x 65536 (audio_state.h) */
static s32 inv_levels[18];              /* 2^30 / levels */
static s32 (*v)[1024];                  /* the synthesis's V history per channel (Q24), a ring */
static int v_at, ready;
static u32 rs_phase;                    /* mp2_resample(): Q16 position between `rs_last` (0) and in[0] (1.0) */
static s16 rs_last[2];

/* a new source: its state block is new (zeroed), so the tables are built again and the resampler starts over */
void mp2_attach(struct mp2_state *s)
{
    window = s->window;
    v = s->v;
    ready = 0;
    rs_phase = 0;
    rs_last[0] = rs_last[1] = 0;
}

static void setup(void)
{
    for (int i = 0; i <= 256; i++) {
        window[i] = window_half[i];
        if (i && i < 256)
            window[512 - i] = (i & 63) ? -window_half[i] : window_half[i];
    }
    for (int c = 1; c < 18; c++)
        inv_levels[c] = (s32)((1u << 30) / classes[c].levels);
    ready = 1;
}

void mp2_reset(void)
{
    for (int i = 0; i < 1024; i++)
        v[0][i] = v[1][i] = 0;
    v_at = 0;
}

int mp2_header(const u8 *h, struct mp2_header *hd)
{
    /* sync (12 bits; MPEG-2.5 not taken), Layer II (layer bits 10); Layer I is not decoded */
    if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF4)
        return 0;
    int lsf = !(h[1] & 0x08), br = h[2] >> 4, fr = (h[2] >> 2) & 3;
    if (br == 0 || br == 15 || fr == 3)                 /* (free format, not taken) */
        return 0;
    hd->lsf = lsf;
    hd->layer = 2;
    hd->rate = lsf ? freqs[fr] / 2 : freqs[fr];
    hd->channels = (h[3] >> 6) == 3 ? 1 : 2;
    hd->bitrate = lsf ? rates_lsf[br] : rates_mpeg1[br];
    hd->samples = 1152;
    hd->bytes = 144000u * hd->bitrate / hd->rate + ((h[2] >> 1) & 1);
    return 1;
}

/* ---- the bit reader ---- */
struct bits {
    const u8 *p;
    u32 at, end;                        /* bits */
};

static u32 get(struct bits *b, int n)   /* n <= 16 */
{
    /* the three bytes from the current one (zero past the frame: lim) cover any field of n <= 16 bits */
    u32 byte = b->at >> 3, lim = b->end >> 3, w;
    if (byte + 2 < lim)
        w = ((u32)b->p[byte] << 16) | ((u32)b->p[byte + 1] << 8) | b->p[byte + 2];
    else
        w = (byte < lim ? (u32)b->p[byte] << 16 : 0) | (byte + 1 < lim ? (u32)b->p[byte + 1] << 8 : 0) |
            (byte + 2 < lim ? (u32)b->p[byte + 2] : 0);
    u32 r = (w >> (24 - (b->at & 7) - (u32)n)) & ((1u << n) - 1);
    b->at += (u32)n;
    return r;
}

/* ---- synthesis: 32 subband samples (Q28) of one channel into 32 PCM samples, every second one of out
   (interleaved stereo); the caller moves v_at back by 64 first ---- */

/* the subband samples (Q28) as the shared synthesis takes them (Q22), the DCT of synth32.c */
static void synth(const s32 *s, s32 *vc, s16 *out)
{
    s32 x[32];

    for (int i = 0; i < 32; i++) {          /* (+-4.0 at most: the DCT's sums and c * 4 stay inside 32 bits) */
        int64_t t = ((int64_t)s[i] + 32) >> 6;

        x[i] = (s32)(t > (1 << 24) - 1 ? (1 << 24) - 1 : t < -((1 << 24) - 1) ? -((1 << 24) - 1) : t);
    }
    synth32(x, vc, (unsigned int)v_at, window, 0, out);
}

/* ---- a frame ---- */
int mp2_dual_second;                    /* dual channel (two languages): 0 = the first on both sides, 1 = the second */

/* 32 samples of each channel (Q28) out as 32 stereo frames at o; mono: one synthesis on both sides; dual
   channel (mode 2, two programmes): one of them on both */
static void out32(const s32 *s0, const s32 *s1, int nch, int mode, s16 *o)
{
    int one = nch == 1 ? 0 : mode == 2 ? (mp2_dual_second ? 1 : 0) : -1;
    v_at = (v_at - 64) & 1023;
    if (one >= 0) {
        synth(one ? s1 : s0, v[0], o);
        for (int j = 0; j < 32; j++)
            o[2 * j + 1] = o[2 * j];
    } else {
        synth(s0, v[0], o);
        synth(s1, v[1], o + 1);
    }
}

int mp2_decode(const u8 *frame, const struct mp2_header *hd, s16 *out)
{
    if (!ready) {
        setup();
        mp2_reset();
    }
    struct bits b = {frame, 32, hd->bytes * 8};
    if (!(frame[1] & 1))
        b.at += 16;                     /* (the CRC: not checked) */
    int mode = frame[3] >> 6, ext = (frame[3] >> 4) & 3, nch = hd->channels;
    const u8 *table;
    int sblimit;
    if (hd->lsf) {
        table = alloc_lsf;
        sblimit = 30;
    } else {
        u32 per = hd->bitrate / (u32)nch;
        if (per <= 48) {
            table = alloc_low;
            sblimit = hd->rate == 32000 ? 12 : 8;
        } else {
            table = alloc_high;
            sblimit = per <= 80 || hd->rate == 48000 ? 27 : 30;
        }
    }
    int bound = mode == 1 ? (ext + 1) * 4 : sblimit;
    if (nch == 1 || bound > sblimit)
        bound = sblimit;
    u8 cls[2][32], scfsi[2][32], sf[2][32][3];
    for (int sb = 0; sb < sblimit; sb++) {
        int nbal = table[sb] >> 4, row = table[sb] & 15;
        for (int ch = 0; ch < nch; ch++) {
            if (sb < bound || ch == 0)
                cls[ch][sb] = classes_of[row][get(&b, nbal)];
            else
                cls[ch][sb] = cls[0][sb];
        }
    }
    for (int sb = 0; sb < sblimit; sb++)
        for (int ch = 0; ch < nch; ch++)
            scfsi[ch][sb] = cls[ch][sb] ? (u8)get(&b, 2) : 0;
    for (int sb = 0; sb < sblimit; sb++)
        for (int ch = 0; ch < nch; ch++) {
            if (!cls[ch][sb])
                continue;
            u8 *f = sf[ch][sb];
            switch (scfsi[ch][sb]) {
            case 0: f[0] = (u8)get(&b, 6); f[1] = (u8)get(&b, 6); f[2] = (u8)get(&b, 6); break;
            case 1: f[0] = f[1] = (u8)get(&b, 6); f[2] = (u8)get(&b, 6); break;
            case 2: f[0] = f[1] = f[2] = (u8)get(&b, 6); break;
            default: f[0] = (u8)get(&b, 6); f[1] = f[2] = (u8)get(&b, 6); break;
            }
        }
    if (b.at > b.end)
        return -1;
    s32 sbs[2][3][32];                  /* the three samples of each subband, per channel (Q28) */
    for (int ch = 0; ch < nch; ch++)    /* (the subbands from sblimit up stay 0: never written below) */
        for (int i = 0; i < 3; i++)
            for (int sb = sblimit; sb < 32; sb++)
                sbs[ch][i][sb] = 0;
    for (int gr = 0; gr < 12; gr++) {
        int part = gr >> 2;
        for (int sb = 0; sb < sblimit; sb++) {
            s32 frac[2][3];             /* each channel's three samples before their scale factor (Q30) */
            for (int ch = 0; ch < nch; ch++) {
                int c = cls[ch][sb];
                if (!c) {
                    frac[ch][0] = frac[ch][1] = frac[ch][2] = 0;
                    continue;
                }
                if (sb >= bound && ch == 1) {           /* (joint stereo: the samples are the first channel's) */
                    frac[1][0] = frac[0][0], frac[1][1] = frac[0][1], frac[1][2] = frac[0][2];
                    continue;
                }
                u32 levels = classes[c].levels, code[3];
                if (classes[c].grouped) {
                    u32 w = get(&b, classes[c].bits);
                    code[0] = w % levels, w /= levels;
                    code[1] = w % levels;
                    code[2] = w / levels;
                } else {
                    code[0] = get(&b, classes[c].bits);
                    code[1] = get(&b, classes[c].bits);
                    code[2] = get(&b, classes[c].bits);
                }
                for (int i = 0; i < 3; i++)
                    frac[ch][i] = (s32)(2 * code[i] - (levels - 1)) * inv_levels[c];
            }
            for (int ch = 0; ch < nch; ch++) {
                int idx = cls[ch][sb] ? sf[ch][sb][part] : 63;
                s32 scale = idx >= 63 ? 0 : (s32)(sf_base[idx % 3] >> (idx / 3));      /* Q29 */
                for (int i = 0; i < 3; i++)
                    sbs[ch][i][sb] = (s32)(((long long)frac[ch][i] * scale) >> 31);    /* Q28 */
            }
        }
        for (int i = 0; i < 3; i++)
            out32(sbs[0][i], sbs[1][i], nch, mode, out + (gr * 3 + i) * 64);
    }
    return b.at > b.end ? -1 : 0;
}

/* ---- linear resampling to 48 kHz, interleaved stereo ---- */
int mp2_resample(const s16 *in, int n, u32 rate, s16 *out, int max)
{
    u32 step = (rate << 16) / 48000u;   /* (rate <= 48000: no overflow) */
    int k = 0;
    if (!step)
        return 0;                       /* (rate < 1: nothing sensible to do) */
    for (;;) {
        u32 at = rs_phase >> 16;        /* 0: between last and in[0]; i: between in[i - 1] and in[i] */
        if ((int)at >= n)
            break;
        u32 f = rs_phase & 0xFFFF;
        if (k < max)                    /* (past max: counted, not written, so the phase stays right) */
            for (int c = 0; c < 2; c++) {
                s32 a = at ? in[2 * (at - 1) + c] : rs_last[c], b = in[2 * at + c];
                out[2 * k + c] = (s16)(a + (((b - a) * (s32)(f >> 1)) >> 15));    /* (15 bits of f: 65535 x 65535
                                                                                       would not fit in 32) */
            }
        k++;
        rs_phase += step;
    }
    rs_phase -= (u32)n << 16;
    if (n) {
        rs_last[0] = in[2 * (n - 1)];
        rs_last[1] = in[2 * (n - 1) + 1];
    }
    return k < max ? k : max;
}
