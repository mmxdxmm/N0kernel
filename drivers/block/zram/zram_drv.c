/*
 * Compressed RAM block device
 *
 * Copyright (C) 2008, 2009, 2010  Nitin Gupta
 *               2012, 2013 Minchan Kim
 *
 * This code is released using a dual license strategy: BSD/GPL
 * You can choose the licence that better fits your requirements.
 *
 * Released under the terms of 3-clause BSD License
 * Released under the terms of GNU General Public License Version 2.0
 *
 */

#define KMSG_COMPONENT "zram"
#define pr_fmt(fmt) KMSG_COMPONENT ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/bio.h>
#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/device.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/backing-dev.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/sysfs.h>
#include <linux/debugfs.h>
#include <linux/cpuhotplug.h>
#include <linux/workqueue.h>
#ifdef CONFIG_ZRAM_ASYNC_GC
#include <linux/bitmap.h>
#endif

#include "zram_drv.h"
#ifdef CONFIG_ZRAM_PAMS
#include <linux/zram_pams.h>
#include <linux/swap.h>
#include <linux/swapfile.h>
#endif
#include "zmako_stats.h"

static DEFINE_IDR(zram_index_idr);
/* idr index must be protected */
static DEFINE_MUTEX(zram_index_mutex);

static int zram_major;
static const char *default_compressor = CONFIG_ZRAM_DEF_COMP;

#define ZRAM_MAX_ALGO_NAME_SZ	128

/* Module params (documentation at end) */
static unsigned int num_devices = 1;
/*
 * Pages that compress to sizes equals or greater than this are stored
 * uncompressed in memory.
 */
static size_t huge_class_size;

static const struct block_device_operations zram_devops;

static void zram_free_page(struct zram *zram, size_t index);
static int zram_read_from_zspool(struct zram *zram, struct page *page,
				 u32 index);
#ifdef CONFIG_ZRAM_WRITEBACK
static int read_from_zspool_raw(struct zram *zram, struct page *page,
				u32 index);
#endif

#define slot_dep_map(zram, index) (&(zram)->table[(index)].dep_map)

static void zram_slot_lock_init(struct zram *zram, u32 index)
{
	static struct lock_class_key __key;

	lockdep_init_map(slot_dep_map(zram, index), "zram->table[index].lock",
			 &__key, 0);
}

/*
 * entry locking rules:
 *
 * 1) Lock is exclusive
 *
 * 2) lock() function can sleep waiting for the lock
 *
 * 3) Lock owner can sleep
 *
 * 4) Use TRY lock variant when in atomic context
 *    - must check return value and handle locking failers
 */
static __must_check bool zram_slot_trylock(struct zram *zram, u32 index)
{
	unsigned long *lock = &zram->table[index].flags;

	if (!test_and_set_bit_lock(ZRAM_ENTRY_LOCK, lock)) {
		mutex_acquire(slot_dep_map(zram, index), 0, 1, _RET_IP_);
		lock_acquired(slot_dep_map(zram, index), _RET_IP_);
		return true;
	}

	return false;
}

static void zram_slot_lock(struct zram *zram, u32 index)
{
	unsigned long *lock = &zram->table[index].flags;

	mutex_acquire(slot_dep_map(zram, index), 0, 0, _RET_IP_);
	wait_on_bit_lock(lock, ZRAM_ENTRY_LOCK, TASK_UNINTERRUPTIBLE);
	lock_acquired(slot_dep_map(zram, index), _RET_IP_);
}

static void zram_slot_unlock(struct zram *zram, u32 index)
{
	unsigned long *lock = &zram->table[index].flags;

	mutex_release(slot_dep_map(zram, index), 1, _RET_IP_);
	clear_and_wake_up_bit(ZRAM_ENTRY_LOCK, lock);
}

static inline bool init_done(struct zram *zram)
{
	return zram->disksize;
}

static inline struct zram *dev_to_zram(struct device *dev)
{
	return (struct zram *)dev_to_disk(dev)->private_data;
}

static unsigned long zram_get_handle(struct zram *zram, u32 index)
{
	return zram->table[index].handle;
}

static void zram_set_handle(struct zram *zram, u32 index, unsigned long handle)
{
	zram->table[index].handle = handle;
}

static bool zram_test_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	return zram->table[index].flags & BIT(flag);
}

static void zram_set_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags |= BIT(flag);
}

static void zram_clear_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags &= ~BIT(flag);
}

static size_t zram_get_obj_size(struct zram *zram, u32 index)
{
	return zram->table[index].flags & (BIT(ZRAM_FLAG_SHIFT) - 1);
}

static void zram_set_obj_size(struct zram *zram,
					u32 index, size_t size)
{
	unsigned long flags = zram->table[index].flags >> ZRAM_FLAG_SHIFT;

	zram->table[index].flags = (flags << ZRAM_FLAG_SHIFT) | size;
}

static inline bool zram_allocated(struct zram *zram, u32 index)
{
	return zram_get_obj_size(zram, index) ||
			zram_test_flag(zram, index, ZRAM_SAME) ||
			zram_test_flag(zram, index, ZRAM_WB);
}

static inline void update_used_max(struct zram *zram, const unsigned long pages)
{
	unsigned long cur_max = atomic_long_read(&zram->stats.max_used_pages);

	do {
		if (cur_max >= pages)
			return;
	} while (!atomic_long_try_cmpxchg(&zram->stats.max_used_pages,
					  &cur_max, pages));
}

static bool zram_can_store_page(struct zram *zram)
{
	unsigned long alloced_pages;

	alloced_pages = zs_get_total_pages(zram->mem_pool);
	update_used_max(zram, alloced_pages);

	return !zram->limit_pages || alloced_pages <= zram->limit_pages;
}

#if PAGE_SIZE != 4096
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return bvec->bv_len != PAGE_SIZE;
}
#define ZRAM_PARTIAL_IO		1
#else
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return false;
}
#endif

static inline void zram_set_priority(struct zram *zram, u32 index, u32 prio)
{
	prio &= ZRAM_COMP_PRIORITY_MASK;
	/*
	 * Clear previous priority value first, in case if we recompress
	 * further an already recompressed page
	 */
	zram->table[index].flags &= ~(ZRAM_COMP_PRIORITY_MASK <<
				      ZRAM_COMP_PRIORITY_BIT1);
	zram->table[index].flags |= (prio << ZRAM_COMP_PRIORITY_BIT1);
}

static inline u32 zram_get_priority(struct zram *zram, u32 index)
{
	u32 prio = zram->table[index].flags >> ZRAM_COMP_PRIORITY_BIT1;

	return prio & ZRAM_COMP_PRIORITY_MASK;
}

static void update_position(u32 *index, int *offset, struct bio_vec *bvec)
{
	*index  += (*offset + bvec->bv_len) / PAGE_SIZE;
	*offset = (*offset + bvec->bv_len) % PAGE_SIZE;
}

#if defined CONFIG_ZRAM_WRITEBACK || defined CONFIG_ZRAM_MULTI_COMP
struct zram_pp_slot {
	unsigned long		index;
	struct list_head	entry;
};

/*
 * A post-processing bucket is, essentially, a size class, this defines
 * the range (in bytes) of pp-slots sizes in particular bucket.
 */
#define PP_BUCKET_SIZE_RANGE	64
#define NUM_PP_BUCKETS		((PAGE_SIZE / PP_BUCKET_SIZE_RANGE) + 1)

struct zram_pp_ctl {
	struct list_head	pp_buckets[NUM_PP_BUCKETS];
};

static struct zram_pp_ctl *init_pp_ctl(void)
{
	struct zram_pp_ctl *ctl;
	u32 idx;

	ctl = kmalloc(sizeof(*ctl), GFP_KERNEL);
	if (!ctl)
		return NULL;

	for (idx = 0; idx < NUM_PP_BUCKETS; idx++)
		INIT_LIST_HEAD(&ctl->pp_buckets[idx]);
	return ctl;
}

static void release_pp_slot(struct zram *zram, struct zram_pp_slot *pps)
{
	list_del_init(&pps->entry);

	zram_slot_lock(zram, pps->index);
	zram_clear_flag(zram, pps->index, ZRAM_PP_SLOT);
	zram_slot_unlock(zram, pps->index);

	kfree(pps);
}

static void release_pp_ctl(struct zram *zram, struct zram_pp_ctl *ctl)
{
	u32 idx;

	if (!ctl)
		return;

	for (idx = 0; idx < NUM_PP_BUCKETS; idx++) {
		while (!list_empty(&ctl->pp_buckets[idx])) {
			struct zram_pp_slot *pps;

			pps = list_first_entry(&ctl->pp_buckets[idx],
					       struct zram_pp_slot,
					       entry);
			release_pp_slot(zram, pps);
		}
	}

	kfree(ctl);
}

static bool place_pp_slot(struct zram *zram, struct zram_pp_ctl *ctl,
			  u32 index)
{
	struct zram_pp_slot *pps;
	u32 bid;

	pps = kmalloc(sizeof(*pps), GFP_NOIO | __GFP_NOWARN);
	if (!pps)
		return false;

	INIT_LIST_HEAD(&pps->entry);
	pps->index = index;

	bid = zram_get_obj_size(zram, pps->index) / PP_BUCKET_SIZE_RANGE;
	list_add(&pps->entry, &ctl->pp_buckets[bid]);

	zram_set_flag(zram, pps->index, ZRAM_PP_SLOT);
	return true;
}

static struct zram_pp_slot *select_pp_slot(struct zram_pp_ctl *ctl)
{
	struct zram_pp_slot *pps = NULL;
	s32 idx = NUM_PP_BUCKETS - 1;

	/* The higher the bucket id the more optimal slot post-processing is */
	while (idx >= 0) {
		pps = list_first_entry_or_null(&ctl->pp_buckets[idx],
					       struct zram_pp_slot,
					       entry);
		if (pps)
			break;

		idx--;
	}
	return pps;
}
#endif

static inline void zram_fill_page(void *ptr, unsigned long len,
					unsigned long value)
{
	WARN_ON_ONCE(!IS_ALIGNED(len, sizeof(unsigned long)));
	memset_l(ptr, value, len / sizeof(unsigned long));
}

static bool page_same_filled(void *ptr, unsigned long *element)
{
	unsigned long *page;
	unsigned long val;
	unsigned int pos, last_pos = PAGE_SIZE / sizeof(*page) - 1;

	page = (unsigned long *)ptr;
	val = page[0];

	if (val != page[last_pos])
		return false;

	for (pos = 1; pos < last_pos; pos++) {
		if (val != page[pos])
			return false;
	}

	*element = val;

	return true;
}

static ssize_t initstate_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u32 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	val = init_done(zram);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%u\n", val);
}

static ssize_t disksize_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", zram->disksize);
}

static ssize_t mem_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 limit;
	char *tmp;
	struct zram *zram = dev_to_zram(dev);

	limit = memparse(buf, &tmp);
	if (buf == tmp) /* no chars parsed, invalid input */
		return -EINVAL;

	down_write(&zram->init_lock);
	zram->limit_pages = PAGE_ALIGN(limit) >> PAGE_SHIFT;
	up_write(&zram->init_lock);

	return len;
}

static ssize_t mem_used_max_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int err;
	unsigned long val;
	struct zram *zram = dev_to_zram(dev);

	err = kstrtoul(buf, 10, &val);
	if (err || val != 0)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		atomic_long_set(&zram->stats.max_used_pages,
				zs_get_total_pages(zram->mem_pool));
	}
	up_read(&zram->init_lock);

	return len;
}

/*
 * Mark all pages which are older than or equal to cutoff as IDLE.
 * Callers should hold the zram init lock in read mode
 */
static void mark_idle(struct zram *zram, ktime_t cutoff)
{
	int is_idle = 1;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	int index;

	for (index = 0; index < nr_pages; index++) {
		/*
		 * Do not mark ZRAM_SAME slots as ZRAM_IDLE, because no
		 * post-processing (recompress, writeback) happens to the
		 * ZRAM_SAME slot.
		 *
		 * And ZRAM_WB slots simply cannot be ZRAM_IDLE.
		 */
		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index) ||
		    zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME)) {
			zram_slot_unlock(zram, index);
			continue;
		}

#ifdef CONFIG_ZRAM_MEMORY_TRACKING
		is_idle = !cutoff ||
			ktime_after(cutoff, zram->table[index].ac_time);
#endif
		if (is_idle)
			zram_set_flag(zram, index, ZRAM_IDLE);
		else
			zram_clear_flag(zram, index, ZRAM_IDLE);
		zram_slot_unlock(zram, index);
	}
}

static ssize_t idle_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	ktime_t cutoff_time = 0;
	ssize_t rv = -EINVAL;

	if (!sysfs_streq(buf, "all")) {
		/*
		 * If it did not parse as 'all' try to treat it as an integer
		 * when we have memory tracking enabled.
		 */
		u64 age_sec;

		if (IS_ENABLED(CONFIG_ZRAM_MEMORY_TRACKING) && !kstrtoull(buf, 0, &age_sec))
			cutoff_time = ktime_sub(ktime_get_boottime(),
					ns_to_ktime(age_sec * NSEC_PER_SEC));
		else
			goto out;
	}

	down_read(&zram->init_lock);
	if (!init_done(zram))
		goto out_unlock;

	/*
	 * A cutoff_time of 0 marks everything as idle, this is the
	 * "all" behavior.
	 */
	mark_idle(zram, cutoff_time);
	rv = len;

out_unlock:
	up_read(&zram->init_lock);
out:
	return rv;
}

#ifdef CONFIG_ZRAM_WRITEBACK
static ssize_t writeback_limit_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	zram->wb_limit_enable = val;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_enable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	bool val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->wb_limit_enable;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static ssize_t writeback_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	zram->bd_wb_limit = val;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->bd_wb_limit;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val);
}

static ssize_t compressed_writeback_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		up_write(&zram->init_lock);
		return -EBUSY;
	}

	zram->wb_compressed = val;
	up_write(&zram->init_lock);

	return len;
}

static ssize_t compressed_writeback_show(struct device *dev,
					 struct device_attribute *attr,
					 char *buf)
{
	bool val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	val = zram->wb_compressed;
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static void reset_bdev(struct zram *zram)
{
	struct block_device *bdev;

	if (!zram->backing_dev)
		return;

	bdev = zram->bdev;
	blkdev_put(bdev, FMODE_READ | FMODE_WRITE);
	/* hope filp_close flush all of IO */
	filp_close(zram->backing_dev, NULL);
	zram->backing_dev = NULL;
	zram->bdev = NULL;
	zram->disk->fops = &zram_devops;
	kvfree(zram->bitmap);
	zram->bitmap = NULL;
}

static ssize_t backing_dev_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct file *file;
	struct zram *zram = dev_to_zram(dev);
	char *p;
	ssize_t ret;

	down_read(&zram->init_lock);
	file = zram->backing_dev;
	if (!file) {
		memcpy(buf, "none\n", 5);
		up_read(&zram->init_lock);
		return 5;
	}

	p = file_path(file, buf, PAGE_SIZE - 1);
	if (IS_ERR(p)) {
		ret = PTR_ERR(p);
		goto out;
	}

	ret = strlen(p);
	memmove(buf, p, ret);
	buf[ret++] = '\n';
out:
	up_read(&zram->init_lock);
	return ret;
}

