/*
 * ALi C3503D SoC platform: boot entry, console, memory and timer
 *
 * Linux runs as the replacement of the vendor "maincode" chunk: the boot
 * ROM and HASH1 bootloader decompress it to 0x80000000 and jump to the
 * entry at 0x80000200 with a0 = 0x80000200, a1 = 0x40, Status = 0.
 * There is no firmware and no device tree: everything is fixed by the
 * SoC, hence the hard-coded constants below (cross-checked against the
 * vendor reference drivers and the simulator).  What differs between boards
 * lives in the board files (struct ali_board, see ali.h).
 *
 * Register map used here (kseg1 uncached view):
 *   UART0      0xB8018300  16550-class, byte-spaced regs, 115200 8E1 (even parity: console=ttyS0,115200e8)
 */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/irq.h>
#include <linux/io.h>
#include <linux/platform_data/ali-sys.h>
#include <linux/platform_device.h>
#include <linux/serial_8250.h>
#include <linux/spinlock.h>

#include <asm/addrspace.h>
#include <asm/bootinfo.h>
#include <asm/irq.h>
#include <asm/irq_cpu.h>
#include <asm/time.h>

#include "ali.h"

/* UART0: 16550-class, byte-spaced registers (regshift 0), polled. */
#define ALI_UART0_PHYS		0x18018300UL	/* physical */
#define ALI_UART0_BASE		0xB8018300UL	/* kseg1 */
#define ALI_UART0_THR		0
#define ALI_UART0_LSR		5
#define ALI_UART_LSR_THRE	0x20

/*
 * CP0 Count rate: 225 MHz on the box (measured 2026-11-21).  The watchdog counter at 0xB8018500 ticks at
 * 27 MHz / 32 = 843750 Hz (ali-wdt); in the window a bare payload took for 20 ms of Count it counted
 * 18794 ticks = 22.27 ms, i.e. Count = 225.0 MHz.  That agrees with the strap (0xB8000070 bits 10:8 = 1:
 * 450 MHz core, Count = core / 2).  The simulator models the C3503D with Count at 100 MHz (count_hz in
 * the simulator source), which is what an emulated kernel would need.
 */
#define ALI_COUNT_CLOCK		225000000

/*
 * The vendor firmware takes the core to 648 MHz at its start (FUN_80366270, chip 0x3503D): the PLL, then the
 * selector at +0x7C (bits 28:26, 7 = the PLL).  Measured on the box 2026-12-29 with the same writes: 648 MHz,
 * Count = core / 2.  The video engine has its own clock, its speed does not change.
 */
#define ALI_SYS_REG(x)		((void __iomem *)(0xB8000000UL + (x)))
#define ALI_CHIP_C3503D		0x3503D
#define ALI_COUNT_CLOCK_PLL	324000000

static unsigned int __initdata ali_count_clock = ALI_COUNT_CLOCK;

static void __init ali_wait_ms(unsigned int ms)
{
	u32 from = read_c0_count(), ticks = ms * (ALI_COUNT_CLOCK_PLL / 1000);	/* (longer on a slower core) */

	while (read_c0_count() - from < ticks)
		;
}

static void __init ali_fast_clock(void)
{
	if (__raw_readl(ALI_SYS_REG(0)) >> 12 != ALI_CHIP_C3503D)
		return;
	/* off the PLL first: after a reboot the selection outlives the registers' reset */
	__raw_writel(0, ALI_SYS_REG(0x7C));
	ali_wait_ms(1);
	__raw_writel(0x00170000, ALI_SYS_REG(0x390));	/* 27 MHz * (0x17 + 1) */
	__raw_writel(0x80170000, ALI_SYS_REG(0x390));
	ali_wait_ms(20);
	__raw_writel(0x00400700, ALI_SYS_REG(0x74));
	__raw_writel(0x1E101100, ALI_SYS_REG(0x7C));
	ali_wait_ms(10);
	ali_count_clock = ALI_COUNT_CLOCK_PLL;
}

void __init prom_init(void)
{
	unsigned long sr;

	/* No firmware arguments; the built-in command line is all we get. */

	/*
	 * The loader enters the kernel with EBase = 0x81002000 (stage 2's own vector page,
	 * measured on the box 2026-11-21: bare payload, ebase_at_entry), so every exception
	 * and interrupt would vector into the loader, which resets the chip.  Point EBase at
	 * 0x80000000, where trap_init() installs the vectors.  Like Linux's own EBase writes
	 * and the vendor maincode this is done with Status.BEV set (without it the write is
	 * ignored on this core); no exception can happen in the window.
	 */
	sr = set_c0_status(ST0_BEV);
	write_c0_ebase(0x80000000);
	write_c0_status(sr);
}

/* Nothing to release: no firmware reservations in RAM. */
void __init prom_free_prom_memory(void)
{
}

const char *get_system_type(void)
{
	return "ALi C3503D";
}

