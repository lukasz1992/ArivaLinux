/*
 * ALi C3503D display output: the HDMI transmitter device (drivers/video/fbdev/ali-hdmi.c) with the board's DDC
 * bus, the output size shared with the layers (ali-gma.c, ali-vpo.c), the layer order (0xB80061E8, the one
 * implementation; its sysfs entry is ali-vpo's layer_order), the sound engine device (sound/mips/ali-snd.c,
 * 0x18002000, INTC bit 5) and the HDMI audio settings it hands to the transmitter.
 *
 *   HDMI transmitter registers 0x1802A000 (chip family 5), interrupt INTC bit 13 (OS IRQ 0x15 in the vendor
 *   firmware: hot plug, CEC).  The DDC is an i2c-gpio bus on the pins the board names (A54: GPIO 1 SCL, 0 SDA,
 *   driven open drain through the direction register like the vendor firmware's i2c_gpio bus 1; requesting the
 *   pins switches them to their GPIO function, which the bootloader leaves off for GPIO 1).
 */
#include <linux/i2c-gpio.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/wait.h>

#include <asm/addrspace.h>

#include "ali.h"

static BLOCKING_NOTIFIER_HEAD(ali_display_chain);
static DEFINE_MUTEX(ali_display_lock);
/* what the display engine shows before ali-hdmi programs a mode (the vendor base set-up: PAL) */
static struct ali_display_output ali_display_out = { 720, 576, true };

static DECLARE_WAIT_QUEUE_HEAD(ali_vsync_wait);
static unsigned int ali_vsyncs;

void ali_display_vsync(void)
{
	WRITE_ONCE(ali_vsyncs, ali_vsyncs + 1);
	wake_up_interruptible(&ali_vsync_wait);
}
EXPORT_SYMBOL_GPL(ali_display_vsync);

int ali_display_wait_vsync(unsigned int timeout_ms)
{
	unsigned int seen = READ_ONCE(ali_vsyncs);
	long ret = wait_event_interruptible_timeout(ali_vsync_wait, READ_ONCE(ali_vsyncs) != seen,
						    msecs_to_jiffies(timeout_ms));

	return ret < 0 ? ret : ret ? 0 : -ETIMEDOUT;
}
EXPORT_SYMBOL_GPL(ali_display_wait_vsync);

void ali_display_get_output(struct ali_display_output *out)
{
	mutex_lock(&ali_display_lock);
	*out = ali_display_out;
	mutex_unlock(&ali_display_lock);
}
EXPORT_SYMBOL_GPL(ali_display_get_output);

void ali_display_set_output(const struct ali_display_output *out)
{
	struct ali_display_output copy;

	mutex_lock(&ali_display_lock);
	ali_display_out = *out;
	copy = *out;
	mutex_unlock(&ali_display_lock);
	blocking_notifier_call_chain(&ali_display_chain, 0, &copy);
}
EXPORT_SYMBOL_GPL(ali_display_set_output);

int ali_display_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&ali_display_chain, nb);
}
EXPORT_SYMBOL_GPL(ali_display_register_notifier);

int ali_display_unregister_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&ali_display_chain, nb);
}
EXPORT_SYMBOL_GPL(ali_display_unregister_notifier);

/*
 * VP+0xE8 (0xB80061E8): every access to the VP block is followed by two dummy reads of 0xB8000000 (as in
 * ali-vpo.c, chips 0x10050/0x10051).
 */
#define ALI_LAYER_ORDER_REG	((void __iomem *)CKSEG1ADDR(0x180061E8UL))
#define ALI_VP_DUMMY_REG	((void __iomem *)CKSEG1ADDR(0x18000000UL))

static u32 ali_order_rd(void)
{
	u32 r = readl(ALI_LAYER_ORDER_REG);

	(void)readl(ALI_VP_DUMMY_REG);
	(void)readl(ALI_VP_DUMMY_REG);
	return r;
}

