// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"
#include "dm-rtier-meta-gen.h"

#include <linux/delay.h>

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * Metadata flush period: the periodic metadata-flush work
 * requeue interval in seconds. Clamped to [1, 3600]: 0 would requeue at
 * delay 0 and hot-spin the flush worker, and >3600 is a misconfiguration.
 * Per-target: ctr copies the module default, a "param" message overrides
 * it, and runtime sysfs only affects later targets.
 */
static unsigned int flush_period = 10;
module_param(flush_period, uint, 0644);
MODULE_PARM_DESC(flush_period,
		 "Metadata flush period in seconds (clamped to 1..3600)");

/*
 * Test-only fault injection: fail the phase after the log commit (the
 * in-place primary rewrite) without touching device health, so the
 * "log committed, primary failed" recovery is constructible from
 * userspace. Each unit fails one flush. Same discipline as the other
 * tier_debug_* hooks (set only through set_module_param, restore 0,
 * never set in production).
 */
static unsigned int tier_debug_flush_primary_fail;
module_param(tier_debug_flush_primary_fail, uint, 0644);
MODULE_PARM_DESC(tier_debug_flush_primary_fail,
		 "Debug: fail the next N post-log-commit primary flushes");

unsigned int rtier_flush_period(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.flush_period);
}

void rtier_flush_period_set(struct rtier_metadata *zmd, unsigned int v)
{
	if (v < 1)
		v = 1;
	else if (v > 3600)
		v = 3600;
	WRITE_ONCE(zmd->params.flush_period, v);
}

void rtier_flush_params_ctr(struct rtier_metadata *zmd)
{
	rtier_flush_period_set(zmd, flush_period);
}

/*
 * Probe a device's local block 0 for a dm-rtier super block and report
 * the zone size it records.
 *
 * The super block address is normally derived from the zone size, so on
 * a device with no hardware zone size (a non-zoned secondary device)
 * there is a chicken-and-egg problem: the geometry cannot be computed
 * before the zone size is known. Both copies we may care about sit at
 * local block 0 of their own device (the primary super block on the
 * regular device, the tertiary one on the secondary device - see
 * rtier_init_zones()), so a single 4KB read settles it without any
 * geometry.
 *
 * Only a CRC-valid super block is trusted, and only a nonzero
 * power-of-two zone size is reported: a legacy super block (0 in the
 * field, which was reserved padding when it was written) is reported as
 * "no value" so the caller falls back to its parameter/default.
 *
 * @is_tertiary receives whether the block we read is the tertiary copy
 * (sb_block == 0). The tool writes 0 there (dmr_write_super() passes the
 * device's block_offset, which is 0 for the secondary device) while a
 * primary copy always has sb_block == zone_id > 0, so this is also the
 * tool's device-order discriminator for single-device auto-pairing.
 *
 * Never fails the caller's control flow: an unreadable or foreign block
 * just returns an error and the caller keeps its fallback.
 */
int rtier_probe_secondary_sb(struct rtier_dev *dev, unsigned int *nr_blocks,
			     bool *is_tertiary)
{
	struct page *page;
	struct rtier_super *sb;
	u32 crc, stored_crc;
	u64 gen;
	int ret;

	if (!dev || !dev->bdev)
		return -EINVAL;

	page = alloc_page(GFP_NOIO);
	if (!page)
		return -ENOMEM;

	ret = rtier_rdwr_block(dev, REQ_OP_READ, 0, page);
	if (ret)
		goto out;

	sb = page_address(page);
	if (le32_to_cpu(sb->magic) != RTIER_MAGIC) {
		ret = -ENXIO;
		goto out;
	}

	gen = le64_to_cpu(sb->gen);
	stored_crc = le32_to_cpu(sb->crc);
	sb->crc = 0;
	crc = crc32_le(gen, (unsigned char *)sb, RTIER_BLOCK_SIZE);
	sb->crc = cpu_to_le32(stored_crc);
	if (crc != stored_crc) {
		ret = -ENXIO;
		goto out;
	}

	*is_tertiary = (le64_to_cpu(sb->sb_block) == 0);
	*nr_blocks = le32_to_cpu(sb->zone_nr_blocks);
	if (!*nr_blocks || !is_power_of_2(*nr_blocks)) {
		/* Legacy (or foreign) super block: no usable value. */
		ret = -ENODATA;
		goto out;
	}

	ret = 0;
out:
	__free_page(page);
	return ret;
}

