/*
 * ALi C3503D IR receiver (M6303 IRC) platform device
 *
 * The remote's keymap is a property of the board: ali_board.ir_map.
 */
#include <linux/init.h>
#include <linux/platform_data/ali-ir.h>
#include <linux/platform_device.h>

#include "ali.h"

static int __init ali_ir_init(void)
{
	const struct resource ir[] = {
		DEFINE_RES_MEM(0x18018100UL, 0x10),
		DEFINE_RES_IRQ(ALI_INTC_IRQ_BASE + 19),		/* INTC bit 19 */
	};
	struct ali_ir_platform_data data = { .map_name = ali_board.ir_map };

	WARN_ON(IS_ERR(platform_device_register_resndata(NULL, "ali-ir", -1,
			ir, ARRAY_SIZE(ir), &data, sizeof(data))));
	return 0;
}
arch_initcall(ali_ir_init);
