/*
 * ALi C3503D: the free part of the video pool as a cache of disk blocks.
 *
 * Copies of sectors read from USB disks (sd) and the flash (mtdblock: the squashfs root), below the file systems: a read
 * whose sectors are all here is answered in generic_make_request() and never reaches the disk.  This level sees every
 * access whatever the file system does with its pages: the 512-byte metadata buffers of FAT as well as file data.
 *
 * Only clean copies, and no page of the page cache lives here: the video drivers take memory back by forgetting it, which
 * cannot fail and does not wait for any I/O.  Ordinary RAM holds the page cache and all dirty data as before.
 *
 * Coherence: a write drops the sectors it covers when it is submitted and again when it is done, and a read is only
 * stored if no write (or drop) touched its region since it was submitted (wclock / wlast).
 *
 * What is stored: reads into page cache pages only (the target of a direct read may change while the read runs).  Reads
 * through the block device's own mapping (metadata) always, file data until SEQ_LIMIT of a file has been read in one run:
 * a film must not push everything else out.
 *
 * Not seen here: SG_IO commands that write, and writes to /dev/mtdN under a mounted mtdblock (aliupdate: a reboot follows).
 *
 * Memory: the slot table lies at the very end of the pool, the slots' 4 KiB pages below it, slot 0 highest, and free slots
 * are used from slot 0 on: the decoder takes the pool from the other end.  Less than MIN_SLOTS: the cache is off.
 */
#include <linux/bio.h>
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/fs.h>
#include <linux/genhd.h>
#include <linux/hash.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/major.h>
#include <linux/mempool.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include <linux/platform_data/ali-blkcache.h>
#include <linux/platform_data/ali-video-pool.h>

#define PAGE_SECT	(PAGE_SIZE >> 9)	/* 8: one bit each in slot.valid */
#define MAX_SLOTS	((ALI_VE_DMA_END - ALI_VE_DMA_START) >> PAGE_SHIFT)
#define TAB_SIZE	PAGE_ALIGN(MAX_SLOTS * sizeof(struct slot))
#define TAB_OFF		(ALI_VE_DMA_END - TAB_SIZE)
#define MIN_SLOTS	64
#define NIL		0xFFFFu
#define BUCKET_BITS	11
#define NDISKS		8
#define NREGIONS	256			/* hashed, of REGION_SHIFT sectors (256 KiB) */
#define REGION_SHIFT	9
#define SEQ_LIMIT	(0x100000 >> PAGE_SHIFT)	/* pages: 1 MiB */
#define NSTREAMS	4
#define CHUNK		64			/* slots handled in one go with interrupts off */

struct slot {
	u32 page;				/* sector / 8 on the whole disk */
	u16 hnext, prev, next;
	u8 valid;				/* sectors present */
	u8 disk;				/* index into cache_disks[] + 1, 0 = free */
};

enum { FREE, LRU };				/* the lists; LRU: head = most recent */

struct rw_ctx {					/* a bio on its way: the owner's completion comes after ours */
	bio_end_io_t *end_io;
	void *private;
	struct bvec_iter iter;
	u32 seq;
};

static DEFINE_SPINLOCK(lock);
static unsigned int cache_slots;			/* 0 = off */
static u16 hash_head[1 << BUCKET_BITS];
static u16 head[2] = { NIL, NIL }, tail[2] = { NIL, NIL };
static struct gendisk *cache_disks[NDISKS];
static u16 disk_slots[NDISKS];			/* slots with this disk's number */
static u32 wclock, drop_clock, wlast[NREGIONS];
static struct { struct address_space *file; pgoff_t next; u32 run; } streams[NSTREAMS];
static unsigned int stream_next;
static mempool_t *write_ctx;			/* a write must be followed to its end; NULL until the init below */
static DECLARE_BITMAP(soiled, MAX_SLOTS);	/* pages of the VE block that hold anything but video */
static u32 st_hit, st_miss, st_fill, st_evict, st_inval, st_skip, st_used;

static inline struct slot *slot(unsigned int i)
{
	return (struct slot *)ali_pool_virt(TAB_OFF) + i;
}

static inline unsigned long slot_off(unsigned int i)
{
	return TAB_OFF - ((unsigned long)i + 1) * PAGE_SIZE;
}

