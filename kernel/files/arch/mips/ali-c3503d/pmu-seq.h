/*
 * ALi C3503D power-off sequence (Ferguson Ariva 54, chip code 0x10051) as the
 * vendor firmware performs it: the register accesses, in order, with their
 * delays.  The addresses are the CPU's kseg1 view.
 *
 * This header only holds the sequence.  The includer defines the access
 * primitives (pmu.c maps them onto the ioremapped block; the host test in
 * the development tree logs them):
 *
 *   PMU_WR8(addr, v), PMU_WR32(addr, v)   store a byte / a word
 *   PMU_RD8(addr), PMU_RD32(addr)         load a byte / a word
 *   PMU_UDELAY(us)                        busy wait, microseconds
 *   PMU_SPIN(n)                           busy wait, n loop iterations
 *   PMU_COPY_BLOB(addr)                   copy the 8051 program to addr
 *
 * Preconditions: the caller has the chip identified as 0x10051 (the branch
 * the sequence is written for) and has disabled interrupts.
 *
 * What is not here: the vendor's standby preparation of the applications
 * (process and driver quiesce) is done by the kernel's device_shutdown()
 * before pm_power_off runs; the mailbox restore (0xB805D200..D20F from the
 * firmware's saved copies) is not done, since the saved copies are not
 * known to this driver.
 */
#ifndef __ALI_PMU_SEQ_H
#define __ALI_PMU_SEQ_H

#define PMU_OR32(a, v)		PMU_WR32((a), PMU_RD32(a) | (v))
#define PMU_AND32(a, v)		PMU_WR32((a), PMU_RD32(a) & (v))
#define PMU_AND8(a, v)		PMU_WR8((a), PMU_RD8(a) & (v))

/* SYS block (0xB8000000): clock / PMU IP control and the GPIO banks. */
#define PMU_SYS_CLK_CTRL	0xB8000084	/* bits 0, 20, 21, 24, 25 */
#define PMU_SYS_CTRL_24		0xB8000024	/* bit 0 */
#define PMU_SYS_CTRL_80		0xB8000080
#define PMU_SYS_CTRL_60		0xB8000060
#define PMU_SYS_CTRL_64		0xB8000064
#define PMU_SYS_GPIO_488	0xB8000488
#define PMU_SYS_GPIO_430	0xB8000430
#define PMU_SYS_GPIO_434	0xB8000434
#define PMU_SYS_GPIO_438	0xB8000438
#define PMU_SYS_GPIO_43C	0xB800043C
#define PMU_SYS_WDT_CTRL	0xB8018504	/* the watchdog's control word */

/* PMU block: the MCU's status and the CPU-to-MCU interface. */
#define PMU_WINDOW		0xB8050000	/* the 8051 program lands here */
#define PMU_FLAG_FFE		0xB8053FFE	/* standby parameters */
#define PMU_FLAG_FFF		0xB8053FFF
#define PMU_FLAG_FFB		0xB8053FFB
#define PMU_FLAG_FFC		0xB8053FFC
#define PMU_CPU_MCU_100		0xB805D100
#define PMU_CPU_MCU_STATUS	0xB805D210	/* CPU-to-MCU interrupt status */
#define PMU_CPU_MCU_ENABLE	0xB805D211	/* CPU-to-MCU interrupt enable */
#define PMU_C022		0xB805C022
#define PMU_C057		0xB805C057
#define PMU_C05F		0xB805C05F
#define PMU_C0A4		0xB805C0A4
#define PMU_E013		0xB805E013

/*
 * Standby parameters, the program copy and the GPIO/clock preparation.  The
 * vendor code does these in the order below before the power-off loop.
 */
static inline void ali_pmu_seq_prepare(void)
{
	PMU_WR8(PMU_FLAG_FFE, 0x00);
	PMU_WR8(PMU_FLAG_FFF, 0x00);
	PMU_COPY_BLOB(PMU_WINDOW);
	PMU_AND32(PMU_SYS_GPIO_488, 0xFFFCFFFF);
	PMU_OR32(PMU_SYS_GPIO_488, 0xA0000000);
	PMU_AND32(PMU_C0A4, 0xFFFFFFFE);
	PMU_OR32(PMU_C0A4, 0x01000000);
	PMU_UDELAY(10);
	PMU_AND32(PMU_C0A4, 0xFEFFFFFF);
	PMU_WR8(PMU_FLAG_FFB, 0x6D);
	PMU_WR8(PMU_FLAG_FFC, 0x00);
}

