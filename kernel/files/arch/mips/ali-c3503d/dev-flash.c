/*
 * ALi C3503D SPI NOR: platform device for drivers/mtd/devices/ali-sflash.c
 *
 * The SF controller (SF_INS/FMT/DUM/CFG at 0x1802E098) reads through a
 * memory window at 0x0F800000 (4 MB below + 4 MB at 0x0FC00000; 0x1FC00000 is the boot ROM).  The
 * partition table is a property of the board (ali_board.flash_parts).
 */
#include <linux/init.h>
#include <linux/mtd/partitions.h>
#include <linux/mtd/physmap.h>
#include <linux/platform_device.h>

#include "ali.h"

static int __init ali_flash_init(void)
{
	const struct resource flash[] = {
		DEFINE_RES_MEM(0x0F800000UL, 8 << 20),
		DEFINE_RES_MEM(0x1802E098UL, 0x38),	/* SF_INS..SF_CS (0x1802E0C8) */
	};
	struct physmap_flash_data data = {
		.parts		= (struct mtd_partition *)ali_board.flash_parts,
		.nr_parts	= ali_board.nr_flash_parts,
	};

	WARN_ON(IS_ERR(platform_device_register_resndata(NULL, "ali-sflash", -1,
			flash, ARRAY_SIZE(flash), &data, sizeof(data))));
	return 0;
}
arch_initcall(ali_flash_init);