void prom_putchar(char c)
{
	volatile u8 *uart = (volatile u8 *)ALI_UART0_BASE;

	int tries = 1000000;		/* a wedged UART must not hang the box in printk */

	while (!(uart[ALI_UART0_LSR] & ALI_UART_LSR_THRE))
		if (!--tries)
			return;
	uart[ALI_UART0_THR] = (u8)c;
}

void __init plat_mem_setup(void)
{
	add_memory_region(0, ali_board.ram_size, BOOT_MEM_RAM);
	/* reserve the video pool before bootmem is built from memblock */
	ali_reserve_video_pool();
}

void __init plat_time_init(void)
{
	/*
	 * CP0 Count/Compare drives both clockevent (IP7) and clocksource.
	 * the simulator models Count ticking at 100 MHz of emulation time
	 * (count_hz in the simulator source) -- Linux reads Count directly, so
	 * it must be told the Count rate itself, not core/2.
	 */
	ali_fast_clock();
	mips_hpt_frequency = ali_count_clock;
}

/*
 * ttyS0 via the 8250 core, after the vendor driver aliuart/ali_8250_uart.c
 * (uartclk 115200*16, PORT_16550A, byte-spaced UPIO_MEM).  UPF_IOREMAP
 * routes through ioremap_nocache(0x18018300) -> ioremap-nommu -> kseg1,
 * which lands back on the physical 0xB8018300 view prom_putchar uses.
 *
 * Interrupt-driven: INTC bit 16 (vendor aliuart, IRQ ALI_INTC_IRQ_BASE + 16).
 * Polled (irq 0), the 16-byte RX FIFO overruns on the box whenever the
 * timer poll comes late, and typed console input loses characters.
 * "ali_uart_poll" on the command line goes back to polling: the simulator
 * does not drive this line (RX goes through its TDS path, no THRE
 * interrupt), so the emulator needs it.
 */
static struct plat_serial8250_port ali_uart0_platform_data[] = {
	{
		.mapbase	= ALI_UART0_PHYS,
		.irq		= ALI_INTC_IRQ_BASE + 16,
		.uartclk	= 115200 * 16,
		.iotype		= UPIO_MEM,
		.flags		= UPF_IOREMAP | UPF_FIXED_TYPE | UPF_SKIP_TEST,
		.type		= PORT_16550A,
	},
	{ },
};

void __init ali_add(const char *name, int id, const struct resource *res,
		    unsigned int nres)
{
	WARN_ON(IS_ERR(platform_device_register_simple(name, id, res, nres)));
}

/* Boards override this by defining ali_board; this one only gives the console and RAM. */
const struct ali_board ali_board __weak = {
	.name		= "generic",
	.ram_size	= 63u << 20,
};

static int __init ali_uart_poll(char *s)
{
	ali_uart0_platform_data[0].irq = 0;
	return 0;
}
early_param("ali_uart_poll", ali_uart_poll);

static int __init ali_devices_init(void)
{
	WARN_ON(IS_ERR(platform_device_register_data(NULL, "serial8250",
			PLAT8250_DEV_PLATFORM, ali_uart0_platform_data,
			sizeof(ali_uart0_platform_data))));
	ali_dvb_devices_init();
	if (ali_board.init)
		ali_board.init();
	return 0;
}
arch_initcall(ali_devices_init);

void __init arch_init_irq(void)
{
	/* CP0 IPs, then the ALi INTC (EISR 0xB8000030, EIER 0xB8000038) cascading on IP3: see irq.c. */
	mips_cpu_irq_init();
	ali_intc_init();
}

/*
 * SYS block (0x18000000): the one lock for its read-modify-writes.  The display/HDMI driver, the sound driver, the
 * video engine and the RTC each own bits in the same registers (+0x028, +0x060, +0x078, +0x080, +0x154, the
 * HDMI PLL bytes at +0x6xx); without a common lock an interrupt or another driver between one driver's read and
 * write would lose the other's change.
 */
#define ALI_SYS_PHYS		0x18000000UL
#define ALI_SYS_SIZE		0x1000

static DEFINE_SPINLOCK(ali_sys_lock);

u32 ali_sys_modify(unsigned int off, unsigned int width, u32 clr, u32 set)
{
	void __iomem *r = (void __iomem *)CKSEG1ADDR(ALI_SYS_PHYS + off);
	unsigned long flags;
	u32 v;

	if (WARN_ON((width != 8 && width != 16 && width != 32) || off >= ALI_SYS_SIZE || off & (width / 8 - 1)))
		return 0;
	spin_lock_irqsave(&ali_sys_lock, flags);
	switch (width) {
	case 8:
		v = (readb(r) & ~clr) | set;
		writeb(v, r);
		break;
	case 16:
		v = (readw(r) & ~clr) | set;
		writew(v, r);
		break;
	default:
		v = (readl(r) & ~clr) | set;
		writel(v, r);
		break;
	}
	spin_unlock_irqrestore(&ali_sys_lock, flags);
	return v;
}
EXPORT_SYMBOL_GPL(ali_sys_modify);
