// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2016, Western Digital.  All rights reserved.
 * Copyright (c) 2020 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Damien Le Moal (damien.lemoal@wdc.com)
 */
#include "dmr_internal.h"

#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <libgen.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <assert.h>
#include <asm/byteorder.h>

/*
 * Test if we are running in repair mode.
 */
static inline int dmr_repair_dev(struct dmr_dev *dev)
{
	return dev->flags & DMR_REPAIR;
}

/*
 * Read a zone bitmap blocks.
 */
int dmr_read_zone_bitmap(struct dmr_dev *dev, struct dmr_meta_set *mset,
			 unsigned int zone_id, __u8 **buf)
{
	__u8 *bitmap_buf;
	__u64 bitmap_block;
	unsigned int b;
	int ret;

	/* Allocate a buffer */
	bitmap_buf = calloc(dev->zone_nr_bitmap_blocks, DMR_BLOCK_SIZE);
	if (!bitmap_buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	bitmap_block = mset->bitmap_block +
		(zone_id * dev->zone_nr_bitmap_blocks);
	for (b = 0; b < dev->zone_nr_bitmap_blocks; b++) {
		ret = dmr_read_block(dev, bitmap_block + b,
				     bitmap_buf + (b * DMR_BLOCK_SIZE));
		if (ret != 0) {
			fprintf(stderr,
				"Read zone %u bitmap block %llu failed\n",
				zone_id, bitmap_block + b);
			free(bitmap_buf);
			return -1;
		}
	}

	*buf = bitmap_buf;

	return 0;
}

/*
 * Write a zone bitmap blocks.
 */
static int dmr_write_zone_bitmap(struct dmr_dev *dev, struct dmr_meta_set *mset,
				 unsigned int zone_id, __u8 *buf)
{
	__u64 bitmap_block;
	unsigned int b;
	int ret;

	bitmap_block = mset->bitmap_block +
		(zone_id * dev->zone_nr_bitmap_blocks);
	for (b = 0; b < dev->zone_nr_bitmap_blocks; b++) {
		ret = dmr_write_block(dev, bitmap_block + b,
				      buf + (b * DMR_BLOCK_SIZE));
		if (ret != 0) {
			fprintf(stderr,
				"Write zone %u bitmap block %llu failed\n",
				zone_id, bitmap_block + b);
			return -1;
		}
	}

	return 0;
}

/*
 * Read a metadata set map table blocks and shadow table blocks.
 */
static int dmr_read_map_blocks(struct dmr_dev *dev, struct dmr_meta_set *mset)
{
	unsigned int b;
	int ret;

	/* Allocate a buffer */
	mset->map_buf = calloc(dev->nr_map_blocks, DMR_BLOCK_SIZE);
	mset->shadow_buf = calloc(dev->nr_shadow_blocks, DMR_BLOCK_SIZE);
	if (!mset->map_buf || !mset->shadow_buf) {
		fprintf(stderr, "Not enough memory\n");
		free(mset->map_buf);
		mset->map_buf = NULL;
		free(mset->shadow_buf);
		mset->shadow_buf = NULL;
		return -1;
	}

	for (b = 0; b < dev->nr_map_blocks; b++) {
		ret = dmr_read_block(dev, mset->map_block + b,
				     mset->map_buf + (b * DMR_BLOCK_SIZE));
		if (ret != 0) {
			fprintf(stderr,
				"Read map block %llu failed\n",
				mset->map_block + b);
			goto err;
		}
	}
	for (b = 0; b < dev->nr_shadow_blocks; b++) {
		ret = dmr_read_block(dev,
				     mset->map_block + dev->nr_map_blocks + b,
				     mset->shadow_buf +
				     (b * DMR_BLOCK_SIZE));
		if (ret != 0) {
			fprintf(stderr,
				"Read shadow block %llu failed\n",
				mset->map_block + dev->nr_map_blocks + b);
			goto err;
		}
	}

	return 0;
err:
	free(mset->map_buf);
	mset->map_buf = NULL;
	free(mset->shadow_buf);
	mset->shadow_buf = NULL;
	return -1;
}

/*
 * Write a metadata set map table blocks.
 */
static int dmr_write_map_blocks(struct dmr_dev *dev, struct dmr_meta_set *mset)
{
	unsigned int b;
	int ret;

	for (b = 0; b < dev->nr_map_blocks; b++) {
		ret = dmr_write_block(dev, mset->map_block + b,
				      mset->map_buf + (b * DMR_BLOCK_SIZE));
		if (ret != 0) {
			fprintf(stderr,
				"Write map block %llu failed\n",
				mset->map_block + b);
			return -1;
		}
	}

	return 0;
}

/*
 * Get a chunk mapping.
 */
static void dmr_get_chunk_mapping(struct dmr_dev *dev,
				  struct dmr_meta_set *mset,
				  unsigned int chunk,
				  unsigned int *dzone_id,
				  unsigned int *bzone_id)
{
	struct dm_rtier_map *map;
	unsigned int map_idx = chunk & DMR_MAP_ENTRIES_MASK;

	map = (struct dm_rtier_map *)
		(mset->map_buf + ((chunk / DMR_MAP_ENTRIES) * DMR_BLOCK_SIZE));
	*dzone_id = __le32_to_cpu(map[map_idx].dzone_id);
	*bzone_id = __le32_to_cpu(map[map_idx].bzone_id);
}

/*
 * Set a chunk mapping.
 */
static void dmr_set_chunk_mapping(struct dmr_dev *dev,
				  struct dmr_meta_set *mset,
				  unsigned int chunk,
				  unsigned int dzone_id,
				  unsigned int bzone_id)
{
	struct dm_rtier_map *map;
	unsigned int map_idx = chunk & DMR_MAP_ENTRIES_MASK;

	map = (struct dm_rtier_map *)
		(mset->map_buf + ((chunk / DMR_MAP_ENTRIES) * DMR_BLOCK_SIZE));
	map[map_idx].dzone_id = __cpu_to_le32(dzone_id);
	map[map_idx].bzone_id = __cpu_to_le32(bzone_id);
}

/*
 * Check that the zones mapping a chunk are not mapping other chunks.
 *
 * Uses zone "seen" arrays (entry = chunk number + 1) filled in a single pass
 * over the mapping table, instead of upstream's scan of the whole table for
 * every chunk (O(nr_chunks^2), unusably slow on large devices). Both see the
 * same end state: with chunks processed in increasing order, the later chunk
 * of a conflicting pair is the one that gets unmapped in repair mode.
 */
static int dmr_validate_chunk_mapping(struct dmr_dev *dev,
				      struct dmr_meta_set *mset,
				      unsigned int chunk,
				      unsigned int dzone_id,
				      unsigned int bzone_id,
				      unsigned int *seen_d,
				      unsigned int *seen_b,
				      int ind)
{
	unsigned int errors = 0;
	unsigned int prev;

	/*
	 * Only valid zone ids take part: out-of-range ids were already
	 * reported above and, in check mode, are left untouched.
	 */
	if (dzone_id != DMR_MAP_UNMAPPED && dzone_id < dev->nr_zones) {

		prev = seen_d[dzone_id] ? seen_d[dzone_id] : seen_b[dzone_id];
		if (prev) {
			dmr_err(dev, ind,
				"Chunk %u: data zone %u used by chunk %u\n",
				chunk, dzone_id, prev - 1);
			errors++;
			if (dmr_repair_dev(dev)) {
				dzone_id = DMR_MAP_UNMAPPED;
				bzone_id = DMR_MAP_UNMAPPED;
			}
		}
	}

	if (bzone_id != DMR_MAP_UNMAPPED && bzone_id < dev->nr_zones) {

		prev = seen_d[bzone_id] ? seen_d[bzone_id] : seen_b[bzone_id];
		if (prev) {
			dmr_err(dev, ind,
				"Chunk %u: buffer zone %u used by chunk %u\n",
				chunk, bzone_id, prev - 1);
			errors++;
			if (dmr_repair_dev(dev)) {
				dzone_id = DMR_MAP_UNMAPPED;
				bzone_id = DMR_MAP_UNMAPPED;
			}
		}
	}

	/*
	 * Mark the zones only if the chunk survived the checks above (a
	 * repair-mode conflict unmaps it), so that later chunks conflict
	 * against the chunk that actually keeps the zones.
	 */
	if (dzone_id != DMR_MAP_UNMAPPED && dzone_id < dev->nr_zones) {
		seen_d[dzone_id] = chunk + 1;
		if (bzone_id != DMR_MAP_UNMAPPED && bzone_id < dev->nr_zones)
			seen_b[bzone_id] = chunk + 1;
	}

	if (dmr_repair_dev(dev) && errors)
		dmr_set_chunk_mapping(dev, mset, chunk,
				      dzone_id, bzone_id);

	return errors;
}

/*
 * Check a chunk mapping to zones.
 */
static int dmr_check_chunk_mapping(struct dmr_dev *dev,
				   struct dmr_meta_set *mset,
				   unsigned int chunk,
				   unsigned int *seen_d,
				   unsigned int *seen_b)
{
	unsigned int dzone_id, bzone_id;
	struct blk_zone *bzone, *dzone;
	unsigned int errors = 0;
	int ind = 4;

	dmr_get_chunk_mapping(dev, mset, chunk, &dzone_id, &bzone_id);

	if (dzone_id != DMR_MAP_UNMAPPED) {
		/* This is a mapped chunk */
		mset->nr_mapped_chunks++;
		if (dzone_id >= dev->nr_zones) {
			dmr_err(dev, ind,
				"Chunk %u: invalid data zone %u\n",
				chunk, dzone_id);
			errors++;
			if (dmr_repair_dev(dev))
				dzone_id = DMR_MAP_UNMAPPED;
		} else if (dzone_id == 0) {
			/*
			 * Zone 0 of the zoned device carries the tertiary
			 * super block and the recovery checkpoint slots: a
			 * chunk mapped onto it would overwrite the recovery
			 * metadata (kernel parity: the zone is flagged META
			 * at load and refused). The primary-set metadata
			 * zones on the regular device cannot be recognised
			 * offline without role flags; the kernel loader
			 * covers them.
			 */
			dmr_err(dev, ind,
				"Chunk %u: data zone %u is the tertiary "
				"metadata zone\n", chunk, dzone_id);
			errors++;
			if (dmr_repair_dev(dev))
				dzone_id = DMR_MAP_UNMAPPED;
		} else if (dmr_zone_is_runt(dev, &dev->zones[dzone_id])) {
			/*
			 * A runt zone is never allocatable (the kernel marks
			 * it OFFLINE), so a chunk mapped to one is a
			 * structural error.
			 */
			dmr_err(dev, ind,
				"Chunk %u: data zone %u is a runt zone\n",
				chunk, dzone_id);
			errors++;
			if (dmr_repair_dev(dev))
				dzone_id = DMR_MAP_UNMAPPED;
		} else if (dmr_zone_cond(&dev->zones[dzone_id]) ==
			   BLK_ZONE_COND_OFFLINE) {
			dmr_err(dev, ind,
				"Chunk %u: data zone %u is an offline zone\n",
				chunk, dzone_id);
			errors++;
			if (dmr_repair_dev(dev))
				dzone_id = DMR_MAP_UNMAPPED;
		} else if (dmr_zone_health(&dev->zones[dzone_id]) ==
			   DMR_ZONE_HEALTH_READONLY) {
			/*
			 * A mapped zone that degraded after the last mount can
			 * still be read back. The kernel accepts it too, returns
			 * -EROFS on writes/discards and quarantines the zone from
			 * allocation. Do not let --repair unmap it: that would
			 * drop readable data.
			 */
			dmr_msg(dev, ind,
				"Warning: Chunk %u: data zone %u is read-only "
				"(kept mapped, writes disabled)\n",
				chunk, dzone_id);
		}
	}

	if (dzone_id == DMR_MAP_UNMAPPED) {
		if (bzone_id != DMR_MAP_UNMAPPED) {
			/* Unmapped chunk should not have a buffer zone */
			dmr_err(dev, ind,
				"Chunk %u: unmapped but buffer zone %u set\n",
				chunk, bzone_id);
			errors++;
			if (dmr_repair_dev(dev))
				bzone_id = DMR_MAP_UNMAPPED;
		}
		goto out;
	}

	if (bzone_id == DMR_MAP_UNMAPPED) {
		/*
		 * Check mode leaves an out-of-range data zone id untouched
		 * (reported above; dmr_validate_chunk_mapping() documents the
		 * same rule), so only inspect the zone when the id is in
		 * range - an unguarded &dev->zones[dzone_id] lookup here is
		 * an out-of-bounds read and a corrupt map crashes --check
		 * instead of being diagnosed.
		 */
		if (dzone_id < dev->nr_zones) {
			dzone = &dev->zones[dzone_id];
			if (dmr_zone_seq_req(dzone) && dmr_zone_empty(dzone)) {
				/*
				 * A mapped, empty, sequential-required zone
				 * has no valid data: it is a structural
				 * anomaly (a repair-mode unmap clears it).
				 * Count it in check mode too - printing an
				 * error while reporting the device healthy
				 * would hide the finding.
				 */
				dmr_err(dev, ind,
					"Chunk %u: mapped to empty seq req zone %u\n",
					chunk, dzone_id);
				errors++;
				if (dmr_repair_dev(dev))
					dzone_id = DMR_MAP_UNMAPPED;
			}
		}
		goto out;
	}

	/* This is a mapped and buffered chunk */
	if (dzone_id < dev->nr_zones) {
		mset->nr_buf_chunks++;
		dzone = &dev->zones[dzone_id];
		if (dmr_zone_is_cache(dev, dzone)) {
			dmr_err(dev, ind,
				"Chunk %u: mapped to cache zone %u "
				"but using buffer zone %u\n",
				chunk, dzone_id, bzone_id);
			errors++;
			if (dmr_repair_dev(dev)) {
				bzone_id = DMR_MAP_UNMAPPED;
				goto out;
			}
		}
	}

	if (bzone_id == dzone_id ||
	    bzone_id >= dev->nr_zones) {
		dmr_err(dev, ind,
			"Chunk %u: invalid buffer zone %u\n",
			chunk, bzone_id);
		errors++;
		if (dmr_repair_dev(dev))
			bzone_id = DMR_MAP_UNMAPPED;
		goto out;
	}

	bzone = &dev->zones[bzone_id];
	if (!dmr_zone_is_cache(dev, bzone)) {
		dmr_err(dev, ind,
			"Chunk %u: buffer zone %u is not a cache zone\n",
			chunk, bzone_id);
		errors++;
		if (dmr_repair_dev(dev))
			bzone_id = DMR_MAP_UNMAPPED;
	}

out:
	if (dmr_repair_dev(dev) && errors)
		dmr_set_chunk_mapping(dev, mset, chunk,
				      dzone_id, bzone_id);

	errors += dmr_validate_chunk_mapping(dev, mset, chunk,
					     dzone_id, bzone_id,
					     seen_d, seen_b, ind);

	return errors;
}

/*
 * Check chunks mapping.
 */
static int dmr_check_mapping(struct dmr_dev *dev,
			     struct dmr_meta_set *mset)
{
	unsigned int chunk = 0;
	int ret, ind = 2;

	dmr_msg(dev, ind, "Checking data chunk mapping...\n");
	fflush(stdout);

	mset->error_count = 0;

	/* Load mapping table */
	ret = dmr_read_map_blocks(dev, mset);
	if (ret != 0)
		return -1;

	{
		/*
		 * Zone "seen" arrays for the one-pass conflict detection
		 * (see dmr_validate_chunk_mapping): entry = chunk + 1.
		 */
		unsigned int *seen_d = calloc(dev->nr_zones,
					      sizeof(unsigned int));
		unsigned int *seen_b = calloc(dev->nr_zones,
					      sizeof(unsigned int));

		if (!seen_d || !seen_b) {
			free(seen_d);
			free(seen_b);
			fprintf(stderr, "Not enough memory\n");
			return -1;
		}

		/* First pass: check zone IDs validity */
		for (chunk = 0; chunk < dev->nr_chunks; chunk++)
			mset->error_count +=
				dmr_check_chunk_mapping(dev, mset, chunk,
							seen_d, seen_b);

		free(seen_d);
		free(seen_b);
	}

	if (mset->error_count == 0) {
		dmr_msg(dev, ind + 2,
			"No error: %u mapped chunk%s (%u buffered) checked\n",
			mset->nr_mapped_chunks,
			dmr_plural(mset->nr_mapped_chunks),
			mset->nr_buf_chunks);
		mset->flags |= DMR_MSET_MAP_VALID;
		return 0;
	}

	dmr_err(dev, ind + 2,
		"%u error%s found: %u mapped chunk%s (%u buffered) checked\n",
		mset->error_count, dmr_plural(mset->error_count),
		mset->nr_mapped_chunks, dmr_plural(mset->nr_mapped_chunks),
		mset->nr_buf_chunks);

	if (dmr_repair_dev(dev)) {
		ret = dmr_write_map_blocks(dev, mset);
		if (ret != 0)
			return -1;
	}

	mset->total_error_count += mset->error_count;

	return 0;
}

/*
 * Check the bitmap of an unmapped zone: all blocks should be invalid.
 *
 * Shadow-aware: an unmapped sequential zone with valid blocks is
 * either a held shadow (the shadow table references it - the
 * redundant SMR copy of an SSD-resident chunk; the kernel's mount
 * normalization keeps or resets it automatically, so it is reported
 * as info, not an error) or an orphan / stale residue (nothing
 * references it: torn removals, pre-shadow leftovers and - the case
 * this distinction exists for - stale checkpoint recoveries whose
 * dropped chunks left their zones behind). The latter stays an
 * ERROR: it is exactly the "stale recovery" signal t14 relies on,
 * and the two on-disk shapes would otherwise be indistinguishable.
 * Unmapped cache zones keep the strict error semantics: the
 * free-zone invariant (bitmap zero) is a hard guarantee there.
 *
 * (Deliberate deviation: the referenced/unreferenced split keeps the
 * pre-shadow staleness detection intact - reviewed decision.)
 */
static int dmr_check_unmapped_zone_bitmap(struct dmr_dev *dev,
					  struct dmr_meta_set *mset,
					  struct blk_zone *zone)
{
	int ret = 0, ind = 4;
	unsigned int b, zone_id = dmr_zone_id(dev, zone);
	unsigned int bad_bits = 0;
	unsigned int wp_block;
	unsigned int i;
	int errors = 0;
	bool seq_zoned, shadow_referenced = false;
	__u8 *buf;

	seq_zoned = dmr_zone_is_any_seq(dev, zone) &&
		dmr_bdev_is_zoned(dmr_zone_to_bdev(dev, zone));

	/* Read in the zone bitmap */
	ret = dmr_read_zone_bitmap(dev, mset, zone_id, &buf);
	if (ret != 0)
		return -1;

	wp_block = dmr_zone_wp_block(dev, zone);

	/*
	 * The shadow-reference scan is O(nr_chunks) and only decides the
	 * info/error wording: run it only when there is something to
	 * classify (valid blocks, or a non-empty write pointer with an
	 * empty bitmap - the torn removal shape). Scanning it for every
	 * clean unmapped zone would cost O(zones x chunks) on large,
	 * mostly-empty devices for nothing.
	 */
	if (seq_zoned) {
		bool residue = false;

		for (i = 0; i < dev->zone_nr_bitmap_blocks * DMR_BLOCK_SIZE;
		     i++) {
			if (buf[i]) {
				residue = true;
				break;
			}
		}
		if (!residue && wp_block == 0)
			goto no_residue;

		/* A valid bits state on an unmapped sequential zone is
		 * only tolerated when the shadow table references the
		 * zone. */
		{
			__le32 *sh = (__le32 *)mset->shadow_buf;
			unsigned int c;

			for (c = 0; c < dev->nr_chunks; c++) {
				if (__le32_to_cpu(sh[c]) == zone_id) {
					shadow_referenced = true;
					break;
				}
			}
		}
	}
no_residue:

	for (b = 0; b < dev->zone_nr_blocks; b++) {
		if (!dmr_test_bit(buf, b))
			continue;
		bad_bits++;
		if (seq_zoned && shadow_referenced) {
			/* Held shadow: tolerated, info. */
			dmr_verr(dev, ind,
				 "Zone %u: shadow residue (unmapped "
				 "sequential zone with block %u valid)\n",
				 zone_id, b);
		} else {
			dmr_verr(dev, ind,
				 "Zone %u: unmapped zone but block %u valid\n",
				 zone_id, b);
			errors++;
		}
		ind = 4;
		if (dmr_repair_dev(dev))
			dmr_clear_bit(buf, b);
	}

	if (bad_bits && seq_zoned && shadow_referenced)
		dmr_msg(dev, ind,
			"Zone %u: shadow residue (unmapped "
			"sequential zone, %u valid block%s) - the kernel "
			"resets it automatically at mount\n",
			zone_id, bad_bits, dmr_plural(bad_bits));
	else if (bad_bits)
		dmr_verr(dev, ind,
			 "Zone %u: unmapped zone but %u block%s valid\n",
			 zone_id, bad_bits, dmr_plural(bad_bits));

	if (dmr_repair_dev(dev) && bad_bits) {
		ret = dmr_write_zone_bitmap(dev, mset, zone_id, buf);
		if (ret != 0)
			goto out;
	}

	if ((dmr_zone_seq_req(zone) || dmr_zone_seq_pref(zone)) &&
	    wp_block != 0) {
		if (seq_zoned && shadow_referenced) {
			/* A shadow's zone is fully written: info, and the
			 * repair resets it like the kernel would. */
			dmr_msg(dev, ind,
				"Zone %u: unmapped sequential zone not empty "
				"(wp at +%u blocks) - shadow residue, "
				"reset by --repair / at mount\n",
				zone_id, wp_block);
		} else {
			dmr_err(dev, ind,
				"Zone %u: unmapped sequential zone not empty "
				"(wp at +%u blocks)\n",
				zone_id, wp_block);
			errors++;
		}
		if (dmr_repair_dev(dev))
			/* Reset zone */
			ret = dmr_reset_zone(dev, zone);
	}

out:
	mset->error_count += errors;
	free(buf);

	return ret;
}

/*
 * Check the bitmap of an mapped zone: applies to only data zones all
 * blocks should be invalid.
 */
static int dmr_check_mapped_zone_bitmap(struct dmr_dev *dev,
					struct dmr_meta_set *mset,
					unsigned int chunk,
					struct blk_zone *zone,
					unsigned int bzone_id)
{
	unsigned int b, wp_block;
	int ret = 0, ind = 4;
	unsigned int dzone_id = dmr_zone_id(dev, zone);
	unsigned int dzone_weight = 0, bzone_weight = 0;
	unsigned int bad_bits;
	int errors = 0;
	__u8 *dbuf, *bbuf = NULL;

	/*
	 * Ignore buffer zones as they are checked together with the
	 * sequential data zone they buffer. Also ignore any data zone whose
	 * write pointer is not a usable upper bound: cache, conventional and
	 * software sequential (SMR conventional) zones have no write
	 * pointer, and read-only/offline hardware sequential zones report
	 * an invalid one, so the "valid block after wp" check below is
	 * meaningless for them and --repair must not clear their bitmap
	 * (dmr_zone_wp_is_bound()).
	 */
	if (dzone_id == bzone_id ||
	    dmr_zone_is_cache(dev, zone) ||
	    !dmr_zone_wp_is_bound(dev, zone))
		return 0;

	/* Read in the zone bitmap */
	ret = dmr_read_zone_bitmap(dev, mset, dzone_id, &dbuf);
	if (ret != 0)
		return -1;

	/* No valid block should be present after the write pointer */
	bad_bits = 0;
	wp_block = dmr_zone_wp_block(dev, zone);
	for (b = 0; b < wp_block; b++) {
		if (dmr_test_bit(dbuf, b))
			dzone_weight++;
	}
	for (b = wp_block; b < dev->zone_nr_blocks; b++) {
		if (!dmr_test_bit(dbuf, b))
			continue;
		dmr_verr(dev, ind,
			 "Zone %u: block %u valid after zone wp block %u\n",
			 dzone_id, b, wp_block);
		dzone_weight++;
		bad_bits++;
		errors++;
		if (dmr_repair_dev(dev))
			dmr_clear_bit(dbuf, b);
	}

	if (bad_bits)
		dmr_err(dev, ind,
			"Zone %u: mapped to chunk %u, weight %u, "
			"%u block%s valid after zone wp block %u\n",
			dzone_id, chunk, dzone_weight,
			bad_bits, dmr_plural(bad_bits),
			wp_block);

	if (bzone_id != DMR_MAP_UNMAPPED) {

		/* Read in the buffer zone bitmap */
		ret = dmr_read_zone_bitmap(dev, mset, bzone_id, &bbuf);
		if (ret != 0)
			goto out;

		bad_bits = 0;
		for (b = 0; b < wp_block; b++) {
			if (!dmr_test_bit(bbuf, b))
				continue;
			bzone_weight++;
			if (dmr_test_bit(dbuf, b)) {
				bad_bits++;
				dmr_verr(dev, ind,
					 "Zone %u: block %u valid in buffer "
					 "zone %u\n",
					 dzone_id, b, bzone_id);
				errors++;
				if (dmr_repair_dev(dev))
					dmr_clear_bit(dbuf, b);
			}
		}
		for (b = wp_block; b < dev->zone_nr_blocks; b++) {
			if (dmr_test_bit(bbuf, b))
				bzone_weight++;
		}

		if (bad_bits)
			dmr_err(dev, ind,
				"Zone %u: mapped to chunk %u, weight %u, "
				"%u valid block%s overlap with buffer zone %u "
				"(weight %u)\n",
				dzone_id, chunk, dzone_weight,
				bad_bits, dmr_plural(bad_bits),
				bzone_id,
				bzone_weight);

		free(bbuf);

	}

	mset->error_count += errors;

	if (dmr_repair_dev(dev) && errors) {
		ret = dmr_write_zone_bitmap(dev, mset, dzone_id, dbuf);
		if (ret != 0)
			ret = -1;
	}

out:
	free(dbuf);

	return ret;
}

/*
 * Get a zone mapping state and eventual buffer zone.
 */
static unsigned int dmr_get_zone_mapping(struct dmr_dev *dev,
					 struct dmr_meta_set *mset,
					 struct blk_zone *zone,
					 unsigned int *bzone_id)
{
	unsigned int c, dzid, bzid;

	for (c = 0; c < dev->nr_chunks; c++) {
		dmr_get_chunk_mapping(dev, mset, c, &dzid, &bzid);
		if (dmr_zone_id(dev, zone) == dzid ||
		    dmr_zone_id(dev, zone) == bzid) {
			*bzone_id = bzid;
			return c;
		}
	}

	return DMR_MAP_UNMAPPED;
}

static int dmr_check_bitmaps(struct dmr_dev *dev,
			     struct dmr_meta_set *mset)
{
	struct blk_zone *zone;
	unsigned int chunk, bzone_id;
	unsigned int i, unmapped_zones = 0;
	unsigned int mapped_zones = 0;
	int ind = 2;
	int ret;

	dmr_msg(dev, ind, "Checking zone bitmaps...\n");
	fflush(stdout);
	mset->error_count = 0;

	/*
	 * For mapped sequential zones, make sure that all valid blocks
	 * are before the zone write pointer position. If the zone is
	 * buffered, also check there is no valid block overlap between
	 * the sequential and buffer zones. For unmapped zones, check that
	 * the bitmap is empty, and that sequential zones are empty.
	 */
	for (i = 0; i < dev->nr_zones; i++) {

		zone = &dev->zones[i];

		/*
		 * Skip the capacity device first zone: it carries the tertiary
		 * super block and the checkpoint slots and has no data bitmap.
		 * Identified by position, not by zoned-ness, so a non-zoned
		 * capacity device (ordinary HDD) is covered too.
		 */
		if (dmr_zone_is_tertiary(dev, zone))
			continue;

		chunk = dmr_get_zone_mapping(dev, mset, zone, &bzone_id);

		if (chunk == DMR_MAP_UNMAPPED) {
			ret = dmr_check_unmapped_zone_bitmap(dev, mset, zone);
			if (ret != 0)
				return -1;
			unmapped_zones++;
		} else {
			ret = dmr_check_mapped_zone_bitmap(dev, mset, chunk,
							   zone, bzone_id);
			if (ret != 0)
				return -1;
			mapped_zones++;
		}
	}

	if (mset->error_count == 0) {
		dmr_msg(dev, ind + 2,
			"No error: %u unmapped zone%s + %u mapped zone%s "
			"checked\n",
			unmapped_zones, dmr_plural(unmapped_zones),
			mapped_zones, dmr_plural(mapped_zones));
		mset->flags |= DMR_MSET_BITMAP_VALID;
		return 0;
	}

	dmr_msg(dev, ind + 2,
		"%u error%s found: %u unmapped zone%s + %u mapped zone%s "
		"checked\n",
		mset->error_count, (mset->error_count > 1) ? "s" : "",
		unmapped_zones, dmr_plural(unmapped_zones),
		mapped_zones, dmr_plural(mapped_zones));

	mset->total_error_count += mset->error_count;

	return 0;
}

/*
 * Check metadata blocks of a meta set.
 */
int dmr_check_meta(struct dmr_dev *dev,
			  struct dmr_meta_set *mset)
{
	int ret;

	/* Check zone mapping */
	ret = dmr_check_mapping(dev, mset);
	if (ret != 0) {
		fprintf(stderr,
			"Check %s metadata set mapping failed\n",
			(mset->id == 0) ? "primary" : "secondary");
		return -1;
	}

	/* Check zone bitmap blocks */
	ret = dmr_check_bitmaps(dev, mset);
	if (ret != 0) {
		fprintf(stderr,
			"Check %s metadata set zone bitmaps failed\n",
			(mset->id == 0) ? "primary" : "secondary");
		return -1;
	}

	if (mset->flags != DMR_MSET_VALID)
		dmr_msg(dev, 2,
			"%s metadata set: %u error%s found%s\n",
			(mset->id == 0) ? "Primary" : "Secondary",
			mset->total_error_count,
			dmr_plural(mset->total_error_count),
			dmr_repair_dev(dev) ? " and repaired" : "");

	return 0;
}

/*
 * Check the content of a super block.
 *
 * @tertiary selects the tertiary super block of the zoned device, which only
 * carries the target identity and the feature flags: its position is derived
 * (always zone 0 of the zoned device) and its geometry fields are stale after
 * a recovery onto a different-sized SSD. The kernel skips those checks too
 * (see rtier_check_sb()), so all geometry validation - and any assignment to
 * dev->nr_* - must be skipped here as well.
 */
static int dmr_check_sb(struct dmr_dev *dev, struct dmr_meta_set *mset,
			bool tertiary)
{
	struct dm_rtier_super *sb = (struct dm_rtier_super *) mset->buf;
	__u32 stored_crc, calculated_crc;
	int ret, ind = 4;

	dmr_msg(dev, ind, "Checking super block... ");
	fflush(stdout);

	/* Read block */
	ret = dmr_read_block(dev, mset->sb_block, mset->buf);
	if (ret != 0) {
		fprintf(stderr,
			"Read superblock %llu failed\n",
			mset->sb_block);
		return -1;
	}

	/* Check magic */
	if (__le32_to_cpu(sb->magic) != DMR_MAGIC) {
		dmr_err(dev, 0,
			"invalid magic (expected 0x%08x read 0x%08x)\n",
			DMR_MAGIC, __le32_to_cpu(sb->magic));
		goto err;
	}

	/* Check CRC */
	stored_crc = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	calculated_crc = dmr_crc32(__le64_to_cpu(sb->gen), mset->buf, DMR_BLOCK_SIZE);
	if (calculated_crc != stored_crc) {
		dmr_err(dev, 0,
			"invalid crc (expected 0x%08x, read 0x%08x)\n",
			calculated_crc, stored_crc);
		goto err;
	}

	/* Check version */
	if (__le32_to_cpu(sb->version) != DMR_META_VER) {
		dmr_err(dev, 0,
			"invalid version (expected 0x%x, read 0x%x)\n",
			DMR_META_VER, __le32_to_cpu(sb->version));
		goto err;
	}

	{
		__u64 bdev_sb_block;
		struct dmr_block_dev *bdev =
			dmr_block_to_bdev(dev, mset->sb_block, &bdev_sb_block);

		/* Check UUID */
		if (uuid_is_null(sb->dmr_uuid)) {
			dmr_err(dev, 0, "DM-Rtier UUID is null\n");
			goto err;
		}

		if (uuid_is_null(dev->uuid)) {
			uuid_copy(dev->uuid, sb->dmr_uuid);
		} else if (uuid_compare(sb->dmr_uuid, dev->uuid)) {
			char dev_uuid_buf[UUID_STR_LEN];
			char sb_uuid_buf[UUID_STR_LEN];

			uuid_unparse(dev->uuid, dev_uuid_buf);
			uuid_unparse(sb->dmr_uuid, sb_uuid_buf);
			dmr_err(dev, 0,
				"DM-Rtier UUID mismatch (expected %s, read %s)\n",
				dev_uuid_buf, sb_uuid_buf);
			goto err;
		}

		/*
		 * Check label. The on-disk field is 32 bytes and dmradm
		 * always writes it NUL-terminated (labels are capped at
		 * 31 characters), but it is untrusted input: a CRC-valid
		 * super block from a foreign writer or crafted metadata
		 * may fill all 32 bytes without a NUL. Never run
		 * strlen()/strncmp() on the raw field (it would over-read
		 * past the field); check it bounded and refuse the
		 * malformed label - a NUL-less label violates the
		 * format's own writer contract. Same discipline as the
		 * kernel loader (rtier_check_sb()).
		 */
		if (!sb->dmr_label[0]) {
			dmr_err(dev, 0, "DM-Rtier label is null\n");
			goto err;
		}
		if (!memchr(sb->dmr_label, 0, DMR_LABEL_LEN)) {
			dmr_err(dev, 0,
				"DM-Rtier label is not NUL-terminated "
				"(foreign or corrupt metadata)\n");
			goto err;
		}

		if (!dev->label[0]) {
			memcpy(dev->label, (const char *)sb->dmr_label,
			       DMR_LABEL_LEN);
			/* Belt-and-braces: keep dev->label a valid C
			 * string even when the label's NUL sits at the
			 * very last byte. */
			dev->label[DMR_LABEL_LEN - 1] = '\0';
		} else if (memcmp(dev->label, (const char *)sb->dmr_label,
				  DMR_LABEL_LEN)) {
			dmr_err(dev, 0,
				"DM-Rtier label mismatch (expected %.*s, "
				"read %.*s)\n",
				DMR_LABEL_LEN, dev->label, DMR_LABEL_LEN,
				sb->dmr_label);
			goto err;
		}

		/* Check device UUID */
		if (uuid_is_null(sb->dev_uuid)) {
			dmr_err(dev, 0, "Device UUID is null\n");
			goto err;
		}

		uuid_copy(bdev->uuid, sb->dev_uuid);
	}

	/*
	 * Geometry contract, validated for *every* copy including the
	 * tertiary one (same order as the kernel: the check used to sit after
	 * the tertiary early-return below, so --check reported no error for a
	 * tertiary super block the kernel then refused).
	 */
	/*
	 * Check the recorded zone size. Mirrors the kernel's rtier_check_sb()
	 * split rule exactly: a zoned secondary device has the hardware as
	 * its authority, so a recorded value merely has to agree with it and
	 * 0 stays legal (a device formatted before the field existed - the
	 * bytes were reserved padding then - must keep loading); a non-zoned
	 * one has no hardware zone size, so the field is the authority and 0
	 * means the format never recorded a geometry.
	 */
	{
		__u32 sb_znb = __le32_to_cpu(sb->zone_nr_blocks);
		bool secondary_zoned =
			dmr_bdev_is_zoned(&dev->bdev[dev->nr_bdev - 1]);

		if (!sb_znb && !secondary_zoned) {
			dmr_err(dev, 0,
				"super block does not record the zone size and "
				"the capacity device is not zoned "
				"(reformat with --zone-size)\n");
			goto err;
		}
		if (sb_znb && sb_znb != dev->zone_nr_blocks) {
			dmr_err(dev, 0,
				"zone size mismatch (super block %u blocks, "
				"device geometry %lu blocks)\n",
				sb_znb, (unsigned long)dev->zone_nr_blocks);
			goto err;
		}
	}

	if (tertiary) {
		/*
		 * The tertiary super block is authoritative for the feature
		 * flags only. Everything below describes the metadata layout
		 * of the regular device and does not apply here.
		 */
		mset->gen = __le64_to_cpu(sb->gen);
		mset->flags |= DMR_MSET_SB_VALID;

		dmr_msg(dev, 0, "OK (version %d, generation %llu)\n",
			__le32_to_cpu(sb->version), mset->gen);

		return 0;
	}

	/* Check location */
	if (__le64_to_cpu(sb->sb_block) != mset->sb_block) {
		dmr_err(dev, 0,
			"invalid location (expected %llu, read %llu)\n",
			mset->sb_block, __le64_to_cpu(sb->sb_block));
		goto err;
	}

	/* Check amount of metadata blocks */
	dev->nr_meta_blocks = 1 + __le32_to_cpu(sb->nr_map_blocks) +
		__le32_to_cpu(sb->nr_shadow_blocks) +
		__le32_to_cpu(sb->nr_bitmap_blocks);
	/* Mirror the kernel (load.c): only a too-small count is invalid,
	 * extra tail blocks are allowed. Both sides currently write the
	 * exact value, so the two checks agree in practice. */
	if (__le32_to_cpu(sb->nr_meta_blocks) < dev->nr_meta_blocks) {
		dmr_err(dev, 0,
			"invalid number of metadata blocks "
			"(expected %u, read %u)\n",
			dev->nr_meta_blocks,
			__le32_to_cpu(sb->nr_meta_blocks));
		goto err;
	}

	/*
	 * Check the number of metadata zones. Must mirror the kernel's
	 * rtier_check_sb(), which rejects nr_meta_zones == 0 or
	 * nr_meta_zones >= nr_cache_zones: an SB accepted here but refused
	 * at mount time would make "--check clean" lie.
	 */
	dev->nr_meta_zones = DIV_ROUND_UP(__le32_to_cpu(sb->nr_meta_blocks),
					  dev->zone_nr_blocks);
	if (!dev->nr_meta_zones ||
	    dev->nr_meta_zones >= dev->nr_cache_zones) {
		dmr_err(dev, 0,
			"invalid number of metadata blocks "
			"(meta zones %u, cache zones %u)\n",
			dev->nr_meta_zones, dev->nr_cache_zones);
		goto err;
	}

	/* Check the number of reserved sequential zones */
	dev->nr_reserved_seq = __le32_to_cpu(sb->nr_reserved_seq);
	if (dev->nr_reserved_seq > dev->nr_cache_zones) {
		dmr_err(dev, 0,
			"invalid number of reserved sequential zones "
			"(expected less than %u, read %u)\n",
			dev->nr_cache_zones, dev->nr_reserved_seq);
		goto err;
	}
	/* Kernel parity: rtier_check_sb() also rejects 0 reserved zones and
	 * a count reaching into the data zone area. */
	if (!dev->nr_reserved_seq ||
	    dev->nr_reserved_seq >= (dev->nr_usable_zones -
				     dev->nr_meta_zones)) {
		dmr_err(dev, 0,
			"invalid number of reserved sequential zones "
			"(usable zones %u, meta zones %u, read %u)\n",
			dev->nr_usable_zones, dev->nr_meta_zones,
			dev->nr_reserved_seq);
		goto err;
	}

	/* Check the number of data chunks */
	{
		unsigned int max_nr_chunks;

		/*
		 * Compare before subtracting (same guard as the kernel's
		 * rtier_check_sb()): when the metadata and reserved zones
		 * exceed nr_usable_zones the unsigned subtraction would wrap
		 * around and accept an oversized nr_chunks.
		 */
		if ((dev->nr_meta_zones * 2 + dev->nr_reserved_seq) >
		    dev->nr_usable_zones) {
			dmr_err(dev, 0,
				"invalid number of metadata and reserved "
				"zones (usable %u, meta %u, reserved %u)\n",
				dev->nr_usable_zones, dev->nr_meta_zones,
				dev->nr_reserved_seq);
			goto err;
		}
		max_nr_chunks = dev->nr_usable_zones -
			((dev->nr_meta_zones * 2) + dev->nr_reserved_seq);
		if (__le32_to_cpu(sb->nr_chunks) > max_nr_chunks) {
			dmr_err(dev, 0,
				"invalid number of chunks "
				"(max %u, read %u)\n",
				max_nr_chunks, __le32_to_cpu(sb->nr_chunks));
			goto err;
		}
		dev->nr_chunks = __le32_to_cpu(sb->nr_chunks);
		dev->headroom_zones = __le32_to_cpu(sb->headroom_zones);
		if (dev->nr_chunks != max_nr_chunks - dev->headroom_zones) {
			dmr_err(dev, 0,
				"invalid headroom "
				"(nr_chunks %u, max %u, headroom %u)\n",
				dev->nr_chunks, max_nr_chunks,
				dev->headroom_zones);
			goto err;
		}
	}

	/* Check number of map blocks */
	dev->nr_map_blocks = DIV_ROUND_UP(dev->nr_chunks, DMR_MAP_ENTRIES);
	if (__le32_to_cpu(sb->nr_map_blocks) != dev->nr_map_blocks) {
		dmr_err(dev, 0,
			"invalid number of map blocks "
			"(expected %u, read %u)\n",
			dev->nr_map_blocks, __le32_to_cpu(sb->nr_map_blocks));
		goto err;
	}

	/* Check number of shadow table blocks: same source formula as the
	 * kernel's rtier_check_sb() (shared with dm-rtier-tier-shadow.h). */
	dev->nr_shadow_blocks = DIV_ROUND_UP(dev->nr_chunks,
					     DMR_SHADOW_ENTRIES);
	if (__le32_to_cpu(sb->nr_shadow_blocks) != dev->nr_shadow_blocks) {
		dmr_err(dev, 0,
			"invalid number of shadow blocks "
			"(expected %u, read %u)\n",
			dev->nr_shadow_blocks,
			__le32_to_cpu(sb->nr_shadow_blocks));
		goto err;
	}

	/* Check the number of zone bitmap blocks */
	dev->nr_bitmap_blocks = dev->nr_zones * dev->zone_nr_bitmap_blocks;
	if (__le32_to_cpu(sb->nr_bitmap_blocks) != dev->nr_bitmap_blocks) {
		dmr_err(dev, 0,
			"invalid number of zone bitmap blocks "
			"(expected %u, read %u)\n",
			dev->nr_bitmap_blocks,
			__le32_to_cpu(sb->nr_bitmap_blocks));
		goto err;
	}

	/* OK */
	mset->gen = __le64_to_cpu(sb->gen);
	mset->flags |= DMR_MSET_SB_VALID;
	mset->map_block = mset->sb_block + 1;
	mset->bitmap_block = mset->map_block + dev->nr_map_blocks +
		dev->nr_shadow_blocks;

	dmr_msg(dev, 0, "OK (version %d, generation %llu)\n",
		__le32_to_cpu(sb->version), mset->gen);

	return 0;

err:
	mset->total_error_count++;
	mset->flags &= ~DMR_MSET_SB_VALID;

	return 0;
}

/*
 * Print format info.
 *
 * This must not modify dev: the number of *usable* cache zones is
 * nr_cache_zones minus the metadata zones, but dev->nr_cache_zones is the
 * plain SSD zone count and is still read afterwards - the secondary super
 * block check compares nr_reserved_seq against it, and a decremented value
 * made "--check --verbose" report a bogus error on a healthy device.
 */
static void dmr_check_print_format(struct dmr_dev *dev,
				   int ind)
{
	unsigned int nr_data_zones, nr_cache_zones;

	if (!(dev->flags & DMR_VERBOSE))
		return;

	dmr_msg(dev, ind, "%u usable zones\n",
		dev->nr_usable_zones);
	dmr_msg(dev, ind, "%u metadata blocks per set\n",
		dev->nr_meta_blocks);
	dmr_msg(dev, ind + 2, "Super block at block %llu and %llu\n",
		dev->sb_block,
		dev->sb_block + (dev->nr_meta_zones * dev->zone_nr_blocks));
	dmr_msg(dev, ind + 2, "%u chunk mapping table blocks\n",
		dev->nr_map_blocks);
	dmr_msg(dev, ind + 2, "%u bitmap blocks\n",
		dev->nr_bitmap_blocks);
	dmr_msg(dev, ind + 2, "Using %u zones per meta-data set (%u total)\n",
		dev->nr_meta_zones,
		dev->total_nr_meta_zones);

	nr_cache_zones = dev->nr_cache_zones - dev->total_nr_meta_zones;
	nr_data_zones = dev->nr_usable_zones
		- (dev->total_nr_meta_zones + nr_cache_zones +
		   dev->nr_reserved_seq);
	dmr_msg(dev, ind, "%u data chunks capacity\n",
		dev->nr_chunks);
	dmr_msg(dev, ind + 2, "%u cache zone%s\n",
		nr_cache_zones,
		nr_cache_zones > 1 ? "s" : "");
	dmr_msg(dev, ind + 2, "%u data zone%s\n",
		nr_data_zones,
		nr_data_zones > 1 ? "s" : "");
	dmr_msg(dev, ind, "%u sequential zone%s reserved for reclaim\n",
		dev->nr_reserved_seq,
		dev->nr_reserved_seq > 1 ? "s" : "");
}

/*
 * Test if a block is a super block.
 */
static int dmr_block_is_sb(__u8 *buf)
{
	struct dm_rtier_super *sb = (struct dm_rtier_super *) buf;

	return __le32_to_cpu(sb->magic) == DMR_MAGIC;
}

/*
 * Check validity of the device superblocks.
 */
int dmr_check_superblocks(struct dmr_dev *dev,
				 struct dmr_meta_set *mset)
{
	unsigned int i;
	int ret, ind = 2;

	/* Calculate metadata location */
	dmr_msg(dev, 0, "Locating metadata...\n");
	if (dmr_locate_metadata(dev, 0) < 0) {
		fprintf(stderr,
			"Failed to locate metadata\n");
		return -1;
	}

	/* Check primary super block */
	dmr_msg(dev, ind, "Primary metadata set at block %llu (zone %u)\n",
	       dev->sb_block, dmr_zone_id(dev, dev->sb_zone));

	mset[0].sb_block = dev->sb_block;
	ret = dmr_check_sb(dev, &mset[0], false);
	if (ret != 0)
		return -1;

	if (mset[0].flags & DMR_MSET_SB_VALID) {

		dmr_check_print_format(dev, ind + 2);

		/* Secondary super block follows the primary metadata set */
		mset[1].sb_block = mset[0].sb_block
			+ (dev->nr_meta_zones * dev->zone_nr_blocks);

	} else {
		bool found = false;

		/* Find secondary super block */
		dmr_err(dev, ind + 2,
			"Super block invalid: locating secondary super block\n");
		mset[1].sb_block = mset[0].sb_block + dev->zone_nr_blocks;
		for (i = 0; i < dev->max_nr_meta_zones - 1; i++) {
			ret = dmr_read_block(dev, mset[1].sb_block,
					     mset[1].buf);
			if (ret != 0)
				continue;
			if (dmr_block_is_sb(mset[1].buf)) {
				dmr_msg(dev, ind + 2,
					"Secondary super block found at "
					"block %llu\n",
					mset[1].sb_block);
				found = true;
				break;
			}
			mset[1].sb_block += dev->zone_nr_blocks;
		}
		if (!found) {
			dmr_err(dev, ind, "Secondary super block not found\n");
			return -1;
		}
	}

	/* Check secondary super block */
	dmr_msg(dev, ind,
		"Secondary metadata set at block %llu (zone %u)\n",
		mset[1].sb_block, dmr_block_zone_id(dev, mset[1].sb_block));

	ret = dmr_check_sb(dev, &mset[1], false);
	if (ret != 0)
		return -1;

	if (mset[1].flags & DMR_MSET_SB_VALID &&
	    !(mset[0].flags & DMR_MSET_SB_VALID))
		dmr_check_print_format(dev, ind + 2);

	return 0;
}

int dmr_check_tertiary_superblocks(struct dmr_dev *dev)
{
	int i;

	for (i = 1; i < dev->nr_bdev; i++) {
		struct dmr_meta_set mset;
		struct dm_rtier_super *sb;

		memset(&mset, 0, sizeof(mset));
		mset.id = i;
		mset.sb_block = dev->bdev[i].block_offset;
		dmr_msg(dev, 2,
			"Tertiary superblock at block %llu (zone %u)\n",
			mset.sb_block, dmr_block_zone_id(dev, mset.sb_block));
		if (dmr_check_sb(dev, &mset, true))
			return -1;

		/*
		 * The tertiary super block is authoritative for the feature
		 * flags (notably the recovery checkpoint bit): preserve it so
		 * that a later relabel/repair does not silently disable the
		 * checkpoint. Only take it from a super block that validated:
		 * dmr_check_sb() reports content errors through
		 * DMR_MSET_SB_VALID, not through its return value.
		 */
		if (!(mset.flags & DMR_MSET_SB_VALID))
			return -1;

		sb = (struct dm_rtier_super *)mset.buf;
		dev->features = __le32_to_cpu(sb->features);
	}

	return 0;
}

/*
 * Validate the recovery checkpoint against the authoritative SSD map and
 * shadow table, and, in repair mode, refresh it (SSD map -> checkpoint,
 * never the other way).
 */
int dmr_check_ckpt(struct dmr_dev *dev, __u8 *ssd_map, __u8 *ssd_shadow)
{
	struct dm_rtier_ckpt_super ckpt;
	__u8 *map_buf, *shadow_buf;
	__u64 gen = 0;
	unsigned int slot = 0;
	int active, ret = 0;

	if (!(dev->features & DMR_FEAT_CKPT))
		return 0;

	map_buf = malloc((size_t)dev->nr_map_blocks * DMR_BLOCK_SIZE);
	shadow_buf = malloc((size_t)dev->nr_shadow_blocks * DMR_BLOCK_SIZE);
	if (!map_buf || !shadow_buf) {
		fprintf(stderr, "Not enough memory\n");
		ret = -1;
		goto out;
	}

	active = dmr_read_ckpt(dev, &ckpt, map_buf, shadow_buf);
	if (active >= 0) {
		gen = __le64_to_cpu(ckpt.gen);
		slot = active ^ 1;
		if (memcmp(map_buf, ssd_map,
			   dev->nr_map_blocks * DMR_BLOCK_SIZE) != 0 ||
		    memcmp(shadow_buf, ssd_shadow,
			   dev->nr_shadow_blocks * DMR_BLOCK_SIZE) != 0)
			dmr_msg(dev, 0,
				"Warning: recovery checkpoint differs from "
				"the metadata map\n");
		else
			dmr_msg(dev, 0,
				"Recovery checkpoint OK (generation %llu)\n",
				gen);
	} else if (active == -ENODATA) {
		dmr_msg(dev, 0, "Warning: recovery checkpoint invalid\n");
	} else {
		fprintf(stderr, "Cannot determine recovery checkpoint slot: %s\n",
			strerror(-active));
		ret = -1;
		goto out;
	}

	if (dmr_repair_dev(dev)) {
		if (gen > ULLONG_MAX - 2) {
			fprintf(stderr, "Recovery checkpoint generation exhausted\n");
			ret = -1;
			goto out;
		}
		/* The writer makes each SB durable before returning. Keep the
		 * last good slot intact until its replacement is committed. */
		if (dmr_write_ckpt_slot(dev, ssd_map, ssd_shadow,
					gen + 1, slot) < 0 ||
		    dmr_write_ckpt_slot(dev, ssd_map, ssd_shadow,
					gen + 2, slot ^ 1) < 0) {
			fprintf(stderr, "Failed to refresh recovery checkpoint\n");
			ret = -1;
		}
	}

out:
	free(map_buf);
	free(shadow_buf);
	return ret;
}

/*
 * Choose a valid metadata set for checks. Here valid means that
 * the set super block has no error AND has the highest generation.
 *
 * Equal generations are the legacy / transitional state; this function
 * only picks a set to *inspect* (both callers run dmr_check_meta() and
 * then content-compare the pair, and dmr_check() reports a differing tie
 * without recommending the default repair). The destructive decision for
 * a torn equal-generation pair lives in dmr_repair(), which refuses to
 * guess there instead of silently overwriting the surviving copy.
 * Selecting the primary deterministically here keeps --check able to
 * diagnose the device - which is the whole point of the tool.
 */
struct dmr_meta_set *dmr_validate_meta_set(struct dmr_dev *dev,
						  struct dmr_meta_set *mset)
{
	bool primary_valid = mset[0].flags & DMR_MSET_SB_VALID;
	bool secondary_valid = mset[1].flags & DMR_MSET_SB_VALID;
	int valid = 0;

	if (dev->force_set >= 0) {
		/* An invalid SB's generation and map offsets were never set.
		 * Its zero-initialized generation must not count as a tie. */
		if (dev->force_set > 1 || !primary_valid || !secondary_valid ||
		    mset[0].gen != mset[1].gen) {
			fprintf(stderr, "--force-set requires two valid superblocks "
				"with equal generations\n");
			return NULL;
		}
		return &mset[dev->force_set];
	}

	if (primary_valid && secondary_valid) {
		if (mset[0].gen < mset[1].gen)
			valid = 1;
		else
			valid = 0;
	} else if (primary_valid) {
		valid = 0;
	} else if (secondary_valid) {
		valid = 1;
	} else {
		dmr_err(dev, 2, "No valid superblock found\n");
		return NULL;
	}

	return &mset[valid];
}

/*
 * Compare one metadata set against the other.
 */
int dmr_compare_meta(struct dmr_dev *dev,
		     struct dmr_meta_set *check_mset,
		     struct dmr_meta_set *mset)
{
	int ret, ind = 2;
	unsigned int b;

	dmr_msg(dev, ind,
		"Validating %s metadata set against %s metadata set...\n",
		(mset->id == 0) ? "primary" : "secondary",
		(check_mset->id == 0) ? "primary" : "secondary");
	fflush(stdout);

	mset->error_count = 0;

	/* Compare blocks (skip the super block) */
	for(b = 1; b < dev->nr_meta_blocks; b++) {

		ret = dmr_read_block(dev, check_mset->sb_block + b,
				     check_mset->buf);
		if (ret != 0)
			return -1;

		ret = dmr_read_block(dev, mset->sb_block + b, mset->buf);
		if (ret != 0)
			return -1;

		if (memcmp(check_mset->buf, mset->buf, DMR_BLOCK_SIZE) != 0) {
			dmr_verr(dev, ind + 2,
				 "Block %llu differ\n",
				 mset->sb_block + b);
			mset->error_count++;
		}

	}

	if (mset->error_count == 0) {
		dmr_msg(dev, ind + 2,
			"No error: %u blocks checked\n",
			dev->nr_meta_blocks);
		mset->flags = DMR_MSET_VALID;
	} else {
		dmr_err(dev, ind + 2,
			"%u block%s differ\n",
			mset->error_count, dmr_plural(mset->error_count));
		mset->total_error_count += mset->error_count;
	}

	return 0;
}

/*
 * Latch the device geometry fields from a metadata set's own super block.
 * dmr_check_sb() rewrites dev->nr_* for every set it checks (primary, then
 * secondary), so after dmr_check_superblocks() those fields describe the
 * *last* set checked, which need not be the set selected for the content
 * check. The map/shadow/bitmap addressing must use the selected set's
 * layout - the same rule dmr_repair_sync_meta() follows before it writes
 * the destination set. nr_meta_blocks is normalized exactly like
 * dmr_check_sb() and the kernel's rtier_check_sb() (the raw field may be
 * larger: extra tail blocks are tolerated).
 *
 * Shared with dmr_repair(): the repair path runs the same
 * dmr_check_superblocks() -> dmr_validate_meta_set() -> dmr_check_meta()
 * pipeline, so it carries exactly the same last-checked-set hazard.
 */
int dmr_check_latch_layout(struct dmr_dev *dev,
			   struct dmr_meta_set *mset)
{
	struct dm_rtier_super *sb;

	if (dmr_read_block(dev, mset->sb_block, mset->buf) != 0) {
		fprintf(stderr, "Read super block %llu failed\n",
			mset->sb_block);
		return -1;
	}
	sb = (struct dm_rtier_super *)mset->buf;

	dev->nr_map_blocks = __le32_to_cpu(sb->nr_map_blocks);
	dev->nr_shadow_blocks = __le32_to_cpu(sb->nr_shadow_blocks);
	dev->nr_bitmap_blocks = __le32_to_cpu(sb->nr_bitmap_blocks);
	dev->nr_meta_blocks = 1 + dev->nr_map_blocks +
		dev->nr_shadow_blocks + dev->nr_bitmap_blocks;
	dev->nr_meta_zones = DIV_ROUND_UP(dev->nr_meta_blocks,
					  dev->zone_nr_blocks);
	dev->nr_chunks = __le32_to_cpu(sb->nr_chunks);
	dev->nr_reserved_seq = __le32_to_cpu(sb->nr_reserved_seq);
	dev->headroom_zones = __le32_to_cpu(sb->headroom_zones);

	return 0;
}

/*
 * Check a device metadata.
 */
int dmr_check(struct dmr_dev *dev)
{
	struct dmr_meta_set mset[3];
	struct dmr_meta_set *check_mset = NULL;
	int id, ret;

	/* Init */
	memset(mset, 0, sizeof(struct dmr_meta_set) * 3);
	mset[1].id = 1;
	mset[2].id = 2;
	mset[2].flags = DMR_MSET_VALID;

	/* Check */
	ret = dmr_check_superblocks(dev, mset);
	if (ret != 0) {
		fprintf(stderr,
			"Check device superblocks failed\n");
		return -1;
	}

	check_mset = dmr_validate_meta_set(dev, mset);
	if (!check_mset)
		return -1;

	dmr_msg(dev, 0, "Checking %s metadata set\n",
		(check_mset->id == 0) ? "primary" : "secondary");

	/* The dev->nr_* fields currently hold the last-checked set's
	 * geometry; latch the selected set's own layout before its map is
	 * read (see dmr_check_latch_layout()). */
	if (dmr_check_latch_layout(dev, check_mset) != 0)
		return -1;

	ret = dmr_check_meta(dev, check_mset);
	if (ret != 0) {
		fprintf(stderr,
			"Check %s metadata set failed\n",
			(check_mset->id == 0) ? "primary" : "secondary");
		ret = -1;
		goto out;
	}

	id = (check_mset->id + 1) % 2;
	if (mset[id].flags & DMR_MSET_SB_VALID) {
		unsigned long long gen_diff =
			check_mset->gen > mset[id].gen ?
			check_mset->gen - mset[id].gen :
			mset[id].gen - check_mset->gen;

		/*
		 * Content-compare the two sets whenever their generations
		 * are equal (legacy flush protocol) or exactly one apart
		 * (the staggered C regime: the log commits at primary + 1
		 * and the primary completes at primary + 2, so a healthy
		 * mirror pair is one generation apart with identical
		 * content). A larger gap is an anomaly: report it instead
		 * of comparing.
		 */
		if (gen_diff <= 1) {
			ret = dmr_compare_meta(dev, check_mset, &mset[id]);
			if (ret != 0) {
				fprintf(stderr,
					"Check %s metadata set failed\n",
					(id == 0) ? "primary" : "secondary");
				ret = -1;
				goto out;
			}
		} else {
			dmr_msg(dev, 0,
				"%s metadata set generation differs: not "
				"checking\n",
				(id == 0) ? "Primary" : "Secondary");
		}

	}

	if (dmr_check_tertiary_superblocks(dev)) {
		mset[2].flags = 0;
	} else {
		ret = dmr_check_ckpt(dev, check_mset->map_buf,
				     check_mset->shadow_buf);
		if (ret)
			goto out;
	}

	if (mset[0].flags == DMR_MSET_VALID &&
	    mset[1].flags == DMR_MSET_VALID &&
	    mset[2].flags == DMR_MSET_VALID) {
		dmr_msg(dev, 0,
			"No error detected\n");
	} else if (check_mset->gen == mset[id].gen && mset[id].error_count) {
		/*
		 * Equal generation + differing content: a crash tore one of
		 * the two sets. The kernel refuses to load; repair cannot
		 * tell which set survived either, so do not point the user
		 * at the default repair (it would have to guess).
		 */
		dmr_msg(dev, 0,
			"Equal-generation metadata sets differ (torn by a "
			"crash?): refusing; repair would have to guess which "
			"set to keep\n");
		ret = -1;
	} else {
		dmr_msg(dev, 0,
			"Errors detected: running repair is recommended\n");
		/*
		 * Report detected errors through the exit status too: a script
		 * that only looks at the return code must not mistake a
		 * damaged device for a healthy one.
		 */
		ret = -1;
	}

out:
	free(mset[0].map_buf);
	free(mset[0].shadow_buf);
	free(mset[1].map_buf);
	free(mset[1].shadow_buf);

	return ret;
}
