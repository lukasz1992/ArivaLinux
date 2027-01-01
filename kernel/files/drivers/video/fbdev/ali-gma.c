/*
 * ALi C3503D GMA (OSD) layers as framebuffers (Ferguson Ariva 54): fb0 = layer 0 ("F", 0xB8006300),
 * fb1 = layer 1 ("S", 0xB8006380; same register layout, 0x80 further on).
 *
 * Each layer shows an ALI_OSD_WIDTH x ALI_OSD_HEIGHT bitmap (1280x720 ARGB8888 by default, 1920x1080 CLUT8
 * with CONFIG_ALI_OSD_1080) through a window of the display output; the display engine scales it (a 1280x720 OSD:
 * 1:1 at 720p, x1.5 at 1080i/1080p; a 1920x1080 OSD: 1:1 at 1080i/1080p, x0.667 at 720p).  The window follows the
 * output size that drivers/video/fbdev/ali-hdmi.c sets (notifier), unless a fixed one was written to the "window"
 * attribute.
 *
 *   layer regs (base 0xB8006300 / 0xB8006380): +00 control (bit 0 on; bit 18 as the vendor driver), +04 head
 *   address (physical), +08 global alpha (bit 16 enables, low byte = value), +50 update lock (bit 0: the head
 *   switch takes effect when it is cleared).
 *   head (in RAM, 0x280 bytes, the firmware's layout):
 *     DW0 flags/format (last block, scale on (bit 2) / edge filter (bit 3), format bits 7..4: 5 ARGB1555,
 *         1 ARGB8888), DW2/DW3 window (x1 << 16 | x0, y1 << 16 | y0, output pixels), DW4 source (h << 16 | w),
 *     DW5 pitch << 16 | 0x0F, DW7 bitmap address, DW9 scale steps (v << 16 | h, 4.12: source / output),
 *     +0x40..+0x23F scaler filter coefficients, +0x240 RGB->YCbCr matrix (13 words, BT.601).
 *     The coefficients and the matrix are the firmware's (ali-gma-coef.h): with them left at zero the
 *     layer stays black.
 *   shared: 0xB80061E8 bits 13..0 layer order (2 bits per layer = depth, higher is on top: MP video 1..0,
 *     GMA S (layer 1) 5..4, GMA F (layer 0) 9..8, AUXP 13..12; default 0x3210 = video, layer 1, layer 0, AUXP
 *     from bottom to top; written only through ali_display_set_layer_order(), arch/mips/ali-c3503d/dev-display.c,
 *     whose sysfs entry is /sys/devices/platform/ali-vpo/layer_order; layer 0's probe sets the default),
 *     0xB80063B8 layer-0 line buffer (0x0002000A for 16-bit formats, firmware value).
 *
 * The bitmap and heads are accessed uncached (kseg1): the engine reads RAM directly.
 * Layer 0 is on after probe.  Layer 1 has no bitmap yet: it stays off, without a framebuffer or attributes.
 * Attributes on the platform device of each layer with a framebuffer (/sys/devices/platform/ali-gma.N/), the same
 * set as the video layer's (ali-vpo):
 *   enable       1 shown / 0 hidden (the same state as /sys/class/graphics/fbN/blank: 0 = unblanked = enable 1)
 *   alpha        0..255 global alpha (255 = opaque)
 *   window       "x y w h" in output pixels, or "auto" (the whole output, follows the output mode); one write
 *                changes the whole window at the next frame
 * ARGB8888 is limited to 1280 pixels per line by the vendor driver (default for the 1280x720 OSD).
 *
 * 8 bpp (CLUT8, default for 1920x1080): the palette is 256 ARGB8888 words in the framebuffer region behind the
 * pages (FBIOPUTCMAP, "transp" is the alpha, 0xFFFF opaque; all entries are transparent after boot).  Two pages fit:
 * yres_virtual is twice the height and FBIOPAN_DISPLAY flips between them at the next frame; FBIO_WAITFORVSYNC waits
 * for it.  ALI_GE_IOCRUN (uapi/linux/ali-ge.h) fills and copies with the 2D engine.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_data/ali-ge.h>
#include <linux/platform_data/ali-video-pool.h>
#include <linux/platform_device.h>
#include <asm/addrspace.h>

#include "ali-gma-coef.h"

#define GMA_WIDTH	ALI_OSD_WIDTH	/* CONFIG_ALI_OSD_720 / _1080 */
#define GMA_HEIGHT	ALI_OSD_HEIGHT

