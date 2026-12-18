#ifndef M2VPLAY_HWDBG_H
#define M2VPLAY_HWDBG_H

/* Read-only dump of the VE / AVC console / VOU-VP registers via /dev/mem (KSEG1 view on this no-MMU kernel). */
void hw_regs_dump(const char *tag);

/* VP_CTRL and its CTRL_FETCH field (0 = BOB/field, 1 = WEAVE/frame, 2 = MAF). */
uint32_t hw_vpo_ctrl(void);
#define HW_FETCH(ctrl) (((ctrl) >> 17) & 3)

#endif