/* --- lists and hash: lock held ------------------------------------------------------------------------------------ */
static void list_del_slot(int l, unsigned int i)
{
	struct slot *s = slot(i);

	if (s->prev != NIL)
		slot(s->prev)->next = s->next;
	else
		head[l] = s->next;
	if (s->next != NIL)
		slot(s->next)->prev = s->prev;
	else
		tail[l] = s->prev;
}

static void list_add_slot(int l, unsigned int i, bool at_tail)
{
	struct slot *s = slot(i);

	s->prev = at_tail ? tail[l] : NIL;
	s->next = at_tail ? NIL : head[l];
	if (s->prev != NIL)
		slot(s->prev)->next = i;
	else
		head[l] = i;
	if (s->next != NIL)
		slot(s->next)->prev = i;
	else
		tail[l] = i;
}

static u16 *bucket(unsigned int disk, u32 page)
{
	return &hash_head[hash_32(page ^ disk << 27, BUCKET_BITS)];
}

static unsigned int find(unsigned int disk, u32 page)
{
	unsigned int i;

	for (i = *bucket(disk, page); i != NIL; i = slot(i)->hnext)
		if (slot(i)->page == page && slot(i)->disk == disk)
			break;
	return i;
}

/* back to the free list */
static void forget(unsigned int i)
{
	struct slot *s = slot(i);
	u16 *p = bucket(s->disk, s->page);

	while (*p != i)
		p = &slot(*p)->hnext;
	*p = s->hnext;
	list_del_slot(LRU, i);
	disk_slots[s->disk - 1]--;
	s->disk = 0;
	s->valid = 0;
	list_add_slot(FREE, i, false);
	st_used--;
}

static unsigned int disk_id(struct gendisk *d, bool add)
{
	unsigned int i, none = NDISKS;

	for (i = 0; i < NDISKS; i++) {
		if (cache_disks[i] == d)
			return i + 1;
		if (!cache_disks[i] || !disk_slots[i])	/* a number no slot has may go to another disk */
			none = i;
	}
	/* a disk that is going away is not taken in again: its number may be reused */
	if (!add || none == NDISKS || !(d->flags & GENHD_FL_UP))
		return 0;
	cache_disks[none] = d;
	return none + 1;
}

static inline unsigned int region(sector_t s)
{
	return (u32)(s >> REGION_SHIFT) % NREGIONS;
}

/* the sectors are being written: what is here is old, and reads on their way must not be stored */
static void overwritten(struct gendisk *d, sector_t s, unsigned int n)
{
	unsigned long flags;
	sector_t at, end = s + n;
	unsigned int id, i;

	spin_lock_irqsave(&lock, flags);
	wclock++;
	if (n >> REGION_SHIFT >= NREGIONS - 1) {
		drop_clock = wclock;		/* (a discard of a whole partition) */
	} else {
		for (at = s & ~(sector_t)((1 << REGION_SHIFT) - 1); at < end; at += 1 << REGION_SHIFT)
			wlast[region(at)] = wclock;
	}
	id = cache_slots ? disk_id(d, false) : 0;
	if (id && n / PAGE_SECT > cache_slots) {
		for (i = 0; i < cache_slots; i++) {
			sector_t p = (sector_t)slot(i)->page * PAGE_SECT;

			if (slot(i)->disk == id && p < end && p + PAGE_SECT > s) {
				forget(i);
				st_inval++;
			}
		}
	} else if (id) {
		while (s < end) {
			unsigned int first = s & (PAGE_SECT - 1);
			unsigned int k = min_t(sector_t, PAGE_SECT - first, end - s);

			i = find(id, (u32)(s / PAGE_SECT));
			if (i != NIL) {
				slot(i)->valid &= ~(((1u << k) - 1) << first);
				if (!slot(i)->valid)
					forget(i);
				st_inval++;
			}
			s += k;
		}
	}
	spin_unlock_irqrestore(&lock, flags);
}

