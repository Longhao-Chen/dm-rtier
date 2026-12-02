// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * RCU callback: free a metadata block whose xarray entry was already
 * erased and whose cache reference was already dropped. The page and
 * the descriptor are freed after a grace period so that a lock-free
 * xa_load + refcount_inc_not_zero() racing with the eviction can never
 * dereference freed memory (a cached block holds refcount >= 1, so a
 * zero refcount means the entry is already erased; the RCU grace period
 * keeps the memory alive until any in-flight lookup has given up).
 */
static void rtier_mblock_rcu_free(struct rcu_head *rcu)
{
	struct rtier_mblock *mblk = container_of(rcu, struct rtier_mblock, rcu);

	__free_pages(mblk->page, 0);
	kfree(mblk);
}

/*
 * Free a metadata block descriptor + page after a grace period. Used by
 * the release path when the last caller reference drops a block that was
 * already evicted (its cache reference already dropped, its xarray entry
 * already erased): the RCU deferral keeps the descriptor alive for any
 * lock-free xa_load that already took the pointer.
 */
void rtier_mblock_free_rcu(struct rtier_mblock *mblk)
{
	call_rcu(&mblk->rcu, rtier_mblock_rcu_free);
}

/*
 * Allocate a metadata block.
 */
struct rtier_mblock *rtier_alloc_mblock(struct rtier_metadata *zmd,
					   sector_t mblk_no)
{
	struct rtier_mblock *mblk, *victim = NULL;
	unsigned long idx, oldest = ULONG_MAX;

	/* Evict the oldest clean unreferenced block when over the limit.
	 * "Unreferenced" means refcount == 1: a cached block is held at
	 * >= 1 (1 = the cache's own reference), and only the cache
	 * reference remains once all callers have released. The victim's
	 * xarray entry is erased and its cache reference dropped; the
	 * descriptor is freed after a grace period iff that was the last
	 * reference (see rtier_mblock_rcu_free). */
	if (zmd->max_nr_mblks && atomic_read(&zmd->nr_mblks) > zmd->max_nr_mblks) {
		spin_lock(&zmd->mblk_lock);
		/* xa_for_each() requires an RCU read-side section (or the
		 * xa_lock) to keep the returned entries valid: a concurrent
		 * lock-free release may evict an ERROR block (xa_erase +
		 * dec to 0 + call_rcu) mid-iteration, so without the RCU
		 * section the scan could read a freed descriptor. */
		rcu_read_lock();
		xa_for_each(&zmd->mblk_xa, idx, mblk) {
			if (refcount_read(&mblk->ref) == 1 &&
			    !test_bit(RTIER_META_DIRTY, &mblk->state) &&
			    !test_bit(RTIER_META_READING, &mblk->state) &&
			    !test_bit(RTIER_META_WRITING, &mblk->state) &&
			    !test_bit(RTIER_META_ERROR, &mblk->state) &&
			    mblk->last_used < oldest) {
				oldest = mblk->last_used;
				victim = mblk;
			}
		}
		rcu_read_unlock();
		/* xa_erase() return guard: a concurrent lock-free release
		 * may evict the victim (ERROR block, rtier_evict_mblock)
		 * between the scan and here; the losing erase must not
		 * double-decrement nr_mblks or underflow the refcount. */
		if (victim && xa_erase(&zmd->mblk_xa, victim->no)) {
			atomic_dec(&zmd->nr_mblks);
			if (refcount_dec_and_test(&victim->ref))
				call_rcu(&victim->rcu, rtier_mblock_rcu_free);
		}
		spin_unlock(&zmd->mblk_lock);
	}

	/* Allocate a new block */
	mblk = kmalloc_obj(struct rtier_mblock, GFP_NOIO);
	if (!mblk)
		return NULL;

	mblk->page = alloc_page(GFP_NOIO);
	if (!mblk->page) {
		kfree(mblk);
		return NULL;
	}

	INIT_LIST_HEAD(&mblk->link);
	refcount_set(&mblk->ref, 0);
	mblk->state = 0;
	mblk->no = mblk_no;
	mblk->last_used = ktime_get_ns();
	mblk->data = page_address(mblk->page);

	atomic_inc(&zmd->nr_mblks);

	return mblk;
}

