// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"
#include "dm-rtier-lru-throttle.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * LRU rotation throttle window (jiffies): the mapped-zone lists are
 * rotated at most once per window per zone instead of on every bio
 * (each rotation is 2-4 list operations plus the list head cache
 * line contention). 0 disables the throttle (historical per-bio
 * rotation). Default HZ = one second; the decision arithmetic lives
 * in the shared header dm-rtier-lru-throttle.h, which the unit tests
 * execute too. 0644 with the set_module_param discipline: tests pin
 * and restore it.
 */
static unsigned int lru_throttle_hz = HZ;
module_param(lru_throttle_hz, uint, 0644);
MODULE_PARM_DESC(lru_throttle_hz,
		 "LRU rotation throttle window in jiffies (0 = off)");

/*
 * Debug only: force the zone with this global id to report
 * BLK_ZONE_COND_READONLY at init and on every re-report. Real read-only
 * degradation (media faults) cannot be synthesised with zloop/null_blk,
 * so the rescue-path tests need this hook; ~0U = off (data zone ids
 * start at 1, zone 0 is the tertiary metadata zone). 0644 with the
 * set_module_param discipline: tests must restore off.
 */
static unsigned int tier_debug_zone_readonly = ~0U;
module_param(tier_debug_zone_readonly, uint, 0644);
MODULE_PARM_DESC(tier_debug_zone_readonly,
		 "Debug only: global zone id forced to BLK_ZONE_COND_READONLY (0xffffffff = off)");

unsigned int rtier_lru_throttle_hz(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.lru_throttle_hz);
}

void rtier_lru_throttle_hz_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.lru_throttle_hz, v);
}



/*
 * Normalized write pointer position of a zone, in blocks.
 *
 * The kernel reports an invalid write pointer position (ULLONG_MAX) for
 * full, read-only and offline zones, so "wp - start" must never be
 * computed directly: rtier_sect2blk() would truncate the sentinel into a
 * garbage block number. A full zone is entirely written, hence its write
 * pointer is at the end of the zone; the write pointer of a read-only or
 * offline zone is meaningless, so treat it as 0. Mirrors the userspace
 * dmr_zone_wp_block() helper.
 */
static unsigned int rtier_zone_wp_block(struct blk_zone *blkz,
					unsigned int zone_nr_blocks)
{
	unsigned int wp_block;

	if (blkz->cond == BLK_ZONE_COND_FULL)
		return zone_nr_blocks;
	if (blkz->wp == (u64)-1 || blkz->wp < blkz->start)
		return 0;
	wp_block = rtier_sect2blk(blkz->wp - blkz->start);
	return wp_block > zone_nr_blocks ? zone_nr_blocks : wp_block;
}

/*
 * Initialize a zone descriptor.
 */
static int rtier_init_zone(struct blk_zone *blkz, unsigned int num, void *data)
{
	struct rtier_dev *dev = data;
	struct rtier_metadata *zmd = dev->metadata;
	int idx = num + dev->zone_offset;
	struct dm_zone *zone;

	zone = rtier_insert(zmd, idx, dev);
	if (IS_ERR(zone))
		return PTR_ERR(zone);

	/* Rescue-path test hook: synthesise a read-only degraded zone. */
	if (idx == tier_debug_zone_readonly)
		blkz->cond = BLK_ZONE_COND_READONLY;

	if (blkz->len != zmd->zone_nr_sectors) {
		/* Ignore the eventual runt (smaller) zone */
		set_bit(RTIER_OFFLINE, &zone->flags);
		return 0;
	}

	/*
	 * Devices that have zones with a capacity smaller than the zone size
	 * (e.g. NVMe zoned namespaces) are not supported.
	 */
	if (blkz->capacity != blkz->len)
		return -ENXIO;

	switch (blkz->type) {
	case BLK_ZONE_TYPE_CONVENTIONAL:
		/*
		 * Conventional zones other than zone 0 are software
		 * sequential zones (RTIER_SEQ_SOFT): kept in the sequential
		 * pool but random-writable - no hardware write pointer, no
		 * ZONE_RESET and no software wp either (wp_block stays 0).
		 * Zone 0 stays RTIER_RND: it hosts the tertiary super block
		 * and the recovery checkpoint, which need in-place rewrite.
		 */
		if (num == 0)
			set_bit(RTIER_RND, &zone->flags);
		else
			set_bit(RTIER_SEQ_SOFT, &zone->flags);
		break;
	case BLK_ZONE_TYPE_SEQWRITE_REQ:
	case BLK_ZONE_TYPE_SEQWRITE_PREF:
		set_bit(RTIER_SEQ, &zone->flags);
		break;
	default:
		return -ENXIO;
	}

	if (rtier_is_rnd(zone) || rtier_is_seq_soft(zone))
		zone->wp_block = 0;
	else
		zone->wp_block = rtier_zone_wp_block(blkz,
						     zmd->zone_nr_blocks);

	/*
	 * Tertiary superblock zones are always at the start of the zoned
	 * devices, so mark them as metadata zone. This must come BEFORE the
	 * condition split: zone 0 hosts the tertiary super block and the
	 * checkpoint mirror even when it reports OFFLINE/READONLY at ctr
	 * time, and rtier_load_sb() refuses the whole device when the
	 * tertiary zone is not marked META ("Tertiary super block zone %u
	 * not marked as metadata zone"). READONLY is a runtime hardware
	 * degradation, not a reason to make the device unloadable - the
	 * rescue policy keeps mapped data readable.
	 */
	if (num == 0)
		set_bit(RTIER_META, &zone->flags);

	if (blkz->cond == BLK_ZONE_COND_OFFLINE)
		set_bit(RTIER_OFFLINE, &zone->flags);
	else if (blkz->cond == BLK_ZONE_COND_READONLY)
		set_bit(RTIER_READ_ONLY, &zone->flags);
	else
		zmd->nr_useable_zones++;

	return 0;
}

/*
 * Emulate the zones of a non-zoned secondary device (an HDD used as the
 * capacity tier).
 *
 * They all belong to the sequential pool but are random-writable: this is
 * exactly the RTIER_SEQ_SOFT class, so no data path changes - writes go
 * direct (rtier_handle_write()), no buffer zone is ever attached, no
 * hardware write pointer exists and no zone reset is needed. Zone 0 is
 * RTIER_RND instead: it hosts the tertiary super block and the recovery
 * checkpoint mirror, both of which need in-place rewrite. It is also a
 * metadata zone, so it is never allocated as a data zone.
 *
 * The usable accounting matches rtier_emulate_zones(): the runt (short
 * last) zone is counted usable *before* being marked OFFLINE, i.e. a
 * non-zoned device's runt is counted but never allocatable - the exact
 * opposite of a zoned device's runt (rtier_init_zone()), which is not
 * counted at all. Keep the asymmetry: nr_chunks is derived from these
 * counts on both sides of the kernel/tool boundary.
 */
static int rtier_emulate_secondary_zones(struct rtier_metadata *zmd,
					 struct rtier_dev *dev)
{
	sector_t zone_offset = 0;
	unsigned int idx;

	for (idx = 0; idx < dev->nr_zones; idx++) {
		struct dm_zone *zone;

		zone = rtier_insert(zmd, dev->zone_offset + idx, dev);
		if (IS_ERR(zone))
			return PTR_ERR(zone);

		if (idx == 0) {
			set_bit(RTIER_RND, &zone->flags);
			set_bit(RTIER_META, &zone->flags);
		} else {
			set_bit(RTIER_SEQ_SOFT, &zone->flags);
		}
		/* No hardware write pointer: the software one stays 0 too. */
		zone->wp_block = 0;
		zmd->nr_useable_zones++;

		if (dev->capacity - zone_offset < zmd->zone_nr_sectors) {
			/* Disable runt zone */
			set_bit(RTIER_OFFLINE, &zone->flags);
			break;
		}
		zone_offset += zmd->zone_nr_sectors;
	}

	return 0;
}