/* The CPU-side handshake for the MCU (chip 0x10051 branch). */
static inline void ali_pmu_seq_handshake(void)
{
	PMU_OR32(PMU_SYS_CLK_CTRL, 0x00100000);
	PMU_UDELAY(5000);
	PMU_AND32(PMU_SYS_CLK_CTRL, 0xFEFFFFFF);
	PMU_UDELAY(5000);
	PMU_OR32(PMU_SYS_CTRL_24, 0x00000001);
	PMU_OR32(PMU_SYS_CTRL_80, 0x0614FBFE);
	PMU_OR32(PMU_SYS_CLK_CTRL, 0x00000001);
	PMU_SPIN(256);
	PMU_WR32(PMU_SYS_CTRL_60, 0x0EBE1FFF);
	PMU_SPIN(256);
	PMU_WR32(PMU_SYS_CTRL_64, 0xEFFEFFFF);
	PMU_SPIN(256);
}

/*
 * Tries of the power-off loop before giving up: one try takes about 250 ms of
 * delays, so 20 is about 5 s.  The includer may set its own.
 */
#ifndef PMU_POWER_OFF_TRIES
#define PMU_POWER_OFF_TRIES	20
#endif

/*
 * The power-off loop.  Normally the MCU cuts the supply while it runs and the
 * caller never gets control back.  The vendor loops forever; here it returns
 * after PMU_POWER_OFF_TRIES so that a box whose MCU never acts (with the
 * watchdog switched off below) is not left hanging: the caller then decides.
 */
static inline void ali_pmu_seq_m36_en(void)
{
	unsigned int tries;

	PMU_WR32(PMU_SYS_WDT_CTRL, 0);		/* watchdog off */
	PMU_WR8(PMU_C057, 0);
	PMU_WR8(PMU_C05F, 0);
	PMU_WR32(PMU_SYS_GPIO_430, 0);
	PMU_WR32(PMU_SYS_GPIO_434, 0);
	PMU_WR32(PMU_SYS_GPIO_438, 0);
	PMU_WR32(PMU_SYS_GPIO_43C, 0);
	ali_pmu_seq_handshake();
	PMU_AND8(PMU_E013, 0x7F);
	PMU_AND8(PMU_C022, 0xB7);

	for (tries = 0; tries < PMU_POWER_OFF_TRIES; tries++) {
		PMU_OR32(PMU_SYS_CLK_CTRL, 0x00200000);
		PMU_UDELAY(1000);
		PMU_COPY_BLOB(PMU_WINDOW);
		PMU_UDELAY(5000);
		PMU_UDELAY(5000);
		PMU_AND8(PMU_CPU_MCU_100, 0xFE);
		PMU_UDELAY(1000);
		PMU_AND32(PMU_SYS_CLK_CTRL, 0xFDFFFFFF);
		PMU_UDELAY(20000);
		PMU_WR8(PMU_CPU_MCU_ENABLE, (PMU_RD8(PMU_CPU_MCU_ENABLE) & 0xF7) | 0x01);
		PMU_WR8(PMU_CPU_MCU_STATUS, (PMU_RD8(PMU_CPU_MCU_STATUS) & 0xF7) | 0x01);
		PMU_UDELAY(200000);
		ali_pmu_seq_handshake();
		PMU_OR32(PMU_SYS_CLK_CTRL, 0x00200000);
		PMU_UDELAY(1000);
		PMU_OR32(PMU_CPU_MCU_100, 0x00000001);
		PMU_UDELAY(1000);
		PMU_WR8(PMU_C057, 0);
		PMU_WR8(PMU_C05F, 0);
	}
}

static inline void ali_pmu_seq_power_off(void)
{
	ali_pmu_seq_prepare();
	ali_pmu_seq_m36_en();
}

#endif /* __ALI_PMU_SEQ_H */
