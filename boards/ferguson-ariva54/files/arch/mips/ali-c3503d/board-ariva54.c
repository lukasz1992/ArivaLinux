/*
 * Ferguson Ariva 54 (A54): board description for the ALi C3503D platform
 *
 * RAM size, the SPI NOR partition table, the FD650K front panel on a
 * bit-banged i2c bus and the RCU540 remote's keymap.
 */
#include <linux/i2c-gpio.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <asm/bootinfo.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_data/ali-dvb.h>
#include <linux/platform_data/ali-sys.h>
#include <linux/platform_data/fd650.h>
#include <linux/platform_device.h>
#include <media/rc-map.h>

#include "ali.h"

/*
 * DDR SDRAM: 64 MiB at 0x00000000 on the A54 (measured on the box: an uncached write/readback probe sees RAM up
 * to 64 MiB and only the bus latch above).  The simulator models 128 MiB.
 *
 * The kernel is given all 64 MiB (no vendor secure runtime runs here, its windows at 0x03F52000.. are unused), but the last page must
 * never be a process stack: `cat /proc/<pid>/cmdline` hung the chip hard (no oops, watchdog reset) when the FDPIC
 * stack sat in the last page below 0x84000000 and the copy routines prefetch (pref, up to 256 bytes ahead) past it;
 * a cached access beyond the DRAM never completes.  That page is the tail of the video pool, which keeps it free.
 */
#define ARIVA54_RAM_SIZE	(64u << 20)

/*
 * SPI NOR (W25Q64, 8 MB).  Partitions follow the A54 chunk chain (mkabs --verify).  The boot loader walks the
 * whole chain: an erased chunk header anywhere stops the box before Linux, so only regions that hold no other
 * chunk's header are writable:
 *   maincode  0x130000..0x57ffff  its own header + data (update), stops below the erase block holding the
 *                                 osd_string header (0x58d400);
 * maincode/osd_string below are the smallest vendor layout (V1.3B1); ali-sflash moves both to the maincode header's
 * span at boot (the box: osd_string at 0x59c200, maincode up to 0x58ffff) and adds "rootfs" (squashfs) and
 * "rootfs_data" (jffs2) inside maincode (docs/rootfs-layout.md);
 *   userdb    0x700000..0x7fffff  channel DB + settings (tmp_info), header at 0x6fff80 kept.
 */
static const struct mtd_partition ariva54_flash_parts[] = {
	{ .name = "hash1",      .offset = 0x000000, .size = 0x02fe00, .mask_flags = MTD_WRITEABLE },
	{ .name = "hdcpkey",    .offset = 0x02fe00, .size = 0x000200, .mask_flags = MTD_WRITEABLE },
	{ .name = "ota_loader", .offset = 0x030000, .size = 0x100000, .mask_flags = MTD_WRITEABLE },
	{ .name = "maincode",   .offset = 0x130000, .size = 0x450000 },
	{ .name = "osd_string", .offset = 0x58d400, .size = 0x022c00, .mask_flags = MTD_WRITEABLE },
	{ .name = "data0",      .offset = 0x5b0000, .size = 0x110000, .mask_flags = MTD_WRITEABLE },	/* Ariva54, seeback */
	{ .name = "defaultdb",  .offset = 0x6c0000, .size = 0x040000, .mask_flags = MTD_WRITEABLE },	/* + userdb header */
	{ .name = "userdb",     .offset = 0x700000, .size = 0x100000 },
};

/*
 * The FD650K panel bus (i2c-gpio).  The ALi pins are push-pull, so SDA cannot be open drain by setting the value
 * high (that drives the line and stops the chip from acknowledging, -ENXIO on every address).  As the vendor
 * firmware does (DO kept 0, only DIR switched), SDA is released by making it an input and pulled low by making it
 * an output: i2c-gpio's default SDA mode.  SCL is push-pull and never stretched.
 */
#define ARIVA54_PANEL_I2C_BUS	8

static const struct i2c_gpio_platform_data ariva54_panel_i2c = {
	.sda_pin = 23, .scl_pin = 24, .udelay = 5,
	.scl_is_output_only = 1,
};

/*
 * FD650K front panel (drivers/auxdisplay/fd650.c), wiring from the A54's own driver (PAN_FD650K; identical to the
 * Ariva T650i's): leftmost position = digit register 2 (0x6C), segments a..g, DP on bits 1, 5, 6, 0, 7, 2, 4, 3 of a
 * digit byte.  Keys (row KI, column DIG): the A54 front panel has only three, power, down and up; the vendor key
 * table lists more positions, which this board does not populate (confirmed by pressing each button).
 */