static int rtier_emulate_zones(struct rtier_metadata *zmd, struct rtier_dev *dev)
{
	int idx;
	sector_t zone_offset = 0;

	for (idx = 0; idx < dev->nr_zones; idx++) {
		struct dm_zone *zone;

		zone = rtier_insert(zmd, dev->zone_offset + idx, dev);
		if (IS_ERR(zone))
			return PTR_ERR(zone);
		set_bit(RTIER_CACHE, &zone->flags);
		zone->wp_block = 0;
		zmd->nr_cache_zones++;
		zmd->nr_useable_zones++;
		if (dev->capacity - zone_offset < zmd->zone_nr_sectors) {
			/* Disable runt zone */
			set_bit(RTIER_OFFLINE, &zone->flags);
			break;
		}
		zone_offset += zmd->zone_nr_sectors;
	}
	return 0;
}

/*
 * Free zones descriptors.
 */
void rtier_drop_zones(struct rtier_metadata *zmd)
{
	int idx;

	for (idx = 0; idx < zmd->nr_zones; idx++) {
		struct dm_zone *zone = xa_load(&zmd->zones, idx);

		kfree(zone);
		xa_erase(&zmd->zones, idx);
	}
	xa_destroy(&zmd->zones);
}

/*
 * Allocate and initialize zone descriptors using the zone
 * information from disk.
 */
int rtier_init_zones(struct rtier_metadata *zmd)
{
	int i, ret;
	struct rtier_dev *zoned_dev;

	/* Init */
	zmd->zone_nr_sectors = zmd->dev[0].zone_nr_sectors;
	zmd->zone_nr_sectors_shift = ilog2(zmd->zone_nr_sectors);
	zmd->zone_nr_blocks = rtier_sect2blk(zmd->zone_nr_sectors);
	zmd->zone_nr_blocks_shift = ilog2(zmd->zone_nr_blocks);
	zmd->zone_bitmap_size = zmd->zone_nr_blocks >> 3;
	zmd->zone_nr_bitmap_blocks =
		max_t(sector_t, 1, zmd->zone_bitmap_size >> RTIER_BLOCK_SHIFT);
	zmd->zone_bits_per_mblk = min_t(sector_t, zmd->zone_nr_blocks,
					RTIER_BLOCK_SIZE_BITS);

	/* Allocate zone array */
	zmd->nr_zones = 0;
	for (i = 0; i < zmd->nr_devs; i++) {
		struct rtier_dev *dev = &zmd->dev[i];

		dev->metadata = zmd;
		zmd->nr_zones += dev->nr_zones;

		atomic_set(&dev->unmap_nr_seq, 0);
		INIT_LIST_HEAD(&dev->unmap_seq_list);
		INIT_LIST_HEAD(&dev->map_seq_list);
	}

	if (!zmd->nr_zones) {
		DMERR("(%s): No zones found", zmd->devname);
		return -ENXIO;
	}
	xa_init(&zmd->zones);

	DMDEBUG("(%s): Using %zu B for zone information",
		zmd->devname, sizeof(struct dm_zone) * zmd->nr_zones);

	ret = rtier_emulate_zones(zmd, &zmd->dev[0]);
	if (ret < 0) {
		DMDEBUG("(%s): Failed to emulate zones, error %d",
			zmd->devname, ret);
		rtier_drop_zones(zmd);
		return ret;
	}

	/*
	 * Primary superblock zone is the first zone of the primary (regular)
	 * device. With the zoned device placed first in the global zone-id
	 * space, that is dev[0].zone_offset, not zone 0.
	 */
	zmd->sb[0].zone = rtier_get(zmd, zmd->dev[0].zone_offset);

	for (i = 1; i < zmd->nr_devs; i++) {
		zoned_dev = &zmd->dev[i];

		/*
		 * A non-zoned secondary device has no zones to report:
		 * emulate them as software sequential zones (plus the
		 * tertiary/checkpoint zone 0). Same split as
		 * rtier_update_zone(), which skips regular devices.
		 */
		if (zoned_dev->flags & RTIER_BDEV_REGULAR)
			ret = rtier_emulate_secondary_zones(zmd, zoned_dev);
		else
			ret = blkdev_report_zones(zoned_dev->bdev, 0,
						  BLK_ALL_ZONES,
						  rtier_init_zone, zoned_dev);
		if (ret < 0) {
			DMDEBUG("(%s): Failed to report zones, error %d",
				zmd->devname, ret);
			rtier_drop_zones(zmd);
			return ret;
		}
	}
	return 0;
}

static int rtier_update_zone_cb(struct blk_zone *blkz, unsigned int idx,
			      void *data)
{
	struct dm_zone *zone = data;

	clear_bit(RTIER_OFFLINE, &zone->flags);
	clear_bit(RTIER_READ_ONLY, &zone->flags);
	/* Rescue-path test hook: keep the synthetic degradation in place. */
	if (zone->id == tier_debug_zone_readonly)
		blkz->cond = BLK_ZONE_COND_READONLY;
	if (blkz->cond == BLK_ZONE_COND_OFFLINE)
		set_bit(RTIER_OFFLINE, &zone->flags);
	else if (blkz->cond == BLK_ZONE_COND_READONLY)
		set_bit(RTIER_READ_ONLY, &zone->flags);

	if (rtier_is_seq(zone))
		zone->wp_block = rtier_zone_wp_block(blkz,
					zone->dev->metadata->zone_nr_blocks);
	else
		zone->wp_block = 0;
	return 0;
}

/*
 * Update a zone information.
 */
static int rtier_update_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	struct rtier_dev *dev = zone->dev;
	unsigned int noio_flag;
	int ret;

	if (dev->flags & RTIER_BDEV_REGULAR)
		return 0;

	/*
	 * Get zone information from disk. Since blkdev_report_zones() uses
	 * GFP_KERNEL by default for memory allocations, set the per-task
	 * PF_MEMALLOC_NOIO flag so that all allocations are done as if
	 * GFP_NOIO was specified.
	 */
	noio_flag = memalloc_noio_save();
	ret = blkdev_report_zones(dev->bdev, rtier_start_sect(zmd, zone), 1,
				  rtier_update_zone_cb, zone);
	memalloc_noio_restore(noio_flag);

	if (ret == 0)
		ret = -EIO;
	if (ret < 0) {
		rtier_dev_err(dev, "Get zone %u report failed",
			    zone->id);
		rtier_check_bdev(dev);
		return ret;
	}

	return 0;
}

/*
 * Check a zone write pointer position when the zone is marked
 * with the sequential write error flag.
 */
static int rtier_handle_seq_write_err(struct rtier_metadata *zmd,
				    struct dm_zone *zone)
{
	struct rtier_dev *dev = zone->dev;
	unsigned int wp = 0;
	int ret;

	wp = zone->wp_block;
	ret = rtier_update_zone(zmd, zone);
	if (ret)
		return ret;

	rtier_dev_warn(dev, "Processing zone %u write error (zone wp %u/%u)",
		     zone->id, zone->wp_block, wp);