static ssize_t backing_dev_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	char *file_name;
	size_t sz;
	struct file *backing_dev = NULL;
	struct inode *inode;
	struct address_space *mapping;
	unsigned int bitmap_sz;
	unsigned long nr_pages, *bitmap = NULL;
	struct block_device *bdev = NULL;
	int err;
	struct zram *zram = dev_to_zram(dev);

	file_name = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!file_name)
		return -ENOMEM;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Can't setup backing device for initialized device\n");
		err = -EBUSY;
		goto out;
	}

	strscpy(file_name, buf, PATH_MAX);
	/* ignore trailing newline */
	sz = strlen(file_name);
	if (sz > 0 && file_name[sz - 1] == '\n')
		file_name[sz - 1] = 0x00;

	backing_dev = filp_open(file_name, O_RDWR|O_LARGEFILE, 0);
	if (IS_ERR(backing_dev)) {
		err = PTR_ERR(backing_dev);
		backing_dev = NULL;
		goto out;
	}

	mapping = backing_dev->f_mapping;
	inode = mapping->host;

	/* Support only block device in this moment */
	if (!S_ISBLK(inode->i_mode)) {
		err = -ENOTBLK;
		goto out;
	}

	bdev = blkdev_get_by_dev(inode->i_rdev, FMODE_READ | FMODE_WRITE,
				 zram);
	if (IS_ERR(bdev)) {
		err = PTR_ERR(bdev);
		bdev = NULL;
		goto out;
	}

	nr_pages = i_size_read(inode) >> PAGE_SHIFT;
	/* Refuse to use zero sized device (also prevents self reference) */
	if (!nr_pages) {
		err = -EINVAL;
		goto out;
	}

	bitmap_sz = BITS_TO_LONGS(nr_pages) * sizeof(long);
	bitmap = kvzalloc(bitmap_sz, GFP_KERNEL);
	if (!bitmap) {
		err = -ENOMEM;
		goto out;
	}

	reset_bdev(zram);

	zram->bdev = bdev;
	zram->backing_dev = backing_dev;
	zram->bitmap = bitmap;
	zram->nr_pages = nr_pages;
	up_write(&zram->init_lock);

	pr_info("setup backing device %s\n", file_name);
	kfree(file_name);

	return len;
out:
	kvfree(bitmap);

	if (bdev)
		blkdev_put(bdev, FMODE_READ | FMODE_WRITE);

	if (backing_dev)
		filp_close(backing_dev, NULL);

	up_write(&zram->init_lock);

	kfree(file_name);

	return err;
}

static unsigned long alloc_block_bdev(struct zram *zram)
{
	unsigned long blk_idx = 1;
retry:
	/* skip 0 bit to confuse zram.handle = 0 */
	blk_idx = find_next_zero_bit(zram->bitmap, zram->nr_pages, blk_idx);
	if (blk_idx == zram->nr_pages)
		return 0;

	if (test_and_set_bit(blk_idx, zram->bitmap))
		goto retry;

	atomic64_inc(&zram->stats.bd_count);
	return blk_idx;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx)
{
	int was_set;

	was_set = test_and_clear_bit(blk_idx, zram->bitmap);
	WARN_ON_ONCE(!was_set);
	atomic64_dec(&zram->stats.bd_count);
}

struct zram_rb_req {
	struct work_struct work;
	struct zram *zram;
	struct page *page;
	/* The read bio for backing device */
	struct bio *bio;
	unsigned long blk_idx;
	union {
		/* The original bio to complete (async read) */
		struct bio *parent;
		/* error status (sync read) */
		int error;
	};
	u32 index;
	/* 1 when this object came from zram->pams_rb_cache (repair B) */
	u8 from_cache;
};

/*
 * PAMS repair B: one shared slab cache for all zram devices. Created lazily on
 * the first zram device and kept for the module lifetime (releasing it while
 * any request could still be in flight would be unsafe; the cache holds no
 * objects once the devices are gone).
 */
static struct kmem_cache *zram_rb_cache;
static struct workqueue_struct *zram_rb_wq;

static struct kmem_cache *zram_rb_cache_get(void)
{
	if (zram_rb_cache)
		return zram_rb_cache;
	zram_rb_cache = kmem_cache_create("zram_rb_req",
					  sizeof(struct zram_rb_req), 0,
					  SLAB_HWCACHE_ALIGN, NULL);
	return zram_rb_cache;
}

/*
 * PAMS repair B: pooled allocation for the backing-device read request.
 * A single helper pair owns allocation and release, so a request allocated
 * from the slab cache is always freed back through kmem_cache_free (never
 * a mismatched kfree). When the cache is unavailable we fall back to plain
 * kmalloc/kfree and record which source the object came from in a flag, so
 * the release side stays matched.
 */
#define ZRAM_RB_FROM_CACHE	0x1

static void zram_rb_req_release(struct zram_rb_req *req)
{
	if (req->from_cache && zram_rb_cache)
		kmem_cache_free(zram_rb_cache, req);
	else
		kfree(req);
}

static struct zram_rb_req *zram_rb_req_alloc(struct zram *zram)
{
	struct zram_rb_req *req;
	struct kmem_cache *cache = zram_rb_cache;

	if (cache) {
		req = kmem_cache_alloc(cache, GFP_NOIO);
		if (req) {
			memset(req, 0, sizeof(*req));
			req->from_cache = 1;
			return req;
		}
	}
	req = kmalloc(sizeof(*req), GFP_NOIO);
	if (req)
		memset(req, 0, sizeof(*req));
	return req;
}

static int decompress_bdev_page(struct zram *zram, struct page *page, u32 index)
{
	struct zcomp_strm *zstrm;
	unsigned int size;
	int ret, prio;
	void *src;

	zram_slot_lock(zram, index);
	/* Since slot was unlocked we need to make sure it's still ZRAM_WB */
	if (!zram_test_flag(zram, index, ZRAM_WB)) {
		zram_slot_unlock(zram, index);
		/* We read some stale data, zero it out */
		src = kmap_atomic(page);
		memset(src, 0, PAGE_SIZE);
		kunmap_atomic(src);
		return -EIO;
	}

	if (zram_test_flag(zram, index, ZRAM_HUGE)) {
		zram_slot_unlock(zram, index);
		return 0;
	}

	size = zram_get_obj_size(zram, index);
	prio = zram_get_priority(zram, index);
	if (prio >= ZRAM_MAX_COMPS || !zram->comps[prio]) {
		zram_slot_unlock(zram, index);
		return -EIO;
	}

	zstrm = zcomp_stream_get(zram->comps[prio]);
	src = kmap_atomic(page);
	ret = zcomp_decompress(zram->comps[prio], zstrm, src, size,
			       zstrm->local_copy);
	if (!ret)
		memcpy(src, zstrm->local_copy, PAGE_SIZE);
	kunmap_atomic(src);
	zcomp_stream_put(zstrm);
	zram_slot_unlock(zram, index);

	return ret;
}

static void zram_deferred_decompress(struct work_struct *work)
{
	struct zram_rb_req *req = container_of(work, struct zram_rb_req, work);
	struct zram *zram = req->zram;
	int ret;

	ret = decompress_bdev_page(zram, req->page, req->index);
	if (ret && !req->parent->bi_status)
		req->parent->bi_status = BLK_STS_IOERR;

	bio_endio(req->parent);
	bio_put(req->bio);
	zram_rb_req_release(req);
}

static void zram_async_read_endio(struct bio *bio)
{
	struct zram_rb_req *req = bio->bi_private;

	if (bio->bi_status) {
		if (!req->parent->bi_status)
			req->parent->bi_status = bio->bi_status;
		bio_endio(req->parent);
		bio_put(bio);
		zram_rb_req_release(req);
		return;
	}

	/*
	 * zram decompression is sleepable, so we need to defer it to a
	 * preemptible context. Repair B: use zram's own high-priority unbound
	 * workqueue so decompress work is not stuck behind unrelated
	 * system_highpri_wq load, and reuse the pooled request object.
	 */
	INIT_WORK(&req->work, zram_deferred_decompress);
	if (!zram_rb_wq ||
	    !queue_work(zram_rb_wq, &req->work))
		queue_work(system_highpri_wq, &req->work);
}

static int read_from_bdev_async(struct zram *zram, struct page *page,
				u32 index, unsigned long blk_idx,
				struct bio *parent)
{
	struct bio *bio;

	if (zram->wb_compressed) {
		struct zram_rb_req *req;

		req = zram_rb_req_alloc(zram);
		if (!req)
			return -ENOMEM;

		bio = bio_alloc(GFP_NOIO, 1);
		if (!bio) {
			zram_rb_req_release(req);
			return -ENOMEM;
		}

		req->zram = zram;
		req->page = page;
		req->index = index;
		req->blk_idx = blk_idx;
		req->bio = bio;
		req->parent = parent;

		bio_set_dev(bio, zram->bdev);
		bio->bi_opf = parent->bi_opf;
		bio->bi_iter.bi_sector = blk_idx * (PAGE_SIZE >> 9);
		bio->bi_private = req;
		bio->bi_end_io = zram_async_read_endio;
		__bio_add_page(bio, page, PAGE_SIZE, 0);
		bio_inc_remaining(parent);
		submit_bio(bio);
		return 0;
	}

	bio = bio_alloc(GFP_NOIO, 1);
	if (!bio)
		return -ENOMEM;

	bio_set_dev(bio, zram->bdev);
	bio->bi_opf = parent->bi_opf;
	bio->bi_iter.bi_sector = blk_idx * (PAGE_SIZE >> 9);
	__bio_add_page(bio, page, PAGE_SIZE, 0);
	bio_chain(bio, parent);
	submit_bio(bio);

	return 0;
}

#define PAGE_WB_SIG "page_index="

#define PAGE_WRITEBACK			0
#define HUGE_WRITEBACK			(1<<0)
#define IDLE_WRITEBACK			(1<<1)
#define INCOMPRESSIBLE_WRITEBACK	(1<<2)

static int scan_slots_for_writeback(struct zram *zram, u32 mode,
				    unsigned long nr_pages,
				    unsigned long index,
				    struct zram_pp_ctl *ctl)
{
	for (; nr_pages != 0; index++, nr_pages--) {
		bool ok = true;

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		if (zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME))
			goto next;

		if (mode & IDLE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_IDLE))
			goto next;
		if (mode & HUGE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_HUGE))
			goto next;
		if (mode & INCOMPRESSIBLE_WRITEBACK &&
		    !zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
			goto next;

		ok = place_pp_slot(zram, ctl, index);
next:
		zram_slot_unlock(zram, index);
		if (!ok)
			break;
	}

	return 0;
}

static ssize_t writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	struct zram_pp_ctl *ctl = NULL;
	struct zram_pp_slot *pps;
	unsigned long index = 0;
	struct bio bio;
	struct bio_vec bio_vec;
	struct page *page = NULL;
	ssize_t ret = len;
	int mode, err;
	unsigned long blk_idx = 0;
	u32 obj_size, prio;
	bool huge;

	if (sysfs_streq(buf, "idle"))
		mode = IDLE_WRITEBACK;
	else if (sysfs_streq(buf, "huge"))
		mode = HUGE_WRITEBACK;
	else if (sysfs_streq(buf, "huge_idle"))
		mode = IDLE_WRITEBACK | HUGE_WRITEBACK;
	else if (sysfs_streq(buf, "incompressible"))
		mode = INCOMPRESSIBLE_WRITEBACK;
	else {
		if (strncmp(buf, PAGE_WB_SIG, sizeof(PAGE_WB_SIG) - 1))
			return -EINVAL;

		if (kstrtol(buf + sizeof(PAGE_WB_SIG) - 1, 10, &index) ||
				index >= nr_pages)
			return -EINVAL;

		nr_pages = 1;
		mode = PAGE_WRITEBACK;
	}

#ifdef CONFIG_ZRAM_PAMS
	/*
	 * PAMS v7.2: let PAMS take over bulk writeback requests with its
	 * merged-bio engine. Hook runs BEFORE init_lock / pp_in_progress are
	 * acquired so it can acquire and release them itself without self-deadlock.
	 * Return 0 -> fall through to native path; >0 -> return len; <0 -> errno.
	 */
	if (mode != PAGE_WRITEBACK) {
		int hook_ret = pams_zram_writeback_store_hook(zram, mode);

		if (hook_ret != 0)
			return hook_ret > 0 ? (ssize_t)len : (ssize_t)hook_ret;
	}
#endif

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	/* Do not permit concurrent post-processing actions. */
	if (atomic_xchg(&zram->pp_in_progress, 1)) {
		up_read(&zram->init_lock);
		return -EAGAIN;
	}

	if (!zram->backing_dev) {
		ret = -ENODEV;
		goto release_init_lock;
	}

	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	ctl = init_pp_ctl();
	if (!ctl) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	scan_slots_for_writeback(zram, mode, nr_pages, index, ctl);

	while ((pps = select_pp_slot(ctl))) {
		spin_lock(&zram->wb_limit_lock);
		if (zram->wb_limit_enable && !zram->bd_wb_limit) {
			spin_unlock(&zram->wb_limit_lock);
			ret = -EIO;
			break;
		}
		spin_unlock(&zram->wb_limit_lock);

		if (!blk_idx) {
			blk_idx = alloc_block_bdev(zram);
			if (!blk_idx) {
				ret = -ENOSPC;
				break;
			}
		}

		index = pps->index;
		zram_slot_lock(zram, index);
		/*
		 * scan_slots() sets ZRAM_PP_SLOT and relases slot lock, so
		 * slots can change in the meantime. If slots are accessed or
		 * freed they lose ZRAM_PP_SLOT flag and hence we don't
		 * post-process them.
		 */
		if (!zram_test_flag(zram, index, ZRAM_PP_SLOT))
			goto next;
		if (zram->wb_compressed)
			err = read_from_zspool_raw(zram, page, index);
		else
			err = zram_read_from_zspool(zram, page, index);
		if (err)
			goto next;
		zram_slot_unlock(zram, index);

		bio_init(&bio, &bio_vec, 1);
		bio_set_dev(&bio, zram->bdev);
		bio.bi_opf = REQ_OP_WRITE | REQ_SYNC;
		bio.bi_iter.bi_sector = blk_idx * (PAGE_SIZE >> 9);
		__bio_add_page(&bio, page, PAGE_SIZE, 0);

		/*
		 * XXX: A single page IO would be inefficient for write
		 * but it would be not bad as starter.
		 */
		err = submit_bio_wait(&bio);
		if (err) {
			release_pp_slot(zram, pps);
			/*
			 * BIO errors are not fatal, we continue and simply
			 * attempt to writeback the remaining objects (pages).
			 * At the same time we need to signal user-space that
			 * some writes (at least one, but also could be all of
			 * them) were not successful and we do so by returning
			 * the most recent BIO error.
			 */
			ret = err;
			continue;
		}

		atomic64_inc(&zram->stats.bd_writes);
		zram_slot_lock(zram, index);
		/*
		 * Same as above, we release slot lock during writeback so
		 * slot can change under us: slot_free() or slot_free() and
		 * reallocation (zram_write_page()). In both cases slot loses
		 * ZRAM_PP_SLOT flag. No concurrent post-processing can set
		 * ZRAM_PP_SLOT on such slots until current post-processing
		 * finishes.
		 */
		if (!zram_test_flag(zram, index, ZRAM_PP_SLOT))
			goto next;

		if (zram->wb_compressed) {
			/*
			 * zram_free_page() drops object metadata, but compressed
			 * writeback slots need it to decompress on read.
			 */
			obj_size = zram_get_obj_size(zram, index);
			prio = zram_get_priority(zram, index);
			huge = zram_test_flag(zram, index, ZRAM_HUGE);
		}

		zram_free_page(zram, index);
		zram_set_flag(zram, index, ZRAM_WB);
		zram_set_handle(zram, index, blk_idx);

		if (zram->wb_compressed) {
			if (huge) {
				zram_set_flag(zram, index, ZRAM_HUGE);
				atomic64_inc(&zram->stats.huge_pages);
			}
			zram_set_obj_size(zram, index, obj_size);
			zram_set_priority(zram, index, prio);
		}

		blk_idx = 0;
		atomic64_inc(&zram->stats.pages_stored);
		spin_lock(&zram->wb_limit_lock);
		if (zram->wb_limit_enable && zram->bd_wb_limit > 0)
			zram->bd_wb_limit -=  1UL << (PAGE_SHIFT - 12);
		spin_unlock(&zram->wb_limit_lock);
next:
		zram_slot_unlock(zram, index);
		release_pp_slot(zram, pps);

		cond_resched();
	}

	if (blk_idx)
		free_block_bdev(zram, blk_idx);

release_init_lock:
	if (page)
		__free_page(page);
	release_pp_ctl(zram, ctl);
	atomic_set(&zram->pp_in_progress, 0);
	up_read(&zram->init_lock);

	return ret;
}

static int decompress_bdev_page(struct zram *zram, struct page *page, u32 index);

static void zram_sync_read(struct work_struct *work)
{
	struct zram_rb_req *req = container_of(work, struct zram_rb_req, work);
	struct bio_vec bv;
	struct bio bio;

	bio_init(&bio, &bv, 1);
	bio_set_dev(&bio, req->zram->bdev);
	bio.bi_opf = REQ_OP_READ;
	bio.bi_iter.bi_sector = req->blk_idx * (PAGE_SIZE >> 9);
	__bio_add_page(&bio, req->page, PAGE_SIZE, 0);
	req->error = submit_bio_wait(&bio);
	bio_uninit(&bio);
}