/* --- reads -------------------------------------------------------------------------------------------------------- */
/* k sectors inside one page of the disk */
static bool copy_out(struct gendisk *d, sector_t s, unsigned int k, void *dst, bool test)
{
	unsigned int first = s & (PAGE_SECT - 1), mask = ((1u << k) - 1) << first, i, id;
	unsigned long flags;
	bool ok = false;

	spin_lock_irqsave(&lock, flags);
	id = cache_slots ? disk_id(d, false) : 0;
	i = id ? find(id, (u32)(s / PAGE_SECT)) : NIL;
	if (i != NIL && (slot(i)->valid & mask) == mask) {
		ok = true;
		if (!test) {
			memcpy(dst, ali_pool_virt(slot_off(i)) + first * 512, k * 512);
			list_del_slot(LRU, i);
			list_add_slot(LRU, i, false);
		}
	}
	spin_unlock_irqrestore(&lock, flags);
	return ok;
}

static void copy_in(struct gendisk *d, sector_t s, unsigned int k, const void *src, u32 seq)
{
	unsigned int first = s & (PAGE_SECT - 1), i, id;
	unsigned long flags;
	struct slot *e;
	u16 *b;

	spin_lock_irqsave(&lock, flags);
	if (!cache_slots || (s32)(wlast[region(s)] - seq) > 0 || (s32)(drop_clock - seq) > 0)
		goto out;
	id = disk_id(d, true);
	if (!id || !(d->flags & GENHD_FL_UP))
		goto out;
	i = find(id, (u32)(s / PAGE_SECT));
	if (i == NIL) {
		if (head[FREE] == NIL) {
			forget(tail[LRU]);
			st_evict++;
		}
		i = head[FREE];
		list_del_slot(FREE, i);
		e = slot(i);
		e->page = (u32)(s / PAGE_SECT);
		e->disk = id;
		disk_slots[id - 1]++;
		e->valid = 0;
		b = bucket(id, e->page);
		e->hnext = *b;
		*b = i;
		st_used++;
		__set_bit((slot_off(i) - ALI_VE_DMA_START) >> PAGE_SHIFT, soiled);
	} else {
		list_del_slot(LRU, i);
	}
	list_add_slot(LRU, i, false);
	memcpy(ali_pool_virt(slot_off(i)) + first * 512, src, k * 512);
	slot(i)->valid |= ((1u << k) - 1) << first;
	st_fill++;
out:
	spin_unlock_irqrestore(&lock, flags);
}

/* every piece of the bio that lies in one page of the disk and one page of memory */
#define for_each_piece(bv, bio, it, start, s, done, k)						\
	__bio_for_each_segment(bv, bio, it, start)						\
		for (s = it.bi_sector, done = 0;						\
		     done < bv.bv_len && (k = min_t(unsigned int, PAGE_SECT - (s & (PAGE_SECT - 1)),	\
						    (bv.bv_len - done) >> 9));			\
		     s += k, done += k << 9)

static bool read_hit(struct bio *bio, struct gendisk *d)
{
	struct bvec_iter it;
	struct bio_vec bv;
	unsigned int done, k, test;
	sector_t s;

	bio_for_each_segment(bv, bio, it)
		if (bv.bv_len & 511)
			return false;		/* the pieces below are whole sectors */
	for (test = 2; test--; )
		for_each_piece(bv, bio, it, bio->bi_iter, s, done, k)
			if (!copy_out(d, s, k, page_address(bv.bv_page) + bv.bv_offset + done, test))
				return false;	/* (one that went away meanwhile: the disk's data overwrites it all) */
	bio_for_each_segment(bv, bio, it)
		flush_dcache_page(bv.bv_page);
	return true;
}

/* 0: not page cache of this disk, 1: file data, 2: the block device's own pages (metadata) */
static int target_kind(struct page *p, struct gendisk *d)
{
	struct address_space *m;
	struct inode *ino;

	if (PageSlab(p) || PageCompound(p))
		return 0;
	m = p->mapping;
	if (!m || (unsigned long)m & PAGE_MAPPING_FLAGS || !m->host)
		return 0;
	ino = m->host;
	if (S_ISBLK(ino->i_mode))
		return 2;
	return ino->i_sb && ino->i_sb->s_bdev && ino->i_sb->s_bdev->bd_disk == d ? 1 : 0;
}

