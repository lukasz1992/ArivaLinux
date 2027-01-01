/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * ALi C3503D 2D engine (GE_M36F), used through the OSD framebuffer: ALI_GE_IOCRUN on /dev/fb0 (8 bpp only).
 * A call runs up to ALI_GE_MAX commands in order and returns when the engine has finished them.
 */
#ifndef _UAPI_LINUX_ALI_GE_H
#define _UAPI_LINUX_ALI_GE_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ALI_GE_FILL	1	/* rectangle of palette index "color" */
#define ALI_GE_BLIT	2	/* copy of a rectangle of 8 bpp pixels */

#define ALI_GE_KEY	0x01	/* BLIT: source pixels of index 0 are not written */

struct ali_ge_cmd {
	__u8 op, flags;
	__u16 color;
	__u16 x, y, w, h;	/* destination in the framebuffer, y in its virtual lines */
	__u16 sx, sy;		/* BLIT: top left corner in the source */
	__u16 spitch;		/* BLIT from memory: bytes (= pixels) from one source line to the next, < 4096 */
	__u16 reserved;
	__u32 src;		/* BLIT: address of the source bitmap; 0: the framebuffer itself (spitch ignored) */
};

#define ALI_GE_MAX	64

struct ali_ge_run {
	__u32 cmds;		/* address of struct ali_ge_cmd[count] */
	__u32 count;
};

#define ALI_GE_IOCRUN	_IOW('F', 0x70, struct ali_ge_run)

#endif