	if (zone->wp_block < wp) {
		/*
		 * The blocks beyond the (repaired) write pointer must not stay
		 * valid: a failed invalidation has to fail the caller, which
		 * then keeps RTIER_SEQ_WRITE_ERR set and fails the bio. The
		 * previous version swallowed the error, the caller cleared the
		 * flag and later reads returned the stale blocks silently.
		 */
		ret = rtier_invalidate_blocks(zmd, zone, zone->wp_block,
					      wp - zone->wp_block, NULL);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Reset a zone write pointer.
 */
static int rtier_reset_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	int ret;

	/*
	 * Ignore offline and read-only zones. Conventional zones (RTIER_RND
	 * and RTIER_SEQ_SOFT) have no hardware write pointer and no ZONE_RESET;
	 * they are never freed through this path (rtier_free_zone() only
	 * resets hardware sequential zones), so this is defensive.
	 */
	if (rtier_is_offline(zone) ||
	    rtier_is_readonly(zone) ||
	    rtier_is_rnd(zone) ||
	    rtier_is_seq_soft(zone))
		return 0;

	if (!rtier_is_empty(zone) || rtier_seq_write_err(zone)) {
		struct rtier_dev *dev = zone->dev;
		unsigned int noio_flag;

		noio_flag = memalloc_noio_save();
		ret = blkdev_zone_mgmt(dev->bdev, REQ_OP_ZONE_RESET,
				       rtier_start_sect(zmd, zone),
				       zmd->zone_nr_sectors);
		memalloc_noio_restore(noio_flag);
		if (ret) {
			rtier_dev_err(dev, "Reset zone %u failed %d",
				    zone->id, ret);
			return ret;
		}
	}

	/* Clear write error bit and rewind write pointer position */
	clear_bit(RTIER_SEQ_WRITE_ERR, &zone->flags);
	zone->wp_block = 0;

	return 0;
}


/*
 * Initialize chunk mapping.
 */
int rtier_load_mapping(struct rtier_metadata *zmd)
{
	struct dm_zone *dzone, *bzone;
	struct rtier_mblock *dmap_mblk = NULL;
	struct rtier_map *dmap;
	unsigned int i = 0, e = 0, chunk = 0, ro_excluded = 0;
	unsigned int dzone_id;
	unsigned int bzone_id;
	int ret;

	/* Metadata block array for the chunk mapping table, followed by
	 * the shadow table blocks (the shadow table lives on disk right
	 * after the map, one __le32 zone id per chunk). */
	zmd->map_mblk = kzalloc_objs(struct rtier_mblock *,
				     zmd->nr_map_blocks +
				     zmd->nr_shadow_blocks);
	if (!zmd->map_mblk)
		return -ENOMEM;

	/* Get chunk mapping table blocks and initialize zone mapping */
	while (chunk < zmd->nr_chunks) {
		if (!dmap_mblk) {
			/* Get mapping block */
			dmap_mblk = rtier_get_mblock(zmd, i + 1);
			if (IS_ERR(dmap_mblk))
				return PTR_ERR(dmap_mblk);
			zmd->map_mblk[i] = dmap_mblk;
			dmap = dmap_mblk->data;
			i++;
			e = 0;
		}

		/* Check data zone */
		dzone_id = le32_to_cpu(dmap[e].dzone_id);
		if (dzone_id == RTIER_MAP_UNMAPPED)
			goto next;

		if (dzone_id >= zmd->nr_zones) {
			rtier_zmd_err(zmd, "Chunk %u mapping: invalid data zone ID %u",
				    chunk, dzone_id);
			return -EIO;
		}

		dzone = rtier_get(zmd, dzone_id);
		if (!dzone) {
			rtier_zmd_err(zmd, "Chunk %u mapping: data zone %u not present",
				    chunk, dzone_id);
			return -EIO;
		}
		set_bit(RTIER_DATA, &dzone->flags);
		ret = rtier_get_zone_weight(zmd, dzone);
		if (ret)
			return ret;
		dzone->chunk = chunk;

		if (rtier_is_cache(dzone))
			list_add_tail(&dzone->link, &zmd->map_cache_list);
		else
			list_add_tail(&dzone->link, &dzone->dev->map_seq_list);

		/* Check buffer zone */
		bzone_id = le32_to_cpu(dmap[e].bzone_id);
		if (bzone_id == RTIER_MAP_UNMAPPED)
			goto next;

		if (bzone_id >= zmd->nr_zones) {
			rtier_zmd_err(zmd, "Chunk %u mapping: invalid buffer zone ID %u",
				    chunk, bzone_id);
			return -EIO;
		}

		bzone = rtier_get(zmd, bzone_id);
		if (!bzone) {
			rtier_zmd_err(zmd, "Chunk %u mapping: buffer zone %u not present",
				    chunk, bzone_id);
			return -EIO;
		}
		if (!rtier_is_cache(bzone)) {
			rtier_zmd_err(zmd, "Chunk %u mapping: invalid buffer zone %u",
				    chunk, bzone_id);
			return -EIO;
		}

		set_bit(RTIER_DATA, &bzone->flags);
		set_bit(RTIER_BUF, &bzone->flags);
		ret = rtier_get_zone_weight(zmd, bzone);
		if (ret)
			return ret;
		bzone->chunk = chunk;
		bzone->bzone = dzone;
		dzone->bzone = bzone;
		/* bzone is cache (validated above). */
		list_add_tail(&bzone->link, &zmd->map_cache_list);
next:
		chunk++;
		e++;
		if (e >= RTIER_MAP_ENTRIES)
			dmap_mblk = NULL;
	}

	/*
	 * Structural map validation (kernel/tool parity):
	 * a corrupt map can point a chunk at a metadata/offline zone, at
	 * itself, or reuse one zone for several chunks. The first pass
	 * above links whatever the map says; validate the entries against
	 * the zone roles before the map is used, mirroring the tool's
	 * dmr_validate_chunk_mapping() rules. A second read-only pass
	 * keeps the early error returns above untouched.
	 */
	{
		unsigned int *seen;
		unsigned int c2;

		seen = kcalloc(zmd->nr_zones, sizeof(unsigned int),
			       GFP_KERNEL);
		if (!seen)
			return -ENOMEM;
		for (c2 = 0; c2 < zmd->nr_chunks; c2++) {
			struct rtier_mblock *cmblk =
				zmd->map_mblk[c2 >> RTIER_MAP_ENTRIES_SHIFT];
			struct rtier_map *cmap = cmblk->data;
			struct rtier_map *ce =
				&cmap[c2 & RTIER_MAP_ENTRIES_MASK];
			unsigned int cd = le32_to_cpu(ce->dzone_id);
			unsigned int cb = le32_to_cpu(ce->bzone_id);
			struct dm_zone *cz;

			if (cd != RTIER_MAP_UNMAPPED) {
				if (cd >= zmd->nr_zones ||
				    !(cz = rtier_get(zmd, cd))) {
					rtier_zmd_err(zmd, "Chunk %u: invalid "
						      "data zone %u",
						      c2, cd);

					ret = -EIO;
					goto out_unmap_validate;
				}
				/*
				 * READONLY is intentionally not rejected here:
				 * a chunk mapped to a zone that degraded after
				 * the last mount stays readable. Writes and
				 * discards return -EROFS, and the zone is
				 * quarantined from allocation (unmapped loop
				 * below and rtier_free_zone()). Do not add
				 * rtier_is_readonly() without a read-only
				 * rescue design.
				 */
				if (rtier_is_meta(cz) ||
				    rtier_is_offline(cz)) {
					rtier_zmd_err(zmd, "Chunk %u: data zone "
						      "%u is not a data zone",
						      c2, cd);
					ret = -EIO;
					goto out_unmap_validate;
				}
				if (seen[cd]) {
					rtier_zmd_err(zmd, "Chunk %u: data zone "
						      "%u used by chunk %u",
						      c2, cd, seen[cd] - 1);
					ret = -EIO;
					goto out_unmap_validate;
				}
				seen[cd] = c2 + 1;
			}
			if (cb != RTIER_MAP_UNMAPPED) {
				/*
				 * Tool parity (dmr_check.c: an unmapped
				 * chunk must not carry a buffer zone). No
				 * kernel writer ever emits this pair: a
				 * buffer zone is only mapped on top of an
				 * existing data zone (rtier_get_chunk_buffer),
				 * so it is pure map corruption (the map has
				 * no CRC). Without this guard the buffer
				 * zone would load as free, be reallocated to
				 * another chunk, and leave two map entries
				 * pointing at one zone - a refusal only at a
				 * later mount, after silent data loss.
				 */
				if (cd == RTIER_MAP_UNMAPPED) {
					rtier_zmd_err(zmd, "Chunk %u: unmapped "
						      "but buffer zone %u set",
						      c2, cb);
					ret = -EIO;
					goto out_unmap_validate;
				}

				/*
				 * A cache data zone writes random/direct and never
				 * owns a buffer: rtier_get_chunk_buffer() is only
				 * reached for unaligned writes to a hardware
				 * sequential zone. This pair is pure map corruption
				 * (the tool rejects it too, dmr_check.c).
				 */
				if (rtier_is_cache(cz)) {
					rtier_zmd_err(zmd, "Chunk %u: cache data zone "
						      "%u has buffer zone %u",
						      c2, cd, cb);
					ret = -EIO;
					goto out_unmap_validate;
				}

				/*
				 * Buffer zones are cache zones, i.e. they
				 * live on the first (cache) device; zones of a
				 * non-zoned device never carry RTIER_READ_ONLY
				 * and are never re-reported (rtier_update_zone()
				 * skips every regular device), so the data-zone
				 * rescue rule above does not apply here.
				 */

				if (cb >= zmd->nr_zones ||
				    !(cz = rtier_get(zmd, cb)) ||
				    !rtier_is_cache(cz) ||
				    rtier_is_meta(cz) ||
				    rtier_is_offline(cz)) {
					rtier_zmd_err(zmd, "Chunk %u: invalid "
						      "buffer zone %u",
						      c2, cb);
					ret = -EIO;
					goto out_unmap_validate;
				}
				if (seen[cb]) {
					rtier_zmd_err(zmd, "Chunk %u: buffer "
						      "zone %u used by chunk "
						      "%u", c2, cb,
						      seen[cb] - 1);
					ret = -EIO;
					goto out_unmap_validate;
				}
				seen[cb] = c2 + 1;
			}
		}
		kfree(seen);
		goto validate_done;
out_unmap_validate:
		kfree(seen);
		return ret;
validate_done:
		;
	}

	/* Get the shadow table blocks (disk blocks right after the map). */
	for (i = 0; i < zmd->nr_shadow_blocks; i++) {
		dmap_mblk = rtier_get_mblock(zmd,
					     zmd->nr_map_blocks + 1 + i);
		if (IS_ERR(dmap_mblk))
			return PTR_ERR(dmap_mblk);
		zmd->map_mblk[zmd->nr_map_blocks + i] = dmap_mblk;
	}

	/*
	 * At this point, only meta zones and mapped data zones were
	 * fully initialized. All remaining zones are unmapped data
	 * zones. Finish initializing those here.
	 */
	for (i = 0; i < zmd->nr_zones; i++) {
		dzone = rtier_get(zmd, i);
		if (!dzone)
			continue;
		if (rtier_is_meta(dzone))
			continue;
		if (rtier_is_offline(dzone))
			continue;
		if (rtier_is_readonly(dzone)) {
			ro_excluded++;
			continue;
		}

		if (rtier_is_cache(dzone))
			zmd->nr_cache++;
		else
			dzone->dev->nr_seq++;

		if (rtier_is_data(dzone)) {
			/* Already initialized */
			continue;
		}

		/* Unmapped data zone */
		set_bit(RTIER_DATA, &dzone->flags);
		dzone->chunk = RTIER_MAP_UNMAPPED;
		if (rtier_is_cache(dzone)) {
			list_add_tail(&dzone->link, &zmd->unmap_cache_list);
			atomic_inc(&zmd->unmap_nr_cache);
		} else if (atomic_read(&zmd->nr_reserved_seq_zones) < zmd->nr_reserved_seq) {
			list_add_tail(&dzone->link, &zmd->reserved_seq_zones_list);
			set_bit(RTIER_RESERVED, &dzone->flags);
			atomic_inc(&zmd->nr_reserved_seq_zones);
			dzone->dev->nr_seq--;
		} else {
			list_add_tail(&dzone->link,
				      &dzone->dev->unmap_seq_list);
			atomic_inc(&dzone->dev->unmap_nr_seq);
		}
	}

	if (ro_excluded)
		rtier_zmd_warn(zmd,
			       "%u read-only zone(s) excluded from allocation",
			       ro_excluded);

	return 0;
}

/*
 * Set a data chunk mapping.
 */
static void rtier_set_chunk_mapping(struct rtier_metadata *zmd, unsigned int chunk,
				  unsigned int dzone_id, unsigned int bzone_id)
{
	struct rtier_mblock *dmap_mblk = zmd->map_mblk[chunk >> RTIER_MAP_ENTRIES_SHIFT];
	struct rtier_map *dmap = dmap_mblk->data;
	int map_idx = chunk & RTIER_MAP_ENTRIES_MASK;

	dmap[map_idx].dzone_id = cpu_to_le32(dzone_id);
	dmap[map_idx].bzone_id = cpu_to_le32(bzone_id);
	rtier_dirty_mblock(zmd, dmap_mblk);
	/*
	 * Remember that the map changed so a checkpoint mirror is scheduled.
	 * The sequence is only cleared once a checkpoint write has actually
	 * landed, so the signal survives a throttle window or a failed write.
	 *
	 * Bump-site discipline: the sequence is also bumped by
	 * rtier_shadow_set_disk() (shadow table writes), from a different
	 * lock domain (flush lock + promote->lock, or no lock at all during
	 * the ctr normalization), so the u64 RMW is racy by construction.
	 * That is safe TODAY because the only consumer is the inequality
	 * "map_seq != done_seq": a lost increment merely delays one mirror
	 * write, it can never forge a "nothing pending" state. NO future
	 * consumer may do arithmetic on this sequence without making the
	 * bump atomic (or single-domain) first.
	 */
	zmd->ckpt_map_seq++;
}

/*
 * The list of mapped zones is maintained in LRU order.
 * This rotates a zone at the end of its map list.
 *
 * The rotation is throttled to one per lru_throttle_hz window per
 * zone (bio hot path): the LRU order only needs window
 * granularity - the cold-first reclaim  does not
 * require per-bio precision, and reclaim walks at worst see a zone
 * one window older than it is. The decision arithmetic is the shared
 * header dm-rtier-lru-throttle.h. last_lru is written here under
 * map_lock and read lock-free by this same path (benign race).
 */
static void __rtier_lru_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	if (list_empty(&zone->link))
		return;

