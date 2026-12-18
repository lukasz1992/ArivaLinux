/*
 * ALi C3503D power-off through the PMU microcontroller (8051), Ferguson Ariva 54.
 *
 * The CPU does not cut its own supply.  It copies a small 8051 program into
 * the PMU window (0xB8050000), sets the CPU-to-MCU request bits and then
 * waits in a loop; the MCU switches the standby supply off.  The sequence
 * (pmu-seq.h) and the program (pmu-mcu.h) are the ones the vendor firmware
 * uses for this chip (ALi chip code 0x10051).
 *
 * Interface:
 *
 *   pm_power_off = ali_pmu_power_off, set only when the chip is an A54.  So
 *   poweroff(8), halt -p and reboot(LINUX_REBOOT_CMD_POWER_OFF) reach it
 *   through kernel_power_off(): device_shutdown() runs first, then the power-off
 *   with interrupts disabled, which does not return.  Userspace syncs and
 *   unmounts before asking for the power-off; the kernel does not sync here.
 *
 *   /sys/devices/platform/ali-pmu/
 *     arm          WO, 1 arms the next poweroff; reads back the armed state
 *     poweroff     WO, 1 powers off; refused (-EPERM) unless armed; the arm is used up
 *     wake_reason  RO, "pmu_resume [type=N]" when the MCU's signature is at
 *                  0xB8000590..592 and "cold_boot" otherwise
 *     mailbox      RO, the 16 mailbox bytes at 0xB805D200 in hex
 *
 * Probe reads the registers and writes nothing; only the power-off path and
 * the arm/poweroff attributes write to the PMU.
 */
#include <linux/delay.h>
#include <linux/irqflags.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/sysfs.h>

#include <asm/processor.h>

#include "ali.h"
#include "pmu-mcu.h"

#define ALI_PMU_PHYS		0x18000000UL	/* SYS block and the PMU block, one mapping */
#define ALI_PMU_SIZE		0x5E020UL	/* up to 0xB805E020 */
#define ALI_PMU_KSEG1		0xB8000000UL	/* the register addresses of pmu-seq.h */
#define ALI_PMU_WINDOW		0xB8050000UL
#define ALI_CHIP_A54		0x3503D000u	/* SYS word 0 with the low 12 bits masked: chip 0x10051 */

#define ALI_PMU_SIG_ADDR	0xB8000590UL	/* 'P', 'M', 'U' written by the MCU on power-key exit */
#define ALI_PMU_EXIT_TYPE	0xB8053FFDUL	/* the MCU's wake source (1 panel, 2 IR, 3 RTC, 4 CEC) */
#define ALI_PMU_MBOX		0xB805D200UL
#define ALI_PMU_MBOX_LEN	16

static void __iomem *ali_pmu_base;
static bool ali_pmu_armed;

/* the access primitives of pmu-seq.h */
#define PMU_WR8(a, v)		writeb((v), ali_pmu_base + ((a) - ALI_PMU_KSEG1))
#define PMU_WR32(a, v)		writel((v), ali_pmu_base + ((a) - ALI_PMU_KSEG1))
#define PMU_RD8(a)		readb(ali_pmu_base + ((a) - ALI_PMU_KSEG1))
#define PMU_RD32(a)		readl(ali_pmu_base + ((a) - ALI_PMU_KSEG1))
#define PMU_UDELAY(us)		ali_pmu_delay_us(us)
#define PMU_SPIN(n)		ali_pmu_spin(n)
#define PMU_COPY_BLOB(a)	ali_pmu_copy_blob((a))

static void ali_pmu_delay_us(unsigned int us)
{
	while (us >= 1000) {
		mdelay(1);
		us -= 1000;
	}
	if (us)
		udelay(us);
}

static void ali_pmu_spin(unsigned int n)
{
	while (n--)
		cpu_relax();
}

/* byte by byte: the window is written as the vendor's copy does, one store per byte */
static void ali_pmu_copy_blob(unsigned long addr)
{
	void __iomem *dst = ali_pmu_base + (addr - ALI_PMU_KSEG1);
	unsigned int i;

	for (i = 0; i < ALI_PMU_MCU_SIZE; i++)
		writeb(ali_pmu_mcu_code[i], dst + i);
}

#include "pmu-seq.h"

static bool ali_pmu_chip_is_a54(void)
{
	return (PMU_RD32(0xB8000000UL) & 0xFFFFF000u) == ALI_CHIP_A54;
}