/*
 * Free a metadata block (direct, non-RCU): used at teardown and for the
 * super-block descriptors, where no lock-free lookup can race.
 */
void rtier_free_mblock(struct rtier_metadata *zmd, struct rtier_mblock *mblk)
{
	__free_pages(mblk->page, 0);
	kfree(mblk);

	atomic_dec(&zmd->nr_mblks);
}

/*
 * Evict a metadata block from the cache: erase its xarray entry and
 * drop the cache's reference. The descriptor is freed after a grace
 * period only when that was the last reference (refcount hits 0); a
 * concurrent caller holding a reference keeps it alive until its own
 * release. Idempotent: the xa_erase() result guards against a double
 * eviction (a second caller sees NULL and leaves the count untouched).
 */
void rtier_evict_mblock(struct rtier_metadata *zmd, struct rtier_mblock *mblk)
{
	if (!xa_erase(&zmd->mblk_xa, mblk->no))
		return;

	atomic_dec(&zmd->nr_mblks);
	if (refcount_dec_and_test(&mblk->ref))
		call_rcu(&mblk->rcu, rtier_mblock_rcu_free);
}

/*
 * Lookup a metadata block in the cache without taking mblk_lock. The
 * xarray load is RCU-safe; the reference is taken with
 * refcount_inc_not_zero(): a cached block always holds >= 1 (the
 * cache's own reference), so the increment succeeds for any block
 * still in the cache, and fails (refcount 0) only for a block whose
 * entry was already erased and is being torn down - in which case the
 * lookup reports a cache miss. The RCU read-side section spans the
 * load and the increment so an evicting xa_erase + call_rcu() cannot
 * free the descriptor in between. Exported for the inline fast-path
 * preflight (rtier_bitmap_pins_acquire): that path must never initiate
 * a metadata read (see rtier_get_mblock_slow for why).
 */
struct rtier_mblock *rtier_get_mblock_fast(struct rtier_metadata *zmd,
					   sector_t mblk_no)
{
	struct rtier_mblock *mblk;

	rcu_read_lock();
	mblk = xa_load(&zmd->mblk_xa, mblk_no);
	if (mblk && !refcount_inc_not_zero(&mblk->ref))
		mblk = NULL;
	rcu_read_unlock();

	return mblk;
}

/*
 * Metadata block BIO end callback.
 */
static void rtier_mblock_bio_end_io(struct bio *bio)
{
	struct rtier_mblock *mblk = bio->bi_private;
	int flag;

	if (bio->bi_status)
		set_bit(RTIER_META_ERROR, &mblk->state);

	if (bio_op(bio) == REQ_OP_WRITE)
		flag = RTIER_META_WRITING;
	else
		flag = RTIER_META_READING;

	clear_bit_unlock(flag, &mblk->state);
	smp_mb__after_atomic();
	wake_up_bit(&mblk->state, flag);

	bio_put(bio);
}

/*
 * Read an uncached metadata block from disk and add it to the cache.
 */