	if (rtier_lru_throttled(READ_ONCE(zone->last_lru), jiffies,
				rtier_lru_throttle_hz(zmd)))
		return;

	list_del_init(&zone->link);
	if (rtier_is_any_seq(zone)) {
		/* LRU rotate sequential zone */
		list_add_tail(&zone->link, &zone->dev->map_seq_list);
	} else {
		/* LRU rotate cache zone (the only other data class; the
		 * rnd class is dead). */
		list_add_tail(&zone->link, &zmd->map_cache_list);
	}
	WRITE_ONCE(zone->last_lru, jiffies);
}

/*
 * The list of mapped zones is maintained
 * in LRU order. This rotates a zone at the end of the list.
 */
static void rtier_lru_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	__rtier_lru_zone(zmd, zone);
	if (zone->bzone)
		__rtier_lru_zone(zmd, zone->bzone);
}

/*
 * Wait for any zone to be freed.
 */
static void rtier_wait_for_free_zones(struct rtier_metadata *zmd)
{
	DEFINE_WAIT(wait);

	prepare_to_wait(&zmd->free_wq, &wait, TASK_UNINTERRUPTIBLE);
	rtier_unlock_map(zmd);
	rtier_unlock_metadata(zmd);

	io_schedule_timeout(HZ);

	rtier_lock_metadata(zmd);
	rtier_lock_map(zmd);
	finish_wait(&zmd->free_wq, &wait);
}

/*
 * Lock a zone for reclaim (set the zone RECLAIM bit).
 * Returns false if the zone cannot be locked or if it is already locked
 * and 1 otherwise.
 *
 * The lockless read path (rtier_get_chunk_mapping_lockless) closes
 * its side of the reclaim race by activating the zone and then
 * checking this bit; this function closes the other side (the
 * bidirectional protocol): the activation check above and the
 * bit-set below are two separate operations, so a lockless reader
 * can activate the zone in between - the reader has not yet seen the
 * bit and would proceed with a zone that is about to be migrated.
 * The re-verify below catches exactly that window: the reader's
 * activation is visible here and the reclaim gives up. The give-up
 * path deliberately does NOT use rtier_unlock_zone_reclaim(): that
 * helper WARNs on active zones (the historical invariant "no active
 * zone in reclaim"), and under the new race the zone is active here
 * by design - normalizing this path would turn every race hit into
 * a WARN storm. Keep the raw clear+wake sequence verbatim.
 */
int rtier_lock_zone_reclaim(struct dm_zone *zone)
{
	/* Active zones cannot be reclaimed */
	if (rtier_is_active(zone))
		return 0;

	if (test_and_set_bit(RTIER_RECLAIM, &zone->flags))
		return 0;

	/*
	 * Re-verify after the bit is set: a lockless reader may have
	 * activated the zone between the check above and the set, and
	 * its own RECLAIM check may have run before the set (reading
	 * the bit clear). Give the zone back to that reader.
	 */
	if (rtier_is_active(zone)) {
		clear_bit_unlock(RTIER_RECLAIM, &zone->flags);
		smp_mb__after_atomic();
		wake_up_bit(&zone->flags, RTIER_RECLAIM);
		return 0;
	}

	return 1;
}

/*
 * Clear a zone reclaim flag.
 */
void rtier_unlock_zone_reclaim(struct dm_zone *zone)
{
	WARN_ON(rtier_is_active(zone));
	WARN_ON(!rtier_in_reclaim(zone));

	clear_bit_unlock(RTIER_RECLAIM, &zone->flags);
	smp_mb__after_atomic();
	wake_up_bit(&zone->flags, RTIER_RECLAIM);
}

