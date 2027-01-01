/* ALi C3503D 2D engine: what the OSD framebuffer driver (ali-gma.c) calls (arch/mips/ali-c3503d/ge.c). */
#ifndef __LINUX_PLATFORM_DATA_ALI_GE_H
#define __LINUX_PLATFORM_DATA_ALI_GE_H

#include <linux/types.h>
#include <uapi/linux/ali-ge.h>

/* the 8 bpp destination: physical address, width = pitch, virtual height */
struct ali_ge_dst {
	u32 phys;
	unsigned int width, height;
};

/* copies the commands from userspace, checks them, runs them and waits for the engine */
int ali_ge_run(const struct ali_ge_dst *dst, const struct ali_ge_run __user *arg);

#endif