#define GMA_CTRL	0x00
#define GMA_HEAD	0x04
#define GMA_K		0x08
#define GMA_LOCK	0x50
#define GMA_CTRL_ON	0x00040001
#define GMA_CTRL_OFF	0x00040000

#define GMA_PF_MASK	0xF0
#define GMA_PF_ARGB8888	0x10
#define GMA_PF_CLUT8	0xC0
#define GMA_CLUT_UPDATE	0x400		/* load the palette with the head */
#define GMA_PAL_SIZE	(256 * 4)

#define VPOST_BASE	0x18006100UL
#define VPOST_LINEBUF	0x2B8		/* 0xB80063B8 */

#define HEAD_SIZE	0x280
#define HEAD_COPY	0x400		/* second head, same page */

/* ARGB8888 where the vendor driver allows it (up to 1280 pixels per line), else CLUT8 */
static unsigned int bpp = ALI_OSD_WIDTH <= 1280 ? 32 : 8;
module_param(bpp, uint, 0444);
MODULE_PARM_DESC(bpp, "bits per pixel: 8 (CLUT8; default for a 1920-wide OSD), 16 (ARGB1555) or 32 (ARGB8888)");

struct ali_gma {
	struct fb_info *info;
	void __iomem *regs;
	void *bitmap, *head;		/* uncached views */
	phys_addr_t bitmap_phys, head_phys;
	unsigned int cur;		/* head copy in use (0/1) */
	u32 pseudo_palette[16];
	u32 *pal;			/* 8 bpp: the palette, uncached */
	phys_addr_t pal_phys;
	unsigned int pages, yoffset;	/* bitmaps in the region, first line shown */
	int layer;
	unsigned int alpha;		/* 0..255, 255 = opaque */
	bool enabled;			/* layer on (= unblanked) */
	struct mutex lock;		/* window, alpha, enable */
	struct ali_display_output out;
	bool auto_window;
	unsigned int wx, wy, ww, wh;	/* window in output pixels */
	struct notifier_block nb;
};

static unsigned int gma_pitch(void)
{
	return GMA_WIDTH * (bpp / 8);
}

static int ali_gma_setcolreg(unsigned int regno, unsigned int red, unsigned int green,
			     unsigned int blue, unsigned int transp, struct fb_info *info)
{
	struct ali_gma *g = info->par;

	if (bpp == 8) {
		if (regno >= 256)
			return 1;
		g->pal[regno] = (transp >> 8) << 24 | (red >> 8) << 16 | (green >> 8) << 8 | (blue >> 8);
		return 0;
	}
	if (regno >= 16)
		return 1;
	if (bpp == 32)
		((u32 *)info->pseudo_palette)[regno] =
			0xFF000000 | ((red >> 8) << 16) | ((green >> 8) << 8) | (blue >> 8);
	else	/* ARGB1555, alpha bit set = opaque */
		((u32 *)info->pseudo_palette)[regno] =
			0x8000 | ((red >> 11) << 10) | ((green >> 11) << 5) | (blue >> 11);
	return 0;
}

static int ali_gma_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
	struct ali_gma *g = info->par;

	if (var->xres != GMA_WIDTH || var->yres != GMA_HEIGHT || var->bits_per_pixel != bpp)
		return -EINVAL;
	/* one fixed mode: whatever else the caller asked for is replaced by it */
	var->xres_virtual = GMA_WIDTH;
	var->yres_virtual = GMA_HEIGHT * g->pages;
	var->xoffset = 0;
	if (var->yoffset > GMA_HEIGHT * (g->pages - 1))
		var->yoffset = 0;
	var->red = info->var.red;
	var->green = info->var.green;
	var->blue = info->var.blue;
	var->transp = info->var.transp;
	return 0;
}