/*
 * Block layer want one ->make_request_fn to be active at a time
 * so if we use chained IO with parent IO in same context,
 * it's a deadlock. To avoid, it, it uses worker thread context.
 *
 * PAMS repair B: the worker hop is only needed while another ->make_request_fn
 * is already active in this task (current->bio_list != NULL). In a plain
 * process-context read there is nothing to deadlock against, so the read is
 * submitted right here: this removes one full workqueue round trip and its
 * scheduling latency from the synchronous flash read path.
 */
static int read_from_bdev_sync(struct zram *zram, struct page *page, u32 index,
			       unsigned long blk_idx)
{
	struct zram_rb_req req;
	int err;

	if (!current->bio_list) {
		struct bio_vec bv;
		struct bio bio;

		bio_init(&bio, &bv, 1);
		bio_set_dev(&bio, zram->bdev);
		bio.bi_opf = REQ_OP_READ;
		bio.bi_iter.bi_sector = blk_idx * (PAGE_SIZE >> 9);
		__bio_add_page(&bio, page, PAGE_SIZE, 0);
		err = submit_bio_wait(&bio);
		bio_uninit(&bio);

		if (err || !zram->wb_compressed)
			return err;
		return decompress_bdev_page(zram, page, index);
	}

	req.page = page;
	req.zram = zram;
	req.blk_idx = blk_idx;

	INIT_WORK_ONSTACK(&req.work, zram_sync_read);
	queue_work(system_unbound_wq, &req.work);
	flush_work(&req.work);
	destroy_work_on_stack(&req.work);

	if (req.error || !zram->wb_compressed)
		return req.error;

	return decompress_bdev_page(zram, page, index);
}

static int read_from_bdev(struct zram *zram, struct page *page, u32 index,
			  unsigned long blk_idx, struct bio *parent)
{
	atomic64_inc(&zram->stats.bd_reads);
	if (!parent) {
		if (WARN_ON_ONCE(!IS_ENABLED(ZRAM_PARTIAL_IO)))
			return -EIO;
		return read_from_bdev_sync(zram, page, index, blk_idx);
	}
	return read_from_bdev_async(zram, page, index, blk_idx, parent);
}
#else
static inline void reset_bdev(struct zram *zram) {};
static int read_from_bdev(struct zram *zram, struct page *page, u32 index,
			  unsigned long blk_idx, struct bio *parent)
{
	return -EIO;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx) {};
#endif

#ifdef CONFIG_ZRAM_MEMORY_TRACKING

static struct dentry *zram_debugfs_root;

static void zram_debugfs_create(void)
{
	zram_debugfs_root = debugfs_create_dir("zram", NULL);
	zmako_stats_debugfs_create(zram_debugfs_root);
}

static void zram_debugfs_destroy(void)
{
	debugfs_remove_recursive(zram_debugfs_root);
}

static void zram_accessed(struct zram *zram, u32 index)
{
	zram_clear_flag(zram, index, ZRAM_IDLE);
	zram_clear_flag(zram, index, ZRAM_PP_SLOT);
	zram->table[index].ac_time = ktime_get_boottime();
}

static ssize_t read_block_state(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	char *kbuf;
	ssize_t index, written = 0;
	struct zram *zram = file->private_data;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	struct timespec64 ts;

	kbuf = kvmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		kvfree(kbuf);
		return -EINVAL;
	}

	for (index = *ppos; index < nr_pages; index++) {
		int copied;

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		ts = ktime_to_timespec64(zram->table[index].ac_time);
		copied = snprintf(kbuf + written, count,
			"%12zd %12lld.%06lu %c%c%c%c%c%c\n",
			index, (s64)ts.tv_sec,
			ts.tv_nsec / NSEC_PER_USEC,
			zram_test_flag(zram, index, ZRAM_SAME) ? 's' : '.',
			zram_test_flag(zram, index, ZRAM_WB) ? 'w' : '.',
			zram_test_flag(zram, index, ZRAM_HUGE) ? 'h' : '.',
			zram_test_flag(zram, index, ZRAM_IDLE) ? 'i' : '.',
			zram_get_priority(zram, index) ? 'r' : '.',
			zram_test_flag(zram, index,
				       ZRAM_INCOMPRESSIBLE) ? 'n' : '.');

		if (count <= copied) {
			zram_slot_unlock(zram, index);
			break;
		}
		written += copied;
		count -= copied;
next:
		zram_slot_unlock(zram, index);
		*ppos += 1;
	}

	up_read(&zram->init_lock);
	if (copy_to_user(buf, kbuf, written))
		written = -EFAULT;
	kvfree(kbuf);

	return written;
}

static const struct file_operations proc_zram_block_state_op = {
	.open = simple_open,
	.read = read_block_state,
	.llseek = default_llseek,
};

static void zram_debugfs_register(struct zram *zram)
{
	if (!zram_debugfs_root)
		return;

	zram->debugfs_dir = debugfs_create_dir(zram->disk->disk_name,
						zram_debugfs_root);
	debugfs_create_file("block_state", 0400, zram->debugfs_dir,
				zram, &proc_zram_block_state_op);
}

static void zram_debugfs_unregister(struct zram *zram)
{
	debugfs_remove_recursive(zram->debugfs_dir);
}
#else
static void zram_debugfs_create(void) {};
static void zram_debugfs_destroy(void) {};
static void zram_accessed(struct zram *zram, u32 index)
{
	zram_clear_flag(zram, index, ZRAM_IDLE);
};
static void zram_debugfs_register(struct zram *zram) {};
static void zram_debugfs_unregister(struct zram *zram) {};
#endif

/*
 * We switched to per-cpu streams and this attr is not needed anymore.
 * However, we will keep it around for some time, because:
 * a) we may revert per-cpu streams in the future
 * b) it's visible to user space and we need to follow our 2 years
 *    retirement rule; but we already have a number of 'soon to be
 *    altered' attrs, so max_comp_streams need to wait for the next
 *    layoff cycle.
 */
static ssize_t max_comp_streams_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", num_online_cpus());
}

static ssize_t max_comp_streams_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	return len;
}

static void comp_algorithm_set(struct zram *zram, u32 prio, const char *alg)
{
	zram->comp_algs[prio] = alg;
}

static ssize_t __comp_algorithm_show(struct zram *zram, u32 prio, char *buf)
{
	ssize_t sz;

	down_read(&zram->init_lock);
	sz = zcomp_available_show(zram->comp_algs[prio], buf);
	up_read(&zram->init_lock);

	return sz;
}

static int __comp_algorithm_store(struct zram *zram, u32 prio, const char *buf)
{
	const char *alg;
	size_t sz;

	sz = strlen(buf);
	if (sz >= ZRAM_MAX_ALGO_NAME_SZ)
		return -E2BIG;

	alg = zcomp_lookup_backend_name(buf);
	if (!alg)
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		up_write(&zram->init_lock);
		pr_info("Can't change algorithm for initialized device\n");
		return -EBUSY;
	}

	comp_algorithm_set(zram, prio, alg);
	up_write(&zram->init_lock);
	return 0;
}

static void comp_params_reset(struct zram *zram, u32 prio)
{
	struct zcomp_params *params = &zram->params[prio];

	vfree(params->dict);
	params->level = ZCOMP_PARAM_NO_LEVEL;
	params->dict_sz = 0;
	params->dict = NULL;
}

static int comp_params_store(struct zram *zram, u32 prio, s32 level,
			     const char *dict_path)
{
	loff_t sz = 0;
	int ret = 0;

	comp_params_reset(zram, prio);

	if (dict_path) {
		ret = kernel_read_file_from_path(dict_path,
						 &zram->params[prio].dict,
						 &sz,
						 INT_MAX,
						 READING_POLICY);
		if (ret)
			return ret;
	}

	zram->params[prio].dict_sz = sz;
	zram->params[prio].level = level;
	return 0;
}

static ssize_t algorithm_params_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf,
				      size_t len)
{
	s32 prio = ZRAM_PRIMARY_COMP, level = ZCOMP_PARAM_NO_LEVEL;
	char *args, *param, *val, *algo = NULL, *dict_path = NULL;
	struct zram *zram = dev_to_zram(dev);
	int ret;

	args = skip_spaces(buf);
	while (*args) {
		args = next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "priority")) {
			ret = kstrtoint(val, 10, &prio);
			if (ret)
				return ret;
			continue;
		}

		if (!strcmp(param, "level")) {
			ret = kstrtoint(val, 10, &level);
			if (ret)
				return ret;
			continue;
		}

		if (!strcmp(param, "algo")) {
			algo = val;
			continue;
		}

		if (!strcmp(param, "dict")) {
			dict_path = val;
			continue;
		}
	}

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		ret = -EBUSY;
		goto unlock;
	}

	/* Lookup priority by algorithm name */
	if (algo) {
		s32 p;

		prio = -EINVAL;
		for (p = ZRAM_PRIMARY_COMP; p < ZRAM_MAX_COMPS; p++) {
			if (!zram->comp_algs[p])
				continue;

			if (!strcmp(zram->comp_algs[p], algo)) {
				prio = p;
				break;
			}
		}
	}

	if (prio < ZRAM_PRIMARY_COMP || prio >= ZRAM_MAX_COMPS) {
		ret = -EINVAL;
		goto unlock;
	}

	ret = comp_params_store(zram, prio, level, dict_path);
	up_write(&zram->init_lock);
	return ret ? ret : len;

unlock:
	up_write(&zram->init_lock);
	return ret;
}

static ssize_t comp_algorithm_show(struct device *dev,
				   struct device_attribute *attr,
				   char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return __comp_algorithm_show(zram, ZRAM_PRIMARY_COMP, buf);
}

static ssize_t comp_algorithm_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf,
				    size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int ret;

	ret = __comp_algorithm_store(zram, ZRAM_PRIMARY_COMP, buf);
	return ret ? ret : len;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static ssize_t recomp_algorithm_show(struct device *dev,
				     struct device_attribute *attr,
				     char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t sz = 0;
	u32 prio;

	for (prio = ZRAM_SECONDARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2, "#%d: ", prio);
		sz += __comp_algorithm_show(zram, prio, buf + sz);
	}

	return sz;
}

static ssize_t recomp_algorithm_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf,
				      size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int prio = ZRAM_SECONDARY_COMP;
	char *args, *param, *val;
	char *alg = NULL;
	int ret;

	args = skip_spaces(buf);
	while (*args) {
		args = next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "algo")) {
			alg = val;
			continue;
		}

		if (!strcmp(param, "priority")) {
			ret = kstrtoint(val, 10, &prio);
			if (ret)
				return ret;
			continue;
		}
	}

	if (!alg)
		return -EINVAL;

	if (prio < ZRAM_SECONDARY_COMP || prio >= ZRAM_MAX_COMPS)
		return -EINVAL;

	ret = __comp_algorithm_store(zram, prio, alg);
	return ret ? ret : len;
}
#endif

static ssize_t compact_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	zs_compact(zram->mem_pool);
	up_read(&zram->init_lock);

	return len;
}

static ssize_t io_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu 0 %8llu\n",
			(u64)atomic64_read(&zram->stats.failed_reads),
			(u64)atomic64_read(&zram->stats.failed_writes),
			(u64)atomic64_read(&zram->stats.notify_free));
	up_read(&zram->init_lock);

	return ret;
}

static ssize_t mm_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zs_pool_stats pool_stats;
	u64 orig_size, mem_used = 0;
	long max_used;
	ssize_t ret;

	memset(&pool_stats, 0x00, sizeof(struct zs_pool_stats));

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		mem_used = zs_get_total_pages(zram->mem_pool);
		zs_pool_stats(zram->mem_pool, &pool_stats);
	}

	orig_size = atomic64_read(&zram->stats.pages_stored);
	max_used = atomic_long_read(&zram->stats.max_used_pages);

	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu %8llu %8lu %8ld %8llu %8lu %8llu %8llu\n",
			orig_size << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.compr_data_size),
			mem_used << PAGE_SHIFT,
			zram->limit_pages << PAGE_SHIFT,
			max_used << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.same_pages),
			atomic_long_read(&pool_stats.pages_compacted),
			(u64)atomic64_read(&zram->stats.huge_pages),
			(u64)atomic64_read(&zram->stats.huge_pages_since));
	up_read(&zram->init_lock);

	return ret;
}

#ifdef CONFIG_ZRAM_WRITEBACK
#define FOUR_K(x) ((x) * (1 << (PAGE_SHIFT - 12)))
static ssize_t bd_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
		"%8llu %8llu %8llu\n",
			FOUR_K((u64)atomic64_read(&zram->stats.bd_count)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_reads)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_writes)));
	up_read(&zram->init_lock);

	return ret;
}
#endif

static ssize_t debug_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	int version = 1;
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"version: %d\n0 %8llu\n",
			version,
			(u64)atomic64_read(&zram->stats.miss_free));
	up_read(&zram->init_lock);

	return ret;
}

static DEVICE_ATTR_RO(io_stat);
static DEVICE_ATTR_RO(mm_stat);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RO(bd_stat);
#endif
static DEVICE_ATTR_RO(debug_stat);

#ifdef CONFIG_ZRAM_ASYNC_GC
/*
 * Async slot GC -- backport of [RFC PATCH] "zram: support asynchronous GC
 * for lazy slot freeing" by Barry Song (Xiaomi), 2026-04-12,
 * Message-Id <20260412060450.15813-1-baohua@kernel.org>.
 *
 * The original patch targets mainline 2026, where the helpers are named
 * slot_free()/slot_trylock()/slot_unlock()/slot_lock_init()/clear_slot_flag()
 * and the workqueue is system_dfl_wq.  This tree is Linux 4.19.246 with a
 * mainline-like zram driver backported, but it keeps the 4.19 names
 * (zram_free_page(), zram_slot_trylock(), zram_slot_unlock(),
 * zram_slot_lock_init(), zram_clear_flag()) and only has system_wq.
 * The symbol mapping is applied below.
 *
 * NOTE: this is an RFC, NOT a mainline-merged feature.  Upstream later
 * evolved the idea into a zsmalloc deferred-free series (RFC v3, 2026-05).
 * Everything is guarded by CONFIG_ZRAM_ASYNC_GC so it can be turned off
 * with a single config change.
 *
 * Known boundaries of this RFC v1 bitmap design (documented rather than
 * silently "improved" on a device kernel that cannot be runtime-tested
 * in this build environment):
 *  - If zram_slot_trylock() fails inside zram_gc_slots_free(), that bit
 *    is skipped for this pass.  It stays set, with gc_slots still
 *    accounting for it, until a later >200 wake-up or zram_meta_free().
 *    This only delays freeing; it never leaks, because zram_meta_free()
 *    does flush_work() + a full drain before bitmap_free().
 *  - zram_slot_free_notify() is a swap callback and does not take
 *    init_lock.  A concurrent notify between flush_work() and
 *    bitmap_free() is covered by gc_map == NULL checks in every path.
 *  - RFC v3 replaces the bitmap with zsmalloc deferred-free + per-CPU
 *    buffers; that needs a newer zsmalloc API than 4.19 provides, so it
 *    is not applicable to this tree.
 */
#define ZRAM_GC_BATCH_WAKEUP	200
#define ZRAM_GC_DIRECT_LIMIT	30000

static void zram_gc_slots_free(struct zram *zram)
{
	size_t num_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index;

	if (!zram->gc_map)
		return;

	index = find_next_bit(zram->gc_map, num_pages, 0);
	while (index < num_pages) {
		if (zram_slot_trylock(zram, index)) {
			if (test_bit(index, zram->gc_map))
				zram_free_page(zram, index);
			zram_slot_unlock(zram, index);
			cond_resched();
		}
		index = find_next_bit(zram->gc_map, num_pages, index + 1);
	}
}

static void zram_gc_work(struct work_struct *work)
{
	struct zram *zram = container_of(work, struct zram, gc_work);

	zram_gc_slots_free(zram);
}
#endif /* CONFIG_ZRAM_ASYNC_GC */

