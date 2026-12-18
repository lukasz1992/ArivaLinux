/* audio_state.h: the state of the audio decoders (mp2.c, ac3.c, aac*.c) in one block.  The decoders keep
   their big tables and buffers here, not in .bss: audio_dec.c allocates one union of them on the heap when a
   source opens and frees it when the source closes (one active source at a time).  Generated from the frozen
   tsplay/ sources by the aliplay transform: the structs are the old file-scope statics, moved verbatim. */
#ifndef TSPLAY_AUDIO_STATE_H
#define TSPLAY_AUDIO_STATE_H

#include <stdint.h>
#include "mp2.h"
#include "ac3.h"
#include "aac_int.h"

#define NSLOT 5                 /* aac: channels decoded at most (5.1 without the LFE) */
#define MAX_ENV 5               /* aac_ps: envelopes per frame */

/* ---- mp2 ---- */
struct mp2_state {
    s32 window[512];            /* D[i] x 65536 */
    s32 v[2][1024];             /* the synthesis's V history per channel (Q24), a ring */
};
void mp2_attach(struct mp2_state *s);

/* ---- mp3 (Layer III) ---- */
#define MP3_RESV 511            /* the reservoir: main_data_begin is 9 bits */
#define MP3_MAXFRAME 1441       /* the largest Layer III frame (MPEG-1, 320 kbit/s at 32 kHz, padded) */
struct mp3_state {
    s32 pow43[1032];            /* |x|^(4/3) x 2^17 (mp3_attach; larger values are extended in mp3.c) */
    s32 win[512];               /* the synthesis window D x 65536 (the same as mp2's) */
    s32 overlap[2][32][18];     /* the second half of the last IMDCT, Q24 */
    s32 v[2][1024];             /* the synthesis' V history per channel (Q24), a ring */
    int vo[2];                  /* where the newest V block of each channel starts in the ring */
    s32 xr[2][576];             /* the granule's lines: the Huffman integers, then Q24 */
    s32 scratch[576];           /* the short blocks' reorder */
    u8 res[MP3_RESV];           /* the reservoir: the stream's last main data bytes */
    int res_len;
    u8 md[MP3_RESV + MP3_MAXFRAME + 64];  /* a frame's main data: the reservoir's tail, then the frame's (zero padded) */
};
void mp3_attach(struct mp3_state *s);

/* ---- ac3 ---- */
struct ac3_chan {
    u8 exp[256];
    u8 bap[256];
    s8 dba[50];                 /* delta bit allocation by band, 6 dB steps (x128 in the mask) */
    int end;                    /* endmant; the coupling channel: cplendmant */
    int fsnr, fgain;            /* fsnroffst, fgaincod */
    int expok;                  /* exponents seen in this frame */
};
struct ac3_st {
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
    struct ac3_chan ch[7];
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
};

#define MAXBYTES 4096           /* E-AC-3's largest (AC-3: 3840, 640 kbit/s at 32 kHz) */

struct ac3_state {
    u8 buf[MAXBYTES + 8];
    s32 chc[5][256];
    s32 bucket[2][2][256];
    s32 ahtm[256];
    u8 gaqg[260];
    s32 zbuf[256];
    s32 half_out[256];
    u16 crctab[256];
    u16 ditherlut[256];
    u8 rev7[128];
    u8 bin_band[256];
    struct ac3_st st;
    int psd[256], bndpsd[50], excite[50], mask[50];
    s32 acc[256];
};
void ac3_attach(struct ac3_state *s);

/* ---- aac ---- */
struct aac_chan {
    s32 saved[512];             /* the second half of the last IMDCT, un-windowed, S16 x 256 */
    u8 ws, kb;                  /* the window sequence and shape parsed last */
    u8 pws, pkb;                /* and before: the overlap's (as FFmpeg, kept by a bad frame) */
};
struct aac_tns {
    u8 n_filt[8], length[8][3], order[8][3], dir[8][3];
    u8 coef[8][3][12];          /* indices into aac_tns_coef */
    u8 res[8], comp[8][3];
    int present;
};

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

struct aac_ps_par {
    int start, enable_iid, enable_icc, enable_ext, enable_ipdopd, iid_quant, icc_mode;
    int nr_iid, nr_icc, nr_ipdopd, num_env, num_env_old, frame_class, is34, is34_old;
    int border[MAX_ENV + 2];
    s8 iid[MAX_ENV + 1][34], icc[MAX_ENV + 1][34], ipd[MAX_ENV + 1][17], opd[MAX_ENV + 1][17];
};

struct aac_state {
    s32 scratch[AAC_SCRATCH_WORDS];
    struct aac_chan slots[NSLOT];
    u8 band_type[2][128];       /* [group * max_sfb + sfb] */
    s16 sfac[2][128];           /* scale factors (0..255) / noise energy / intensity position */
    u8 ms_mask[128];
    struct aac_tns tns[2];
    s32 ebuf[AAC_SBR_UNITS][2][1024];
    s16 msbr[2 * 2048];         /* one element's SBR output, S16 stereo */
    struct sbr_hdr hdr[AAC_SBR_UNITS];
    struct sbr_ch pool[AAC_SBR_CH];
    struct aac_ps_par ps;
};
void aac_attach(struct aac_state *s);
void aac_sbr_attach(struct aac_state *s);
void aac_ps_attach(struct aac_state *s);

#endif