static struct rtier_mblock *rtier_get_mblock_slow(struct rtier_metadata *zmd,
					      sector_t mblk_no)
{
	struct rtier_mblock *mblk, *m;
	sector_t block = zmd->sb[zmd->mblk_primary].block + mblk_no;
	struct rtier_dev *dev = zmd->sb[zmd->mblk_primary].dev;
	struct bio *bio;

	/*
	 * Canary for the inline fast-path deadlock class: this function
	 * submits a metadata read and then
	 * WAITS for it. Inside a submit_bio context (the inline fast
	 * path runs in rtier_map under dm_submit_bio) current->bio_list
	 * is non-NULL and the block layer defers the submitted read
	 * until the map returns - the wait below never wakes up. The
	 * fast path therefore must never reach here: its preflight
	 * (rtier_bitmap_pins_acquire) holds references on every bitmap
	 * block it needs, making all its gets pure cache hits. A hit
	 * here with current->bio_list set means the pin set got out of
	 * sync with the code that consumes bitmap blocks - warn loudly
	 * (the deadlock the warn predicts was actually reproduced and
	 * analyzed in stage 19).
	 */
	WARN_ON_ONCE(current->bio_list);

	if (rtier_bdev_is_dying(dev))
		return ERR_PTR(-EIO);

retry:
	/* Get a new block and a BIO to read it */
	mblk = rtier_alloc_mblock(zmd, mblk_no);
	if (!mblk)
		return ERR_PTR(-ENOMEM);

	bio = bio_alloc(dev->bdev, 1, REQ_OP_READ | REQ_META | REQ_PRIO,
			GFP_NOIO);
	if (!bio) {
		rtier_free_mblock(zmd, mblk);
		return ERR_PTR(-ENOMEM);
	}

	/*
	 * Publish the block atomically: a concurrent creator wins
	 * (xa_cmpxchg returns the existing entry), in which case our
	 * fresh block is freed and the winner's block is referenced
	 * instead. The block is fully initialised before publication:
	 * refcount 2 = the cache's reference + the creating caller's
	 * reference, and READING set.
	 */
	refcount_set(&mblk->ref, 2);
	set_bit(RTIER_META_READING, &mblk->state);
	m = xa_cmpxchg(&zmd->mblk_xa, mblk_no, NULL, mblk, GFP_NOIO);
	if (xa_is_err(m)) {
		rtier_free_mblock(zmd, mblk);
		bio_put(bio);
		return ERR_PTR(xa_err(m));
	}
	if (m) {
		rtier_free_mblock(zmd, mblk);
		bio_put(bio);
		/*
		 * xa_cmpxchg() returns the winner with no RCU read-side:
		 * the pointer is unprotected the moment xa_lock is released.
		 * Re-fetch through rtier_get_mblock_fast(), whose
		 * rcu_read_lock() -> xa_load() -> refcount_inc_not_zero()
		 * ordering takes the lock BEFORE the pointer - the only order
		 * that closes the window against a concurrent eviction +
		 * grace period. NULL means the winner was evicted - rebuild.
		 */
		m = rtier_get_mblock_fast(zmd, mblk_no);
		if (!m)
			goto retry;
		return m;
	}

	/* Submit read BIO */
	bio->bi_iter.bi_sector = rtier_blk2sect(block);
	bio->bi_private = mblk;
	bio->bi_end_io = rtier_mblock_bio_end_io;
	__bio_add_page(bio, mblk->page, RTIER_BLOCK_SIZE, 0);
	submit_bio(bio);

	return mblk;
}

/*
 * Free metadata blocks.
 */
static unsigned long rtier_shrink_mblock_cache(struct rtier_metadata *zmd,
					     unsigned long limit)
{
	struct rtier_mblock *mblk, *victim;
	unsigned long idx, oldest;
	unsigned long count = 0;

	if (!zmd->max_nr_mblks)
		return 0;

	/* Caller holds mblk_lock. Evict the oldest clean unreferenced
	 * blocks one at a time until the limit or min_nr_mblks.
	 * "Unreferenced" = refcount == 1 (cache reference only). The
	 * victim's xarray entry is erased and its cache reference
	 * dropped; the descriptor is freed after a grace period iff that
	 * was the last reference (a lock-free lookup may still hold it). */
	while (atomic_read(&zmd->nr_mblks) > zmd->min_nr_mblks &&
	       count < limit) {
		victim = NULL;
		oldest = ULONG_MAX;
		rcu_read_lock();
		xa_for_each(&zmd->mblk_xa, idx, mblk) {
			if (refcount_read(&mblk->ref) == 1 &&
			    !test_bit(RTIER_META_DIRTY, &mblk->state) &&
			    !test_bit(RTIER_META_READING, &mblk->state) &&
			    !test_bit(RTIER_META_WRITING, &mblk->state) &&
			    !test_bit(RTIER_META_ERROR, &mblk->state) &&
			    mblk->last_used < oldest) {
				oldest = mblk->last_used;
				victim = mblk;
			}
		}
		rcu_read_unlock();
		if (!victim)
			break;
		/* xa_erase() return guard (see rtier_alloc_mblock). */
		if (!xa_erase(&zmd->mblk_xa, victim->no))
			continue;
		atomic_dec(&zmd->nr_mblks);
		if (refcount_dec_and_test(&victim->ref))
			call_rcu(&victim->rcu, rtier_mblock_rcu_free);
		count++;
	}

	return count;
}