static void zram_meta_free(struct zram *zram, u64 disksize)
{
	size_t num_pages = disksize >> PAGE_SHIFT;
	size_t index;

	if (!zram->table)
		return;

#ifdef CONFIG_ZRAM_ASYNC_GC
	/*
	 * The GC worker dereferences zram->table / mem_pool, so it must be
	 * stopped and drained before either is torn down.  gc_map is only
	 * non-NULL after a successful zram_meta_alloc(), which is also where
	 * gc_work gets INIT_WORK()'d -- hence flushing only when gc_map set.
	 */
	if (zram->gc_map) {
		flush_work(&zram->gc_work);
		zram_gc_slots_free(zram);
	}
#endif

	/* Free all pages that are still in this zram device */
	for (index = 0; index < num_pages; index++)
		zram_free_page(zram, index);

	zs_destroy_pool(zram->mem_pool);
	vfree(zram->table);
	zram->table = NULL;
#ifdef CONFIG_ZRAM_ASYNC_GC
	bitmap_free(zram->gc_map);
	zram->gc_map = NULL;
#endif
}

static bool zram_meta_alloc(struct zram *zram, u64 disksize)
{
	size_t num_pages, index;

	num_pages = disksize >> PAGE_SHIFT;
	zram->table = vzalloc(array_size(num_pages, sizeof(*zram->table)));
	if (!zram->table)
		return false;

	zram->mem_pool = zs_create_pool(zram->disk->disk_name);
	if (!zram->mem_pool) {
		vfree(zram->table);
		zram->table = NULL;
		return false;
	}

	if (!huge_class_size)
		huge_class_size = zs_huge_class_size(zram->mem_pool);

#ifdef CONFIG_ZRAM_ASYNC_GC
	zram->gc_map = bitmap_zalloc((unsigned int)num_pages, GFP_KERNEL);
	if (!zram->gc_map) {
		zs_destroy_pool(zram->mem_pool);
		vfree(zram->table);
		zram->table = NULL;
		return false;
	}
	atomic64_set(&zram->stats.gc_slots, 0);
	INIT_WORK(&zram->gc_work, zram_gc_work);
#endif

	for (index = 0; index < num_pages; index++)
		zram_slot_lock_init(zram, index);

	return true;
}

static void zram_free_page(struct zram *zram, size_t index)
{
	unsigned long handle;

#ifdef CONFIG_ZRAM_ASYNC_GC
	/*
	 * Every free path (GC worker, direct free, write overwrite) goes
	 * through here.  Clearing the pending bit keeps gc_slots exact and
	 * prevents the GC worker from freeing a slot that has already been
	 * reused by a new write after swap_slot_free_notify().
	 */
	if (zram->gc_map && test_and_clear_bit(index, zram->gc_map))
		atomic64_dec(&zram->stats.gc_slots);
#endif

#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	zram->table[index].ac_time = 0;
#endif

	zram_clear_flag(zram, index, ZRAM_IDLE);
	zram_clear_flag(zram, index, ZRAM_INCOMPRESSIBLE);
	zram_clear_flag(zram, index, ZRAM_PP_SLOT);
	zram_set_priority(zram, index, 0);

	if (zram_test_flag(zram, index, ZRAM_HUGE)) {
		zram_clear_flag(zram, index, ZRAM_HUGE);
		atomic64_dec(&zram->stats.huge_pages);
	}

	if (zram_test_flag(zram, index, ZRAM_WB)) {
		zram_clear_flag(zram, index, ZRAM_WB);
		free_block_bdev(zram, zram_get_handle(zram, index));
		goto out;
	}

	/*
	 * No memory is allocated for same element filled pages.
	 * Simply clear same page flag.
	 */
	if (zram_test_flag(zram, index, ZRAM_SAME)) {
		zram_clear_flag(zram, index, ZRAM_SAME);
		atomic64_dec(&zram->stats.same_pages);
		goto out;
	}

	handle = zram_get_handle(zram, index);
	if (!handle)
		return;

	zs_free(zram->mem_pool, handle);

	atomic64_sub(zram_get_obj_size(zram, index),
		     &zram->stats.compr_data_size);
out:
	atomic64_dec(&zram->stats.pages_stored);
	zram_set_handle(zram, index, 0);
	zram_set_obj_size(zram, index, 0);
}

static int read_same_filled_page(struct zram *zram, struct page *page,
				 u32 index)
{
	void *mem;

	mem = kmap_atomic(page);
	zram_fill_page(mem, PAGE_SIZE, zram_get_handle(zram, index));
	kunmap_atomic(mem);
	return 0;
}

static int read_incompressible_page(struct zram *zram, struct page *page,
				    u32 index)
{
	unsigned long handle;
	void *src, *dst;

	handle = zram_get_handle(zram, index);
	src = zs_obj_read_begin(zram->mem_pool, handle, NULL);
	dst = kmap_atomic(page);
	copy_page(dst, src);
	kunmap_atomic(dst);
	zs_obj_read_end(zram->mem_pool, handle, src);

	return 0;
}

static int read_compressed_page(struct zram *zram, struct page *page, u32 index)
{
	struct zcomp_strm *zstrm;
	unsigned long handle;
	unsigned int size;
	void *src, *dst;
	int ret, prio;

	handle = zram_get_handle(zram, index);
	size = zram_get_obj_size(zram, index);
	prio = zram_get_priority(zram, index);

	zstrm = zcomp_stream_get(zram->comps[prio]);
	src = zs_obj_read_begin(zram->mem_pool, handle, zstrm->local_copy);
	dst = kmap_atomic(page);
	ret = zcomp_decompress(zram->comps[prio], zstrm, src, size, dst);
	kunmap_atomic(dst);
	zs_obj_read_end(zram->mem_pool, handle, src);
	zcomp_stream_put(zstrm);

	return ret;
}

#ifdef CONFIG_ZRAM_WRITEBACK
static int read_from_zspool_raw(struct zram *zram, struct page *page, u32 index)
{
	struct zcomp_strm *zstrm;
	unsigned long handle;
	unsigned int size;
	void *src, *dst;

	if (zram_test_flag(zram, index, ZRAM_HUGE))
		return read_incompressible_page(zram, page, index);

	handle = zram_get_handle(zram, index);
	size = zram_get_obj_size(zram, index);

	/*
	 * We need the stream just for ->local_copy buffer, in case the
	 * object spans two physical pages. No decompression happens here.
	 */
	zstrm = zcomp_stream_get(zram->comps[ZRAM_PRIMARY_COMP]);
	src = zs_obj_read_begin(zram->mem_pool, handle, zstrm->local_copy);
	dst = kmap_atomic(page);
	memcpy(dst, src, size);
	kunmap_atomic(dst);
	zs_obj_read_end(zram->mem_pool, handle, src);
	zcomp_stream_put(zstrm);

	return 0;
}
#endif

/*
 * Reads (decompresses if needed) a page from zspool (zsmalloc).
 * Corresponding ZRAM slot should be locked.
 */
static int zram_read_from_zspool(struct zram *zram, struct page *page,
				 u32 index)
{
	if (zram_test_flag(zram, index, ZRAM_SAME) ||
	    !zram_get_handle(zram, index))
		return read_same_filled_page(zram, page, index);

	if (!zram_test_flag(zram, index, ZRAM_HUGE))
		return read_compressed_page(zram, page, index);
	else
		return read_incompressible_page(zram, page, index);
}

static int zram_read_page(struct zram *zram, struct page *page, u32 index,
			  struct bio *parent)
{
	int ret;

	zram_slot_lock(zram, index);
	if (!zram_test_flag(zram, index, ZRAM_WB)) {
		/* Slot should be locked through out the function call */
		ret = zram_read_from_zspool(zram, page, index);
		zram_slot_unlock(zram, index);
	} else {
		unsigned long blk_idx = zram_get_handle(zram, index);

		/*
		 * The slot should be unlocked before reading from the backing
		 * device.
		 */
		zram_slot_unlock(zram, index);

		ret = read_from_bdev(zram, page, index, blk_idx, parent);
	}

	/* Should NEVER happen. Return bio error if it does. */
	if (WARN_ON(ret < 0))
		pr_err("Decompression failed! err=%d, page=%u\n", ret, index);

	return ret;
}

/*
 * Use a temporary buffer to decompress the page, as the decompressor
 * always expects a full page for the output.
 */
static int zram_bvec_read_partial(struct zram *zram, struct bio_vec *bvec,
				  u32 index, int offset)
{
	struct page *page = alloc_page(GFP_NOIO);
	int ret;

	if (!page)
		return -ENOMEM;
	ret = zram_read_page(zram, page, index, NULL);
	if (likely(!ret))
		memcpy_to_bvec(bvec, page_address(page) + offset);
	__free_page(page);
	return ret;
}

static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
			  u32 index, int offset, struct bio *bio)
{
	if (is_partial_io(bvec))
		return zram_bvec_read_partial(zram, bvec, index, offset);
	return zram_read_page(zram, bvec->bv_page, index, bio);
}

static int write_same_filled_page(struct zram *zram, unsigned long fill,
				  u32 index)
{
	zram_slot_lock(zram, index);
	zram_set_flag(zram, index, ZRAM_SAME);
	zram_set_handle(zram, index, fill);
	zram_slot_unlock(zram, index);

	atomic64_inc(&zram->stats.same_pages);
	atomic64_inc(&zram->stats.pages_stored);

	return 0;
}

static int write_incompressible_page(struct zram *zram, struct page *page,
				     u32 index)
{
	unsigned long handle;
	void *src;

	/*
	 * This function is called from preemptible context so we don't need
	 * to do optimistic and fallback to pessimistic handle allocation,
	 * like we do for compressible pages.
	 */
	handle = zs_malloc(zram->mem_pool, PAGE_SIZE,
			   GFP_NOIO | __GFP_NOWARN |
			   __GFP_HIGHMEM | __GFP_MOVABLE);
	if (IS_ERR_VALUE(handle))
		return PTR_ERR((void *)handle);

	if (!zram_can_store_page(zram)) {
		zs_free(zram->mem_pool, handle);
		return -ENOMEM;
	}

	src = kmap_atomic(page);
	zs_obj_write(zram->mem_pool, handle, src, PAGE_SIZE);
	kunmap_atomic(src);

	zram_slot_lock(zram, index);
	zram_set_flag(zram, index, ZRAM_HUGE);
	zram_set_handle(zram, index, handle);
	zram_set_obj_size(zram, index, PAGE_SIZE);
	zram_slot_unlock(zram, index);

	atomic64_add(PAGE_SIZE, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.huge_pages);
	atomic64_inc(&zram->stats.huge_pages_since);
	atomic64_inc(&zram->stats.pages_stored);

	return 0;
}

static int zram_write_page(struct zram *zram, struct page *page, u32 index)
{
	int ret = 0;
	unsigned long handle;
	unsigned int comp_len;
	void *mem;
	struct zcomp_strm *zstrm;
	unsigned long element;
	bool same_filled;

	/* First, free memory allocated to this slot (if any) */
	zram_slot_lock(zram, index);
	zram_free_page(zram, index);
	zram_slot_unlock(zram, index);

	mem = kmap_atomic(page);
	same_filled = page_same_filled(mem, &element);
	kunmap_atomic(mem);
	if (same_filled)
		return write_same_filled_page(zram, element, index);

	zstrm = zcomp_stream_get(zram->comps[ZRAM_PRIMARY_COMP]);
	mem = kmap_atomic(page);
	ret = zcomp_compress(zram->comps[ZRAM_PRIMARY_COMP], zstrm,
			     mem, &comp_len);
	kunmap_atomic(mem);

	if (unlikely(ret)) {
		zcomp_stream_put(zstrm);
		pr_err("Compression failed! err=%d\n", ret);
		return ret;
	}

	if (comp_len >= huge_class_size) {
		zcomp_stream_put(zstrm);
		return write_incompressible_page(zram, page, index);
	}

	handle = zs_malloc(zram->mem_pool, comp_len,
			   GFP_NOIO | __GFP_NOWARN |
			   __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_CMA);
	if (IS_ERR_VALUE(handle)) {
		zcomp_stream_put(zstrm);
		return PTR_ERR((void *)handle);
	}

	if (!zram_can_store_page(zram)) {
		zcomp_stream_put(zstrm);
		zs_free(zram->mem_pool, handle);
		return -ENOMEM;
	}

	zs_obj_write(zram->mem_pool, handle, zstrm->buffer, comp_len);
	zcomp_stream_put(zstrm);

	zram_slot_lock(zram, index);
	zram_set_handle(zram, index, handle);
	zram_set_obj_size(zram, index, comp_len);
	zram_slot_unlock(zram, index);

	/* Update stats */
	atomic64_inc(&zram->stats.pages_stored);
	atomic64_add(comp_len, &zram->stats.compr_data_size);

	return ret;
}

/*
 * This is a partial IO. Read the full page before writing the changes.
 */
static int zram_bvec_write_partial(struct zram *zram, struct bio_vec *bvec,
				   u32 index, int offset, struct bio *bio)
{
	struct page *page = alloc_page(GFP_NOIO);
	int ret;

	if (!page)
		return -ENOMEM;

	ret = zram_read_page(zram, page, index, bio);
	if (!ret) {
		memcpy_from_bvec(page_address(page) + offset, bvec);
		ret = zram_write_page(zram, page, index);
	}
	__free_page(page);
	return ret;
}

static int zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
			   u32 index, int offset, struct bio *bio)
{
	if (is_partial_io(bvec))
		return zram_bvec_write_partial(zram, bvec, index, offset, bio);
	return zram_write_page(zram, bvec->bv_page, index);
}

#ifdef CONFIG_ZRAM_MULTI_COMP
#define RECOMPRESS_IDLE		(1 << 0)
#define RECOMPRESS_HUGE		(1 << 1)

static int scan_slots_for_recompress(struct zram *zram, u32 mode, u32 prio_max,
				     struct zram_pp_ctl *ctl)
{
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index;

	for (index = 0; index < nr_pages; index++) {
		bool ok = true;

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		if (mode & RECOMPRESS_IDLE &&
		    !zram_test_flag(zram, index, ZRAM_IDLE))
			goto next;

		if (mode & RECOMPRESS_HUGE &&
		    !zram_test_flag(zram, index, ZRAM_HUGE))
			goto next;

		if (zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME) ||
		    zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
			goto next;

		/* Already compressed with same of higher priority */
		if (zram_get_priority(zram, index) + 1 >= prio_max)
			goto next;

		ok = place_pp_slot(zram, ctl, index);
next:
		zram_slot_unlock(zram, index);
		if (!ok)
			break;
	}

	return 0;
}

/*
 * This function will decompress (unless it's ZRAM_HUGE) the page and then
 * attempt to compress it using provided compression algorithm priority
 * (which is potentially more effective).
 *
 * Corresponding ZRAM slot should be locked.
 */
