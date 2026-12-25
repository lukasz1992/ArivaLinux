/*
 * ALi C3503D: block cache in the free part of the video pool (arch/mips/ali-c3503d/blkcache.c).
 */
#ifndef __ALI_BLKCACHE_H
#define __ALI_BLKCACHE_H

#include <linux/types.h>

struct bio;
struct block_device;
struct gendisk;

#ifdef CONFIG_MIPS_ALI_C3503D
/* generic_make_request, partition already remapped; true: a read answered from the cache, the bio is completed */
bool ali_blkcache_submit(struct bio *bio);
/* the device's page cache is thrown away (last close, media change, BLKFLSBUF): so are the copies */
void ali_blkcache_drop_bdev(struct block_device *bdev);
/* del_gendisk, after GENHD_FL_UP is cleared */
void ali_blkcache_drop_disk(struct gendisk *disk);
#else
static inline bool ali_blkcache_submit(struct bio *bio) { return false; }
static inline void ali_blkcache_drop_bdev(struct block_device *bdev) { }
static inline void ali_blkcache_drop_disk(struct gendisk *disk) { }
#endif

/* for pool.c, ali_pool_mutex held.  The cache may use [start, ALI_VE_DMA_END) of the pool from now on.  When this
 * returns it has forgotten everything below start and does not touch it again; it never waits for a device. */
void ali_blkcache_resize(unsigned long start);
/* memory of the frame stores that comes into use: clear what held cached data (or was never cleared since boot) */
void ali_blkcache_clear(unsigned long from, unsigned long to);
ssize_t ali_blkcache_stats(char *buf, size_t size);

#endif