/*
 * Read/write a metadata block.
 */
int rtier_rdwr_block(struct rtier_dev *dev, enum req_op op,
			  sector_t block, struct page *page)
{
	struct bio *bio;
	int ret;

	if (WARN_ON(!dev))
		return -EIO;

	if (rtier_bdev_is_dying(dev))
		return -EIO;

	bio = bio_alloc(dev->bdev, 1, op | REQ_SYNC | REQ_META | REQ_PRIO,
			GFP_NOIO);
	if (!bio)
		return -ENOMEM;
	bio->bi_iter.bi_sector = rtier_blk2sect(block);
	__bio_add_page(bio, page, RTIER_BLOCK_SIZE, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);

	if (ret)
		rtier_check_bdev(dev);
	return ret;
}

/*
 * Write super block of the specified metadata set with the given
 * generation (the caller picks the value from the staggered arithmetic
 * in dm-rtier-meta-gen.h: the log set commits at primary_gen + 1 and
 * the primary set completes at primary_gen + 2). The generation is the
 * super block CRC seed, so a torn super block write fails the CRC on
 * load.
 */
int rtier_write_sb(struct rtier_metadata *zmd, unsigned int set, u64 gen)
{
	struct rtier_mblock *mblk = zmd->sb[set].mblk;
	struct rtier_super *sb = zmd->sb[set].sb;
	struct rtier_dev *dev = zmd->sb[set].dev;
	sector_t sb_block;
	int ret;

	/* Rebuild every field so that stale data is never left on disk. */
	memset(sb, 0, RTIER_BLOCK_SIZE);

	sb->magic = cpu_to_le32(RTIER_MAGIC);

	sb->version = cpu_to_le32(zmd->sb_version);
	BUILD_BUG_ON(UUID_SIZE != 16);
	export_uuid(sb->rtier_uuid, &zmd->uuid);
	memcpy(sb->rtier_label, zmd->label, BDEVNAME_SIZE);
	export_uuid(sb->dev_uuid, &dev->uuid);

	sb->gen = cpu_to_le64(gen);

	/*
	 * The metadata always references the absolute block address,
	 * ie relative to the entire block range, not the per-device
	 * block address. The explicit (u64) cast pins the arithmetic in
	 * the 64-bit domain - zone->id is an unsigned int and without it
	 * the expression's width would follow the promotion rules of
	 * zone_nr_blocks_shift (sector_t, 64-bit on every supported
	 * build). Keep it verbatim identical to rtier_check_sb()'s
	 * (u64)dsb->zone->id << shift comparison so the two can never
	 * disagree on any device size.
	 */
	sb_block = (u64)zmd->sb[set].zone->id << zmd->zone_nr_blocks_shift;
	sb->sb_block = cpu_to_le64(sb_block);
	sb->nr_meta_blocks = cpu_to_le32(zmd->nr_meta_blocks);
	sb->nr_reserved_seq = cpu_to_le32(zmd->nr_reserved_seq);
	sb->nr_chunks = cpu_to_le32(zmd->nr_chunks);

	sb->nr_map_blocks = cpu_to_le32(zmd->nr_map_blocks);
	sb->nr_bitmap_blocks = cpu_to_le32(zmd->nr_bitmap_blocks);
	sb->nr_shadow_blocks = cpu_to_le32(zmd->nr_shadow_blocks);

	sb->features = cpu_to_le32(zmd->features);
	sb->headroom_zones = cpu_to_le32(zmd->headroom_zones);
	/* Always rewritten: a legacy super block (0 = the field did not
	 * exist yet) is self-healed by the first flush, which is what
	 * makes tolerating 0 on load safe. */
	sb->zone_nr_blocks = cpu_to_le32((u32)zmd->zone_nr_blocks);

	sb->crc = 0;
	sb->crc = cpu_to_le32(crc32_le(gen, (unsigned char *)sb, RTIER_BLOCK_SIZE));

	ret = rtier_rdwr_block(dev, REQ_OP_WRITE, zmd->sb[set].block,
			     mblk->page);
	if (ret == 0)
		ret = blkdev_issue_flush(dev->bdev);

	return ret;
}