static int recompress_slot(struct zram *zram, u32 index, struct page *page,
			   u64 *num_recomp_pages, u32 threshold, u32 prio,
			   u32 prio_max)
{
	struct zcomp_strm *zstrm = NULL;
	unsigned long handle_old;
	unsigned long handle_new;
	unsigned int comp_len_old;
	unsigned int comp_len_new;
	unsigned int class_index_old;
	unsigned int class_index_new;
	void *src;
	int ret = 0;

	handle_old = zram_get_handle(zram, index);
	if (!handle_old)
		return -EINVAL;

	comp_len_old = zram_get_obj_size(zram, index);
	/*
	 * Do not recompress objects that are already "small enough".
	 */
	if (comp_len_old < threshold)
		return 0;

	ret = zram_read_from_zspool(zram, page, index);
	if (ret)
		return ret;

	/*
	 * We touched this entry so mark it as non-IDLE. This makes sure that
	 * we don't preserve IDLE flag and don't incorrectly pick this entry
	 * for different post-processing type (e.g. writeback).
	 */
	zram_clear_flag(zram, index, ZRAM_IDLE);

	class_index_old = zs_lookup_class_index(zram->mem_pool, comp_len_old);

	prio = max(prio, zram_get_priority(zram, index) + 1);
	/*
	 * Recompression slots scan should not select slots that are
	 * already compressed with a higher priority algorithm, but
	 * just in case
	 */
	if (prio >= prio_max)
		return 0;

	/*
	 * Iterate the secondary comp algorithms list (in order of priority)
	 * and try to recompress the page.
	 */
	for (; prio < prio_max; prio++) {
		if (!zram->comps[prio])
			continue;

		zstrm = zcomp_stream_get(zram->comps[prio]);
		src = kmap_atomic(page);
		ret = zcomp_compress(zram->comps[prio], zstrm,
				     src, &comp_len_new);
		kunmap_atomic(src);

		if (ret) {
			zcomp_stream_put(zstrm);
			zstrm = NULL;
			break;
		}

		class_index_new = zs_lookup_class_index(zram->mem_pool,
							comp_len_new);

		/* Continue until we make progress */
		if (class_index_new >= class_index_old ||
		    (threshold && comp_len_new >= threshold)) {
			zcomp_stream_put(zstrm);
			zstrm = NULL;
			continue;
		}

		/* Recompression was successful so break out */
		break;
	}

	/*
	 * Decrement the limit (if set) on pages we can recompress, even
	 * when current recompression was unsuccessful or did not compress
	 * the page below the threshold, because we still spent resources
	 * on it.
	 */
	if (*num_recomp_pages)
		*num_recomp_pages -= 1;

	/* Compression error */
	if (ret)
		return ret;

	if (!zstrm) {
		/*
		 * Secondary algorithms failed to re-compress the page
		 * in a way that would save memory.
		 *
		 * Mark the object incompressible if the max-priority
		 * algorithm couldn't re-compress it.
		 */
		if (prio < zram->num_active_comps)
			return 0;
		zram_set_flag(zram, index, ZRAM_INCOMPRESSIBLE);
		return 0;
	}

	/*
	 * We are holding per-CPU stream mutex and entry lock so better
	 * avoid direct reclaim.  Allocation error is not fatal since
	 * we still have the old object in the mem_pool.
	 */
	handle_new = zs_malloc(zram->mem_pool, comp_len_new,
			       GFP_NOIO | __GFP_NOWARN |
			       __GFP_HIGHMEM | __GFP_MOVABLE);
	if (IS_ERR_VALUE(handle_new)) {
		zcomp_stream_put(zstrm);
		return PTR_ERR((void *)handle_new);
	}

	zs_obj_write(zram->mem_pool, handle_new, zstrm->buffer, comp_len_new);
	zcomp_stream_put(zstrm);

	zram_free_page(zram, index);
	zram_set_handle(zram, index, handle_new);
	zram_set_obj_size(zram, index, comp_len_new);
	zram_set_priority(zram, index, prio);

	atomic64_add(comp_len_new, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.pages_stored);

	return 0;
}

static ssize_t recompress_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	char *args, *param, *val, *algo = NULL;
	u64 num_recomp_pages = ULLONG_MAX;
	struct zram_pp_ctl *ctl = NULL;
	struct zram_pp_slot *pps;
	u32 mode = 0, threshold = 0;
	u32 prio, prio_max;
	struct page *page = NULL;
	ssize_t ret;

	prio = ZRAM_SECONDARY_COMP;
	prio_max = zram->num_active_comps;

	args = skip_spaces(buf);
	while (*args) {
		args = next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "type")) {
			if (!strcmp(val, "idle"))
				mode = RECOMPRESS_IDLE;
			if (!strcmp(val, "huge"))
				mode = RECOMPRESS_HUGE;
			if (!strcmp(val, "huge_idle"))
				mode = RECOMPRESS_IDLE | RECOMPRESS_HUGE;
			continue;
		}

		if (!strcmp(param, "max_pages")) {
			/*
			 * Limit the number of entries (pages) we attempt to
			 * recompress.
			 */
			ret = kstrtoull(val, 10, &num_recomp_pages);
			if (ret)
				return ret;
			continue;
		}

		if (!strcmp(param, "threshold")) {
			/*
			 * We will re-compress only idle objects equal or
			 * greater in size than watermark.
			 */
			ret = kstrtouint(val, 10, &threshold);
			if (ret)
				return ret;
			continue;
		}

		if (!strcmp(param, "algo")) {
			algo = val;
			continue;
		}

		if (!strcmp(param, "priority")) {
			ret = kstrtouint(val, 10, &prio);
			if (ret)
				return ret;

			if (prio == ZRAM_PRIMARY_COMP)
				prio = ZRAM_SECONDARY_COMP;

			prio_max = prio + 1;
			continue;
		}
	}

	if (threshold >= huge_class_size)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	/* Do not permit concurrent post-processing actions. */
	if (atomic_xchg(&zram->pp_in_progress, 1)) {
		up_read(&zram->init_lock);
		return -EAGAIN;
	}

	if (algo) {
		bool found = false;

		for (; prio < ZRAM_MAX_COMPS; prio++) {
			if (!zram->comp_algs[prio])
				continue;

			if (!strcmp(zram->comp_algs[prio], algo)) {
				prio_max = prio + 1;
				found = true;
				break;
			}
		}

		if (!found) {
			ret = -EINVAL;
			goto release_init_lock;
		}
	}

	prio_max = min(prio_max, (u32)zram->num_active_comps);
	if (prio >= prio_max) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	ctl = init_pp_ctl();
	if (!ctl) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	scan_slots_for_recompress(zram, mode, prio_max, ctl);

	ret = len;
	while ((pps = select_pp_slot(ctl))) {
		int err = 0;

		if (!num_recomp_pages)
			break;

		zram_slot_lock(zram, pps->index);
		if (!zram_test_flag(zram, pps->index, ZRAM_PP_SLOT))
			goto next;

		err = recompress_slot(zram, pps->index, page,
				      &num_recomp_pages, threshold,
				      prio, prio_max);
next:
		zram_slot_unlock(zram, pps->index);
		release_pp_slot(zram, pps);

		if (err) {
			ret = err;
			break;
		}

		cond_resched();
	}

release_init_lock:
	if (page)
		__free_page(page);
	release_pp_ctl(zram, ctl);
	atomic_set(&zram->pp_in_progress, 0);
	up_read(&zram->init_lock);
	return ret;
}
#endif

static void zram_bio_discard(struct zram *zram, struct bio *bio)
{
	size_t n = bio->bi_iter.bi_size;
	u32 index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	u32 offset = (bio->bi_iter.bi_sector & (SECTORS_PER_PAGE - 1)) <<
			SECTOR_SHIFT;

	/*
	 * zram manages data in physical block size units. Because logical block
	 * size isn't identical with physical block size on some arch, we
	 * could get a discard request pointing to a specific offset within a
	 * certain physical block.  Although we can handle this request by
	 * reading that physiclal block and decompressing and partially zeroing
	 * and re-compressing and then re-storing it, this isn't reasonable
	 * because our intent with a discard request is to save memory.  So
	 * skipping this logical block is appropriate here.
	 */
	if (offset) {
		if (n <= (PAGE_SIZE - offset))
			goto end_bio;

		n -= (PAGE_SIZE - offset);
		index++;
	}

	while (n >= PAGE_SIZE) {
		zram_slot_lock(zram, index);
		zram_free_page(zram, index);
		zram_slot_unlock(zram, index);
		atomic64_inc(&zram->stats.notify_free);
		index++;
		n -= PAGE_SIZE;
	}

end_bio:
	bio_endio(bio);
}

/*
 * Returns errno if it has some problem. Otherwise return 0 or 1.
 * Returns 0 if IO request was done synchronously
 * Returns 1 if IO request was successfully submitted.
 */
static int zram_bvec_rw(struct zram *zram, struct bio_vec *bvec, u32 index,
			int offset, unsigned int op, struct bio *bio)
{
	unsigned long start_time = jiffies;
	struct request_queue *q = zram->disk->queue;
	int ret;

	generic_start_io_acct(q, op, bvec->bv_len >> SECTOR_SHIFT,
			&zram->disk->part0);

	if (!op_is_write(op)) {
		ret = zram_bvec_read(zram, bvec, index, offset, bio);
		if (unlikely(ret < 0)) {
			atomic64_inc(&zram->stats.failed_reads);
			return ret;
		}
		flush_dcache_page(bvec->bv_page);
	} else {
		ret = zram_bvec_write(zram, bvec, index, offset, bio);
		if (unlikely(ret < 0)) {
			atomic64_inc(&zram->stats.failed_writes);
			return ret;
		}
	}

	generic_end_io_acct(q, op, &zram->disk->part0, start_time);

	zram_slot_lock(zram, index);
	zram_accessed(zram, index);
	zram_slot_unlock(zram, index);
	return 0;
}

static void __zram_make_request(struct zram *zram, struct bio *bio)
{
	int offset;
	u32 index;
	struct bio_vec bvec;
	struct bvec_iter iter;

	index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (bio->bi_iter.bi_sector &
		  (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	bio_for_each_segment(bvec, bio, iter) {
		struct bio_vec bv = bvec;
		unsigned int unwritten = bvec.bv_len;

		do {
			bv.bv_len = min_t(unsigned int, PAGE_SIZE - offset,
							unwritten);
			if (zram_bvec_rw(zram, &bv, index, offset,
					 bio_op(bio), bio) < 0)
				goto out;

			bv.bv_offset += bv.bv_len;
			unwritten -= bv.bv_len;

			update_position(&index, &offset, &bv);
		} while (unwritten);
	}

	bio_endio(bio);
	return;

out:
	bio_io_error(bio);
}

/*
 * Handler function for all zram I/O requests.
 */
static blk_qc_t zram_make_request(struct request_queue *queue, struct bio *bio)
{
	struct zram *zram = bio->bi_disk->private_data;

	switch (bio_op(bio)) {
	case REQ_OP_READ:
	case REQ_OP_WRITE:
		__zram_make_request(zram, bio);
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		zram_bio_discard(zram, bio);
		break;
	default:
		WARN_ON_ONCE(1);
		bio_endio(bio);
	}
	return BLK_QC_T_NONE;
}

#ifdef CONFIG_ZRAM_ASYNC_GC
/*
 * Called with the slot lock held.  On failure the caller frees the slot
 * synchronously, so a failed trylock never leaves a bit set in gc_map.
 */
static bool try_slot_lazy_free(struct zram *zram, unsigned long index)
{
	if (!zram->gc_map)
		return false;

	/* Too many pending lazy-free slots: fall back to direct free. */
	if (atomic64_read(&zram->stats.gc_slots) > ZRAM_GC_DIRECT_LIMIT)
		return false;
	if (test_and_set_bit(index, zram->gc_map))
		return false;
	/* Enough accumulated work: wake the GC worker. */
	if (atomic64_inc_return(&zram->stats.gc_slots) > ZRAM_GC_BATCH_WAKEUP)
		queue_work(system_wq, &zram->gc_work);
	return true;
}
#endif

static void zram_slot_free_notify(struct block_device *bdev,
				unsigned long index)
{
	struct zram *zram;

	zram = bdev->bd_disk->private_data;

	atomic64_inc(&zram->stats.notify_free);
	if (!zram_slot_trylock(zram, index)) {
		atomic64_inc(&zram->stats.miss_free);
		return;
	}

#ifdef CONFIG_ZRAM_ASYNC_GC
	if (!try_slot_lazy_free(zram, index))
#endif
		zram_free_page(zram, index);
	zram_slot_unlock(zram, index);
}

static void zram_comp_params_reset(struct zram *zram)
{
	u32 prio;

	for (prio = ZRAM_PRIMARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		comp_params_reset(zram, prio);
	}
}

static void zram_destroy_comps(struct zram *zram)
{
	u32 prio;

	for (prio = ZRAM_PRIMARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		struct zcomp *comp = zram->comps[prio];

		zram->comps[prio] = NULL;
		if (!comp)
			continue;
		zcomp_destroy(comp);
		zram->num_active_comps--;
	}

	for (prio = ZRAM_PRIMARY_COMP; prio < ZRAM_MAX_COMPS; prio++)
		zram->comp_algs[prio] = NULL;

	zram_comp_params_reset(zram);
}

static void zram_reset_device(struct zram *zram)
{
	down_write(&zram->init_lock);

	zram->limit_pages = 0;

	set_capacity(zram->disk, 0);
	part_stat_set_all(&zram->disk->part0, 0);

	/* I/O operation under all of CPU are done so let's free */
	zram_meta_free(zram, zram->disksize);
	zram->disksize = 0;
	zram_destroy_comps(zram);
	memset(&zram->stats, 0, sizeof(zram->stats));
	atomic_set(&zram->pp_in_progress, 0);
	reset_bdev(zram);

	comp_algorithm_set(zram, ZRAM_PRIMARY_COMP, default_compressor);
	up_write(&zram->init_lock);
}

static ssize_t disksize_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 disksize;
	struct zcomp *comp;
	struct zram *zram = dev_to_zram(dev);
	int err;
	u32 prio;

	disksize = memparse(buf, NULL);
	if (!disksize)
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Cannot change disksize for initialized device\n");
		err = -EBUSY;
		goto out_unlock;
	}

	disksize = PAGE_ALIGN(disksize);
	if (!zram_meta_alloc(zram, disksize)) {
		err = -ENOMEM;
		goto out_unlock;
	}

	for (prio = ZRAM_PRIMARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		comp = zcomp_create(zram->comp_algs[prio],
				    &zram->params[prio]);
		if (IS_ERR(comp)) {
			pr_err("Cannot initialise %s compressing backend\n",
			       zram->comp_algs[prio]);
			err = PTR_ERR(comp);
			goto out_free_comps;
		}

		zram->comps[prio] = comp;
		zram->num_active_comps++;
	}
	zram->disksize = disksize;
	set_capacity(zram->disk, zram->disksize >> SECTOR_SHIFT);

	revalidate_disk(zram->disk);
	up_write(&zram->init_lock);

	return len;

out_free_comps:
	zram_destroy_comps(zram);
	zram_meta_free(zram, disksize);
out_unlock:
	up_write(&zram->init_lock);
	return err;
}

static ssize_t reset_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int ret;
	unsigned short do_reset;
	struct zram *zram;
	struct block_device *bdev;

	ret = kstrtou16(buf, 10, &do_reset);
	if (ret)
		return ret;

	if (!do_reset)
		return -EINVAL;

	zram = dev_to_zram(dev);
	bdev = bdget_disk(zram->disk, 0);
	if (!bdev)
		return -ENOMEM;

	mutex_lock(&bdev->bd_mutex);
	/* Do not reset an active device or claimed device */
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_mutex);
		bdput(bdev);
		return -EBUSY;
	}

	/* From now on, anyone can't open /dev/zram[0-9] */
	zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	/* Make sure all the pending I/O are finished */
	sync_blockdev(bdev);
	zram_reset_device(zram);
	revalidate_disk(zram->disk);
	bdput(bdev);

	mutex_lock(&bdev->bd_mutex);
	zram->claim = false;
	mutex_unlock(&bdev->bd_mutex);

	return len;
}

static int zram_open(struct block_device *bdev, fmode_t mode)
{
	int ret = 0;
	struct zram *zram;

	WARN_ON(!mutex_is_locked(&bdev->bd_mutex));

	zram = bdev->bd_disk->private_data;
	/* zram was claimed to reset so open request fails */
	if (zram->claim)
		ret = -EBUSY;

	return ret;
}

static const struct block_device_operations zram_devops = {
	.open = zram_open,
	.swap_slot_free_notify = zram_slot_free_notify,
	.owner = THIS_MODULE
};

static DEVICE_ATTR_WO(compact);
static DEVICE_ATTR_RW(disksize);
static DEVICE_ATTR_RO(initstate);
static DEVICE_ATTR_WO(reset);
static DEVICE_ATTR_WO(mem_limit);
static DEVICE_ATTR_WO(mem_used_max);
static DEVICE_ATTR_WO(idle);
static DEVICE_ATTR_RW(max_comp_streams);
static DEVICE_ATTR_RW(comp_algorithm);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RW(backing_dev);
static DEVICE_ATTR_WO(writeback);
static DEVICE_ATTR_RW(writeback_limit);
static DEVICE_ATTR_RW(writeback_limit_enable);
static DEVICE_ATTR_RW(compressed_writeback);
#endif
#ifdef CONFIG_ZRAM_MULTI_COMP
static DEVICE_ATTR_RW(recomp_algorithm);
static DEVICE_ATTR_WO(recompress);
#endif
static DEVICE_ATTR_WO(algorithm_params);