/*
 * Wait for a zone reclaim to complete.
 */
static void rtier_wait_for_reclaim(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	rtier_unlock_map(zmd);
	rtier_unlock_metadata(zmd);
	set_bit(RTIER_RECLAIM_TERMINATE, &zone->flags);
	wait_on_bit_timeout(&zone->flags, RTIER_RECLAIM, TASK_UNINTERRUPTIBLE, HZ);
	clear_bit(RTIER_RECLAIM_TERMINATE, &zone->flags);
	rtier_lock_metadata(zmd);
	rtier_lock_map(zmd);
}

/*
 * Select a cache zone for reclaim. With the degraded layout rejected
 * (nr_cache > 0 always) and the SMR conventional zones kept in the
 * sequential pool (RTIER_SEQ_SOFT), the reclaim source is the SSD cache
 * zones alone - the rnd list is permanently empty and no idle fallback
 * exists.
 */
static struct dm_zone *rtier_get_rnd_zone_for_reclaim(struct rtier_metadata *zmd)
{
	struct dm_zone *dzone = NULL;
	struct dm_zone *zone, *cold_z = NULL;
	struct list_head *zone_list;

	zone_list = &zmd->map_cache_list;

	/*
	 * Find the first (oldest, coldest) buffer zone in LRU order or the
	 * first (oldest) data zone that can be reclaimed.
	 *
	 * Deliberate deviation from upstream: upstream picks the buffer
	 * zone with the heaviest weight, on the theory that reclaiming it
	 * frees the most space. For a tiered layout that heuristic is
	 * backwards - the heaviest buffer is typically the hottest chunk,
	 * which should migrate to the SMR last. We instead pick the LRU
	 * head, i.e. the coldest buffer, so that within the buffer class
	 * cold data goes first. No cross-class ordering is guaranteed:
	 * a lockable data zone wins over any buffer zone.
	 */
	list_for_each_entry(zone, zone_list, link) {
		if (rtier_is_buf(zone)) {
			dzone = zone->bzone;

			if (!cold_z)
				cold_z = dzone;
		} else {
			dzone = zone;
			if (rtier_lock_zone_reclaim(dzone))
				return dzone;
		}
	}

	if (cold_z && rtier_lock_zone_reclaim(cold_z))
		return cold_z;

	/*
	 * If we come here, none of the zones inspected could be locked for
	 * reclaim. Try again, being more aggressive, that is, find the
	 * first zone that can be reclaimed regardless of its weitght.
	 */
	list_for_each_entry(zone, zone_list, link) {
		if (rtier_is_buf(zone)) {
			dzone = zone->bzone;

		} else
			dzone = zone;
		if (rtier_lock_zone_reclaim(dzone))
			return dzone;
	}

	return NULL;
}

/*
 * Select a mapped read-only buffered sequential zone for the rescue
 * direction. Such a zone is wp-less (must never be written to) and its
 * chunk's newer data lives in the cache buffer: the rescue merges it OUT
 * into that buffer (rtier_reclaim_seq_data) and frees the degraded zone.
 * Deliberately not gated on the reserved pool - rescuing readable data
 * off a degraded zone must not wait for cache pressure to drain the
 * reserve, and this candidate gives up its SMR zone instead of consuming
 * one. Empty read-only zones are harmless through the normal gated path.
 */
static struct dm_zone *rtier_get_readonly_seq_for_reclaim(struct rtier_metadata *zmd,
							  unsigned int idx)
{
	struct dm_zone *zone;

	list_for_each_entry(zone, &zmd->dev[idx].map_seq_list, link) {
		if (!zone->bzone || !rtier_is_readonly(zone))
			continue;
		if (rtier_lock_zone_reclaim(zone))
			return zone;
	}

	return NULL;
}

/*
 * Select a buffered sequential zone for reclaim.
 */
static struct dm_zone *rtier_get_seq_zone_for_reclaim(struct rtier_metadata *zmd,
						    unsigned int idx)
{
	struct dm_zone *zone;

	list_for_each_entry(zone, &zmd->dev[idx].map_seq_list, link) {
		if (!zone->bzone)
			continue;
		if (rtier_lock_zone_reclaim(zone))
			return zone;
	}

	return NULL;
}

/*
 * Select an empty unbuffered sequential zone for reclaim.
 *
 * Deliberate deviation from upstream: such a zone (weight 0, no buffer
 * zone) is typically a chunk a bio-side discard fully invalidated. The
 * discard bio path keeps the data zone active at put time, so the empty
 * zone stays mapped and its release is reclaim's job -
 * skipping it would strand the SMR capacity until the chunk is
 * rewritten. Unlike the buffered merge scan below it must NOT wait for
 * the reserved pool to drain: the cushion exists to feed demotions, and
 * gating capacity hygiene behind it leaves discard-emptied zones
 * stranded while demotions consume the free pool instead.
 */
static struct dm_zone *rtier_get_empty_seq_zone_for_reclaim(struct rtier_metadata *zmd,
							 unsigned int idx)
{
	struct dm_zone *zone;

	list_for_each_entry(zone, &zmd->dev[idx].map_seq_list, link) {
		if (zone->bzone || rtier_weight(zone))
			continue;
		if (rtier_lock_zone_reclaim(zone))
			return zone;
	}

	return NULL;
}

/*
 * Select a zone for reclaim.
 */
struct dm_zone *rtier_get_zone_for_reclaim(struct rtier_metadata *zmd,
					 unsigned int dev_idx)
{
	struct dm_zone *zone = NULL;

	/*
	 * Search for a zone candidate to reclaim: 3 cases are possible.
	 * (1) An empty sequential zone (weight 0, no buffer) is pending:
	 *     releasing it costs no copy, so it always wins - capacity
	 *     hygiene is not gated by the reserved pool.
	 * (2) There is no reserved sequential zone left. Then a cache
	 *     zone cannot count on the cushion and a buffered sequential
	 *     zone is reclaimed (merge) so that afterward a cache zone
	 *     can be reclaimed.
	 * (3) Otherwise choose the oldest cache zone (data or buffer)
	 *     that can be locked.
	 */
	rtier_lock_map(zmd);
	zone = rtier_get_empty_seq_zone_for_reclaim(zmd, dev_idx);
	if (!zone)
		zone = rtier_get_readonly_seq_for_reclaim(zmd, dev_idx);
	if (!zone && list_empty(&zmd->reserved_seq_zones_list))
		zone = rtier_get_seq_zone_for_reclaim(zmd, dev_idx);
	if (!zone)
		zone = rtier_get_rnd_zone_for_reclaim(zmd);
	rtier_unlock_map(zmd);

	return zone;
}

/*
 * Device index for a bio-path zone allocation. With the degraded layout
 * rejected, bio writes always allocate cache zones on the regular device
 * (index 0) and the cache flag does not use the index at all.
 */
static unsigned int rtier_bio_alloc_dev(struct rtier_metadata *zmd,
					unsigned long alloc_flags)
{
	return 0;
}

/*
 * Lockless read hit: resolve a
 * mapped-chunk READ without taking map_lock. Correctness argument:
 *
 * - the map entries are only switched under map_lock and dzone_id is
 *   a __le32, so the READ_ONCE reads cannot tear;
 * - the zone is activated (a plain refcount) and the RECLAIM bit is
 *   then checked: reclaim locks the zone before migrating it, so a
 *   set bit means the zone is being moved and the caller must take
 *   the slow path, whose wait-for-reclaim semantics apply. The other
 *   direction is closed by rtier_lock_zone_reclaim(), which
 *   re-verifies the activation count AFTER setting the bit and gives
 *   up when a reader slipped in - the reader keeps a zone reclaim
 *   will not touch;
 * - the dmap re-read catches a migration that COMPLETED between the
 *   two reads (the zone was unmapped and possibly re-assigned to
 *   another chunk); the retry loop re-reads the fresh value. The
 *   retry is unbounded like the slow path's again: loop - a
 *   migration is a finite millisecond event and every round reads a
 *   newer value;
 * - the chunk's buffer zone is stable while the dzone is active:
 *   every reclaim path that touches it (reclaim_buf/seq_data) is
 *   selected through the dzone and holds the dzone RECLAIM bit
 *   (excluded above), and the bio's own put_chunk_mapping is
 *   per-chunk serialized;
 * - P1 (the sequential write-error repair mutates the bitmap and
 *   does a submit-then-wait blkdev_report_zones) is excluded by
 *   falling back to the slow path; P6 (the empty sequential zone
 *   guard) applies here exactly like on the slow preflight path;
 * - there is no access-pattern observation here: the observation is
 *   done exactly once by the caller after the mapping is final (the
 *   inline fast path after its operation, the worker right after this
 *   lookup), so a deferred bio is not counted on the inline attempt
 *   and again on the replay. The promote worker re-verifies the
 *   mapping under map_lock before acting on a request, so a stale
 *   observation is benign.
 *
 * No LRU rotation here: the put side rotates for lockless reads
 * (its condition holds for any mapped read hit).
 *
 * Returns the activated zone, NULL to fall back to the slow path, or
 * ERR_PTR(-EAGAIN) for the inline P6 defer (preflight only).
 */