/*
 * Write dirty metadata blocks to the specified set.
 */
static int rtier_write_dirty_mblocks(struct rtier_metadata *zmd,
				   struct list_head *write_list,
				   unsigned int set)
{
	struct rtier_mblock *mblk;
	struct rtier_dev *dev = zmd->sb[set].dev;
	struct blk_plug plug;
	int ret = 0, nr_mblks_submitted = 0;

	/* Issue writes */
	blk_start_plug(&plug);
	list_for_each_entry(mblk, write_list, link) {
		ret = rtier_write_mblock(zmd, mblk, set);
		if (ret)
			break;
		nr_mblks_submitted++;
	}
	blk_finish_plug(&plug);

	/* Wait for completion */
	list_for_each_entry(mblk, write_list, link) {
		if (!nr_mblks_submitted)
			break;
		wait_on_bit_io(&mblk->state, RTIER_META_WRITING,
			       TASK_UNINTERRUPTIBLE);
		if (test_bit(RTIER_META_ERROR, &mblk->state)) {
			clear_bit(RTIER_META_ERROR, &mblk->state);
			rtier_check_bdev(dev);
			ret = -EIO;
		}
		nr_mblks_submitted--;
	}

	/* Flush drive cache (this will also sync data) */
	if (ret == 0)
		ret = blkdev_issue_flush(dev->bdev);

	return ret;
}

/*
 * Log dirty metadata blocks.
 */
static int rtier_log_dirty_mblocks(struct rtier_metadata *zmd,
				  struct list_head *write_list,
				  bool *sb_attempted)
{
	unsigned int log_set = zmd->mblk_primary ^ 0x1;
	int ret;

	/*
	 * Write dirty blocks to the log set, then validate the log by
	 * flipping its super block generation: the log commits one
	 * generation above the primary set's current one (staggered
	 * arithmetic, dm-rtier-meta-gen.h), so a crash after this point
	 * leaves the log set the strictly higher one and the loader picks
	 * this complete committed batch.
	 */
	ret = rtier_write_dirty_mblocks(zmd, write_list, log_set);
	if (ret)
		return ret;

	*sb_attempted = true;
	return rtier_write_sb(zmd, log_set,
			      rtier_meta_log_gen(zmd->sb_gen));
}

/*
 * Establish a new durable anchor after an uncertain commit. A raw read
 * alone can hit volatile cache after a failed barrier. First require a
 * successful barrier, then read both SBs: an unreadable copy might be the
 * true highest generation, unlike one that was read and failed its CRC.
 * The choice may never go below the last confirmed commit.
 */
static int rtier_sb_durable_choice(struct rtier_metadata *zmd, u64 min_gen)
{
	struct page *page;
	u64 gen[2] = {0, 0};
	bool good[2] = {false, false};
	int i, sel = -1;

	if (blkdev_issue_flush(zmd->sb[zmd->mblk_primary].dev->bdev))
		return -EIO;

	/*
	 * A single transient GFP_NOIO failure must not dead-mark an otherwise
	 * healthy target. Retry a bounded number of times - one page in an
	 * error path, no throughput concern - and report the allocation
	 * failure distinctly (-ENOMEM) so the log does not blame the disk.
	 */
	for (i = 0; i < 3; i++) {
		page = alloc_page(GFP_NOIO);
		if (page)
			break;
		if (i < 2)
			msleep(1);
	}
	if (!page)
		return -ENOMEM;

	for (i = 0; i < 2; i++) {
		struct rtier_super *sb;
		u32 crc, stored_crc;

		if (!zmd->sb[i].dev ||
		    rtier_rdwr_block(zmd->sb[i].dev, REQ_OP_READ,
				    zmd->sb[i].block, page)) {
			__free_page(page);
			return -EIO;
		}
		sb = page_address(page);
		if (le32_to_cpu(sb->magic) != RTIER_MAGIC)
			continue;
		gen[i] = le64_to_cpu(sb->gen);
		stored_crc = le32_to_cpu(sb->crc);
		sb->crc = 0;
		crc = crc32_le(gen[i], (unsigned char *)sb,
			       RTIER_BLOCK_SIZE);
		sb->crc = cpu_to_le32(stored_crc);
		if (crc != stored_crc)
			continue;
		good[i] = true;
	}

	__free_page(page);

	if (good[0] && good[1])
		sel = (gen[1] > gen[0]) ? 1 : 0;
	else if (good[0])
		sel = 0;
	else if (good[1])
		sel = 1;

	if (sel < 0 || gen[sel] < min_gen)
		return -EIO;

	zmd->sb_gen = gen[sel];

	return sel;
}

