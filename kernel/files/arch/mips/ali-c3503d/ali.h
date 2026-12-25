/*
 * ALi C3503D platform: definitions shared by the SoC code, the per-block
 * device registration files and the board files.
 */
#ifndef __ALI_C3503D_H
#define __ALI_C3503D_H

#include <linux/init.h>
#include <linux/ioport.h>
#include <asm/irq.h>
#include <asm/irq_cpu.h>

/* IRQ numbering: the CPU IPs 0..7 sit below, INTC bit N = Linux IRQ N+8. */
#define ALI_INTC_IRQ_BASE	(MIPS_CPU_IRQ_BASE + 8)

struct mtd_partition;
struct ali_hdmi_platform_data;
struct ali_dvb_platform_data;

/*
 * What differs between boards built around the C3503D: how much RAM the
 * kernel may use, the SPI NOR partition table and the board's own devices
 * (front panel, ...).  Exactly one board file defines ali_board; without
 * one the weak default in setup.c applies.
 */
struct ali_board {
	const char *name;
	unsigned long ram_size;			/* bytes handed to the allocator, from 0 */
	const struct mtd_partition *flash_parts;
	unsigned int nr_flash_parts;
	const char *ir_map;			/* rc keymap (RC_MAP_*) of the board's remote */
	const struct ali_hdmi_platform_data *hdmi;	/* HDMI port wiring, NULL: none (dev-display.c) */
	const struct ali_dvb_platform_data *dvb;	/* demodulator, tuner, TS input, NULL: no front end (dev-dvb.c) */
	void (*init)(void);			/* register board-specific devices */
};

extern const struct ali_board ali_board;

void __init ali_dvb_devices_init(void);
void __init ali_reserve_video_pool(void);
/* Register a platform device without platform data (SoC blocks). */
void __init ali_add(const char *name, int id, const struct resource *res,
		    unsigned int nres);

void __init ali_intc_init(void);

#endif /* __ALI_C3503D_H */