static struct attribute *zram_disk_attrs[] = {
	&dev_attr_disksize.attr,
	&dev_attr_initstate.attr,
	&dev_attr_reset.attr,
	&dev_attr_compact.attr,
	&dev_attr_mem_limit.attr,
	&dev_attr_mem_used_max.attr,
	&dev_attr_idle.attr,
	&dev_attr_max_comp_streams.attr,
	&dev_attr_comp_algorithm.attr,
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_backing_dev.attr,
	&dev_attr_writeback.attr,
	&dev_attr_writeback_limit.attr,
	&dev_attr_writeback_limit_enable.attr,
	&dev_attr_compressed_writeback.attr,
#endif
	&dev_attr_io_stat.attr,
	&dev_attr_mm_stat.attr,
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_bd_stat.attr,
#endif
	&dev_attr_debug_stat.attr,
#ifdef CONFIG_ZRAM_MULTI_COMP
	&dev_attr_recomp_algorithm.attr,
	&dev_attr_recompress.attr,
#endif
	&dev_attr_algorithm_params.attr,
	NULL,
};

ATTRIBUTE_GROUPS(zram_disk);

/*
 * Allocate and initialize new zram device. the function returns
 * '>= 0' device_id upon success, and negative value otherwise.
 */
static int zram_add(void)
{
	struct zram *zram;
	struct request_queue *queue;
	int ret, device_id;

	zram = kzalloc(sizeof(struct zram), GFP_KERNEL);
	if (!zram)
		return -ENOMEM;

	ret = idr_alloc(&zram_index_idr, zram, 0, 0, GFP_KERNEL);
	if (ret < 0)
		goto out_free_dev;
	device_id = ret;

	init_rwsem(&zram->init_lock);
#ifdef CONFIG_ZRAM_WRITEBACK
	spin_lock_init(&zram->wb_limit_lock);
	zram->wb_compressed = true;
	/*
	 * PAMS repair B: shared high-priority unbound workqueue for the deferred
	 * flash decompress path, plus a slab cache that reuses the
	 * backing-device read request objects. Both are best-effort: on failure
	 * we keep using system_highpri_wq and plain kmalloc.
	 */
	zram_rb_cache_get();
	if (!zram_rb_wq)
		zram_rb_wq = alloc_workqueue("zram-rb",
					     WQ_HIGHPRI | WQ_UNBOUND |
					     WQ_MEM_RECLAIM, 0);
#endif
	queue = blk_alloc_queue(GFP_KERNEL);
	if (!queue) {
		pr_err("Error allocating disk queue for device %d\n",
			device_id);
		ret = -ENOMEM;
		goto out_free_idr;
	}

	blk_queue_make_request(queue, zram_make_request);

	/* gendisk structure */
	zram->disk = alloc_disk(1);
	if (!zram->disk) {
		pr_err("Error allocating disk structure for device %d\n",
			device_id);
		ret = -ENOMEM;
		goto out_free_queue;
	}

	zram->disk->major = zram_major;
	zram->disk->first_minor = device_id;
	zram->disk->fops = &zram_devops;
	zram->disk->queue = queue;
	zram->disk->private_data = zram;
	snprintf(zram->disk->disk_name, 16, "zram%d", device_id);
	atomic_set(&zram->pp_in_progress, 0);
	zram_comp_params_reset(zram);
	comp_algorithm_set(zram, ZRAM_PRIMARY_COMP, default_compressor);

	/* Actual capacity set using sysfs (/sys/block/zram<id>/disksize */
	set_capacity(zram->disk, 0);
	/* zram devices sort of resembles non-rotational disks */
	blk_queue_flag_set(QUEUE_FLAG_NONROT, zram->disk->queue);
	blk_queue_flag_clear(QUEUE_FLAG_ADD_RANDOM, zram->disk->queue);

	/*
	 * To ensure that we always get PAGE_SIZE aligned
	 * and n*PAGE_SIZED sized I/O requests.
	 */
	blk_queue_physical_block_size(zram->disk->queue, PAGE_SIZE);
	blk_queue_logical_block_size(zram->disk->queue,
					ZRAM_LOGICAL_BLOCK_SIZE);
	blk_queue_io_min(zram->disk->queue, PAGE_SIZE);
	blk_queue_io_opt(zram->disk->queue, PAGE_SIZE);
	zram->disk->queue->limits.discard_granularity = PAGE_SIZE;
	blk_queue_max_discard_sectors(zram->disk->queue, UINT_MAX);
	blk_queue_flag_set(QUEUE_FLAG_DISCARD, zram->disk->queue);

	/*
	 * zram_bio_discard() will clear all logical blocks if logical block
	 * size is identical with physical block size(PAGE_SIZE). But if it is
	 * different, we will skip discarding some parts of logical blocks in
	 * the part of the request range which isn't aligned to physical block
	 * size.  So we can't ensure that all discarded logical blocks are
	 * zeroed.
	 */
	if (ZRAM_LOGICAL_BLOCK_SIZE == PAGE_SIZE)
		blk_queue_max_write_zeroes_sectors(zram->disk->queue, UINT_MAX);

	zram->disk->queue->backing_dev_info->capabilities |= BDI_CAP_STABLE_WRITES;
	device_add_disk(NULL, zram->disk, zram_disk_groups);

	zram_debugfs_register(zram);
	pr_info("Added device: %s\n", zram->disk->disk_name);
	return device_id;

out_free_queue:
	blk_cleanup_queue(queue);
out_free_idr:
	idr_remove(&zram_index_idr, device_id);
out_free_dev:
	kfree(zram);
	return ret;
}

static int zram_remove(struct zram *zram)
{
	struct block_device *bdev;
	bool claimed;

	bdev = bdget_disk(zram->disk, 0);
	if (!bdev)
		return -ENOMEM;

	mutex_lock(&bdev->bd_mutex);
	if (bdev->bd_openers) {
		mutex_unlock(&bdev->bd_mutex);
		bdput(bdev);
		return -EBUSY;
	}

	claimed = zram->claim;
	if (!claimed)
		zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	zram_debugfs_unregister(zram);

	if (claimed) {
		/*
		 * If we were claimed by reset_store(), del_gendisk() will
		 * wait until reset_store() is done, so nothing need to do.
		 */
		;
	} else {
		/* Make sure all the pending I/O are finished */
		sync_blockdev(bdev);
		zram_reset_device(zram);
	}
	bdput(bdev);

	pr_info("Removed device: %s\n", zram->disk->disk_name);

	del_gendisk(zram->disk);
	blk_cleanup_queue(zram->disk->queue);

	/* del_gendisk drains pending reset_store */
	WARN_ON_ONCE(claimed && zram->claim);


	/*
	 * disksize_store() may be called in between zram_reset_device()
	 * and del_gendisk(), so run the last reset to avoid leaking
	 * anything allocated with disksize_store()
	 */
	zram_reset_device(zram);

	put_disk(zram->disk);
	kfree(zram);
	return 0;
}

/* zram-control sysfs attributes */

/*
 * NOTE: hot_add attribute is not the usual read-only sysfs attribute. In a
 * sense that reading from this file does alter the state of your system -- it
 * creates a new un-initialized zram device and returns back this device's
 * device_id (or an error code if it fails to create a new device).
 */
static ssize_t hot_add_show(struct class *class,
			struct class_attribute *attr,
			char *buf)
{
	int ret;

	mutex_lock(&zram_index_mutex);
	ret = zram_add();
	mutex_unlock(&zram_index_mutex);

	if (ret < 0)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", ret);
}
static struct class_attribute class_attr_hot_add =
	__ATTR(hot_add, 0400, hot_add_show, NULL);

static ssize_t hot_remove_store(struct class *class,
			struct class_attribute *attr,
			const char *buf,
			size_t count)
{
	struct zram *zram;
	int ret, dev_id;

	/* dev_id is gendisk->first_minor, which is `int' */
	ret = kstrtoint(buf, 10, &dev_id);
	if (ret)
		return ret;
	if (dev_id < 0)
		return -EINVAL;

	mutex_lock(&zram_index_mutex);

	zram = idr_find(&zram_index_idr, dev_id);
	if (zram) {
		ret = zram_remove(zram);
		if (!ret)
			idr_remove(&zram_index_idr, dev_id);
	} else {
		ret = -ENODEV;
	}

	mutex_unlock(&zram_index_mutex);
	return ret ? ret : count;
}
static CLASS_ATTR_WO(hot_remove);

static struct attribute *zram_control_class_attrs[] = {
	&class_attr_hot_add.attr,
	&class_attr_hot_remove.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zram_control_class);

static struct class zram_control_class = {
	.name		= "zram-control",
	.class_groups	= zram_control_class_groups,
};

static int zram_remove_cb(int id, void *ptr, void *data)
{
	WARN_ON_ONCE(zram_remove(ptr));
	return 0;
}

static void destroy_devices(void)
{
	class_unregister(&zram_control_class);
	idr_for_each(&zram_index_idr, &zram_remove_cb, NULL);
	zram_debugfs_destroy();
	idr_destroy(&zram_index_idr);
	unregister_blkdev(zram_major, "zram");
	cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
#ifdef CONFIG_ZRAM_WRITEBACK
	/*
	 * PAMS repair B: all zram devices are gone at this point, so drain and
	 * destroy the shared decompress workqueue. Any request that was still
	 * in flight has completed during the device teardown above.
	 */
	if (zram_rb_wq) {
		destroy_workqueue(zram_rb_wq);
		zram_rb_wq = NULL;
	}
#endif
}

static int __init zram_init(void)
{
	struct zram_table_entry zram_te;
	int ret;

	BUILD_BUG_ON(__NR_ZRAM_PAGEFLAGS > sizeof(zram_te.flags) * 8);

	ret = cpuhp_setup_state_multi(CPUHP_ZCOMP_PREPARE, "block/zram:prepare",
				      zcomp_cpu_up_prepare, zcomp_cpu_dead);
	if (ret < 0)
		return ret;

	ret = class_register(&zram_control_class);
	if (ret) {
		pr_err("Unable to register zram-control class\n");
		cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
		return ret;
	}

	zram_debugfs_create();
	zram_major = register_blkdev(0, "zram");
	if (zram_major <= 0) {
		pr_err("Unable to get major number\n");
		class_unregister(&zram_control_class);
		cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
		return -EBUSY;
	}

	while (num_devices != 0) {
		mutex_lock(&zram_index_mutex);
		ret = zram_add();
		mutex_unlock(&zram_index_mutex);
		if (ret < 0)
			goto out_error;
		num_devices--;
	}

	return 0;

out_error:
	destroy_devices();
	return ret;
}

static void __exit zram_exit(void)
{
	destroy_devices();
}

#ifdef CONFIG_ZRAM_PAMS
/* =========================================================================
 * PAMS zram bridge (built directly into zram_drv.c so all internal zram APIs
 * and locks are used natively).
 *
 * Locking invariants (verified against zram_remove / hot_remove_store /
 * zram_reset_device / recompress_store / writeback_store):
 *  - Order of acquisition is ALWAYS zram_index_mutex -> init_lock -> slot_lock.
 *  - hot_remove_store holds zram_index_mutex and then waits on init_lock(w).
 *    Therefore NO function may acquire zram_index_mutex while holding
 *    init_lock(r) or init_lock(w). Doing so would create an AB-BA deadlock.
 *  - Inside bulk/slice loops, each slice acquires:
 *      mutex_lock(zram_index_mutex) -> down_read(init_lock) -> pp_in_progress
 *    and releases pp_in_progress -> init_lock -> zram_index_mutex at the end
 *    of EVERY slice. Re-acquiring pp_in_progress per slice never self-deadlocks
 *    and allows concurrent recompress/writeback to interleave between slices.
 *  - writeback_store() takeover hook NEVER takes zram_index_mutex; it holds
 *    down_read(init_lock) + pp_in_progress for the entire synchronous call
 *    (identical to native writeback_store), so its semantics are atomic and
 *    struct zram/table/bdev/bitmap cannot disappear underneath it.
 *  - The ONLY entry point callable from softirq context is
 *    pams_zram_wb_slot_keep_base(): it takes no sleepable lock at all and
 *    never allocates.
 * ========================================================================= */

/* Native writeback mode bit values (must match #defines above). */
#define PAMS_WB_MODE_HUGE		(1 << 0)
#define PAMS_WB_MODE_IDLE		(1 << 1)
#define PAMS_WB_MODE_INCOMPRESSIBLE	(1 << 2)

static bool pams_zram_disk_is_zram(const struct gendisk *disk)
{
	return disk && disk->fops == &zram_devops &&
	       strncmp(disk->disk_name, "zram", 4) == 0;
}

static bool pams_zram_in_idr_locked(struct zram *zram)
{
	struct zram *it;
	int id;

	if (!zram)
		return false;
	idr_for_each_entry(&zram_index_idr, it, id) {
		if (it == zram)
			return true;
	}
	return false;
}

/* Find the zram instance backing writable swap `type`. Caller holds
 * zram_index_mutex. */
static struct zram *pams_zram_for_swap_type_locked(int type, u32 *index_offset_out)
{
	struct swap_info_struct *sis = NULL;
	struct block_device *bdev = NULL;
	struct zram *zram;
	sector_t blk0;

	if (type < 0 || type >= MAX_SWAPFILES)
		return NULL;

	spin_lock(&swap_lock);
	sis = READ_ONCE(swap_info[type]);
	if (sis && (sis->flags & (SWP_USED | SWP_WRITEOK)) == (SWP_USED | SWP_WRITEOK) &&
	    (sis->flags & SWP_BLKDEV) && !(sis->flags & SWP_FILE) &&
	    sis->bdev && sis->bdev->bd_disk &&
	    pams_zram_disk_is_zram(sis->bdev->bd_disk))
		bdev = sis->bdev;
	spin_unlock(&swap_lock);

	if (!bdev)
		return NULL;
	zram = bdev->bd_disk->private_data;
	if (!zram || zram->disk != bdev->bd_disk || !pams_zram_in_idr_locked(zram))
		return NULL;

	/* Swap offsets on a zram block device map to disk blocks via swap extents. */
	blk0 = 0;
	spin_lock(&swap_lock);
	sis = READ_ONCE(swap_info[type]);
	if (sis && (sis->flags & SWP_USED)) {
		struct swap_extent *se = &sis->first_swap_extent;

		if (!list_empty(&se->list))
			blk0 = se->start_block;
	}
	spin_unlock(&swap_lock);

	*index_offset_out = (u32)blk0;
	return zram;
}

static struct zram *pams_active_zram_swap_locked(void)
{
	struct swap_info_struct *sis;
	struct block_device *bdev = NULL;
	struct zram *zram;

	spin_lock(&swap_lock);
	plist_for_each_entry(sis, &swap_active_head, list) {
		if ((sis->flags & (SWP_USED | SWP_WRITEOK)) != (SWP_USED | SWP_WRITEOK))
			continue;
		if ((sis->flags & SWP_BLKDEV) && !(sis->flags & SWP_FILE) &&
		    sis->bdev && sis->bdev->bd_disk &&
		    pams_zram_disk_is_zram(sis->bdev->bd_disk)) {
			bdev = sis->bdev;
			break;
		}
	}
	spin_unlock(&swap_lock);

	if (!bdev)
		return NULL;
	zram = bdev->bd_disk->private_data;
	if (!zram || zram->disk != bdev->bd_disk || !pams_zram_in_idr_locked(zram))
		return NULL;
	return zram;
}

int pams_zram_active_swap_type(void)
{
	struct swap_info_struct *sis;
	int type = -1;

	spin_lock(&swap_lock);
	plist_for_each_entry(sis, &swap_active_head, list) {
		if ((sis->flags & (SWP_USED | SWP_WRITEOK)) != (SWP_USED | SWP_WRITEOK))
			continue;
		if ((sis->flags & SWP_BLKDEV) && !(sis->flags & SWP_FILE) &&
		    sis->bdev && sis->bdev->bd_disk &&
		    pams_zram_disk_is_zram(sis->bdev->bd_disk)) {
			type = (int)sis->type;
			break;
		}
	}
	spin_unlock(&swap_lock);
	return type;
}
EXPORT_SYMBOL_GPL(pams_zram_active_swap_type);

unsigned long pams_zram_get_swap_mem_used_bytes(void)
{
	struct zram *zram;
	unsigned long bytes = 0;

	mutex_lock(&zram_index_mutex);
	zram = pams_active_zram_swap_locked();
	if (zram) {
		down_read(&zram->init_lock);
		if (init_done(zram) && zram->mem_pool)
			bytes = (unsigned long)zs_get_total_pages(zram->mem_pool) << PAGE_SHIFT;
		up_read(&zram->init_lock);
	}
	mutex_unlock(&zram_index_mutex);
	return bytes;
}
EXPORT_SYMBOL_GPL(pams_zram_get_swap_mem_used_bytes);