enum {
	RTIER_CAPACITY_WRITE = -1,
	RTIER_CAPACITY_VALIDITY_WRITE = -2,
};

int rtier_data_write_start(struct dm_zone *zone)
{
	struct rtier_metadata *zmd = zone->dev->metadata;
	unsigned int shard;

	if (zone->dev->dev_idx == 1) {
		atomic_inc(&zmd->capacity_writes);
		WRITE_ONCE(zmd->capacity_dirty, true);
		if (zone->bzone || (rtier_is_seq_soft(zone) &&
				    rtier_weight(zone) != zmd->zone_nr_blocks))
			return RTIER_CAPACITY_VALIDITY_WRITE;
		return RTIER_CAPACITY_WRITE;
	}

	/* A full SSD data zone needs no validity or mapping change on an
	 * overwrite. Its explicit sync still flushes SSD like any other. */
	if (!rtier_is_buf(zone) && rtier_weight(zone) == zmd->zone_nr_blocks)
		return 0;

	shard = raw_smp_processor_id() % RTIER_WRITE_SHARDS;
	atomic_inc(&zmd->ssd_writes[shard].pending);
	return shard + 1;
}

void rtier_data_write_end(struct rtier_metadata *zmd, int slot,
			  blk_status_t status)
{
	atomic_t *pending;

	if (!slot)
		return;
	/* A lower write error on a potential ownership change must not let
	 * the in-memory validity changes overwrite the durable map. */
	if (unlikely(status && (slot > 0 ||
				slot == RTIER_CAPACITY_VALIDITY_WRITE))) {
		if (!READ_ONCE(zmd->flush_failed))
			rtier_zmd_err(zmd, "Data write failed during validity update; metadata commit blocked");
		WRITE_ONCE(zmd->flush_failed, true);
		wake_up_all(&zmd->free_wq);
	}
	pending = slot > 0 ? &zmd->ssd_writes[slot - 1].pending :
			     &zmd->capacity_writes;
	if (atomic_dec_and_test(pending) && waitqueue_active(&zmd->data_write_wq))
		wake_up(&zmd->data_write_wq);
}

static bool rtier_data_writes_pending(struct rtier_metadata *zmd)
{
	unsigned int i;

	if (atomic_read(&zmd->capacity_writes))
		return true;
	for (i = 0; i < RTIER_WRITE_SHARDS; i++)
		if (atomic_read(&zmd->ssd_writes[i].pending))
			return true;
	return false;
}

/* New foreground writes are excluded by the metadata write semaphore.
 * Completion needs neither metadata lock. Migration writes to the capacity
 * device are made durable before their metadata changes are published. */
static int rtier_flush_capacity_writes(struct rtier_metadata *zmd)
{
	struct rtier_dev *dev = &zmd->dev[1];
	int ret;

	if (!READ_ONCE(zmd->capacity_dirty))
		return 0;

	ret = blkdev_issue_flush(dev->bdev);
	if (ret) {
		rtier_dev_err(dev, "Capacity write flush failed %d", ret);
		rtier_check_bdev(dev);
		return ret;
	}
	WRITE_ONCE(zmd->capacity_dirty, false);
	return 0;
}

/*
 * Flush dirty metadata blocks.
 */
