/*
 * ALi C3503D SYS block (0x18000000): clock gates, reset pulses, interrupt enables, PLLs.  Several drivers own bits
 * in the same bytes and words (ali-hdmi, ali-snd, ali-ve, the RTC), so every read-modify-write of the block goes
 * through ali_sys_modify() (arch/mips/ali-c3503d/setup.c), which holds one spinlock with interrupts off.
 */
#ifndef __LINUX_PLATFORM_DATA_ALI_SYS_H
#define __LINUX_PLATFORM_DATA_ALI_SYS_H

#include <linux/types.h>

/*
 * Clears @clr and sets @set in the @width-bit register (8, 16 or 32) at byte offset @off of the block and returns
 * the value written.  Any context; it does not sleep.
 */
u32 ali_sys_modify(unsigned int off, unsigned int width, u32 clr, u32 set);

#endif