void pams_zram_refresh_caps(bool *active_is_zram, bool *active_has_backing,
			    u64 *bd_writes, unsigned long *used_bytes)
{
	struct zram *zram;
	bool is_zram = false, has_b = false;
	u64 writes = 0;
	unsigned long used = 0;

	mutex_lock(&zram_index_mutex);
	zram = pams_active_zram_swap_locked();
	if (zram) {
		is_zram = true;
		down_read(&zram->init_lock);
		if (init_done(zram) && zram->table) {
			if (zram->mem_pool)
				used = (unsigned long)zs_get_total_pages(zram->mem_pool) << PAGE_SHIFT;
#ifdef CONFIG_ZRAM_WRITEBACK
			if (zram->backing_dev && zram->bdev && zram->bitmap)
				has_b = true;
			writes = (u64)atomic64_read(&zram->stats.bd_writes);
#endif
		}
		up_read(&zram->init_lock);
	}
	mutex_unlock(&zram_index_mutex);
	if (active_is_zram)
		*active_is_zram = is_zram;
	if (active_has_backing)
		*active_has_backing = has_b;
	if (bd_writes)
		*bd_writes = writes;
	if (used_bytes)
		*used_bytes = used;
}
EXPORT_SYMBOL_GPL(pams_zram_refresh_caps);

/* -------------------------------------------------------------------------
 * Repair A: softirq-safe "is this slot a clean flash base" probe.
 * ------------------------------------------------------------------------- */
bool pams_zram_wb_slot_keep_base(struct swap_info_struct *sis,
				 unsigned long offset)
{
	struct gendisk *disk;
	struct zram *zram;
	unsigned long *flags_p;
	unsigned long max_slots;
	u32 index;
	bool keep = false;

	if (!sis || !pams_keep_wb_clean_base())
		return false;
	if (!(sis->flags & SWP_BLKDEV) || (sis->flags & SWP_FILE))
		return false;
	if (!sis->bdev || !sis->bdev->bd_disk)
		return false;

	disk = sis->bdev->bd_disk;
	if (!pams_zram_disk_is_zram(disk))
		return false;
	zram = disk->private_data;
	if (!zram || zram->disk != disk)
		return false;
	if (!READ_ONCE(zram->table) || !READ_ONCE(zram->disksize))
		return false;

	max_slots = (unsigned long)(READ_ONCE(zram->disksize) >> PAGE_SHIFT);
	if (offset >= max_slots || offset > UINT_MAX)
		return false;
	index = (u32)offset;

	flags_p = &zram->table[index].flags;

	/* Non-blocking bit-lock attempt: never wait, never sleep. */
	if (!test_and_set_bit_lock(ZRAM_ENTRY_LOCK, flags_p)) {
		unsigned long fl = READ_ONCE(*flags_p);

		/* ZRAM_WB set, and neither SAME nor an in-flight PP_SLOT. */
		if ((fl & BIT(ZRAM_WB)) && !(fl & BIT(ZRAM_SAME)) &&
		    !(fl & BIT(ZRAM_PP_SLOT)))
			keep = true;
		clear_and_wake_up_bit(ZRAM_ENTRY_LOCK, flags_p);
	}

#ifdef CONFIG_ZRAM_ASYNC_GC
	/* Async-GC pending slots must still be reclaimed: their free was only
	 * deferred, so keeping the flash base would leak the block for good. */
	if (keep && READ_ONCE(zram->gc_map) &&
	    test_bit(index, zram->gc_map))
		keep = false;
#endif
	return keep;
}
EXPORT_SYMBOL_GPL(pams_zram_wb_slot_keep_base);

int pams_zram_mark_entries_idle(unsigned int type, unsigned long *offsets,
				unsigned int nr, unsigned int *marked)
{
	unsigned int i, done = 0;
	struct zram *zram;
	u32 base = 0;
	unsigned long max_slots = 0;

	if (marked)
		*marked = 0;
	if (!offsets || !nr)
		return -EINVAL;

	mutex_lock(&zram_index_mutex);
	zram = pams_zram_for_swap_type_locked((int)type, &base);
	if (!zram) {
		mutex_unlock(&zram_index_mutex);
		return -ENODEV;
	}

	down_read(&zram->init_lock);
	if (!init_done(zram) || !zram->table) {
		up_read(&zram->init_lock);
		mutex_unlock(&zram_index_mutex);
		return -ENODEV;
	}
	max_slots = (unsigned long)(zram->disksize >> PAGE_SHIFT);

	for (i = 0; i < nr; i++) {
		u32 idx;

		if (offsets[i] > UINT_MAX - base)
			continue;
		idx = (u32)(base + (u32)offsets[i]);
		if (idx >= max_slots)
			continue;

		if (zram_slot_trylock(zram, idx)) {
			/*
			 * v7.2: only count slots that TRANSITION to IDLE here.
			 * Already-IDLE slots are NOT re-marked and NOT counted,
			 * eliminating the 580M-page re-marking spin observed in v7.1.
			 */
			if (zram_allocated(zram, idx) &&
			    !zram_test_flag(zram, idx, ZRAM_IDLE) &&
			    !zram_test_flag(zram, idx, ZRAM_WB) &&
			    !zram_test_flag(zram, idx, ZRAM_SAME) &&
			    !zram_test_flag(zram, idx, ZRAM_PP_SLOT)) {
				zram_set_flag(zram, idx, ZRAM_IDLE);
				offsets[done++] = offsets[i];
			}
			zram_slot_unlock(zram, idx);
		}
		if ((i & 63U) == 63U)
			cond_resched();
	}
	up_read(&zram->init_lock);
	mutex_unlock(&zram_index_mutex);
	if (marked)
		*marked = done;
	return 0;
}
EXPORT_SYMBOL_GPL(pams_zram_mark_entries_idle);

#ifdef CONFIG_ZRAM_WRITEBACK

/*
 * Reserve one backing block, preferring (prev_blk + 1) for contiguity.
 * Skips block 0 (handle==0 is reserved) and keeps the last 32 blocks of the
 * backing bitmap as a reserve when wb_limit protection is active.
 */
static unsigned long pams_alloc_clustered_blk(struct zram *zram,
					      unsigned long prev_blk,
					      bool have_prev)
{
	unsigned long pos, limit, start;
	unsigned long max_blk = zram->nr_pages;

	/* Keep block 0 unallocated so handle 0 remains unambiguous. */
	if (max_blk <= 1)
		return 0;

	if (have_prev && prev_blk > 0 && prev_blk + 1 < max_blk) {
		if (!test_and_set_bit(prev_blk + 1, zram->bitmap)) {
			atomic64_inc(&zram->stats.bd_count);
			return prev_blk + 1;
		}
	}

	start = find_next_zero_bit(zram->bitmap, max_blk, 1);
	if (start >= max_blk)
		return 0;

	/* Bounded probe first (2048 bits), then full scan without skipping. */
	pos = start;
	limit = min_t(unsigned long, max_blk, start + 2048UL);
	while (pos < limit) {
		if (!test_and_set_bit(pos, zram->bitmap)) {
			atomic64_inc(&zram->stats.bd_count);
			return pos;
		}
		pos++;
	}

	pos = limit;
	while (pos < max_blk) {
		if (!test_and_set_bit(pos, zram->bitmap)) {
			atomic64_inc(&zram->stats.bd_count);
			return pos;
		}
		pos++;
	}
	return 0;
}

/* One staging entry of a merged bio. */
struct pams_wb_ent {
	u32 index;
	unsigned long blk_idx;
	struct page *page;
	u32 obj_size;
	u32 prio;
	bool huge;
};

/*
 * Remaining writeback quota in 4KB pages.
 * bd_wb_limit is a cumulative byte budget counted in 4KB units, not a rate
 * limit: once it reaches 0 native writeback_store() fails with -EIO.
 * We keep a hard reserve of PAMS_WB_QUOTA_RESERVE pages (32 pages) so PAMS
 * never drives bd_wb_limit to 0.
 */
#define PAMS_WB_QUOTA_RESERVE	32ULL

static unsigned long pams_wb_quota_pages(struct zram *zram)
{
	unsigned long quota = ULONG_MAX;
	unsigned long reserve_units = PAMS_WB_QUOTA_RESERVE << (PAGE_SHIFT - 12);
	u64 limit;

	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable) {
		limit = zram->bd_wb_limit;
		if (limit <= reserve_units)
			quota = 0;
		else
			quota = (unsigned long)((limit - reserve_units) >>
						(PAGE_SHIFT - 12));
	}
	spin_unlock(&zram->wb_limit_lock);
	return quota;
}

static void pams_wb_charge_quota(struct zram *zram, unsigned long pages)
{
	unsigned int shift = PAGE_SHIFT - 12;
	u64 cost = (u64)pages << shift;
	u64 reserve_units = PAMS_WB_QUOTA_RESERVE << shift;

	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable) {
		if (zram->bd_wb_limit > cost + reserve_units)
			zram->bd_wb_limit -= cost;
		else if (zram->bd_wb_limit > reserve_units)
			zram->bd_wb_limit = reserve_units;
	}
	spin_unlock(&zram->wb_limit_lock);
}

/*
 * Predicate matching native scan_slots_for_writeback() semantics exactly:
 *   IDLE_WRITEBACK (bit1)          -> slot must have ZRAM_IDLE
 *   HUGE_WRITEBACK (bit0)          -> slot must have ZRAM_HUGE
 *   IDLE_WRITEBACK|HUGE_WRITEBACK  -> slot must have BOTH
 *   INCOMPRESSIBLE_WRITEBACK (bit2) -> slot must have ZRAM_INCOMPRESSIBLE
 * plus common conditions: allocated && !WB && !SAME && !PP_SLOT.
 */
static int pams_wb_claim_one(struct zram *zram, u32 index, struct page *dst,
			     unsigned int mode_flags, bool require_idle,
			     bool enforce_mode_flags, struct pams_wb_ent *ent)
{
	u32 obj_size = 0, prio = 0;
	bool huge = false, do_wb_compressed;
	unsigned long fl;
	int err;

	zram_slot_lock(zram, index);
	fl = zram->table[index].flags;
	if (!zram_allocated(zram, index) ||
	    (fl & (BIT(ZRAM_WB) | BIT(ZRAM_SAME) | BIT(ZRAM_PP_SLOT))) ||
	    (require_idle && !(fl & BIT(ZRAM_IDLE))) ||
	    (enforce_mode_flags &&
	     ((mode_flags & PAMS_WB_MODE_IDLE && !(fl & BIT(ZRAM_IDLE))) ||
	      (mode_flags & PAMS_WB_MODE_HUGE && !(fl & BIT(ZRAM_HUGE))) ||
	      (mode_flags & PAMS_WB_MODE_INCOMPRESSIBLE &&
	       !(fl & BIT(ZRAM_INCOMPRESSIBLE)))))) {
		zram_slot_unlock(zram, index);
		return -ENOENT;
	}
	zram_set_flag(zram, index, ZRAM_PP_SLOT);
	zram_slot_unlock(zram, index);

	/* Snapshot payload + exact metadata; re-verify PP_SLOT under lock. */
	zram_slot_lock(zram, index);
	if (!zram_test_flag(zram, index, ZRAM_PP_SLOT) ||
	    zram_test_flag(zram, index, ZRAM_WB)) {
		if (zram_test_flag(zram, index, ZRAM_PP_SLOT))
			zram_clear_flag(zram, index, ZRAM_PP_SLOT);
		zram_slot_unlock(zram, index);
		return -EAGAIN;
	}
	do_wb_compressed = zram->wb_compressed;
	obj_size = (u32)zram_get_obj_size(zram, index);
	prio = zram_get_priority(zram, index);
	huge = zram_test_flag(zram, index, ZRAM_HUGE);
	if (do_wb_compressed)
		err = read_from_zspool_raw(zram, dst, index);
	else
		err = zram_read_from_zspool(zram, dst, index);
	zram_slot_unlock(zram, index);

	if (err) {
		zram_slot_lock(zram, index);
		if (zram_test_flag(zram, index, ZRAM_PP_SLOT))
			zram_clear_flag(zram, index, ZRAM_PP_SLOT);
		zram_slot_unlock(zram, index);
		return err;
	}

	ent->index = index;
	ent->page = dst;
	ent->obj_size = obj_size;
	ent->prio = prio;
	ent->huge = huge;
	return 0;
}

/* Commit one slot whose payload was already written to ent->blk_idx. */
static int pams_wb_commit_one(struct zram *zram, struct pams_wb_ent *ent,
			      bool do_wb_compressed)
{
	zram_slot_lock(zram, ent->index);
	if (!zram_test_flag(zram, ent->index, ZRAM_PP_SLOT) ||
	    zram_test_flag(zram, ent->index, ZRAM_WB)) {
		if (zram_test_flag(zram, ent->index, ZRAM_PP_SLOT))
			zram_clear_flag(zram, ent->index, ZRAM_PP_SLOT);
		zram_slot_unlock(zram, ent->index);
		return -EAGAIN;
	}

	/* Exact native writeback_store() state transition. */
	zram_free_page(zram, ent->index);
	zram_set_flag(zram, ent->index, ZRAM_WB);
	zram_set_handle(zram, ent->index, ent->blk_idx);
	if (do_wb_compressed) {
		if (ent->huge) {
			zram_set_flag(zram, ent->index, ZRAM_HUGE);
			atomic64_inc(&zram->stats.huge_pages);
		}
		zram_set_obj_size(zram, ent->index, ent->obj_size);
		zram_set_priority(zram, ent->index, ent->prio);
	}
	atomic64_inc(&zram->stats.pages_stored);
	zram_slot_unlock(zram, ent->index);
	return 0;
}

static void pams_wb_abort_one(struct zram *zram, struct pams_wb_ent *ent)
{
	zram_slot_lock(zram, ent->index);
	if (zram_test_flag(zram, ent->index, ZRAM_PP_SLOT))
		zram_clear_flag(zram, ent->index, ZRAM_PP_SLOT);
	zram_slot_unlock(zram, ent->index);
}

/* Write a contiguous run of staging entries with ONE bio. */
static int pams_wb_submit_run(struct zram *zram, struct pams_wb_ent *ents,
			      unsigned int run)
{
	struct bio bio;
	struct bio_vec *bvecs;
	unsigned int i;
	int err;

	if (!run)
		return 0;

	bvecs = kcalloc(run, sizeof(*bvecs), GFP_NOIO);
	if (!bvecs)
		return -ENOMEM;

	bio_init(&bio, bvecs, run);
	bio_set_dev(&bio, zram->bdev);
	bio.bi_opf = REQ_OP_WRITE | REQ_SYNC;
	bio.bi_iter.bi_sector = (sector_t)ents[0].blk_idx << SECTORS_PER_PAGE_SHIFT;
	for (i = 0; i < run; i++)
		__bio_add_page(&bio, ents[i].page, PAGE_SIZE, 0);
	err = submit_bio_wait(&bio);
	bio_uninit(&bio);
	kfree(bvecs);
	return err;
}

/*
 * Flush a batch of claimed entries through contiguous merged bios.
 * Counts quota and bd_writes ONLY for pages actually committed.
 * Returns number of committed pages; sets *limit_stop if quota ran out.
 */
static unsigned long pams_wb_flush_ents(struct zram *zram,
					struct pams_wb_ent *ents,
					unsigned int n, bool *limit_stop)
{
	unsigned long written = 0;
	unsigned int i = 0, k;
	bool do_wb_compressed = zram->wb_compressed;

	while (i < n) {
		unsigned int run = 1, committed = 0;
		unsigned long quota;
		int err;

		if (limit_stop && *limit_stop)
			break;

		quota = pams_wb_quota_pages(zram);
		if (quota == 0) {
			pams_wb_account(0, 0, 1);
			if (limit_stop)
				*limit_stop = true;
			break;
		}

		while (i + run < n &&
		       ents[i + run].blk_idx == ents[i].blk_idx + run &&
		       (quota == ULONG_MAX || run < quota))
			run++;

		err = pams_wb_submit_run(zram, &ents[i], run);
		for (k = i; k < i + run; k++) {
			if (!err && !pams_wb_commit_one(zram, &ents[k],
							do_wb_compressed)) {
				committed++;
				ents[k].blk_idx = 0;	/* block owned by slot */
			} else {
				pams_wb_abort_one(zram, &ents[k]);
				if (ents[k].blk_idx) {
					free_block_bdev(zram, ents[k].blk_idx);
					ents[k].blk_idx = 0;
				}
			}
		}
		if (committed) {
			atomic64_add(committed, &zram->stats.bd_writes);
			pams_wb_account(committed, 1, 0);
			pams_wb_charge_quota(zram, committed);
			written += committed;
		}
		i += run;
	}

	/* Abort any remaining unprocessed entries. */
	for (k = i; k < n; k++) {
		pams_wb_abort_one(zram, &ents[k]);
		if (ents[k].blk_idx) {
			free_block_bdev(zram, ents[k].blk_idx);
			ents[k].blk_idx = 0;
		}
	}
	return written;
}