int rtier_flush_metadata(struct rtier_metadata *zmd)
{
	struct rtier_mblock *mblk;
	struct list_head write_list;
	struct rtier_dev *dev;
	int ret;
	bool log_committed = false;
	bool log_sb_attempted = false;

	if (WARN_ON(!zmd))
		return 0;

	INIT_LIST_HEAD(&write_list);

	/*
	 * Make sure that metadata blocks are stable before logging: take
	 * the write lock on the metadata semaphore to prevent target BIOs
	 * from modifying metadata.
	 */
	down_write(&zmd->mblk_sem);
	dev = zmd->sb[zmd->mblk_primary].dev;

	/*
	 * This is called from the target flush work and reclaim work.
	 * Concurrent execution is not allowed.
	 */
	rtier_lock_flush(zmd);

	if (READ_ONCE(zmd->flush_failed) || rtier_bdev_is_dying(dev)) {
		ret = -EIO;
		goto out;
	}

	/* A clone can have been deferred by submit_bio_noacct(). An SSD
	 * barrier alone cannot order one that has not reached its backend. */
	wait_event(zmd->data_write_wq, !rtier_data_writes_pending(zmd));
	if (READ_ONCE(zmd->flush_failed)) {
		ret = -EIO;
		goto out;
	}

	/* Includes the no-dirty-metadata case: an in-place capacity write
	 * can leave all validity bits unchanged. */
	ret = rtier_flush_capacity_writes(zmd);
	if (ret)
		goto out;

	/* Get dirty blocks */
	spin_lock(&zmd->mblk_lock);
	list_splice_init(&zmd->mblk_dirty_list, &write_list);
	spin_unlock(&zmd->mblk_lock);

	/* If there are no dirty metadata blocks, just flush the device cache */
	if (list_empty(&write_list)) {
		ret = blkdev_issue_flush(dev->bdev);
		if (ret == 0) {
			/* An already durable map may need a fresh recovery mirror. */
			WRITE_ONCE(zmd->ckpt_committed_seq, zmd->ckpt_map_seq);
			rtier_ckpt_schedule(zmd);
			/*
			 * Fast path is not a no-op for discard: the batch
			 * budget can leave staged zones behind (their map
			 * mblocks were cleaned by the flush that produced
			 * the remainder), and the next flush without any
			 * metadata change goes through this path - it is
			 * their only drain point. Zones staged but never
			 * dirtied (e.g. free of an unmapped buffer zone)
			 * also rely on this path.
			 */
			rtier_release_retired_zones(zmd);
			rtier_discard_splice_staging(zmd);
			goto out;
		}
		goto err;
	}

	/*
	 * The primary metadata set is still clean. Keep it this way until
	 * all updates are successful in the secondary set. That is, use
	 * the secondary set as a log.
	 */
	ret = rtier_log_dirty_mblocks(zmd, &write_list, &log_sb_attempted);
	if (ret)
		goto err;

	/* The log set is committed from here on: its super block carries a
	 * generation strictly above the primary set's current one. */
	log_committed = true;

	/*
	 * Test-only fault injection: fail after the log commit, at the
	 * in-place primary rewrite, without marking the device dying.
	 */
	if (tier_debug_flush_primary_fail) {
		tier_debug_flush_primary_fail--;
		ret = -EIO;
		goto err;
	}

	/*
	 * The log is on disk. It is now safe to update in place
	 * in the primary metadata set: it completes two generations
	 * above its previous value (one above the log's), so after the
	 * flush the primary set is exactly one generation above the log
	 * and the two sets can never tie.
	 */
	ret = rtier_write_dirty_mblocks(zmd, &write_list, zmd->mblk_primary);
	if (ret)
		goto err;

	ret = rtier_write_sb(zmd, zmd->mblk_primary,
			     rtier_meta_primary_gen(zmd->sb_gen));
	if (ret)
		goto err;

	while (!list_empty(&write_list)) {
		mblk = list_first_entry(&write_list, struct rtier_mblock, link);
		list_del_init(&mblk->link);

		spin_lock(&zmd->mblk_lock);
		clear_bit(RTIER_META_DIRTY, &mblk->state);
		if (refcount_read(&mblk->ref) == 1)
			WRITE_ONCE(mblk->last_used, ktime_get_ns());
		spin_unlock(&zmd->mblk_lock);
	}

	/* The primary set now carries this generation on disk. */
	zmd->sb_gen = rtier_meta_primary_gen(zmd->sb_gen);

	/* Publish the committed map before the checkpoint worker snapshots it. */
	WRITE_ONCE(zmd->ckpt_committed_seq, zmd->ckpt_map_seq);
	rtier_ckpt_schedule(zmd);

	/*
	 * The unmap of every staged zone is now durable (or was never
	 * dirty): hand them to the discard worker. Inside the lock region,
	 * before the error path - a failed flush must leave staging alone.
	 */
	rtier_release_retired_zones(zmd);
	rtier_discard_splice_staging(zmd);
out:
	rtier_unlock_flush(zmd);
	up_write(&zmd->mblk_sem);

	return ret;

err:
	/*
	 * Observability: the splice-back below must never silently lose
	 * dirty metadata blocks - a failure here is reported (unconditionally:
	 * a metadata flush failure is rare enough to always warrant a line,
	 * and rate limiting would hide the first failure of a test window
	 * after an earlier storm; t22 §8 asserts on this line).
	 */
	rtier_dev_err(dev, "Metadata flush failed %d", ret);

	/*
	 * A failure after the log commit means the flush died while rewriting
	 * the primary set in place - but a failed flush does NOT prove the
	 * in-place write (or even the log's super block) did not reach the
	 * disk: rtier_write_sb() writes the block and only then flushes, and
	 * the flush error is what the caller sees. Leaving mblk_primary/sb_gen
	 * untouched would make the next flush rewrite the highest-generation
	 * set on disk in place and re-commit it at the same generation,
	 * breaking the "the set being written is always the lower one"
	 * invariant: a crash inside that window would tear the highest set
	 * while its super block stays valid, and the loader (which only
	 * compares content on an equal-generation tie) would select a batch
	 * that mixes two generations. Re-anchor only after a successful
	 * barrier and read-back, never below a log commit we already know
	 * was durable. Otherwise prevent another rewrite.
	 */
	if (log_sb_attempted) {
		u64 min_gen = log_committed ? rtier_meta_log_gen(zmd->sb_gen) :
					      zmd->sb_gen;
		int sel = rtier_sb_durable_choice(zmd, min_gen);

		if (sel < 0) {
			/*
			 * The durable state is unknown - neither set could be
			 * established, or no scratch page was available (even
			 * after the bounded retry). Guessing could let the
			 * next flush tear the highest set. Fail closed, and
			 * name the actual cause so a transient allocation
			 * failure is not misread as a corrupt disk.
			 */
			if (sel == -ENOMEM)
				rtier_dev_err(dev,
					      "Metadata flush failed %d; no scratch page for the "
					      "super block read-back - marking device dying",
					      ret);
			else
				rtier_dev_err(dev,
					      "Metadata flush failed %d; no durable metadata "
					      "set readable - marking device dying", ret);
			WRITE_ONCE(zmd->flush_failed, true);
			wake_up_all(&zmd->free_wq);
		} else if (sel != zmd->mblk_primary) {
			zmd->mblk_primary = sel;
			if (log_committed)
				rtier_dev_warn(dev,
					       "Metadata flush failed %d after log commit; "
					       "promoted log set %u to primary (gen %llu)",
					       ret, zmd->mblk_primary, zmd->sb_gen);
			else
				rtier_dev_warn(dev,
					       "Metadata flush failed %d; promoted set %u "
					       "to primary (gen %llu)",
					       ret, zmd->mblk_primary, zmd->sb_gen);
		} else if (log_committed) {
			rtier_dev_warn(dev,
				       "Metadata flush failed %d after log commit; active "
				       "set %u re-anchored (gen %llu)",
				       ret, zmd->mblk_primary, zmd->sb_gen);
		}
	}

	if (!list_empty(&write_list)) {
		spin_lock(&zmd->mblk_lock);
		list_splice(&write_list, &zmd->mblk_dirty_list);
		spin_unlock(&zmd->mblk_lock);
	}
	if (!rtier_check_bdev(dev))
		ret = -EIO;
	goto out;
}
