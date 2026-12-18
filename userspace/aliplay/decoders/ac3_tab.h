/* ac3_tab.h: constant tables of ac3, defined in ac3_tab.c.  Only declarations here (sizes explicit) and scalar
   macros; the definitions stay in one translation unit so the tables are not copied into every user. */
#ifndef TSPLAY_AC3_TAB_H
#define TSPLAY_AC3_TAB_H

#include "ac3.h"

extern const u16 kbps_tab[19];
extern const u8 nfchans_tab[8];
extern const u8 slowdec[4];
extern const u8 fastdec[4];
extern const u16 slowgain[4];
extern const u16 dbpbtab[4];
extern const s16 floortab[8];
extern const u16 fastgain[8];
extern const u8 baptab[64];
extern const u8 qbits[16];
extern const u16 hth[3][50];
extern const u8 latab[256];
extern const s32 window[256];
extern const s32 fft_cos[64];
extern const s32 fft_sin[64];
extern const s32 rot512[256];
extern const s32 rot256[128];
extern const s32 q3[3];
extern const s32 q5[5];
extern const s32 q7[7];
extern const s32 q11[11];
extern const s32 q15[15];
extern const u8 hebaptab[64];
extern const u8 hebits[20];
extern const s16 gaq_a1[12];
extern const s16 gaq_a24[9][2];
extern const s16 gaq_b24[9][2];
extern const u16 vq_off[7];
extern const s16 vq_tab[956][6];
extern const u16 frmexpstr[32];
extern const s32 idct6t[6][5];
extern const s32 pow15[15];
extern const s32 lev_tab[8];
extern const u8 cmix_code[4];
extern const u8 smix_code[4];
extern const u8 cpl_bndstrc_def[19];
extern const u8 spx_bndstrc_def[18];

#define M3DB 11863283

#endif
