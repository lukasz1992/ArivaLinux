/*
 *  ALi C3503D specific CPU feature overrides
 *
 *  The C3503D core is a MIPS 4K-family core running in fixed mapping
 *  mode (Config0.MT == 3, PRId 0x18055, MIPS32 release 1): there is no
 *  TLB at all (Config1.MMU_size reads as 0) and no FPU.  Pins the
 *  features the generic probe cannot infer from Config registers, so
 *  the compiler can drop the dead code.
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License version 2 as published
 *  by the Free Software Foundation.
 */
#ifndef __ASM_MACH_ALI_CPU_FEATURE_OVERRIDES_H
#define __ASM_MACH_ALI_CPU_FEATURE_OVERRIDES_H

#define cpu_has_tlb		0
#define cpu_has_tlbinv		0
#define cpu_has_ftlb		0
#define cpu_has_fpu		0
#define cpu_has_64bits		0
#define cpu_has_mips32r1	1
#define cpu_has_mips32r2	0
#define cpu_has_mipsmt		0

#endif /* __ASM_MACH_ALI_CPU_FEATURE_OVERRIDES_H */