/* for every read, also those that hit: they belong to the run */
static bool worth_storing(struct bio *bio, struct gendisk *d)
{
	struct page *first = bio_page(bio);
	unsigned int i, n = DIV_ROUND_UP(bio->bi_iter.bi_size, PAGE_SIZE);
	struct bvec_iter it;
	struct bio_vec bv;
	unsigned long flags;
	int kind = 2;
	bool ok;

	bio_for_each_segment(bv, bio, it) {
		int k = (bv.bv_offset | bv.bv_len) & 511 ? 0 : target_kind(bv.bv_page, d);

		if (!k)
			return false;
		kind = min(kind, k);
	}
	if (kind == 2)
		return true;
	spin_lock_irqsave(&lock, flags);
	for (i = 0; i < NSTREAMS; i++)
		if (streams[i].file == first->mapping && streams[i].next == first->index)
			break;
	if (i == NSTREAMS) {
		i = stream_next++ % NSTREAMS;
		streams[i].file = first->mapping;
		streams[i].run = 0;
	}
	ok = streams[i].run < SEQ_LIMIT;
	if (ok)
		streams[i].run += n;
	else
		st_skip++;
	streams[i].next = first->index + n;
	spin_unlock_irqrestore(&lock, flags);
	return ok;
}

static void restore(struct bio *bio, const struct rw_ctx *c)
{
	bio->bi_end_io = c->end_io;
	bio->bi_private = c->private;
}

static void read_done(struct bio *bio)
{
	struct rw_ctx *c = bio->bi_private;
	struct gendisk *d = bio->bi_bdev->bd_disk;
	struct bvec_iter it;
	struct bio_vec bv;
	unsigned int done, k;
	sector_t s;

	/* before the owner's completion: it unlocks the pages */
	if (!bio->bi_error)
		for_each_piece(bv, bio, it, c->iter, s, done, k)
			copy_in(d, s, k, page_address(bv.bv_page) + bv.bv_offset + done, c->seq);
	restore(bio, c);
	kfree(c);
	if (bio->bi_end_io)
		bio->bi_end_io(bio);
}

static void write_done(struct bio *bio)
{
	struct rw_ctx *c = bio->bi_private;

	/* failed or not, anything may be on the disk now */
	overwritten(bio->bi_bdev->bd_disk, c->iter.bi_sector, c->iter.bi_size >> 9);
	restore(bio, c);
	mempool_free(c, write_ctx);
	if (bio->bi_end_io)
		bio->bi_end_io(bio);
}

bool ali_blkcache_submit(struct bio *bio)
{
	struct gendisk *d = bio->bi_bdev->bd_disk;
	unsigned int n = bio_sectors(bio);
	struct rw_ctx *c;

	if (!write_ctx || !n || (d->major != SCSI_DISK0_MAJOR && d->major != MTD_BLOCK_MAJOR))
		return false;
	/* the rest of a bio that blk_queue_split() cut comes here again */
	if (bio->bi_end_io == read_done || bio->bi_end_io == write_done)
		return false;
	if (bio->bi_rw & (REQ_WRITE | REQ_DISCARD | REQ_WRITE_SAME)) {
		c = mempool_alloc(write_ctx, GFP_NOIO);
		overwritten(d, bio->bi_iter.bi_sector, n);
	} else {
		bool store;

		if (!cache_slots || (bio->bi_iter.bi_sector + n) / PAGE_SECT > U32_MAX)
			return false;			/* (beyond 16 TiB: never stored) */
		store = worth_storing(bio, d);
		if (read_hit(bio, d)) {
			st_hit++;
			bio->bi_error = 0;
			bio_endio(bio);
			return true;
		}
		st_miss++;
		if (!store)
			return false;
		c = kmalloc(sizeof(*c), GFP_NOWAIT | __GFP_NOWARN);
		if (!c)
			return false;
	}
	c->end_io = bio->bi_end_io;
	c->private = bio->bi_private;
	c->iter = bio->bi_iter;
	c->seq = wclock;
	bio->bi_private = c;
	bio->bi_end_io = bio->bi_rw & (REQ_WRITE | REQ_DISCARD | REQ_WRITE_SAME) ? write_done : read_done;
	return false;
}