static const struct fd650_key ariva54_panel_keys[] = {
	{ 4, 1, KEY_DOWN },
	{ 6, 2, KEY_POWER },
	{ 7, 1, KEY_UP },
};

/*
 * The indicators hang on the DP lines of the digit positions (confirmed on the box by lighting each DP):
 * position 2 (reg 3) the red standby LED, position 3 (reg 1) the green lock LED, position 4 (reg 0) the colon;
 * position 1 (reg 2) drives nothing visible.
 */
static const struct fd650_led ariva54_panel_leds[] = {
	{ .name = "a54:red:standby",   .reg = 3 },
	{ .name = "a54:green:lock",    .reg = 1 },
	{ .name = "a54:green:colon",   .reg = 0 },
};

static const struct fd650_platform_data ariva54_panel_data = {
	.i2c_bus	= ARIVA54_PANEL_I2C_BUS,
	.digit_reg	= { 2, 3, 1, 0 },
	.seg_map	= { 1, 5, 6, 0, 7, 2, 4, 3 },
	.keys		= ariva54_panel_keys,
	.nkeys		= ARRAY_SIZE(ariva54_panel_keys),
	.leds		= ariva54_panel_leds,
	.nleds		= ARRAY_SIZE(ariva54_panel_leds),
	.poll_ms	= 50,
	.brightness	= 3,		/* the vendor's boot setting (ctrl 0x31) */
	.boot_text	= "    ",	/* blank: clears what the bootloader showed */
};

/*
 * HDMI port: the DDC is the vendor firmware's i2c_gpio bus 1 (i2c_dev 0x00010001), GPIO 1 = SCL, GPIO 0 = SDA,
 * both driven open drain through the direction register.  Output "auto": from the EDID, 50 Hz first (1080p50
 * until a TV is seen).
 */
#define ARIVA54_DDC_I2C_BUS	9

static const struct ali_hdmi_platform_data ariva54_hdmi = {
	.ddc_sda = 0, .ddc_scl = 1, .ddc_bus = ARIVA54_DDC_I2C_BUS,
	.mode = "auto",
};

/*
 * Satellite front end: the SoC's own S3505 demodulator with an M3031 tuner on SCB1 (needs the pin functions below).
 * The stream arrives on TSI input 0, the SDK's TSI_SPI_QPSK (found on the box: input 4 carries nothing).
 */
static const struct ali_dvb_platform_data ariva54_dvb = {
	.demod		= ALI_DEMOD_S3505,
	.tuner		= ALI_TUNER_M3031,
	.tuner_bus	= 1,
	.tuner_addr	= 0x20,
	.ts_input	= 0,
	.ts_attr	= 0x83,
};

/*
 * Pin functions: the A54 firmware's own table (38 entries at 0x80984C30 of V1.3B1), as the bits it touches and their
 * values.  The boot loader leaves 0x001B700C / 0: the tuner's I2C (SCB1) is then not on its pins, SDA reads low, and
 * every address seems to answer with zeros.
 */
#define ARIVA54_PINMUX0		0x488
#define ARIVA54_PINMUX0_MASK	0xB37BB812
#define ARIVA54_PINMUX0_VAL	0x002B3012
#define ARIVA54_PINMUX1		0x48C
#define ARIVA54_PINMUX1_MASK	0x001FFFFF
#define ARIVA54_PINMUX1_VAL	0x00000088

static void ariva54_init(void)
{
	ali_sys_modify(ARIVA54_PINMUX0, 32, ARIVA54_PINMUX0_MASK, ARIVA54_PINMUX0_VAL);
	ali_sys_modify(ARIVA54_PINMUX1, 32, ARIVA54_PINMUX1_MASK, ARIVA54_PINMUX1_VAL);
	WARN_ON(IS_ERR(platform_device_register_data(NULL, "i2c-gpio", ARIVA54_PANEL_I2C_BUS,
			&ariva54_panel_i2c, sizeof(ariva54_panel_i2c))));
	WARN_ON(IS_ERR(platform_device_register_data(NULL, "fd650", -1,
			&ariva54_panel_data, sizeof(ariva54_panel_data))));
}

const struct ali_board ali_board = {
	.name		= "Ferguson Ariva 54",
	.ram_size	= ARIVA54_RAM_SIZE,
	.flash_parts	= ariva54_flash_parts,
	.nr_flash_parts	= ARRAY_SIZE(ariva54_flash_parts),
	.ir_map		= RC_MAP_FERGUSON_RCU540,
	.hdmi		= &ariva54_hdmi,
	.dvb		= &ariva54_dvb,
	.init		= ariva54_init,
};