/* g->lock held (or probe) */
static void ali_gma_set_enable(struct ali_gma *g, bool on)
{
	g->enabled = on;
	writel(on ? GMA_CTRL_ON : GMA_CTRL_OFF, g->regs + GMA_CTRL);
}

static int ali_gma_blank(int blank, struct fb_info *info)
{
	struct ali_gma *g = info->par;

	mutex_lock(&g->lock);
	ali_gma_set_enable(g, blank == FB_BLANK_UNBLANK);
	mutex_unlock(&g->lock);
	return 0;
}

/* Builds the head for the current window into the unused copy and switches the layer to it. */
static void ali_gma_update(struct ali_gma *g)
{
	unsigned int off = g->cur ? 0 : HEAD_COPY;
	u32 *h = g->head + off;
	unsigned int hstep = (GMA_WIDTH << 12) / g->ww, vstep = (GMA_HEIGHT << 12) / g->wh;
	const u32 (*coef)[2];
	u32 dw0;
	unsigned int i;

	if (g->ww == GMA_WIDTH && g->wh == GMA_HEIGHT) {
		dw0 = 0xAA200B51;		/* 1:1 (the firmware at 720p) */
		coef = ali_gma_coef_smooth;
	} else if (g->ww > GMA_WIDTH || g->wh > GMA_HEIGHT) {
		dw0 = 0xAA200B5D;		/* scaled up, edge filter on (the firmware at 1080) */
		coef = ali_gma_coef_up;
	} else {
		dw0 = 0xAA200B55;		/* scaled down (the firmware at 576) */
		coef = ali_gma_coef_smooth;
	}
	if (bpp == 32)
		dw0 = (dw0 & ~GMA_PF_MASK) | GMA_PF_ARGB8888;
	else if (bpp == 8)
		dw0 = (dw0 & ~GMA_PF_MASK) | GMA_PF_CLUT8 | GMA_CLUT_UPDATE;
	h[0] = dw0;
	h[1] = bpp == 8 ? g->pal_phys : 0;
	h[2] = ((g->wx + g->ww - 1) << 16) | g->wx;
	h[3] = ((g->wy + g->wh - 1) << 16) | g->wy;
	h[4] = (GMA_HEIGHT << 16) | GMA_WIDTH;
	h[5] = (gma_pitch() << 16) | 0x0F;
	h[6] = 0;
	h[7] = g->bitmap_phys + g->yoffset * gma_pitch();
	h[8] = 0;
	h[9] = (dw0 & 0x04) ? (vstep << 16) | hstep : 0;
	for (i = 0; i < ARRAY_SIZE(ali_gma_coef_smooth); i++) {
		h[0x40 / 4 + 4 * i] = coef[i][0];
		h[0x40 / 4 + 4 * i + 1] = coef[i][1];
		h[0x40 / 4 + 4 * i + 2] = 0;
		h[0x40 / 4 + 4 * i + 3] = 0;
	}
	for (i = 0; i < ARRAY_SIZE(ali_gma_csc); i++)
		h[0x240 / 4 + i] = ali_gma_csc[i];
	wmb();
	/* as the vendor driver: lock, new head address, unlock (the switch happens at the next frame) */
	writel(readl(g->regs + GMA_LOCK) | 1, g->regs + GMA_LOCK);
	writel(g->head_phys + off, g->regs + GMA_HEAD);
	writel(readl(g->regs + GMA_LOCK) & ~1, g->regs + GMA_LOCK);
	g->cur ^= 1;
	/* every time, not only when it changes: on the box the register was found cleared after the boot (the output
	 * being set up after this driver), and the layer stayed off with "enable" still 1 */
	ali_gma_set_enable(g, g->enabled);
}

static void ali_gma_auto_window(struct ali_gma *g)
{
	g->wx = g->wy = 0;
	g->ww = g->out.width;
	g->wh = g->out.height;
}

static int ali_gma_output_changed(struct notifier_block *nb, unsigned long action, void *data)
{
	struct ali_gma *g = container_of(nb, struct ali_gma, nb);

	mutex_lock(&g->lock);
	g->out = *(struct ali_display_output *)data;
	if (g->auto_window || g->wx + g->ww > g->out.width || g->wy + g->wh > g->out.height)
		ali_gma_auto_window(g);		/* (a fixed window that no longer fits falls back too) */
	ali_gma_update(g);
	mutex_unlock(&g->lock);
	return NOTIFY_OK;
}