static struct dm_zone *rtier_get_chunk_mapping_lockless(struct rtier_metadata *zmd,
							unsigned int chunk,
							bool preflight)
{
	struct rtier_mblock *dmap_mblk = zmd->map_mblk[chunk >> RTIER_MAP_ENTRIES_SHIFT];
	struct rtier_map *dmap = dmap_mblk->data;
	int dmap_idx = chunk & RTIER_MAP_ENTRIES_MASK;
	unsigned int dzone_id;
	struct dm_zone *dzone;

again:
	dzone_id = le32_to_cpu(READ_ONCE(dmap[dmap_idx].dzone_id));
	if (dzone_id == RTIER_MAP_UNMAPPED)
		return NULL;	/* zero-fill read, slow path */

	dzone = rtier_get(zmd, dzone_id);
	if (!dzone || dzone->chunk != chunk)
		return NULL;

	if (rtier_seq_write_err(dzone))
		return NULL;	/* P1: repair is submit+wait, slow path */

	/*
	 * P6 (defense in depth, inline only): an empty sequential zone
	 * without a buffer would hit the free-then-reset branch (a
	 * submit+wait) in rtier_put_chunk_mapping() if this activation
	 * were the last reference. See the slow path.
	 */
	if (preflight && rtier_is_seq(dzone) &&
	    rtier_weight(dzone) == 0 && !dzone->bzone)
		return ERR_PTR(-EAGAIN);

	rtier_activate_zone(dzone);
	if (rtier_in_reclaim(dzone)) {
		rtier_deactivate_zone(dzone);
		return NULL;	/* slow path waits for the reclaim */
	}
	if (le32_to_cpu(READ_ONCE(dmap[dmap_idx].dzone_id)) != dzone_id) {
		rtier_deactivate_zone(dzone);
		goto again;
	}

	return dzone;
}

/*
 * Get the zone mapping a chunk, if the chunk is mapped already.
 * If no mapping exist and the operation is WRITE, a zone is
 * allocated and used to map the chunk.
 * The zone returned will be set to the active state.
 *
 * READ operations try the lockless hit first; everything
 * else takes the mapping lock as before.
 *
 * The preflight flag is only ever true for the inline bio fast path
 *: the lookup must then never perform any
 * I/O it would have to wait for. The two spots below that do are
 * excluded by returning -EAGAIN, which the fast-path caller treats
 * as "hand the bio to the worker", never as an I/O error:
 *
 * P1: a sequential zone with the write-error flag set needs the
 * repair path, whose blkdev_report_zones() is a submit-then-wait -
 * inline it would deadlock exactly like the metadata read in TODO
 * section 1.6. Always deferring the error path is a hard rule.
 *
 * P6 (defense in depth, carries no correctness): an empty
 * sequential zone without a buffer zone would take the
 * free-then-reset path in rtier_put_chunk_mapping() if the bio
 * activation were the last reference; that reset is the second
 * submit-then-wait spot. Normal bios always hold a second
 * reference at put time, so this cannot happen today, but the
 * guard makes the inline path structurally immune to any future
 * accounting change.
 */
struct dm_zone *rtier_get_chunk_mapping(struct rtier_metadata *zmd,
				      unsigned int chunk, enum req_op op,
				      bool preflight,
				      struct rtier_bitmap_pins *pins)
{
	struct rtier_mblock *dmap_mblk = zmd->map_mblk[chunk >> RTIER_MAP_ENTRIES_SHIFT];
	struct rtier_map *dmap = dmap_mblk->data;
	int dmap_idx = chunk & RTIER_MAP_ENTRIES_MASK;
	unsigned int dzone_id;
	struct dm_zone *dzone = NULL;
	int ret = 0;
	int alloc_flags = RTIER_ALLOC_CACHE;

	if (op == REQ_OP_READ) {
		dzone = rtier_get_chunk_mapping_lockless(zmd, chunk,
							 preflight);
		if (dzone && !IS_ERR(dzone))
			return dzone;
		if (dzone == ERR_PTR(-EAGAIN))
			return dzone;
		dzone = NULL;
	}

	rtier_lock_map(zmd);
again:
	/* Get the chunk mapping */
	dzone_id = le32_to_cpu(dmap[dmap_idx].dzone_id);
	if (dzone_id == RTIER_MAP_UNMAPPED) {
		/*
		 * Read or discard in unmapped chunks are fine. But for
		 * writes, we need a mapping, so get one.
		 */
		if (op != REQ_OP_WRITE)
			goto out;

		/* Allocate a cache zone */
		dzone = rtier_alloc_zone(zmd, rtier_bio_alloc_dev(zmd,
							       alloc_flags),
					 alloc_flags);
		if (!dzone) {
			if (preflight) {
				/* Inline fast path: waiting for a free zone
				 * is a wait-for-state path, not a
				 * submit-then-wait; defer to the worker so
				 * the submitter thread never blocks. */
				dzone = ERR_PTR(-EAGAIN);
				goto out;
			}
			if (rtier_dev_is_dying(zmd)) {
				dzone = ERR_PTR(-EIO);
				goto out;
			}
			rtier_wait_for_free_zones(zmd);
			goto again;
		}

		rtier_map_zone(zmd, dzone, chunk);

	} else {
		/* The chunk is already mapped: get the mapping zone */
		dzone = rtier_get(zmd, dzone_id);
		if (!dzone) {
			dzone = ERR_PTR(-EIO);
			goto out;
		}
		if (dzone->chunk != chunk) {
			dzone = ERR_PTR(-EIO);
			goto out;
		}

		/* Repair write pointer if the sequential dzone has error */
		if (rtier_seq_write_err(dzone)) {
			if (preflight) {
				/* P1: repair is a submit+wait path */
				dzone = ERR_PTR(-EAGAIN);
				goto out;
			}
			ret = rtier_handle_seq_write_err(zmd, dzone);
			if (ret) {
				dzone = ERR_PTR(-EIO);
				goto out;
			}
			clear_bit(RTIER_SEQ_WRITE_ERR, &dzone->flags);
		}

		/*
		 * P6: defense in depth for the inline path only. An
		 * empty sequential zone without a buffer would hit the
		 * free-then-reset branch (a submit+wait) in
		 * rtier_put_chunk_mapping() if this activation were
		 * the last reference; defer instead. Must run before
		 * the activation below. The weight check is a plain
		 * read: the mapping lock is held, so the zone is not
		 * being reclaimed right now.
		 */
		if (preflight && rtier_is_seq(dzone) &&
		    rtier_weight(dzone) == 0 && !dzone->bzone) {
			dzone = ERR_PTR(-EAGAIN);
			goto out;
		}
	}

