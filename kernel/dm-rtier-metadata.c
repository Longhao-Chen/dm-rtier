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
 * Various accessors
 */
static unsigned int rtier_dev_zone_id(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	if (WARN_ON(!zone))
		return 0;

	return zone->id - zone->dev->zone_offset;
}

sector_t rtier_start_sect(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	unsigned int zone_id = rtier_dev_zone_id(zmd, zone);

	return (sector_t)zone_id << zmd->zone_nr_sectors_shift;
}

sector_t rtier_start_block(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	unsigned int zone_id = rtier_dev_zone_id(zmd, zone);

	return (sector_t)zone_id << zmd->zone_nr_blocks_shift;
}

unsigned int rtier_zone_nr_blocks(struct rtier_metadata *zmd)
{
	return zmd->zone_nr_blocks;
}

unsigned int rtier_zone_nr_sectors(struct rtier_metadata *zmd)
{
	return zmd->zone_nr_sectors;
}

unsigned int rtier_zone_nr_sectors_shift(struct rtier_metadata *zmd)
{
	return zmd->zone_nr_sectors_shift;
}

unsigned int rtier_nr_zones(struct rtier_metadata *zmd)
{
	return zmd->nr_zones;
}

unsigned int rtier_nr_chunks(struct rtier_metadata *zmd)
{
	return zmd->nr_chunks;
}

atomic_t *rtier_chunk_readers(struct rtier_metadata *zmd)
{
	return zmd->chunk_readers;
}

atomic_t *rtier_chunk_writers(struct rtier_metadata *zmd)
{
	return zmd->chunk_writers;
}

unsigned int rtier_nr_cache_zones(struct rtier_metadata *zmd)
{
	return zmd->nr_cache;
}

unsigned int rtier_nr_unmap_cache_zones(struct rtier_metadata *zmd)
{
	return atomic_read(&zmd->unmap_nr_cache);
}

unsigned int rtier_nr_seq_zones(struct rtier_metadata *zmd, int idx)
{
	return zmd->dev[idx].nr_seq;
}

unsigned int rtier_nr_unmap_seq_zones(struct rtier_metadata *zmd, int idx)
{
	return atomic_read(&zmd->dev[idx].unmap_nr_seq);
}

struct dm_zone *rtier_get(struct rtier_metadata *zmd, unsigned int zone_id)
{
	return xa_load(&zmd->zones, zone_id);
}

struct dm_zone *rtier_insert(struct rtier_metadata *zmd,
				  unsigned int zone_id, struct rtier_dev *dev)
{
	struct dm_zone *zone = kzalloc_obj(struct dm_zone);

	if (!zone)
		return ERR_PTR(-ENOMEM);

	if (xa_insert(&zmd->zones, zone_id, zone, GFP_KERNEL)) {
		kfree(zone);
		return ERR_PTR(-EBUSY);
	}

	INIT_LIST_HEAD(&zone->link);
	INIT_LIST_HEAD(&zone->discard_link);
	atomic_set(&zone->refcount, 0);
	zone->id = zone_id;
	zone->chunk = RTIER_MAP_UNMAPPED;
	zone->dev = dev;

	return zone;
}

const char *rtier_metadata_label(struct rtier_metadata *zmd)
{
	return (const char *)zmd->label;
}

bool rtier_check_dev(struct rtier_metadata *zmd)
{
	unsigned int i;

	for (i = 0; i < zmd->nr_devs; i++) {
		if (!rtier_check_bdev(&zmd->dev[i]))
			return false;
	}
	return true;
}

bool rtier_dev_is_dying(struct rtier_metadata *zmd)
{
	unsigned int i;

	if (READ_ONCE(zmd->flush_failed))
		return true;

	for (i = 0; i < zmd->nr_devs; i++) {
		if (rtier_bdev_is_dying(&zmd->dev[i]))
			return true;
	}
	return false;
}

/*
 * Lock/unlock mapping table.
 * The map lock also protects all the zone lists.
 */
