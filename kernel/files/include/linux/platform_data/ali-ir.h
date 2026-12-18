#ifndef __LINUX_PLATFORM_DATA_ALI_IR_H
#define __LINUX_PLATFORM_DATA_ALI_IR_H

/* Platform data of the ali-ir receiver: which rc keymap the board's remote uses. */
struct ali_ir_platform_data {
	const char *map_name;		/* RC_MAP_*, NULL for an empty keymap */
};

#endif
