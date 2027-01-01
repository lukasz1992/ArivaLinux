/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The DSC block of the C3503D (drivers/crypto/ali-dsc.c) as the demux sees it:
 * the CSA descrambler. The same engine does AES and SHA for the crypto API.
 */
#ifndef __LINUX_PLATFORM_DATA_ALI_DSC_H
#define __LINUX_PLATFORM_DATA_ALI_DSC_H

#include <linux/errno.h>
#include <linux/types.h>

#define ALI_DSC_PIDS	64
#define ALI_DSC_KEYS	64		/* ca descramblers = key slots */
#define ALI_DSC_PKTS	128		/* packets per DMA */

#ifdef CONFIG_ALI_DSC
bool ali_dsc_present(void);
void ali_dsc_csa_reset(void);		/* no PIDs, no keys, engine reset */
void ali_dsc_csa_retry(void);		/* after failures: try again */
int ali_dsc_csa_set_key(unsigned int slot, unsigned int odd, const u8 *cw);
int ali_dsc_csa_set_pid(u16 pid, int slot);	/* slot < 0: remove */
bool ali_dsc_csa_active(void);		/* any PID to descramble */
/* n (even, <= ALI_DSC_PKTS) TS packets from src into dst, both in the linear map */
int ali_dsc_csa_run(void *src, void *dst, unsigned int n);
void ali_dsc_csa_stats(unsigned int *pids, unsigned long *dmas, unsigned long *errors);
#else
static inline bool ali_dsc_present(void) { return false; }
static inline void ali_dsc_csa_reset(void) { }
static inline void ali_dsc_csa_retry(void) { }
static inline int ali_dsc_csa_set_key(unsigned int s, unsigned int o, const u8 *cw) { return -ENODEV; }
static inline int ali_dsc_csa_set_pid(u16 pid, int slot) { return -ENODEV; }
static inline bool ali_dsc_csa_active(void) { return false; }
static inline int ali_dsc_csa_run(void *src, void *dst, unsigned int n) { return -ENODEV; }
static inline void ali_dsc_csa_stats(unsigned int *p, unsigned long *d, unsigned long *e) { *p = 0; *d = *e = 0; }
#endif
#endif