static void ali_gma_set_alpha(struct ali_gma *g, unsigned int alpha)
{
	g->alpha = alpha;
	writel(alpha == 255 ? 0xFF : (0x10000 | alpha), g->regs + GMA_K);
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ali_gma *g = dev_get_drvdata(dev);

	return sprintf(buf, "%d\n", g->enabled);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct ali_gma *g = dev_get_drvdata(dev);
	unsigned int v;

	if (kstrtouint(buf, 0, &v) || v > 1)
		return -EINVAL;
	mutex_lock(&g->lock);
	ali_gma_set_enable(g, v);
	mutex_unlock(&g->lock);
	return count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t alpha_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ali_gma *g = dev_get_drvdata(dev);

	return sprintf(buf, "%u\n", g->alpha);
}

static ssize_t alpha_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct ali_gma *g = dev_get_drvdata(dev);
	unsigned int v;

	if (kstrtouint(buf, 0, &v) || v > 255)
		return -EINVAL;
	mutex_lock(&g->lock);
	ali_gma_set_alpha(g, v);
	mutex_unlock(&g->lock);
	return count;
}
static DEVICE_ATTR_RW(alpha);

static ssize_t window_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ali_gma *g = dev_get_drvdata(dev);

	return sprintf(buf, "%u %u %u %u%s\n", g->wx, g->wy, g->ww, g->wh, g->auto_window ? " (auto)" : "");
}

static ssize_t window_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct ali_gma *g = dev_get_drvdata(dev);
	unsigned int x, y, w, h;

	mutex_lock(&g->lock);
	if (sysfs_streq(buf, "auto")) {
		g->auto_window = true;
		ali_gma_auto_window(g);
	} else if (sscanf(buf, "%u %u %u %u", &x, &y, &w, &h) == 4 && w >= 16 && h >= 16 &&
		   x < g->out.width && w <= g->out.width - x && y < g->out.height && h <= g->out.height - y &&
		   (GMA_WIDTH << 12) / w <= 0xFFFF && (GMA_HEIGHT << 12) / h <= 0xFFFF) {
		g->auto_window = false;
		g->wx = x;
		g->wy = y;
		g->ww = w;
		g->wh = h;
	} else {
		mutex_unlock(&g->lock);
		return -EINVAL;
	}
	ali_gma_update(g);
	mutex_unlock(&g->lock);
	return count;
}
static DEVICE_ATTR_RW(window);

static struct attribute *ali_gma_attrs[] = {
	&dev_attr_enable.attr, &dev_attr_alpha.attr, &dev_attr_window.attr, NULL,
};
static const struct attribute_group ali_gma_group = { .attrs = ali_gma_attrs };

static int ali_gma_pan_display(struct fb_var_screeninfo *var, struct fb_info *info)
{
	struct ali_gma *g = info->par;

	if (var->xoffset || var->yoffset > GMA_HEIGHT * (g->pages - 1))
		return -EINVAL;
	mutex_lock(&g->lock);
	g->yoffset = var->yoffset;
	ali_gma_update(g);
	mutex_unlock(&g->lock);
	return 0;
}

static int ali_gma_ioctl(struct fb_info *info, unsigned int cmd, unsigned long arg)
{
	struct ali_gma *g = info->par;
	struct ali_ge_dst dst = { g->bitmap_phys, GMA_WIDTH, GMA_HEIGHT * g->pages };

	switch (cmd) {
	case FBIO_WAITFORVSYNC:
		return ali_display_wait_vsync(100);
	case ALI_GE_IOCRUN:
		if (bpp != 8)
			return -EINVAL;
		return ali_ge_run(&dst, (const void __user *)arg);
	}
	return -ENOTTY;
}

