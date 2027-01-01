#ifndef M2VPLAY_HWDBG_H
#define M2VPLAY_HWDBG_H

/* Read-only dump of the VE / AVC console / VOU-VP registers via /dev/mem (KSEG1 view on this no-MMU kernel). */
void hw_regs_dump(const char *tag);

#endif