/*
 * For mblock shrinker: get the number of unused metadata blocks in the cache.
 */
unsigned long rtier_mblock_shrinker_count(struct shrinker *shrink,
					       struct shrink_control *sc)
{
	struct rtier_metadata *zmd = shrink->private_data;

	return atomic_read(&zmd->nr_mblks);
}

/*
 * For mblock shrinker: scan unused metadata blocks and shrink the cache.
 */
unsigned long rtier_mblock_shrinker_scan(struct shrinker *shrink,
					      struct shrink_control *sc)
{
	struct rtier_metadata *zmd = shrink->private_data;
	unsigned long count;

	spin_lock(&zmd->mblk_lock);
	count = rtier_shrink_mblock_cache(zmd, sc->nr_to_scan);
	spin_unlock(&zmd->mblk_lock);

	return count ? count : SHRINK_STOP;
}

/*
 * Release a metadata block.
 *
 * Deliberate deviation from upstream (stage 19, approved): upstream
 * shrinks the cache down to min_nr_mblks on every clean release
 * (rtier_shrink_mblock_cache(zmd, 1)), so the steady-state cache is
 * min_nr_mblks regardless of load and the documented "512 more
 * blocks when busy" headroom (max_nr_mblks) is unreachable outside
 * concurrently-referenced blocks. That made the inline bio fast path
 * degrade on any working set larger than ~16 zones: the preflight
 * bitmap pins missed 42% of the time on a 64-zone (4G) working set
 * because every released bitmap block was immediately evicted, and
 * each miss cost more than the plain worker path it was supposed to
 * skip (measured, see tests/bench/README.md and ).
 * We therefore drop the release-time shrink: clean blocks stay
 * cached until rtier_alloc_mblock() evicts the least-recently-used
 * block beyond max_nr_mblks or the registered shrinker reclaims them
 * under VM memory pressure. The extra memory per target is bounded by
 * (max_nr_mblks - min_nr_mblks) * 4 KiB = 2 MiB.
 */
void rtier_release_mblock(struct rtier_metadata *zmd,
			       struct rtier_mblock *mblk)
{

	if (!mblk)
		return;

	/* Lock-free release of a caller reference. A cached block holds
	 * refcount >= 1 (1 = the cache's reference: "released but
	 * cached"). Dropping a caller reference that leaves the count at
	 * 1 does the bookkeeping: an ERROR block is evicted (cache
	 * reference dropped, freed when it hits 0), a clean block records
	 * its last-used timestamp (a benign-race LRU hint). Reaching 0
	 * means the cache already dropped its reference (the block was
	 * evicted) and we were the last caller: free it now.
	 *
	 * The rcu_read_lock() spans the decrement and the "last caller"
	 * bookkeeping: after the decrement to refcount 1 the block is held
	 * only by the cache reference, and a concurrent eviction (xa_erase
	 * + dec to 0 + call_rcu) may schedule its free. The read-side
	 * section entered BEFORE the decrement keeps the descriptor alive
	 * until the bookkeeping is done (the grace period cannot end while
	 * this CPU is in the read-side section, and eviction can only
	 * observe refcount 1 after the decrement). */
	rcu_read_lock();
	if (!refcount_dec_and_test(&mblk->ref)) {
		if (refcount_read(&mblk->ref) == 1) {
			if (test_bit(RTIER_META_ERROR, &mblk->state) &&
			    !test_bit(RTIER_META_DIRTY, &mblk->state)) {
				rtier_evict_mblock(zmd, mblk);
			} else if (!test_bit(RTIER_META_DIRTY, &mblk->state)) {
				WRITE_ONCE(mblk->last_used, ktime_get_ns());
			}
		}
		rcu_read_unlock();
		return;
	}
	rcu_read_unlock();

