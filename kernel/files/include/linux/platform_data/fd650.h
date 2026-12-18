/*
 * FD650 / TM1650 4-digit LED display and key scanner: board data.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 as published
 * by the Free Software Foundation.
 */
#ifndef __LINUX_PLATFORM_DATA_FD650_H
#define __LINUX_PLATFORM_DATA_FD650_H

#include <linux/types.h>

/* A key at row KI (1..8) and column DIG (1..4) of the scan matrix. */
struct fd650_key {
	u8 row;
	u8 col;
	u16 code;			/* input key code */
};

/* An LED wired to the DP line of one digit register (0..3). */
struct fd650_led {
	const char *name;
	const char *default_trigger;
	u8 reg;
};

struct fd650_platform_data {
	int i2c_bus;			/* adapter number of the panel bus */
	u8 digit_reg[4];		/* display position -> digit register */
	u8 seg_map[8];			/* segment a..g, DP -> bit of the digit byte */
	const struct fd650_key *keys;
	unsigned int nkeys;
	const struct fd650_led *leds;
	unsigned int nleds;
	unsigned int poll_ms;		/* key scan period */
	u8 brightness;			/* initial, 0..7 */
	const char *boot_text;		/* up to 4 characters, NULL = blank */
};

#endif