	/*
	 * If the zone is being reclaimed, the chunk mapping may change
	 * to a different zone. So wait for reclaim and retry. Otherwise,
	 * activate the zone (this will prevent reclaim from touching it).
	 */
	if (rtier_in_reclaim(dzone)) {
		if (preflight) {
			/* Inline fast path: waiting for reclaim is a
			 * wait-for-state path; defer to the worker so the
			 * submitter thread never blocks. The worker
			 * re-resolves the chunk mapping from scratch after
			 * the reclaim completes (the mapping may have moved). */
			dzone = ERR_PTR(-EAGAIN);
			goto out;
		}
		rtier_wait_for_reclaim(zmd, dzone);
		goto again;
	}
	rtier_activate_zone(dzone);
	rtier_lru_zone(zmd, dzone);
	/*
	 * Tiering: shadow write invalidation. The mapping is final here
	 * (map_lock held) and the caller holds the mblk_sem read lock,
	 * so the shadow table/bitmap update and the cache bitmap update
	 * that follows land in the same flush batch (P1).
	 *
	 * Only writes can invalidate a shadow: reads keep it (the whole
	 * point of the shadow), discards mirror their deleted blocks
	 * separately in rtier_handle_discard(). The heat / hit-rate /
	 * ghost observation is NOT done here: it runs exactly once after
	 * the mapping is final (see rtier_promote_bio_observe()), so a
	 * bio deferred after this call is not counted twice.
	 *
	 * With preflight (inline fast path) the invalidation pins the
	 * shadow bitmap (P2); a cold shadow bitmap returns -EAGAIN with
	 * no shadow state touched - hand the bio to the worker. The
	 * activation taken above is given back here (P2's unwind order);
	 * the caller must NOT call rtier_put_chunk_mapping() on this
	 * error (the mapping was never completed for it).
	 */
	if (op == REQ_OP_WRITE) {
		ret = rtier_promote_shadow_write_invalidate(zmd, dzone, chunk,
							    preflight, pins);
		if (ret == -EAGAIN) {
			rtier_deactivate_zone(dzone);
			dzone = ERR_PTR(-EAGAIN);
		}
	}
out:
	rtier_unlock_map(zmd);

	return dzone;
}

/*
 * Release a chunk mapping obtained with rtier_get_chunk_mapping().
 * Write and discard change the block validity of data zones and their
 * buffer zones. Check here that valid blocks are still present. If
 * all blocks are invalid, the zones can be unmapped on the fly
 * without waiting for reclaim to do it.
 *
 * Lock-free skip (stage 19 lock contention): the common
 * put on a healthy zone does nothing but drop the mapping activation
 * and maybe rotate the LRU - and the rotation is throttled to one per
 * lru_throttle_hz window. When the locked path could do nothing else
 * (no buffer zone, the data zone has weight, rotation throttled), the
 * map_lock is skipped entirely:
 *
 * - dzone->bzone is stable while this bio holds the zone active: its
 *   allocation and removal are under map_lock, the reclaim paths that
 *   touch it need the dzone's RECLAIM bit (which requires the zone
 *   inactive, excluded by the bidirectional reclaim protocol), and a
 *   zone maps exactly one chunk whose bios are per-chunk serialized;
 * - the weight is stable for the same reason: reads never mutate the
 *   bitmap, writes/discards mutate only their own bitmap before the
 *   put, and reclaim's bitmap writes are excluded while the zone is
 *   active. The weight check keeps the free branch (weight == 0) out
 *   of the lock-free path: that branch unmap+free's the zone, and for
 *   an empty sequential zone the free is a zone reset - a
 *   submit-then-wait the inline path must never perform (W6);
 * - last_lru and the throttle decision are benign races by design
 *   (one rotation early or late per window).
 *
 * When the precheck fails the historical locked path runs unchanged.
 */
void rtier_put_chunk_mapping(struct rtier_metadata *zmd, struct dm_zone *dzone)
{
	struct dm_zone *bzone;

	if (!READ_ONCE(dzone->bzone) && READ_ONCE(dzone->weight) > 0 &&
	    rtier_lru_throttled(READ_ONCE(dzone->last_lru), jiffies,
				rtier_lru_throttle_hz(zmd))) {
		rtier_deactivate_zone(dzone);
		return;
	}

	rtier_lock_map(zmd);

	bzone = dzone->bzone;
	if (bzone) {
		if (rtier_weight(bzone))
			rtier_lru_zone(zmd, bzone);
		else {
			/* Empty buffer zone: reclaim it */
			rtier_unmap_zone(zmd, bzone);
			rtier_retire_zone(zmd, bzone);
			bzone = NULL;
		}
	}

	/* Deactivate the data zone */
	rtier_deactivate_zone(dzone);
	if (rtier_is_active(dzone) || bzone || rtier_weight(dzone))
		rtier_lru_zone(zmd, dzone);
	else {
		/* Unbuffered inactive empty data zone: reclaim it */
		rtier_unmap_zone(zmd, dzone);
		rtier_retire_zone(zmd, dzone);
	}

	rtier_unlock_map(zmd);
}

/*
 * Allocate and map a cache zone to buffer a chunk
 * already mapped to a sequential zone.
 */
struct dm_zone *rtier_get_chunk_buffer(struct rtier_metadata *zmd,
				     struct dm_zone *dzone)
{
	struct dm_zone *bzone;
	int alloc_flags = RTIER_ALLOC_CACHE;

	rtier_lock_map(zmd);
again:
	bzone = dzone->bzone;
	if (bzone)
		goto out;

	/* Allocate a cache zone */
	bzone = rtier_alloc_zone(zmd, rtier_bio_alloc_dev(zmd, alloc_flags),
				 alloc_flags);
	if (!bzone) {
		if (rtier_dev_is_dying(zmd)) {
			bzone = ERR_PTR(-EIO);
			goto out;
		}
		rtier_wait_for_free_zones(zmd);
		goto again;
	}

	/* Update the chunk mapping */
	rtier_set_chunk_mapping(zmd, dzone->chunk, dzone->id, bzone->id);

	set_bit(RTIER_BUF, &bzone->flags);
	bzone->chunk = dzone->chunk;
	bzone->bzone = dzone;
	dzone->bzone = bzone;
	/* bzone is always a cache zone (allocated with RTIER_ALLOC_CACHE). */
	list_add_tail(&bzone->link, &zmd->map_cache_list);
out:
	rtier_unlock_map(zmd);

	return bzone;
}

/*
 * Get an unmapped (free) zone.
 * This must be called with the mapping lock held.
 */
