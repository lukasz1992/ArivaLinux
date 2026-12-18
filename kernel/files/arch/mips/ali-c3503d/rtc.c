/*
 * ALi C3503D real-time clock, Ferguson Ariva 54.
 *
 * Software-counted variant.  The block at 0xB8018A00 (kseg1; 0x60 bytes) is
 * used as follows (layout from the firmware and the vendor's reference RTC code):
 *
 *   +00  write: load the time word (bit 31 set, fields packed below);
 *        read: the last word loaded (0xFFFFFFFF: never loaded).  The
 *        hardware keeps it; it does not run.
 *   +04  hardware calendar: stopped, not used here.
 *   +08  byte 0: control, 0x14 = run.  Bits 25..16: 1 kHz counter (ms).
 *   +0C  32-bit counter of seconds since the block was reset, +1/s while
 *        control 0x14 is set in +08 and +18.
 *   +18  byte 0: control of the second group (set together with +08).
 *   SYS 0xB8000080 bit 22: pulse (set, short delay, clear) resets the block:
 *        +00 -> FFFFFFFF, +0C and the control bytes -> 0.
 *
 * Time = (time word in +00, decoded) + (seconds in +0C).  Variant chosen:
 * set_time() resets the block with the SYS pulse, loads the new time word
 * into +00 (value of the time at the moment of the load, +0C = 0 then) and
 * starts the counters.  Only one value has to survive: the time word.  The
 * second value (the seconds counter) starts from zero at every set_time, so
 * the pair stays consistent.  Setting +10/+14/+44/+54 as a second store was
 * not tried on the board, so it is not used.
 *
 * Behaviour across a restart: not verified on the board yet.  If the block
 * keeps its state (+00 loaded), probe() does not pulse SYS; it only sets
 * the control bytes and the clock continues from the stored word.  If +00
 * is FFFFFFFF (never loaded), probe() pulses SYS (nothing is lost) and
 * HCTOSYS gets the default time of ALI_RTC_DEFAULT.
 *
 * Year: the hardware keeps only the year's two low bits.  The driver keeps
 * the full year of the last load in year_base.  A read takes the first year
 * >= year_base whose two low bits match the word.  After a restart year_base
 * is ALI_RTC_BASE_YEAR, so the decoding is right for loads made in
 * ALI_RTC_BASE_YEAR .. ALI_RTC_BASE_YEAR+3 only; set_time refuses earlier
 * years.  Bump ALI_RTC_BASE_YEAR on release.
 *
 * Weekday: written into the word (firmware layout) but not used on read; the
 * weekday of the result is computed from the date.
 *
 * The alarm registers exist (interrupt 30) but are not wired here yet.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_data/ali-sys.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>

#include "ali.h"

#define ALI_RTC_BASE_YEAR	2026	/* earliest year assumed at power-up; bump on release */
#define ALI_RTC_DEFAULT		1767225600	/* 2026-01-01 00:00:00 UTC */

#define ALI_RTC_RES_START	0x18018A00UL
#define ALI_RTC_RES_SIZE	0x60
#define ALI_SYS_RST_ADDR	0x18000080UL	/* SYS: reset pulses */
#define ALI_SYS_RST		0x080		/* its offset in the SYS block */
#define ALI_SYS_RST_RTC		(1u << 22)

#define ALI_RTC_TIME		0x00
#define ALI_RTC_CTRL0		0x08
#define ALI_RTC_SECS		0x0C
#define ALI_RTC_CTRL1		0x18
#define ALI_RTC_CTRL_RUN	0x14
#define ALI_RTC_UNLOADED	0xFFFFFFFFu

struct ali_rtc {
	void __iomem *regs;
	void __iomem *sys;		/* SYS reset word: only read here (the pulse delay) */
	struct rtc_device *rtc;
	int year_base;
	spinlock_t lock;
};

/* Time word for tm (bit 31 is added by the caller). */
static u32 ali_rtc_pack(const struct rtc_time *tm)
{
	return ((u32)(tm->tm_year + 1900) & 3) << 29 |
	       ((u32)(tm->tm_mon + 1) << 25) |
	       ((u32)tm->tm_mday << 20) |
	       ((u32)(tm->tm_wday ? tm->tm_wday : 7) << 17) |
	       ((u32)tm->tm_hour << 12) |
	       ((u32)tm->tm_min << 6) |
	       (u32)tm->tm_sec;
}

/*
 * Time from a stored word w (taken as the time of the load) and the seconds
 * counter cnt (seconds since that load).  base is the year the word belongs
 * to: the first year >= base whose two low bits are w's.  Returns the year
 * chosen (so the caller can keep it), or a negative error.
 */
static int ali_rtc_compose(u32 w, u32 cnt, int base, struct rtc_time *out)
{
	struct rtc_time t = { 0 };
	int year, yy = (w >> 29) & 3;
	u64 secs;

	if (w == ALI_RTC_UNLOADED)
		return -EINVAL;

	year = base + ((yy - base) % 4 + 4) % 4;

	t.tm_year = year - 1900;
	t.tm_mon = ((w >> 25) & 0xF) - 1;
	t.tm_mday = (w >> 20) & 0x1F;
	t.tm_hour = (w >> 12) & 0x1F;
	t.tm_min = (w >> 6) & 0x3F;
	t.tm_sec = w & 0x3F;
	if (rtc_valid_tm(&t))
		return -EINVAL;

	/* 64-bit add: the 32-bit counter cannot wrap inside the sum */
	secs = rtc_tm_to_time64(&t) + (u64)cnt;
	rtc_time64_to_tm(secs, out);
	return year;
}