void rtier_lock_map(struct rtier_metadata *zmd)
{
	mutex_lock(&zmd->map_lock);
}

void rtier_unlock_map(struct rtier_metadata *zmd)
{
	mutex_unlock(&zmd->map_lock);
}

/*
 * Lock/unlock metadata access. This is a "read" lock on a semaphore
 * that prevents metadata flush from running while metadata are being
 * modified. The actual metadata write mutual exclusion is achieved with
 * the map lock and zone state management (active and reclaim state are
 * mutually exclusive).
 */
void rtier_lock_metadata(struct rtier_metadata *zmd)
{
	down_read(&zmd->mblk_sem);
}

bool rtier_try_lock_metadata(struct rtier_metadata *zmd)
{
	return down_read_trylock(&zmd->mblk_sem);
}

void rtier_unlock_metadata(struct rtier_metadata *zmd)
{
	up_read(&zmd->mblk_sem);
}

/*
 * Lock/unlock flush: prevent concurrent executions
 * of rtier_flush_metadata as well as metadata modification in reclaim
 * while flush is being executed.
 */
void rtier_lock_flush(struct rtier_metadata *zmd)
{
	mutex_lock(&zmd->mblk_flush_lock);
}

void rtier_unlock_flush(struct rtier_metadata *zmd)
{
	mutex_unlock(&zmd->mblk_flush_lock);
}

/*
 * Cleanup the zoned metadata resources.
 */
static void rtier_cleanup_metadata(struct rtier_metadata *zmd)
{
	struct rtier_mblock *mblk;
	unsigned long idx;
	int i;

	/*
	 * Quiesce checkpoint mirroring first: a queued or running checkpoint
	 * write dereferences zmd->map_mblk[] and the private page buffers, so
	 * it must be stopped before anything below is released.
	 */
	rtier_ckpt_free(zmd);

	/* Path B per-chunk reader/writer counters (kvfree(NULL) is a no-op). */
	kvfree(zmd->chunk_readers);
	zmd->chunk_readers = NULL;
	kvfree(zmd->chunk_writers);
	zmd->chunk_writers = NULL;

	/* Release zone mapping resources */
	if (zmd->map_mblk) {
		for (i = 0; i < zmd->nr_map_blocks + zmd->nr_shadow_blocks; i++)
			rtier_release_mblock(zmd, zmd->map_mblk[i]);
		kfree(zmd->map_mblk);
		zmd->map_mblk = NULL;
	}

	/* Release super blocks */
	for (i = 0; i < 2; i++) {
		if (zmd->sb[i].mblk) {
			rtier_free_mblock(zmd, zmd->sb[i].mblk);
			zmd->sb[i].mblk = NULL;
		}
	}

	/* Free cached blocks: the dirty list first (its blocks are also in
	 * the xarray), then any remainder still in the cache (map blocks
	 * released above and any leaked references). */
	while (!list_empty(&zmd->mblk_dirty_list)) {
		mblk = list_first_entry(&zmd->mblk_dirty_list,
					struct rtier_mblock, link);
		rtier_zmd_warn(zmd, "mblock %llu still in dirty list (ref %u)",
			     (u64)mblk->no, refcount_read(&mblk->ref));
		list_del_init(&mblk->link);
		xa_erase(&zmd->mblk_xa, mblk->no);
		rtier_free_mblock(zmd, mblk);
	}

	xa_for_each(&zmd->mblk_xa, idx, mblk) {
		/*
		 * Resident cache blocks are by design (stage 19: clean
		 * blocks stay cached until the shrinker/allocator evicts
		 * them) and hold exactly the cache reference (ref == 1)
		 * at teardown: force-releasing them is not a leak and
		 * must not warn per block on every clean remove (that
		 * spammed ~one KERN_WARNING per resident map/shadow/
		 * bitmap block). Only warn for a genuinely outstanding
		 * reference (ref > 1) or a dirty block that escaped the
		 * dirty-list drain above.
		 */
		if (refcount_read(&mblk->ref) != 1 ||
		    test_bit(RTIER_META_DIRTY, &mblk->state))
			rtier_zmd_warn(zmd, "mblock %llu ref %u still in cache",
				     (u64)mblk->no, refcount_read(&mblk->ref));
		else
			rtier_zmd_debug(zmd,
					"mblock %llu ref %u still in cache",
					(u64)mblk->no,
					refcount_read(&mblk->ref));
		refcount_set(&mblk->ref, 0);
		xa_erase(&zmd->mblk_xa, idx);
		rtier_free_mblock(zmd, mblk);
	}
	xa_destroy(&zmd->mblk_xa);

	/*
	 * Destroy the discard workqueue before the zone descriptors are
	 * freed: the worker holds dm_zone pointers (to clear pending
	 * bits), so it must be gone first. NULL-guarded because the ctr
	 * error path runs this with a NULL workqueue when the creation
	 * failed, and the dtr path is equally expected to be safe. The
	 * stop bit (set by the DM core suspend that always precedes dtr)
	 * makes a running worker exit immediately, so no discard is issued
	 * at teardown time by design.
	 */
	if (zmd->discard_wq)
		destroy_workqueue(zmd->discard_wq);

	/* Free the zone descriptors */
	rtier_drop_zones(zmd);

	mutex_destroy(&zmd->ckpt_lock);

	mutex_destroy(&zmd->mblk_flush_lock);
	mutex_destroy(&zmd->map_lock);
}

