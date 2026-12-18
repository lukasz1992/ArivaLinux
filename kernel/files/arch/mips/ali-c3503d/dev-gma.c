/*
 * ALi C3503D OSD layers (GMA) for drivers/video/fbdev/ali-gma.c
 *
 * Layer 0 (register block 0x18006300) becomes fb0 and is on after probe;
 * layer 1 (0x18006380) becomes fb1 and stays off until it is unblanked.
 */
#include <linux/init.h>
#include <linux/platform_device.h>

#include "ali.h"

static int __init ali_gma_init(void)
{
	const struct resource gma0 = DEFINE_RES_MEM(0x18006300UL, 0x80);	/* layer F */
	const struct resource gma1 = DEFINE_RES_MEM(0x18006380UL, 0x80);	/* layer S */

	ali_add("ali-gma", 0, &gma0, 1);
	ali_add("ali-gma", 1, &gma1, 1);
	return 0;
}
arch_initcall(ali_gma_init);