static struct fb_ops ali_gma_ops = {
	.owner		= THIS_MODULE,
	.fb_blank	= ali_gma_blank,
	.fb_check_var	= ali_gma_check_var,
	.fb_setcolreg	= ali_gma_setcolreg,
	.fb_pan_display	= ali_gma_pan_display,
	.fb_ioctl	= ali_gma_ioctl,
	.fb_fillrect	= cfb_fillrect,
	.fb_copyarea	= cfb_copyarea,
	.fb_imageblit	= cfb_imageblit,
};

static int ali_gma_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	unsigned int size = gma_pitch() * GMA_HEIGHT;
	struct fb_info *info;
	struct ali_gma *g;
	unsigned int layer = pdev->id > 0 ? pdev->id : 0;
	void __iomem *regs, *vpost;
	void *bitmap, *head;
	int ret = -ENOMEM;

	if (bpp != 8 && bpp != 16 && bpp != 32) {
		dev_err(&pdev->dev, "bpp must be 8, 16 or 32\n");
		return -EINVAL;
	}
	if (size + (bpp == 8 ? GMA_PAL_SIZE : 0) > ALI_FB_SIZE) {	/* the palette lies after the picture */
		dev_err(&pdev->dev, "%ux%u at %u bpp does not fit the %lu KiB OSD region (CONFIG_ALI_OSD_*)\n",
			GMA_WIDTH, GMA_HEIGHT, bpp, ALI_FB_SIZE >> 10);
		return -EINVAL;
	}
	regs = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(regs))
		return PTR_ERR(regs);
	/* line buffer: shared by both layers, not requested */
	vpost = devm_ioremap(&pdev->dev, VPOST_BASE, 0x300);
	if (!vpost)
		return -ENOMEM;

	/* layer 1 stays 0x0: no bitmap, no framebuffer, no sysfs node */
	if (layer) {
		dev_info(&pdev->dev, "layer 1: 0x0 (no framebuffer)\n");
		return 0;
	}

	info = framebuffer_alloc(sizeof(*g), &pdev->dev);
	if (!info)
		return -ENOMEM;
	g = info->par;
	g->info = info;
	g->regs = regs;
	g->layer = layer;
	g->alpha = 255;
	g->pages = bpp == 8 && 2 * size + GMA_PAL_SIZE <= ALI_FB_SIZE ? 2 : 1;
	g->auto_window = true;
	mutex_init(&g->lock);

	bitmap = (void *)KSEG1ADDR(ALI_VIDEO_POOL_PHYS + ALI_FB_OFF);
	head = (void *)KSEG1ADDR(ALI_VIDEO_POOL_PHYS + ALI_FB_HEAD_OFF);
	/*
	 * Everything here goes through the uncached KSEG1 views, the zeroing included.  The write-back-invalidate is
	 * only a precaution for lines of the region still in the D-cache from an earlier cached access (a hit cache
	 * operation matches the physical address): it comes first, so such a line can neither overwrite the zeros
	 * nor be evicted over what is written later.
	 */
	dma_cache_wback_inv((unsigned long)bitmap, ALI_FB_SIZE);
	dma_cache_wback_inv((unsigned long)head, ALI_FB_HEAD_SIZE);
	memset(bitmap, 0, ALI_FB_SIZE);		/* (with the palette: all transparent) */
	memset(head, 0, ALI_FB_HEAD_SIZE);
	g->bitmap_phys = ali_pool_phys(ALI_FB_OFF);
	g->head_phys = ali_pool_phys(ALI_FB_HEAD_OFF);
	if (bpp == 8) {
		g->pal_phys = g->bitmap_phys + g->pages * size;
		g->pal = (void *)KSEG1ADDR(g->pal_phys);
	}
	g->bitmap = (void *)KSEG1ADDR(g->bitmap_phys);		/* uncached views */
	g->head = (void *)KSEG1ADDR(g->head_phys);

	info->fbops = &ali_gma_ops;
	info->flags = FBINFO_DEFAULT;
	info->screen_base = (char __iomem *)g->bitmap;
	info->screen_size = g->pages * size;
	info->pseudo_palette = g->pseudo_palette;
	snprintf(info->fix.id, sizeof(info->fix.id), "ali-gma%d", g->layer);
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = bpp == 8 ? FB_VISUAL_PSEUDOCOLOR : FB_VISUAL_TRUECOLOR;
	info->fix.ypanstep = g->pages > 1;
	info->fix.smem_start = g->bitmap_phys;
	info->fix.smem_len = g->pages * size;
	info->fix.line_length = gma_pitch();
	info->var.xres = info->var.xres_virtual = GMA_WIDTH;
	info->var.yres = GMA_HEIGHT;
	info->var.yres_virtual = GMA_HEIGHT * g->pages;
	info->var.bits_per_pixel = bpp;
	if (bpp == 32) {
		info->var.red = (struct fb_bitfield){ 16, 8, 0 };
		info->var.green = (struct fb_bitfield){ 8, 8, 0 };
		info->var.blue = (struct fb_bitfield){ 0, 8, 0 };
		info->var.transp = (struct fb_bitfield){ 24, 8, 0 };
	} else if (bpp == 8) {
		info->var.red.length = info->var.green.length = info->var.blue.length = 8;
		info->var.transp.length = 8;
	} else {
		info->var.red = (struct fb_bitfield){ 10, 5, 0 };
		info->var.green = (struct fb_bitfield){ 5, 5, 0 };
		info->var.blue = (struct fb_bitfield){ 0, 5, 0 };
		info->var.transp = (struct fb_bitfield){ 15, 1, 0 };
	}
	info->var.activate = FB_ACTIVATE_NOW;

	platform_set_drvdata(pdev, g);
	/*
	 * The notifier first, then the output read and the head built under the lock: a mode change in between is
	 * either seen by the read or delivered to the notifier after it, never lost.  (Not registered under g->lock:
	 * the chain is called with its rwsem held and the callback takes g->lock.)
	 */
	g->nb.notifier_call = ali_gma_output_changed;
	ali_display_register_notifier(&g->nb);
	mutex_lock(&g->lock);
	ali_display_get_output(&g->out);
	ali_gma_auto_window(g);
	ali_gma_update(g);
	mutex_unlock(&g->lock);
	ret = register_framebuffer(info);
	if (ret)
		goto unreg;

	ali_gma_set_alpha(g, 255);
	if (g->layer == 0) {
		ali_display_set_layer_order(ALI_LAYER_ORDER_DEFAULT);
		if (bpp != 32)
			writel(0x0002000A, vpost + VPOST_LINEBUF);
	}
	/* layer 0 shows at once (as the vendor firmware does); layer 1 stays off until unblanked */
	ali_gma_set_enable(g, !g->layer);
	if (sysfs_create_group(&pdev->dev.kobj, &ali_gma_group))
		dev_warn(&pdev->dev, "cannot create the attributes\n");
	dev_info(&pdev->dev, "layer %d: %dx%d %s -> %ux%u window, bitmap %pa, %s\n",
		 g->layer, GMA_WIDTH, GMA_HEIGHT, bpp == 32 ? "ARGB8888" : bpp == 8 ? "CLUT8" : "ARGB1555", g->ww, g->wh,
		 &g->bitmap_phys, g->layer ? "off (unblank fb to show)" : "on");
	return 0;
unreg:
	ali_display_unregister_notifier(&g->nb);
	framebuffer_release(info);
	return ret;
}

static int ali_gma_remove(struct platform_device *pdev)
{
	struct ali_gma *g = platform_get_drvdata(pdev);

	if (!g)
		return 0;		/* layer 1: no framebuffer was made */
	ali_display_unregister_notifier(&g->nb);
	sysfs_remove_group(&pdev->dev.kobj, &ali_gma_group);
	writel(GMA_CTRL_OFF, g->regs + GMA_CTRL);
	unregister_framebuffer(g->info);
	framebuffer_release(g->info);
	return 0;
}

static struct platform_driver ali_gma_driver = {
	.probe	= ali_gma_probe,
	.remove	= ali_gma_remove,
	.driver	= { .name = "ali-gma" },
};
module_platform_driver(ali_gma_driver);

MODULE_DESCRIPTION("ALi C3503D GMA layers 0 and 1 framebuffers");
MODULE_ALIAS("platform:ali-gma");
MODULE_LICENSE("GPL");