int ali_display_set_layer_order(u32 order)
{
	unsigned int seen = 0, i;

	if (order & ~ALI_LAYER_ORDER_MASK)
		return -EINVAL;
	for (i = 0; i < 4; i++)
		seen |= 1 << ((order >> (4 * i)) & 3);
	if (seen != 0xF)
		return -EINVAL;
	mutex_lock(&ali_display_lock);
	writel((ali_order_rd() & ~0x3FFF) | order, ALI_LAYER_ORDER_REG);
	(void)readl(ALI_VP_DUMMY_REG);
	(void)readl(ALI_VP_DUMMY_REG);
	mutex_unlock(&ali_display_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(ali_display_set_layer_order);

u32 ali_display_get_layer_order(void)
{
	u32 r;

	mutex_lock(&ali_display_lock);
	r = ali_order_rd() & 0x3FFF;
	mutex_unlock(&ali_display_lock);
	return r;
}
EXPORT_SYMBOL_GPL(ali_display_get_layer_order);

static struct ali_hdmi_audio ali_display_audio = { 48000, false, false };
static void (*ali_audio_hook)(void *priv, const struct ali_hdmi_audio *audio);
static void *ali_audio_priv;

void ali_display_get_audio(struct ali_hdmi_audio *audio)
{
	mutex_lock(&ali_display_lock);
	*audio = ali_display_audio;
	mutex_unlock(&ali_display_lock);
}
EXPORT_SYMBOL_GPL(ali_display_get_audio);

void ali_display_set_audio(const struct ali_hdmi_audio *audio)
{
	void (*hook)(void *priv, const struct ali_hdmi_audio *audio);
	struct ali_hdmi_audio copy;
	void *priv;

	mutex_lock(&ali_display_lock);
	ali_display_audio = *audio;
	copy = *audio;
	hook = ali_audio_hook;
	priv = ali_audio_priv;
	mutex_unlock(&ali_display_lock);
	if (hook)
		hook(priv, &copy);
}
EXPORT_SYMBOL_GPL(ali_display_set_audio);

void ali_display_set_audio_hook(void (*hook)(void *priv, const struct ali_hdmi_audio *audio), void *priv)
{
	mutex_lock(&ali_display_lock);
	ali_audio_hook = hook;
	ali_audio_priv = priv;
	mutex_unlock(&ali_display_lock);
}
EXPORT_SYMBOL_GPL(ali_display_set_audio_hook);

static int __init ali_display_init(void)
{
	const struct ali_hdmi_platform_data *hdmi = ali_board.hdmi;
	const struct resource res[] = {
		DEFINE_RES_MEM(0x1802A000UL, 0x100),
		DEFINE_RES_IRQ(ALI_INTC_IRQ_BASE + 13),		/* INTC bit 13 */
	};
	struct i2c_gpio_platform_data ddc = {
		.udelay = 10,		/* ~50 kHz: below the DDC's 100 kHz with margin for long cables */
		.timeout = HZ / 10,
	};

	const struct resource snd[] = {
		DEFINE_RES_MEM(0x18002000UL, 0x200),
		DEFINE_RES_IRQ(ALI_INTC_IRQ_BASE + 5),		/* INTC bit 5 (OS IRQ 13 in the vendor firmware) */
	};

	const struct resource vpo[] = {
		DEFINE_RES_MEM(0x18006000UL, 0x200),		/* VOU + VP (main picture layer) */
		DEFINE_RES_IRQ(ALI_INTC_IRQ_BASE + 2),		/* INTC bit 2: VOU line meet / vblank */
	};

	if (!hdmi)
		return 0;
	ali_add("ali-vpo", -1, vpo, ARRAY_SIZE(vpo));
	/* the sound engine: its output goes to the HDMI transmitter (and the S/PDIF / DAC pins) */
	ali_add("ali-snd", -1, snd, ARRAY_SIZE(snd));
	/* both lines open drain through the direction register (i2c-gpio's default when not *_is_open_drain) */
	ddc.sda_pin = hdmi->ddc_sda;
	ddc.scl_pin = hdmi->ddc_scl;
	WARN_ON(IS_ERR(platform_device_register_data(NULL, "i2c-gpio", hdmi->ddc_bus, &ddc, sizeof(ddc))));
	WARN_ON(IS_ERR(platform_device_register_resndata(NULL, "ali-hdmi", -1, res, ARRAY_SIZE(res),
							 hdmi, sizeof(*hdmi))));
	return 0;
}
/* after the board's init (setup.c, arch_initcall): the GPIO banks exist by then */
subsys_initcall(ali_display_init);