static bool ali_rtc_running(struct ali_rtc *rtc)
{
	return (readb(rtc->regs + ALI_RTC_CTRL0) & ALI_RTC_CTRL_RUN) == ALI_RTC_CTRL_RUN &&
	       readl(rtc->regs + ALI_RTC_SECS) != 0;
}

static void ali_rtc_start(struct ali_rtc *rtc)
{
	writeb(ALI_RTC_CTRL_RUN, rtc->regs + ALI_RTC_CTRL0);
	writeb(ALI_RTC_CTRL_RUN, rtc->regs + ALI_RTC_CTRL1);
}

/*
 * SYS bit 22 pulse: resets the block (+00 and +0C cleared).  Caller holds the lock.  The register is shared with
 * other drivers' reset bits: the set and the clear each go through ali_sys_modify().
 */
static void ali_rtc_reset(struct ali_rtc *rtc)
{
	int i;

	ali_sys_modify(ALI_SYS_RST, 32, 0, ALI_SYS_RST_RTC);
	for (i = 0; i < 2000; i++)		/* short delay: bus reads, as the firmware does */
		(void)readl(rtc->sys);
	ali_sys_modify(ALI_SYS_RST, 32, ALI_SYS_RST_RTC, 0);
}

static int ali_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct ali_rtc *rtc = dev_get_drvdata(dev);
	unsigned long flags;
	u32 w, cnt;
	int year;

	spin_lock_irqsave(&rtc->lock, flags);
	w = readl(rtc->regs + ALI_RTC_TIME);
	cnt = readl(rtc->regs + ALI_RTC_SECS);
	year = ali_rtc_compose(w, cnt, rtc->year_base, tm);
	if (year >= 0)
		rtc->year_base = year;		/* the year of the load: stable for this word */
	spin_unlock_irqrestore(&rtc->lock, flags);

	return year < 0 ? year : 0;
}

static int ali_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct ali_rtc *rtc = dev_get_drvdata(dev);
	struct rtc_time t;
	unsigned long flags;
	int year = tm->tm_year + 1900;

	if (year < ALI_RTC_BASE_YEAR)		/* the decoder cannot place earlier loads */
		return -EINVAL;
	if (rtc_valid_tm(tm))
		return -EINVAL;

	/* weekday for the word, from the date */
	rtc_time64_to_tm(rtc_tm_to_time64(tm), &t);

	spin_lock_irqsave(&rtc->lock, flags);
	ali_rtc_reset(rtc);			/* +0C -> 0: the counter now counts from this load */
	writel(0x80000000u | ali_rtc_pack(&t), rtc->regs + ALI_RTC_TIME);
	rtc->year_base = year;
	ali_rtc_start(rtc);
	spin_unlock_irqrestore(&rtc->lock, flags);
	return 0;
}

static const struct rtc_class_ops ali_rtc_ops = {
	.read_time = ali_rtc_read_time,
	.set_time = ali_rtc_set_time,
};

static int ali_rtc_probe(struct platform_device *pdev)
{
	struct ali_rtc *rtc;
	struct resource *res;
	struct rtc_time tm;
	int ret;

	rtc = devm_kzalloc(&pdev->dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;
	spin_lock_init(&rtc->lock);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	rtc->regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(rtc->regs))
		return PTR_ERR(rtc->regs);
	rtc->sys = devm_ioremap(&pdev->dev, ALI_SYS_RST_ADDR, 4);
	if (!rtc->sys)
		return -ENOMEM;

	platform_set_drvdata(pdev, rtc);

	/*
	 * Pulse SYS only when nothing is loaded: a block that holds a time
	 * (+00 loaded, e.g. after a driver reload) keeps it.
	 */
	rtc->year_base = ALI_RTC_BASE_YEAR;
	if (readl(rtc->regs + ALI_RTC_TIME) == ALI_RTC_UNLOADED && !ali_rtc_running(rtc)) {
		unsigned long flags;

		spin_lock_irqsave(&rtc->lock, flags);
		ali_rtc_reset(rtc);
		spin_unlock_irqrestore(&rtc->lock, flags);
	}
	ali_rtc_start(rtc);

	if (ali_rtc_read_time(&pdev->dev, &tm)) {
		/* never loaded: start at a sane time so HCTOSYS gets a valid date */
		rtc_time64_to_tm(ALI_RTC_DEFAULT, &tm);
		ret = ali_rtc_set_time(&pdev->dev, &tm);
		if (ret)
			return ret;
	}

	rtc->rtc = devm_rtc_device_register(&pdev->dev, "ali-rtc",
					    &ali_rtc_ops, THIS_MODULE);
	if (IS_ERR(rtc->rtc)) {
		ret = PTR_ERR(rtc->rtc);
		dev_err(&pdev->dev, "failed to register rtc: %d\n", ret);
		return ret;
	}

	dev_info(&pdev->dev, "rtc at %pR, year base %d\n", res, rtc->year_base);
	return 0;
}

static struct platform_driver ali_rtc_driver = {
	.probe = ali_rtc_probe,
	.driver = {
		.name = "ali-rtc",
		.owner = THIS_MODULE,
	},
};

static int __init ali_rtc_init(void)
{
	return platform_driver_register(&ali_rtc_driver);
}
/* not subsys_initcall: the RTC class itself is one (linked later), and a device registered before it ends up outside the class, invisible to HCTOSYS */
device_initcall(ali_rtc_init);

static int __init ali_rtc_add(void)
{
	const struct resource rtc = DEFINE_RES_MEM(ALI_RTC_RES_START, ALI_RTC_RES_SIZE);

	ali_add("ali-rtc", -1, &rtc, 1);
	return 0;
}
arch_initcall(ali_rtc_add);