/*
 * Scan slice: scans [*cursor, end_index) in table-index space, claims up to
 * `slice_pages` matching slots and flushes them via merged bios.
 * Caller holds init_lock(r) and owns pp_in_progress (NOT zram_index_mutex).
 * Sets *limit_stop on quota exhaustion and *io_err on unrecoverable IO error.
 */
static unsigned long pams_zram_wb_slice(struct zram *zram, u32 base,
					unsigned long max_slots,
					unsigned long *cursor,
					unsigned long end_index,
					unsigned int mode_flags,
					bool require_idle, bool enforce_mode_flags,
					unsigned long slice_pages,
					bool *limit_stop, int *io_err)
{
	struct pams_wb_ent *ents = NULL;
	struct page **pages = NULL;
	unsigned int batch, n = 0, i, got = 0;
	unsigned long written = 0, scanned = *cursor;
	unsigned long prev_blk = 0;
	bool have_prev = false;

	*io_err = 0;
	if (limit_stop && *limit_stop)
		return 0;

	batch = pams_wb_batch_pages();
	if (!batch)
		batch = 1;
	if (batch > 64U)
		batch = 64U;
	if (slice_pages && batch > slice_pages)
		batch = (unsigned int)slice_pages;

	ents = kcalloc(batch, sizeof(*ents), GFP_NOIO);
	pages = kcalloc(batch, sizeof(*pages), GFP_NOIO);
	if (!ents || !pages)
		goto out_free;

	for (i = 0; i < batch; i++) {
		pages[i] = alloc_page(GFP_NOIO | __GFP_NOWARN);
		if (!pages[i])
			break;
	}
	if (!i)
		goto out_free;
	batch = i;

	/* Bound scan work per slice so a non-matching pool cannot spin forever. */
	{
		unsigned long scan_budget = max_t(unsigned long, slice_pages * 16UL, 4096UL);
		unsigned long scan_end = min_t(unsigned long, end_index, scanned + scan_budget);

		for (; scanned < scan_end && n < batch; scanned++) {
			u32 idx;
			int r;

			if (scanned > (unsigned long)UINT_MAX - base)
				continue;
			idx = (u32)(base + (u32)scanned);
			if (idx >= max_slots)
				break;

			r = pams_wb_claim_one(zram, idx, pages[n], mode_flags,
					      require_idle, enforce_mode_flags, &ents[n]);
			if (r)
				continue;
			ents[n].blk_idx = 0;
			n++;
		}
		*cursor = scanned < end_index ? scanned : end_index;
	}

	if (n) {
		for (i = 0; i < n; i++) {
			unsigned long blk = pams_alloc_clustered_blk(zram, prev_blk,
								     have_prev);
			if (!blk) {
				*io_err = -ENOSPC;
				break;
			}
			prev_blk = blk;
			have_prev = true;
			ents[i].blk_idx = blk;
			got++;
		}

		written = pams_wb_flush_ents(zram, ents, got, limit_stop);
		/* Entries in [got, n) never got a block: drop PP_SLOT. */
		for (i = got; i < n; i++)
			pams_wb_abort_one(zram, &ents[i]);
	}

out_free:
	if (pages) {
		for (i = 0; i < batch; i++)
			if (pages[i])
				__free_page(pages[i]);
	}
	kfree(pages);
	kfree(ents);
	return written;
}
#else /* !CONFIG_ZRAM_WRITEBACK */
static __maybe_unused unsigned long pams_zram_wb_slice(struct zram *zram, u32 base,
					unsigned long max_slots,
					unsigned long *cursor,
					unsigned long end_index,
					unsigned int mode_flags,
					bool require_idle, bool enforce_mode_flags,
					unsigned long slice_pages,
					bool *limit_stop, int *io_err)
{
	(void)zram; (void)base; (void)max_slots; (void)cursor; (void)end_index;
	(void)mode_flags; (void)require_idle; (void)enforce_mode_flags;
	(void)slice_pages;
	if (io_err)
		*io_err = 0;
	return 0;
}
#endif /* CONFIG_ZRAM_WRITEBACK */

int pams_zram_bulk_writeback(unsigned int mode, unsigned long max_pages,
			     unsigned long *written_out, bool *stopped_by_limit)
{
	unsigned long total = 0;
	int ret = 0;

	if (written_out)
		*written_out = 0;
	if (stopped_by_limit)
		*stopped_by_limit = false;

#ifdef CONFIG_ZRAM_WRITEBACK
	{
		int type = pams_zram_active_swap_type();
		unsigned long cursor = 0;
		bool stop = false;
		bool first = true;

		if (type < 0)
			return -ENODEV;

		while (!stop) {
			struct zram *zram;
			u32 base = 0;
			unsigned long max_slots, slice, quota;
			bool limit_hit = false;
			bool need_idle = (mode == 0);
			int io_err = 0;

			if (max_pages && total >= max_pages)
				break;

			mutex_lock(&zram_index_mutex);
			zram = pams_zram_for_swap_type_locked(type, &base);
			if (!zram) {
				mutex_unlock(&zram_index_mutex);
				ret = -ENODEV;
				break;
			}
			down_read(&zram->init_lock);
			if (!init_done(zram) || !zram->table || !zram->backing_dev ||
			    !zram->bdev || !zram->bitmap) {
				up_read(&zram->init_lock);
				mutex_unlock(&zram_index_mutex);
				ret = -ENODEV;
				break;
			}
			if (atomic_xchg(&zram->pp_in_progress, 1)) {
				up_read(&zram->init_lock);
				mutex_unlock(&zram_index_mutex);
				ret = -EAGAIN;
				break;
			}
			max_slots = (unsigned long)(zram->disksize >> PAGE_SHIFT);

			if (first) {
				first = false;
				if (mode == 1)
					mark_idle(zram, 0);
			}

			quota = pams_wb_quota_pages(zram);
			if (quota == 0) {
				stop = true;
				limit_hit = true;
				pams_wb_account(0, 0, 1);
			} else {
				slice = 512;
				if (max_pages && max_pages - total < slice)
					slice = max_pages - total;
				if (quota != ULONG_MAX && quota < slice)
					slice = quota;
				if (slice == 0)
					slice = 1;
				total += pams_zram_wb_slice(zram, base, max_slots,
							    &cursor, max_slots, 0,
							    need_idle, false, slice,
							    &limit_hit, &io_err);
				if (limit_hit || cursor >= max_slots)
					stop = true;
			}

			if (limit_hit)
				ret = -EIO;

			atomic_set(&zram->pp_in_progress, 0);
			up_read(&zram->init_lock);
			mutex_unlock(&zram_index_mutex);
			cond_resched();

			if (!stop && max_pages && total >= max_pages)
				break;
		}
	}
#else
	(void)mode;
	(void)max_pages;
	ret = -EOPNOTSUPP;
#endif

	if (stopped_by_limit && ret == -EIO)
		*stopped_by_limit = true;
	if (written_out)
		*written_out = total;
	if (ret == -EIO && total > 0)
		ret = 0;
	return ret;
}
EXPORT_SYMBOL_GPL(pams_zram_bulk_writeback);

int pams_zram_writeback_entries(unsigned int type, const unsigned long *offsets,
				unsigned int nr, unsigned long *written_out,
				bool *stopped_by_limit)
{
	unsigned long written = 0;
	int ret = 0;

	if (written_out)
		*written_out = 0;
	if (stopped_by_limit)
		*stopped_by_limit = false;
	if (!offsets || !nr)
		return -EINVAL;

#ifdef CONFIG_ZRAM_WRITEBACK
	{
		unsigned int pos = 0;
		unsigned int budget = pams_wb_batch_pages();

		/* Keep on-stack staging arrays small (<=32 entries = ~1KB stack) */
		if (!budget || budget > 32U)
			budget = 32U;

		while (pos < nr) {
			struct zram *zram;
			struct pams_wb_ent ents[32];
			struct page *pages[32];
			u32 base = 0;
			unsigned long max_slots, quota;
			unsigned int batch = budget, n = 0, i, alloc_nr = 0, got = 0;
			unsigned long prev_blk = 0;
			bool have_prev = false, limit_hit = false;
			unsigned int batch_start = pos;

			if (batch > nr - pos)
				batch = nr - pos;

			mutex_lock(&zram_index_mutex);
			zram = pams_zram_for_swap_type_locked((int)type, &base);
			if (!zram) {
				mutex_unlock(&zram_index_mutex);
				ret = -ENODEV;
				break;
			}
			down_read(&zram->init_lock);
			if (!init_done(zram) || !zram->backing_dev || !zram->bdev ||
			    !zram->bitmap || !zram->table) {
				up_read(&zram->init_lock);
				mutex_unlock(&zram_index_mutex);
				ret = -ENODEV;
				break;
			}
			if (atomic_xchg(&zram->pp_in_progress, 1)) {
				up_read(&zram->init_lock);
				mutex_unlock(&zram_index_mutex);
				ret = -EAGAIN;
				break;
			}
			max_slots = (unsigned long)(zram->disksize >> PAGE_SHIFT);

			quota = pams_wb_quota_pages(zram);
			if (quota == 0) {
				limit_hit = true;
				pams_wb_account(0, 0, 1);
				atomic_set(&zram->pp_in_progress, 0);
				up_read(&zram->init_lock);
				mutex_unlock(&zram_index_mutex);
				if (stopped_by_limit)
					*stopped_by_limit = true;
				ret = -EIO;
				break;
			}
			if (quota != ULONG_MAX && quota < batch)
				batch = (unsigned int)quota;

			for (i = 0; i < batch; i++) {
				pages[i] = alloc_page(GFP_NOIO | __GFP_NOWARN);
				if (!pages[i])
					break;
				alloc_nr++;
			}

			/*
			 * Strictly advance `pos` for EVERY consumed input offset,
			 * whether skipped (out of range / non-IDLE) or claimed.
			 * Never leave pos unchanged inside the batch loop.
			 */
			for (i = 0; i < alloc_nr && (pos - batch_start) < batch; pos++) {
				u32 idx;
				unsigned int slot_in_buf = pos - batch_start;

				if (slot_in_buf >= alloc_nr)
					break;
				if (offsets[pos] > (unsigned long)UINT_MAX - base)
					continue;
				idx = (u32)(base + (u32)offsets[pos]);
				if (idx >= max_slots)
					continue;
				if (pams_wb_claim_one(zram, idx, pages[slot_in_buf],
						      0, true, false, &ents[n]))
					continue;
				ents[n].blk_idx = 0;
				n++;
			}

			if (n) {
				for (i = 0; i < n; i++) {
					unsigned long blk = pams_alloc_clustered_blk(zram, prev_blk, have_prev);

					if (!blk)
						break;
					prev_blk = blk;
					have_prev = true;
					ents[i].blk_idx = blk;
					got++;
				}
				written += pams_wb_flush_ents(zram, ents, got, &limit_hit);
				for (i = got; i < n; i++)
					pams_wb_abort_one(zram, &ents[i]);
			}

			for (i = 0; i < alloc_nr; i++)
				__free_page(pages[i]);

			if (limit_hit) {
				if (stopped_by_limit)
					*stopped_by_limit = true;
				ret = -EIO;
			}
			atomic_set(&zram->pp_in_progress, 0);
			up_read(&zram->init_lock);
			mutex_unlock(&zram_index_mutex);
			cond_resched();

			if (limit_hit || ret)
				break;
			/* Defensive progress guarantee: never stall on pos. */
			if (pos <= batch_start)
				pos = batch_start + 1;
		}
	}
#else
	(void)type;
	ret = -EOPNOTSUPP;
#endif

	if (written_out)
		*written_out = written;
	return ret;
}
EXPORT_SYMBOL_GPL(pams_zram_writeback_entries);

/*
 * writeback_store() takeover hook. Defined only when both CONFIG_ZRAM_PAMS and
 * CONFIG_ZRAM_WRITEBACK are enabled; writeback_store itself is compiled out
 * when CONFIG_ZRAM_WRITEBACK=n, and mm/zram_pams.c provides a __weak fallback.
 *
 * Never takes zram_index_mutex (holding init_lock(r) while acquiring
 * zram_index_mutex would deadlock against hot_remove_store).
 */
int pams_zram_writeback_store_hook(struct zram *zram, int wb_mode)
{
#ifdef CONFIG_ZRAM_WRITEBACK
	unsigned long cursor = 0, max_slots, total = 0;
	bool limit_hit = false;
	int last_io_err = 0, ret = 1;

	if (!pams_writeback_hook_enabled())
		return 0;
	if (wb_mode == 0)	/* PAGE_WRITEBACK: never take over */
		return 0;

	down_read(&zram->init_lock);
	if (!init_done(zram) || !zram->table) {
		up_read(&zram->init_lock);
		return 0;	/* let native path return -EINVAL */
	}
	if (atomic_xchg(&zram->pp_in_progress, 1)) {
		up_read(&zram->init_lock);
		return -EAGAIN;
	}
	if (!zram->backing_dev || !zram->bdev || !zram->bitmap) {
		atomic_set(&zram->pp_in_progress, 0);
		up_read(&zram->init_lock);
		return -ENODEV;
	}

	max_slots = (unsigned long)(zram->disksize >> PAGE_SHIFT);
	while (cursor < max_slots && !limit_hit) {
		unsigned long slice_written;
		int io_err = 0;

		slice_written = pams_zram_wb_slice(zram, 0, max_slots,
						   &cursor, max_slots,
						   (unsigned int)wb_mode,
						   false, true, 512,
						   &limit_hit, &io_err);
		total += slice_written;
		if (io_err && !last_io_err)
			last_io_err = io_err;
		if (io_err == -ENOSPC)
			break;	/* backing bitmap full: stop immediately like native */
		cond_resched();
	}

	atomic_set(&zram->pp_in_progress, 0);
	up_read(&zram->init_lock);
	pams_wb_hook_stats(1, total);

	/* Match native writeback_store return convention:
	 * - quota exhausted with nothing written -> -EIO
	 * - storage full with nothing written -> -ENOSPC
	 * - otherwise return success (positive -> caller returns len),
	 *   matching native "BIO errors are not fatal, continue and return len
	 *   if at least progress was made" behaviour. */
	if (limit_hit && total == 0)
		return -EIO;
	if (last_io_err && total == 0)
		return last_io_err;
	return ret;
#else /* !CONFIG_ZRAM_WRITEBACK */
	(void)zram;
	(void)wb_mode;
	return 0;
#endif
}
EXPORT_SYMBOL_GPL(pams_zram_writeback_store_hook);

bool pams_zram_backing_storage_busy(void)
{
	struct zram *zram;
	struct block_device *bb = NULL;
	bool busy = false;

	mutex_lock(&zram_index_mutex);
	zram = pams_active_zram_swap_locked();
	if (zram) {
		down_read(&zram->init_lock);
#ifdef CONFIG_ZRAM_WRITEBACK
		bb = zram->bdev;
#endif
		up_read(&zram->init_lock);
	}
	mutex_unlock(&zram_index_mutex);

	if (bb && bb->bd_queue) {
		unsigned int depth = blk_queue_depth(bb->bd_queue);
		unsigned int inflight = (unsigned int)queue_in_flight(bb->bd_queue);

		if (!depth)
			depth = 32U;
		if (inflight * 100U > depth * 70U)
			busy = true;
	}
	return busy;
}
EXPORT_SYMBOL_GPL(pams_zram_backing_storage_busy);
#endif /* CONFIG_ZRAM_PAMS */

module_init(zram_init);
module_exit(zram_exit);

module_param(num_devices, uint, 0);
MODULE_PARM_DESC(num_devices, "Number of pre-created zram devices");

MODULE_LICENSE("Dual BSD/GPL");
MODULE_AUTHOR("Nitin Gupta <ngupta@vflare.org>");
MODULE_DESCRIPTION("Compressed RAM Block Device");