static void rtier_print_dev(struct rtier_metadata *zmd, int num)
{
	struct rtier_dev *dev = &zmd->dev[num];

	if (!bdev_is_zoned(dev->bdev))
		rtier_dev_info(dev, "Regular block device");
	else
		rtier_dev_info(dev, "Host-managed zoned block device");

	{
		sector_t sector_offset =
			dev->zone_offset << zmd->zone_nr_sectors_shift;

		rtier_dev_info(dev, "  %llu 512-byte logical sectors (offset %llu)",
			     (u64)dev->capacity, (u64)sector_offset);
		rtier_dev_info(dev, "  %u zones of %llu 512-byte logical sectors (offset %llu)",
			     dev->nr_zones, (u64)zmd->zone_nr_sectors,
			     (u64)dev->zone_offset);
	}
}

/*
 * Initialize the zoned metadata.
 */
int rtier_ctr_metadata(struct rtier_dev *dev, int num_dev,
		     struct rtier_metadata **metadata,
		     const char *devname)
{
	struct rtier_metadata *zmd;
	unsigned int i;
	struct dm_zone *zone;
	int ret;

	zmd = kzalloc_obj(struct rtier_metadata);
	if (!zmd)
		return -ENOMEM;

	strscpy(zmd->devname, devname);
	zmd->dev = dev;
	zmd->nr_devs = num_dev;
	xa_init(&zmd->mblk_xa);
	init_rwsem(&zmd->mblk_sem);
	mutex_init(&zmd->mblk_flush_lock);
	spin_lock_init(&zmd->mblk_lock);
	INIT_LIST_HEAD(&zmd->mblk_dirty_list);
	atomic_set(&zmd->capacity_writes, 0);
	for (i = 0; i < RTIER_WRITE_SHARDS; i++)
		atomic_set(&zmd->ssd_writes[i].pending, 0);
	init_waitqueue_head(&zmd->data_write_wq);

	mutex_init(&zmd->map_lock);
	mutex_init(&zmd->ckpt_lock);

	atomic_set(&zmd->unmap_nr_cache, 0);
	INIT_LIST_HEAD(&zmd->unmap_cache_list);
	INIT_LIST_HEAD(&zmd->map_cache_list);
	INIT_LIST_HEAD(&zmd->retired_zones);

	atomic_set(&zmd->nr_reserved_seq_zones, 0);
	INIT_LIST_HEAD(&zmd->reserved_seq_zones_list);

	init_waitqueue_head(&zmd->free_wq);

	atomic_set(&zmd->nr_discard_pending, 0);
	atomic_set(&zmd->nr_discard_staged, 0);
	spin_lock_init(&zmd->discard_lock);
	INIT_LIST_HEAD(&zmd->discard_list);
	INIT_LIST_HEAD(&zmd->discard_staging_list);
	INIT_WORK(&zmd->discard_work, rtier_discard_work);

	/* Initialize zone descriptors */
	ret = rtier_init_zones(zmd);
	if (ret)
		goto err;

	/*
	 * Probe the discard capability of every device up front: backends
	 * without discard support must never queue discard work (they are
	 * silently skipped; a runtime -EOPNOTSUPP remains as fallback).
	 * Note that loop devices do report discard when their backing
	 * file system supports punch-hole, so this is not a blanket
	 * degradation for the loop-backed test setups.
	 */
	for (i = 0; i < zmd->nr_devs; i++) {
		if (!bdev_max_discard_sectors(zmd->dev[i].bdev))
			set_bit(RTIER_BDEV_NO_DISCARD_BIT,
				&zmd->dev[i].discard_flags);
	}

	/* Get super block */
	ret = rtier_load_sb(zmd);
	if (ret)
		goto err;

	/* Set metadata zones starting from sb_zone */
	for (i = 0; i < zmd->nr_meta_zones << 1; i++) {
		zone = rtier_get(zmd, zmd->sb[0].zone->id + i);
		if (!zone) {
			rtier_zmd_err(zmd,
				    "metadata zone %u not present", i);
			ret = -ENXIO;
			goto err;
		}
		if (!rtier_is_rnd(zone) && !rtier_is_cache(zone)) {
			rtier_zmd_err(zmd,
				    "metadata zone %d is not random", i);
			ret = -ENXIO;
			goto err;
		}
		set_bit(RTIER_META, &zone->flags);
	}
	/* Load mapping table */
	ret = rtier_load_mapping(zmd);
	if (ret)
		goto err;

	/*
	 * Degraded layout (nr_cache == 0) is rejected: without at least one
	 * usable cache zone on the SSD, the bio write path would have no
	 * cache zone to allocate from and would deadlock in
	 * rtier_wait_for_free_zones(). The format tool
	 * refuses such layouts up front, but a raw "dmsetup table" bypasses
	 * it, so the kernel must be the authoritative guard: a clean -ENXIO
	 * here (refcount 0, no oops) instead of a hang.
	 */
	if (!rtier_nr_cache_zones(zmd)) {
		rtier_zmd_err(zmd, "No usable cache zones (degraded layout rejected)");
		ret = -ENXIO;
		goto err;
	}

	/*
	 * Path B per-chunk reader/writer counters (read without chunk
	 * work). Allocated eagerly with no fallback:
	 * they are the read path's core state, so a failure fails the
	 * ctr cleanly (three-part discipline: clean error, no oops,
	 * refcount 0) rather than degrading. kvcalloc zero-initialises
	 * each atomic_t (readers == 0, writers == 0).
	 */
	zmd->chunk_readers = kvcalloc(zmd->nr_chunks, sizeof(atomic_t),
				      GFP_KERNEL);
	zmd->chunk_writers = kvcalloc(zmd->nr_chunks, sizeof(atomic_t),
				      GFP_KERNEL);
	if (!zmd->chunk_readers || !zmd->chunk_writers) {
		rtier_zmd_err(zmd, "Allocate chunk reader/writer counters failed");
		ret = -ENOMEM;
		goto err;
	}

	/* Initialize recovery checkpoint mirroring (best effort). */
	rtier_ckpt_init(zmd);

	/*
	 * Cache size boundaries: allow at least 2 super blocks, the chunk map
	 * blocks and enough blocks to be able to cache the bitmap blocks of
	 * up to 16 zones when idle (min_nr_mblks). Otherwise, if busy, allow
	 * the cache to add 512 more metadata blocks.
	 */
	zmd->min_nr_mblks = 2 + zmd->nr_map_blocks + zmd->nr_shadow_blocks +
		zmd->zone_nr_bitmap_blocks * 16;
	zmd->max_nr_mblks = zmd->min_nr_mblks + 512;

	/*
	 * Discard workqueue. WQ_MEM_RECLAIM: the write path's forward
	 * progress depends on the discard worker clearing pending bits
	 * and waking free_wq (an "all pending" allocation would otherwise
	 * stall in the 1s wait loop), so it needs a rescuer thread.
	 * Created before the shrinker below on purpose: a failure here
	 * must land on the error path while no shrinker is registered -
	 * rtier_cleanup_metadata() does not free the shrinker, so a
	 * failure after registering it would leak a shrinker pointing at
	 * freed memory.
	 */
	zmd->discard_wq = alloc_workqueue("rtier_dwq_%s",
					  WQ_MEM_RECLAIM | WQ_UNBOUND, 0,
					  devname);
	if (!zmd->discard_wq) {
		ret = -ENOMEM;
		rtier_zmd_err(zmd, "Create discard workqueue failed");
		goto err;
	}

	/* Metadata cache shrinker */
	zmd->mblk_shrinker = shrinker_alloc(0,  "dm-rtier-meta:(%u:%u)",
					    MAJOR(dev->bdev->bd_dev),
					    MINOR(dev->bdev->bd_dev));
	if (!zmd->mblk_shrinker) {
		ret = -ENOMEM;
		rtier_zmd_err(zmd, "Allocate metadata cache shrinker failed");
		goto err;
	}

	zmd->mblk_shrinker->count_objects = rtier_mblock_shrinker_count;
	zmd->mblk_shrinker->scan_objects = rtier_mblock_shrinker_scan;
	zmd->mblk_shrinker->private_data = zmd;

	shrinker_register(zmd->mblk_shrinker);

	rtier_zmd_info(zmd, "DM-Rtier metadata version %d", zmd->sb_version);
	for (i = 0; i < zmd->nr_devs; i++)
		rtier_print_dev(zmd, i);

	rtier_zmd_info(zmd, "  %u zones of %llu 512-byte logical sectors",
		     zmd->nr_zones, (u64)zmd->zone_nr_sectors);
	rtier_zmd_debug(zmd, "  %u metadata zones",
		      zmd->nr_meta_zones * 2);
	rtier_zmd_debug(zmd, "  %u data zones for %u chunks",
		      zmd->nr_data_zones, zmd->nr_chunks);
	rtier_zmd_debug(zmd, "    %u cache zones (%u unmapped)",
		      zmd->nr_cache, atomic_read(&zmd->unmap_nr_cache));
	for (i = 0; i < zmd->nr_devs; i++) {
		rtier_zmd_debug(zmd, "    %u sequential zones (%u unmapped)",
			      rtier_nr_seq_zones(zmd, i),
			      rtier_nr_unmap_seq_zones(zmd, i));
	}
	rtier_zmd_debug(zmd, "  %u reserved sequential data zones",
		      zmd->nr_reserved_seq);
	rtier_zmd_debug(zmd, "Format:");
	rtier_zmd_debug(zmd, "%u metadata blocks per set (%u max cache)",
		      zmd->nr_meta_blocks, zmd->max_nr_mblks);
	rtier_zmd_debug(zmd, "  %u data zone mapping blocks",
		      zmd->nr_map_blocks);
	rtier_zmd_debug(zmd, "  %u bitmap blocks",
		      zmd->nr_bitmap_blocks);

	*metadata = zmd;

	return 0;
err:
	rtier_cleanup_metadata(zmd);
	kfree(zmd);
	*metadata = NULL;

	return ret;
}

/*
 * Cleanup the zoned metadata resources.
 */
void rtier_dtr_metadata(struct rtier_metadata *zmd)
{
	shrinker_free(zmd->mblk_shrinker);
	rtier_cleanup_metadata(zmd);
	kfree(zmd);
}