/* --- drops -------------------------------------------------------------------------------------------------------- */
static void drop_range(struct gendisk *d, sector_t from, sector_t to)
{
	unsigned int i = 0, end, id;
	unsigned long flags;
	bool more = true;

	if (!write_ctx)
		return;
	spin_lock_irqsave(&lock, flags);
	drop_clock = ++wclock;			/* reads on their way are not stored */
	spin_unlock_irqrestore(&lock, flags);
	while (more) {
		spin_lock_irqsave(&lock, flags);
		id = disk_id(d, false);
		for (end = min(i + CHUNK, cache_slots); id && i < end; i++) {
			sector_t s = (sector_t)slot(i)->page * PAGE_SECT;

			if (slot(i)->disk == id && s < to && s + PAGE_SECT > from)
				forget(i);
		}
		more = id && i < cache_slots;
		/* nothing is stored for a disk that is not up: no slot has its number any more */
		if (!more && id && !(d->flags & GENHD_FL_UP))
			cache_disks[id - 1] = NULL;
		spin_unlock_irqrestore(&lock, flags);
	}
}

void ali_blkcache_drop_disk(struct gendisk *disk)
{
	drop_range(disk, 0, ~(sector_t)0);
}

void ali_blkcache_drop_bdev(struct block_device *bdev)
{
	struct hd_struct *p = bdev->bd_part;

	if (!bdev->bd_disk)
		return;
	if (bdev == bdev->bd_contains || !p)
		drop_range(bdev->bd_disk, 0, ~(sector_t)0);
	else
		drop_range(bdev->bd_disk, p->start_sect, p->start_sect + part_nr_sects_read(p));
}

/* --- the memory: ali_pool_mutex held ------------------------------------------------------------------------------ */
void ali_blkcache_resize(unsigned long start)
{
	unsigned int want = start < TAB_OFF ? (TAB_OFF - start) >> PAGE_SHIFT : 0, k;
	unsigned long flags;
	bool more = true;

	if (!write_ctx || want < MIN_SLOTS)
		want = 0;
	if (!want) {
		spin_lock_irqsave(&lock, flags);
		cache_slots = st_used = 0;
		memset(disk_slots, 0, sizeof(disk_slots));
		memset(hash_head, 0xFF, sizeof(hash_head));
		head[FREE] = head[LRU] = tail[FREE] = tail[LRU] = NIL;
		spin_unlock_irqrestore(&lock, flags);
		return;
	}
	bitmap_set(soiled, (TAB_OFF - ALI_VE_DMA_START) >> PAGE_SHIFT, TAB_SIZE >> PAGE_SHIFT);
	/* one slot after the other, so that the table is consistent whenever the lock is free */
	while (more) {
		spin_lock_irqsave(&lock, flags);
		for (k = 0; k < CHUNK && cache_slots < want; k++) {
			slot(cache_slots)->disk = slot(cache_slots)->valid = 0;
			list_add_slot(FREE, cache_slots++, true);
		}
		for (; k < CHUNK && cache_slots > want; k++) {
			if (slot(cache_slots - 1)->disk)
				forget(cache_slots - 1);
			list_del_slot(FREE, --cache_slots);
		}
		more = cache_slots != want;
		spin_unlock_irqrestore(&lock, flags);
	}
}

void ali_blkcache_clear(unsigned long from, unsigned long to)
{
	for (from = max(from, ALI_FRAMES_OFF); from < to; from += PAGE_SIZE) {
		if (test_and_clear_bit((from - ALI_VE_DMA_START) >> PAGE_SHIFT, soiled))
			memset(ali_pool_virt(from), 0, PAGE_SIZE);
		if (!(from & 0xFFFF))
			cond_resched();			/* up to 24 MiB: sound and demux go on */
	}
}

ssize_t ali_blkcache_stats(char *buf, size_t size)
{
	return scnprintf(buf, size, "pages %u used %u\nreads: hit %u miss %u\nstored %u evicted %u overwritten %u streamed %u\n",
			 cache_slots, st_used, st_hit, st_miss, st_fill, st_evict, st_inval, st_skip);
}

static int __init ali_blkcache_init(void)
{
	BUILD_BUG_ON(MAX_SLOTS >= NIL);
	BUILD_BUG_ON(sizeof(struct slot) != 12);
	BUILD_BUG_ON((ALI_VE_DMA_START | ALI_VE_DMA_END | ALI_FRAMES_OFF) & ~PAGE_MASK);
	bitmap_fill(soiled, MAX_SLOTS);
	memset(hash_head, 0xFF, sizeof(hash_head));
	write_ctx = mempool_create_kmalloc_pool(16, sizeof(struct rw_ctx));
	return write_ctx ? 0 : -ENOMEM;
}
subsys_initcall(ali_blkcache_init);			/* before any disk; pool.c gives it the memory later */
