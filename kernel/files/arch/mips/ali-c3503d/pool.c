/*
 * ALi C3503D: who uses the video engine's part of the video pool (see linux/platform_data/ali-video-pool.h).
 *
 * The memory in use is one range from ALI_VE_DMA_START up to taken_end: first the regions every stream needs, then
 * the frame stores.  The rest, up to ALI_VE_DMA_END, holds the block cache (blkcache.c).
 *
 * /sys/kernel/ali_pool/usage: the range in use, the free one (physical addresses) and the frame stores.
 * /sys/kernel/ali_pool/cache: the block cache's counters; write 0: emptied and off, 1: on.
 */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include <linux/platform_data/ali-av.h>
#include <linux/platform_data/ali-blkcache.h>
#include <linux/platform_data/ali-video-pool.h>

DEFINE_MUTEX(ali_pool_mutex);
EXPORT_SYMBOL_GPL(ali_pool_mutex);
struct ali_pool_frames ali_pool_frames;
EXPORT_SYMBOL_GPL(ali_pool_frames);

static unsigned long users;			/* bit = enum ali_pool_user */
static unsigned long taken_end = ALI_VE_DMA_START;

static bool cache_on;				/* set by the init below, once the drivers have reset their engines */

/* between the memory in use and the cache: an engine that runs a little past its buffer hits nothing */
#define CACHE_GUARD	0x10000UL

/* mutex held */
static void cache_update(void)
{
	ali_blkcache_resize(!cache_on ? ALI_VE_DMA_END : users ? taken_end + CACHE_GUARD : ALI_VE_DMA_START);
}

/* mutex held.  Memory that comes into use goes to bus masters: no line of it may stay in the CPU cache, a dirty one
 * would be written back over a picture later (the whole D-cache is flushed at once for a range this large). */
static void set_taken_end(unsigned long end)
{
	unsigned long old = taken_end;

	taken_end = end;
	cache_update();
	if (end > old) {
		ali_blkcache_clear(old, end);
		dma_cache_wback_inv((unsigned long)ali_pool_virt(old), end - old);
	}
}

/* true: the user did not hold the memory before */
bool ali_pool_get(enum ali_pool_user who)
{
	bool taken;

	mutex_lock(&ali_pool_mutex);
	taken = !__test_and_set_bit(who, &users);
	if (taken_end == ALI_VE_DMA_START)
		set_taken_end(ALI_FRAMES_OFF);
	mutex_unlock(&ali_pool_mutex);
	return taken;
}
EXPORT_SYMBOL_GPL(ali_pool_get);

void ali_pool_put(enum ali_pool_user who)
{
	mutex_lock(&ali_pool_mutex);
	if (__test_and_clear_bit(who, &users) && !users) {
		memset(&ali_pool_frames, 0, sizeof(ali_pool_frames));
		set_taken_end(ALI_VE_DMA_START);
	}
	mutex_unlock(&ali_pool_mutex);
}
EXPORT_SYMBOL_GPL(ali_pool_put);

int ali_pool_layout(bool h264, unsigned int width, unsigned int height, unsigned int count,
		    struct ali_pool_frames *f)
{
	unsigned int w, rows;

	if (!width || !height || width > 4096 || height > 4096 || !count)
		return -EINVAL;
	/* tiles of 512 B: H.264 16 px x 32 lines, MPEG-2 32 px x 16 lines.  Rows of 32 lines hold both (an interlaced
	 * MPEG-2 frame is a multiple of 32 lines anyway); the chroma has half of them, rounded up. */
	w = ALIGN(width, h264 ? 16 : 32);
	rows = DIV_ROUND_UP(height, 32);
	f->luma = w * rows * 32;
	f->size = f->luma + w * DIV_ROUND_UP(rows, 2) * 32;
	if (f->size > ALI_FRAME_SIZE)
		return -EINVAL;
	f->stride = ALI_SZ8K(f->size);
	f->count = min3(count, (unsigned int)ALI_NFRAMES, (unsigned int)(ALI_FRAMES_SIZE / f->stride));
	return 0;
}
EXPORT_SYMBOL_GPL(ali_pool_layout);

int ali_pool_set_frames(const struct ali_pool_frames *f)
{
	int ret = 0;
	u32 busy;

	mutex_lock(&ali_pool_mutex);
	busy = ali_vpo_busy_slots();
	if (WARN_ON(!test_bit(ALI_POOL_VE, &users))) {
		ret = -EINVAL;
	} else if (busy && (f->stride != ali_pool_frames.stride || f->luma != ali_pool_frames.luma ||
			    busy >> f->count)) {
		ret = -EBUSY;
	} else {
		ali_pool_frames = *f;
		set_taken_end(ALI_FRAMES_OFF + f->count * f->stride);
	}
	mutex_unlock(&ali_pool_mutex);
	return ret;
}
EXPORT_SYMBOL_GPL(ali_pool_set_frames);

static ssize_t usage_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	ssize_t n;

	mutex_lock(&ali_pool_mutex);
	n = scnprintf(buf, PAGE_SIZE, "used 0x%08lx %lu\nfree 0x%08lx %lu\nframes %u stride %u luma %u\nusers%s%s\n",
		      ali_pool_phys(ALI_VE_DMA_START), taken_end - ALI_VE_DMA_START,
		      ali_pool_phys(taken_end), ALI_VE_DMA_END - taken_end,
		      ali_pool_frames.count, ali_pool_frames.stride, ali_pool_frames.luma,
		      test_bit(ALI_POOL_VE, &users) ? " decoder" : "", test_bit(ALI_POOL_VPO, &users) ? " display" : "");
	mutex_unlock(&ali_pool_mutex);
	return n;
}

static struct kobj_attribute usage_attr = __ATTR_RO(usage);

static ssize_t cache_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return ali_blkcache_stats(buf, PAGE_SIZE);
}

static ssize_t cache_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	bool on;

	if (strtobool(buf, &on))
		return -EINVAL;
	mutex_lock(&ali_pool_mutex);
	cache_on = on;
	cache_update();
	mutex_unlock(&ali_pool_mutex);
	return n;
}

static struct kobj_attribute cache_attr = __ATTR_RW(cache);

static int __init ali_pool_init(void)
{
	struct kobject *k = kobject_create_and_add("ali_pool", kernel_kobj);

	if (!k || sysfs_create_file(k, &usage_attr.attr) || sysfs_create_file(k, &cache_attr.attr))
		pr_warn("ali_pool: no sysfs\n");
	mutex_lock(&ali_pool_mutex);
	cache_on = true;
	cache_update();
	mutex_unlock(&ali_pool_mutex);
	return 0;
}
late_initcall(ali_pool_init);
