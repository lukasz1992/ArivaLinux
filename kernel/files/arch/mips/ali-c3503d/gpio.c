/*
 * ALi C3503D GPIO controller (Ferguson Ariva 54 and clones).
 *
 * Five banks of 32 pins, each with three 32-bit registers (the pin
 * numbering is the vendor's "GPIO N", bank = N/32, bit = N%32):
 *
 *   DO   data-out   0xB8000054 / 0xB80000D4 / 0xB80000F4 /
 *                   0xB8000354 / 0xB8000454
 *   DI   data-in    DO - 4
 *   DIR  direction  DO + 4   (bit set = output)
 *   EN   GPIO function enable  0xB8000430 + 4 * bank   (bit set = the pin is a
 *        GPIO, else its other function; vendor reference gpio_enable_pin)
 *
 * Plain memory-mapped banks: the generic basic-mmio helper does the work.
 * An output reads back from DO (DI is only trusted for inputs); DIR is
 * shadowed: it is left as the bootloader set it (outputs that power or reset
 * the tuner/LNB/USB must not float when Linux starts) and read into the shadow.
 * A pin is switched to its GPIO function when it is requested: the bootloader
 * enables only the pins it uses (A54: 0, 23, 24), not e.g. GPIO 1, the HDMI
 * DDC clock, which the vendor firmware enables itself before reading the EDID.
 */
#include <linux/basic_mmio_gpio.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#define ALI_GPIO_BASE	0xB8000000UL
#define ALI_GPIO_BANKS	5
#define ALI_GPIO_EN	0x430		/* + 4 * bank */

static const u16 ali_gpio_do[ALI_GPIO_BANKS] = {
	0x054, 0x0D4, 0x0F4, 0x354, 0x454,
};

static struct bgpio_chip ali_gpio[ALI_GPIO_BANKS];
static DEFINE_SPINLOCK(ali_gpio_en_lock);

static int ali_gpio_request(struct gpio_chip *gc, unsigned int offset)
{
	struct bgpio_chip *bgc = container_of(gc, struct bgpio_chip, gc);
	void __iomem *en = (void __iomem *)(ALI_GPIO_BASE + ALI_GPIO_EN + 4 * (bgc - ali_gpio));
	unsigned long flags;

	if (offset >= gc->ngpio)
		return -EINVAL;
	spin_lock_irqsave(&ali_gpio_en_lock, flags);
	writel(readl(en) | BIT(offset), en);
	spin_unlock_irqrestore(&ali_gpio_en_lock, flags);
	return 0;
}

static int __init ali_gpio_init(void)
{
	struct platform_device *pdev;
	int i, ret;

	pdev = platform_device_register_simple("ali-gpio", -1, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);

	for (i = 0; i < ALI_GPIO_BANKS; i++) {
		void __iomem *dout = (void __iomem *)(ALI_GPIO_BASE + ali_gpio_do[i]);

		ret = bgpio_init(&ali_gpio[i], &pdev->dev, 4, dout - 4, dout, NULL,
				 dout + 4, NULL,
				 BGPIOF_READ_OUTPUT_REG_SET);
		if (ret)
			return ret;
		ali_gpio[i].gc.base = 32 * i;
		ali_gpio[i].gc.request = ali_gpio_request;
		ret = gpiochip_add(&ali_gpio[i].gc);
		if (ret)
			return ret;
	}
	return 0;
}
postcore_initcall(ali_gpio_init);