struct dm_zone *rtier_alloc_zone(struct rtier_metadata *zmd, unsigned int dev_idx,
			       unsigned long flags)
{
	struct list_head *list;
	struct dm_zone *zone, *z, *next;
	bool removed;
	int i;

	/* Schedule reclaim to ensure free zones are available */
	if (!(flags & RTIER_ALLOC_RECLAIM)) {
		for (i = 0; i < zmd->nr_devs; i++)
			rtier_schedule_reclaim(zmd->migrate.reclaim[i]);
	}

	i = 0;
again:
	if (flags & RTIER_ALLOC_CACHE)
		list = &zmd->unmap_cache_list;
	else
		list = &zmd->dev[dev_idx].unmap_seq_list;

	if (list_empty(list)) {
		/*
		 * No free zone: return NULL if this is for not reclaim.
		 */
		if (!(flags & RTIER_ALLOC_RECLAIM))
			return NULL;
		/*
		 * Try to allocate from other devices
		 */
		if (i < zmd->nr_devs) {
			dev_idx = (dev_idx + 1) % zmd->nr_devs;
			i++;
			goto again;
		}

		/*
		 * Fallback to the reserved sequential zones
		 */
		zone = list_first_entry_or_null(&zmd->reserved_seq_zones_list,
						struct dm_zone, link);
		if (zone) {
			list_del_init(&zone->link);
			atomic_dec(&zmd->nr_reserved_seq_zones);
		}
		return zone;
	}

	/*
	 * Scan the list for an allocatable zone. Zones with a discard
	 * pending are skipped and stay in place: their discard is in
	 * flight and reallocating them would race the TRIM with new
	 * writes. Offline, read-only and metadata zones are removed as
	 * before (a plain skip would leave the list non-empty forever, so
	 * the reclaim path below would lose its other-device retry and the
	 * reserved-zone fallback, and every allocation would re-warn on
	 * them with an unratelimited pr_warn). Staged zones are removed
	 * from the staging list and allocated directly: no discard was
	 * issued for them yet, so their data is intact.
	 *
	 * Do not wait here: if the whole list is pending, return NULL and
	 * let the callers run their existing rtier_wait_for_free_zones()
	 * loop (the discard worker wakes free_wq when it clears a pending
	 * bit). Any change of plan must keep the caller-cached pointers
	 * in rtier_get_chunk_mapping()/rtier_get_chunk_buffer() valid:
	 * never block inside this function.
	 */
	zone = NULL;
	removed = false;
	list_for_each_entry_safe(z, next, list, link) {
		if (rtier_is_offline(z) || rtier_is_readonly(z) ||
		    rtier_is_meta(z)) {
			if (rtier_is_offline(z))
				rtier_zmd_warn(zmd, "Zone %u is offline", z->id);
			else if (rtier_is_readonly(z))
				rtier_zmd_warn(zmd, "Zone %u is read-only", z->id);
			else
				rtier_zmd_warn(zmd, "Zone %u has metadata", z->id);
			/*
			 * Purge instead of skipping: these zones are excluded
			 * from the free pool everywhere else (rtier_load_
			 * mapping() never lists them and rtier_free_zone()
			 * never re-lists them), so a listing is a leftover
			 * from a health change while queued or from a bug.
			 * Removing it keeps the counter honest, keeps the
			 * list drainable (so an emptied list reaches the
			 * fallback branches below) and warns once instead of
			 * on every allocation.
			 */
			rtier_discard_cursor_remove(zmd, z, list);
			list_del_init(&z->link);
			if (rtier_is_cache(z))
				atomic_dec(&zmd->unmap_nr_cache);
			else
				atomic_dec(&z->dev->unmap_nr_seq);
			removed = true;
			continue;
		}

		if (test_bit(RTIER_DISCARD_STAGED, &z->flags)) {
			/*
			 * Take the zone off the staging list: it was
			 * never discarded, so it can be allocated as is.
			 * When a full-disk scan is running, requeue the
			 * worker: staging being emptied may have been the
			 * only thing standing between the worker exit and
			 * the scan progress, and without this wake-up the
			 * scan would stall forever (future messages would
			 * be swallowed as duplicates).
			 */
			spin_lock(&zmd->discard_lock);
			list_del_init(&z->discard_link);
			atomic_dec(&zmd->nr_discard_staged);
			spin_unlock(&zmd->discard_lock);
			clear_bit(RTIER_DISCARD_STAGED, &z->flags);
			if (READ_ONCE(zmd->discard_scan_active))
				queue_work(zmd->discard_wq, &zmd->discard_work);
			zone = z;
			break;
		}

		if (test_bit(RTIER_DISCARD_PENDING, &z->flags))
			/* Discard in flight: skip, leave in place. */
			continue;

		zone = z;
		break;
	}

	if (!zone) {
		/*
		 * Offline/read-only/metadata zones were removed: retry from
		 * the top so that an emptied list takes the list_empty
		 * branch and the reclaim path keeps its other-device retry
		 * and the reserved-zone fallback. A second pass removes
		 * nothing (the purged zones are gone, so nothing can be
		 * removed again): every remaining zone is discard-pending.
		 * For the bio paths the caller waits via
		 * rtier_wait_for_free_zones(); the reclaim path cannot
		 * actually reach that state (it never allocates cache
		 * zones, the only discardable class), so keep it as a
		 * once-only assertion against future layout changes.
		 */
		if (removed)
			goto again;
		if (flags & RTIER_ALLOC_RECLAIM)
			WARN_ON_ONCE(1);
		return NULL;
	}

	rtier_discard_cursor_remove(zmd, zone, list);
	list_del_init(&zone->link);

	if (rtier_is_cache(zone))
		atomic_dec(&zmd->unmap_nr_cache);
	else
		atomic_dec(&zone->dev->unmap_nr_seq);

	return zone;
}

/* Optional TRIM bookkeeping, separate from eligibility for allocation. */
static void rtier_stage_trim(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	if (!rtier_is_cache(zone) || rtier_is_offline(zone) ||
	    rtier_is_readonly(zone) || rtier_is_meta(zone) ||
	    test_bit(RTIER_DISCARD_STAGED, &zone->flags) ||
	    test_bit(RTIER_BDEV_NO_DISCARD_BIT, &zone->dev->discard_flags))
		return;

	spin_lock(&zmd->discard_lock);
	list_add_tail(&zone->discard_link, &zmd->discard_staging_list);
	set_bit(RTIER_DISCARD_STAGED, &zone->flags);
	atomic_inc(&zmd->nr_discard_staged);
	spin_unlock(&zmd->discard_lock);
}

/* Called after detaching a zone whose old mapping might still be durable. */
void rtier_retire_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	if (rtier_is_seq(zone) && zmd->migrate.promote.wq) {
		rtier_promote_reset_defer(zmd, zone);
		return;
	}
	list_add_tail(&zone->link, &zmd->retired_zones);
	if (rtier_is_cache(zone))
		WRITE_ONCE(zmd->nr_retired_cache, zmd->nr_retired_cache + 1);
	rtier_stage_trim(zmd, zone);
}

/* Both flush locks exclude producers of new retired zones. */
void rtier_release_retired_zones(struct rtier_metadata *zmd)
{
	struct dm_zone *zone, *next;

	if (list_empty(&zmd->retired_zones))
		return;
	rtier_lock_map(zmd);
	list_for_each_entry_safe(zone, next, &zmd->retired_zones, link) {
		list_del_init(&zone->link);
		rtier_free_zone(zmd, zone);
	}
	WRITE_ONCE(zmd->nr_retired_cache, 0);
	rtier_unlock_map(zmd);
}

/* Return a zone no durable mapping can reference. Hold map_lock. */
void rtier_free_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	/* Never reuse a hardware sequential zone whose reset failed. */
	if (rtier_is_seq(zone) && rtier_reset_zone(zmd, zone))
		return;

	/*
	 * Return the zone to its type unmap list. Read-only, offline and
	 * metadata zones are not reusable: keep them off every allocation
	 * list so they cannot be handed out as a write/reclaim target.
	 * A mapped read-only zone stays readable until its chunk is
	 * deleted; the backing zone waits for the next reload to be
	 * re-evaluated. This mirrors the discard staging guard below.
	 */
	if (rtier_is_offline(zone) || rtier_is_readonly(zone) ||
	    rtier_is_meta(zone)) {
		rtier_zmd_warn(zmd,
			       "Zone %u is read-only/offline/meta; not reusable",
			       zone->id);
	} else if (rtier_is_cache(zone)) {
		list_add_tail(&zone->link, &zmd->unmap_cache_list);
		atomic_inc(&zmd->unmap_nr_cache);
	} else if (rtier_is_reserved(zone)) {
		list_add_tail(&zone->link, &zmd->reserved_seq_zones_list);
		atomic_inc(&zmd->nr_reserved_seq_zones);
	} else {
		list_add_tail(&zone->link, &zone->dev->unmap_seq_list);
		atomic_inc(&zone->dev->unmap_nr_seq);
	}

	rtier_stage_trim(zmd, zone);
	wake_up_all(&zmd->free_wq);
}

/*
 * Map a chunk to a zone.
 * This must be called with the mapping lock held.
 */
void rtier_map_zone(struct rtier_metadata *zmd, struct dm_zone *dzone,
		  unsigned int chunk)
{
	/* Set the chunk mapping */
	rtier_set_chunk_mapping(zmd, chunk, dzone->id,
			      RTIER_MAP_UNMAPPED);
	dzone->chunk = chunk;
	if (rtier_is_cache(dzone))
		list_add_tail(&dzone->link, &zmd->map_cache_list);
	else
		list_add_tail(&dzone->link, &dzone->dev->map_seq_list);
}

/*
 * Unmap a zone.
 * This must be called with the mapping lock held.
 */
void rtier_unmap_zone(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	unsigned int chunk = zone->chunk;
	unsigned int dzone_id;

	if (chunk == RTIER_MAP_UNMAPPED) {
		/* Already unmapped */
		return;
	}

	if (test_and_clear_bit(RTIER_BUF, &zone->flags)) {
		/*
		 * Unmapping the chunk buffer zone: clear only
		 * the chunk buffer mapping
		 */
		dzone_id = zone->bzone->id;
		zone->bzone->bzone = NULL;
		zone->bzone = NULL;

	} else {
		/*
		 * Unmapping the chunk data zone: the zone must
		 * not be buffered.
		 */
		if (WARN_ON(zone->bzone)) {
			zone->bzone->bzone = NULL;
			zone->bzone = NULL;
		}
		dzone_id = RTIER_MAP_UNMAPPED;
	}

	rtier_set_chunk_mapping(zmd, chunk, dzone_id, RTIER_MAP_UNMAPPED);

	zone->chunk = RTIER_MAP_UNMAPPED;
	list_del_init(&zone->link);
}


void rtier_zone_params_ctr(struct rtier_metadata *zmd)
{
	rtier_lru_throttle_hz_set(zmd, lru_throttle_hz);
}