/*
 * Runs with interrupts disabled and does not return.  The kernel has already
 * shut the devices down (kernel_power_off), so nothing else is touched.
 * If the MCU has not cut the supply after the bounded loop (about 5 s), reboot
 * through the watchdog (machine_restart arms it) rather than spin forever with
 * the watchdog off; without a watchdog driver machine_restart halts instead.
 */
static void ali_pmu_power_off(void)
{
	local_irq_disable();
	ali_pmu_seq_power_off();
	pr_emerg("ali-pmu: the MCU did not cut the power, restarting\n");
	machine_restart(NULL);
	for (;;)
		cpu_relax();
}

static ssize_t arm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%d\n", ali_pmu_armed ? 1 : 0);
}

static ssize_t arm_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;
	ali_pmu_armed = on;
	return count;
}
static DEVICE_ATTR_RW(arm);

static ssize_t poweroff_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	bool on;
	int ret;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;
	if (!on)
		return count;
	if (!ali_pmu_armed)
		return -EPERM;
	ali_pmu_armed = false;
	/* the user syncs first: nothing here does it */
	kernel_power_off();
	return count;			/* not reached */
}
static DEVICE_ATTR_WO(poweroff);

static ssize_t wake_reason_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	bool resume = PMU_RD8(ALI_PMU_SIG_ADDR) == 'P' &&
		      PMU_RD8(ALI_PMU_SIG_ADDR + 1) == 'M' &&
		      PMU_RD8(ALI_PMU_SIG_ADDR + 2) == 'U';

	if (!resume)
		return sprintf(buf, "cold_boot\n");
	return sprintf(buf, "pmu_resume type=%u\n", PMU_RD8(ALI_PMU_EXIT_TYPE));
}
static DEVICE_ATTR_RO(wake_reason);

static ssize_t mailbox_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	ssize_t n = 0;
	int i;

	for (i = 0; i < ALI_PMU_MBOX_LEN; i++)
		n += sprintf(buf + n, "%02x%c", PMU_RD8(ALI_PMU_MBOX + i),
			     i == ALI_PMU_MBOX_LEN - 1 ? '\n' : ' ');
	return n;
}
static DEVICE_ATTR_RO(mailbox);

static struct attribute *ali_pmu_attrs[] = {
	&dev_attr_arm.attr,
	&dev_attr_poweroff.attr,
	&dev_attr_wake_reason.attr,
	&dev_attr_mailbox.attr,
	NULL,
};

static const struct attribute_group ali_pmu_group = {
	.attrs = ali_pmu_attrs,
};

static int ali_pmu_probe(struct platform_device *pdev)
{
	struct resource *res;
	int ret;

	BUILD_BUG_ON(ALI_PMU_MCU_SIZE != 13500);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;
	ali_pmu_base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!ali_pmu_base)
		return -ENOMEM;

	if (!ali_pmu_chip_is_a54()) {
		dev_info(&pdev->dev, "not an A54 (chip word %08x): no PMU power-off\n",
			 PMU_RD32(0xB8000000UL));
		ali_pmu_base = NULL;
		return -ENODEV;
	}

	ret = sysfs_create_group(&pdev->dev.kobj, &ali_pmu_group);
	if (ret)
		return ret;

	pm_power_off = ali_pmu_power_off;
	dev_info(&pdev->dev, "PMU at %pR, power-off through the MCU\n", res);
	return 0;
}

static int ali_pmu_remove(struct platform_device *pdev)
{
	if (pm_power_off == ali_pmu_power_off)
		pm_power_off = NULL;
	sysfs_remove_group(&pdev->dev.kobj, &ali_pmu_group);
	ali_pmu_base = NULL;
	return 0;
}

static struct platform_driver ali_pmu_driver = {
	.probe = ali_pmu_probe,
	.remove = ali_pmu_remove,
	.driver = {
		.name = "ali-pmu",
		.owner = THIS_MODULE,
	},
};

static int __init ali_pmu_init(void)
{
	return platform_driver_register(&ali_pmu_driver);
}
subsys_initcall(ali_pmu_init);

static int __init ali_pmu_add(void)
{
	const struct resource pmu = DEFINE_RES_MEM(ALI_PMU_PHYS, ALI_PMU_SIZE);

	ali_add("ali-pmu", -1, &pmu, 1);
	return 0;
}
arch_initcall(ali_pmu_add);
