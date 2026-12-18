/* mp2_tab.h: constant tables of mp2, defined in mp2_tab.c.  Only declarations here (sizes explicit) and scalar
   macros; the definitions stay in one translation unit so the tables are not copied into every user. */
#ifndef TSPLAY_MP2_TAB_H
#define TSPLAY_MP2_TAB_H

#include "mp2.h"

struct mp2_class {
    u16 levels;
    u8 grouped, bits;
};

extern const u16 rates_mpeg1[15];
extern const u16 rates_lsf[15];
extern const u16 freqs[3];
extern const struct mp2_class classes[18];
extern const u8 alloc_low[12];
extern const u8 alloc_high[30];
extern const u8 alloc_lsf[30];
extern const u8 classes_of[6][16];
extern const s32 window_half[257];
extern const u32 sf_base[3];


#endif