	rtier_mblock_free_rcu(mblk);
}

/*
 * Get a metadata block from the cache. If the block
 * is not present, read it from disk.
 */
struct rtier_mblock *rtier_get_mblock(struct rtier_metadata *zmd,
					 sector_t mblk_no)
{
	struct rtier_mblock *mblk;
	struct rtier_dev *dev = zmd->sb[zmd->mblk_primary].dev;

	/* Lock-free cache lookup */
	mblk = rtier_get_mblock_fast(zmd, mblk_no);

	if (!mblk) {
		/* Cache miss: read the block from disk */
		mblk = rtier_get_mblock_slow(zmd, mblk_no);
		if (IS_ERR(mblk))
			return mblk;
	}

	/* Wait for on-going read I/O and check for error */
	wait_on_bit_io(&mblk->state, RTIER_META_READING,
		       TASK_UNINTERRUPTIBLE);
	if (test_bit(RTIER_META_ERROR, &mblk->state)) {
		rtier_release_mblock(zmd, mblk);
		rtier_check_bdev(dev);
		return ERR_PTR(-EIO);
	}

	return mblk;
}

/*
 * Mark a metadata block dirty.
 */
void rtier_dirty_mblock(struct rtier_metadata *zmd, struct rtier_mblock *mblk)
{
	spin_lock(&zmd->mblk_lock);
	if (!test_and_set_bit(RTIER_META_DIRTY, &mblk->state))
		list_add_tail(&mblk->link, &zmd->mblk_dirty_list);
	spin_unlock(&zmd->mblk_lock);
}

/*
 * Metadata block cache accounting for rtier_status(). The dirty count
 * is computed under mblk_lock: rtier_dirty_mblock() modifies the dirty
 * list under that lock, so a lock-free traversal would be a torn read
 * rather than an approximation. The cached count and the min/max
 * bounds are plain values.
 */
void rtier_mblk_status(struct rtier_metadata *zmd, unsigned int *nr_cached,
		       unsigned int *nr_dirty, unsigned int *min,
		       unsigned int *max)
{
	struct rtier_mblock *mblk;
	unsigned int dirty = 0;

	spin_lock(&zmd->mblk_lock);
	list_for_each_entry(mblk, &zmd->mblk_dirty_list, link)
		dirty++;
	spin_unlock(&zmd->mblk_lock);

	*nr_cached = atomic_read(&zmd->nr_mblks);
	*nr_dirty = dirty;
	*min = zmd->min_nr_mblks;
	*max = zmd->max_nr_mblks;
}

/*
 * Issue a metadata block write BIO.
 */
int rtier_write_mblock(struct rtier_metadata *zmd, struct rtier_mblock *mblk,
		    unsigned int set)
{
	struct rtier_dev *dev = zmd->sb[set].dev;
	sector_t block = zmd->sb[set].block + mblk->no;
	struct bio *bio;

	if (rtier_bdev_is_dying(dev))
		return -EIO;

	bio = bio_alloc(dev->bdev, 1, REQ_OP_WRITE | REQ_META | REQ_PRIO,
			GFP_NOIO);
	if (!bio)
		return -ENOMEM;

	set_bit(RTIER_META_WRITING, &mblk->state);

	bio->bi_iter.bi_sector = rtier_blk2sect(block);
	bio->bi_private = mblk;
	bio->bi_end_io = rtier_mblock_bio_end_io;
	__bio_add_page(bio, mblk->page, RTIER_BLOCK_SIZE, 0);
	submit_bio(bio);

	return 0;
}
