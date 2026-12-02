// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2016, Western Digital.  All rights reserved.
 * Copyright (c) 2020 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Damien Le Moal (damien.lemoal@wdc.com)
 */
#include "dmr.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <assert.h>

#include <sys/types.h>
#include <asm/byteorder.h>

/*
 * Prepare the zone containing a super block.
 */
static int dmr_prepare_super_zone(struct dmr_dev *dev, __u64 sb_block)
{
	unsigned int zone_id = dmr_block_zone_id(dev, sb_block);
	struct blk_zone *zone = &dev->zones[zone_id];

	/*
	 * For conventional and empty zones, we have nothing to do.
	 * For non-empty seuential zones, reset the zone so that overwrites
	 * of the super block by the relabel or repair operations does not fail.
	 */
	if (dmr_zone_unknown(zone) ||
	    dmr_zone_conv(zone) ||
	    dmr_zone_empty(zone))
		return 0;

	return dmr_reset_zone(dev, zone);
}

/*
 * Fill and write a super block.
 */
int dmr_write_super(struct dmr_dev *dev, __u64 gen, __u64 offset, __u32 features,
		    bool tertiary)
{
	/*
	 * The tertiary super block lives at a device-local block 0 of the zoned
	 * device, which the callers pass as the absolute @offset (bdev.block_offset);
	 * the primary/secondary sets pass a relative @offset into the metadata
	 * area. The two cannot be told apart from gen or offset, so the caller
	 * must say which one this is.
	 */
	__u64 sb_block = tertiary ? offset : dev->sb_block + offset;
	__u64 bdev_sb_block;
	struct dm_rtier_super *sb;
	struct dmr_block_dev *bdev;
	__u32 crc;
	__u8 *buf;
	int ret;

	if (dmr_prepare_super_zone(dev, sb_block))
		return -1;

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	memset(buf, 0, DMR_BLOCK_SIZE);

	bdev = dmr_block_to_bdev(dev, sb_block, &bdev_sb_block);

	printf("  Writing super block to %s block %llu\n",
	       bdev->name, bdev_sb_block);

	sb = (struct dm_rtier_super *) buf;

	sb->magic = __cpu_to_le32(DMR_MAGIC);
	sb->version = __cpu_to_le32(dev->sb_version);

	sb->gen = __cpu_to_le64(gen);

	sb->sb_block = __cpu_to_le64(sb_block);
	sb->nr_meta_blocks = __cpu_to_le32(dev->nr_meta_blocks);
	sb->nr_reserved_seq = __cpu_to_le32(dev->nr_reserved_seq);
	sb->nr_chunks = __cpu_to_le32(dev->nr_chunks);

	sb->nr_map_blocks = __cpu_to_le32(dev->nr_map_blocks);
	sb->nr_bitmap_blocks = __cpu_to_le32(dev->nr_bitmap_blocks);
	sb->nr_shadow_blocks = __cpu_to_le32(dev->nr_shadow_blocks);

	sb->features = __cpu_to_le32(features);
	sb->headroom_zones = __cpu_to_le32(dev->headroom_zones);
	/* Recorded on every super block write path (format, repair,
	 * relabel): the kernel cross-checks it, and it is the only zone
	 * size source for a non-zoned secondary device. Layout-compatible
	 * with the kernel's struct rtier_super field of the same name. */
	sb->zone_nr_blocks = __cpu_to_le32((__u32)dev->zone_nr_blocks);

	memcpy(sb->dmr_uuid, dev->uuid, DMR_UUID_LEN);
	memcpy(sb->dmr_label, dev->label, DMR_LABEL_LEN);
	memcpy(sb->dev_uuid, bdev->uuid, DMR_UUID_LEN);
	crc = dmr_crc32(gen, sb, DMR_BLOCK_SIZE);
	sb->crc = __cpu_to_le32(crc);

	ret = dmr_write_block(dev, sb_block, buf);
	if (ret < 0)
		fprintf(stderr,
			"%s: Write super block at block %llu failed\n",
			bdev->name, bdev_sb_block);

	free(buf);

	return ret;
}

/*
 * Write mapping table blocks.
 */
static int dmr_write_mapping(struct dmr_dev *dev, __u64 offset)
{
	__u64 map_block;
	struct dm_rtier_map *dmap;
	unsigned int i;
	__u8 *buf;
	int ret = -1;

	printf("  Writing mapping table\n");

	/* Setup "all unmapped" mapping block */
	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	dmap = (struct dm_rtier_map *)buf;
	for (i = 0; i < DMR_MAP_ENTRIES; i++) {
		dmap->dzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
		dmap->bzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
		dmap++;
	}

	/* Write mapping table */
	map_block = offset + dev->map_block;
	for (i = 0; i < dev->nr_map_blocks; i++) {
		ret = dmr_write_block(dev, map_block + i, buf);
		if (ret < 0) {
			fprintf(stderr,
				"%s: Write mapping block %llu failed\n",
				dev->label,
				map_block + i);
			break;
		}
	}

	free(buf);

	return ret;
}

/*
 * Write zone bitmap blocks.
 */
static int dmr_write_bitmap(struct dmr_dev *dev, __u64 offset)
{
	__u64 bitmap_block;
	unsigned int i;
	__u8 *buf;
	int ret = -1;

	printf("  Writing bitmap blocks\n");

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	memset(buf, 0, DMR_BLOCK_SIZE);

	/* Clear bitmap blocks */
	bitmap_block = offset + dev->bitmap_block;
	for (i = 0; i < dev->nr_bitmap_blocks; i++) {
		ret = dmr_write_block(dev, bitmap_block + i, buf);
		if (ret < 0) {
			fprintf(stderr,
				"%s: Write bitmap block %llu failed\n",
				dev->label,
				bitmap_block + i);
			break;
		}
	}

	free(buf);

	return ret;
}

/*
 * Write the shadow table blocks (all entries "no shadow").
 */
static int dmr_write_shadow(struct dmr_dev *dev, __u64 offset)
{
	__u64 shadow_block;
	unsigned int i;
	__u8 *buf;
	int ret = -1;

	printf("  Writing shadow table\n");

	/* Setup "all unmapped" shadow block (0xFF = RTIER_SHADOW_UNMAPPED:
	 * a zeroed table would read as "zone 0 shadows every chunk"). */
	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	memset(buf, 0xff, DMR_BLOCK_SIZE);

	shadow_block = offset + dev->shadow_block;
	for (i = 0; i < dev->nr_shadow_blocks; i++) {
		ret = dmr_write_block(dev, shadow_block + i, buf);
		if (ret < 0) {
			fprintf(stderr,
				"%s: Write shadow block %llu failed\n",
				dev->label,
				shadow_block + i);
			break;
		}
	}

	free(buf);

	return ret;
}

/*
 * Write formatted metadata blocks.
 */
static int dmr_write_meta(struct dmr_dev *dev, __u64 offset)
{

	/* Write mapping table */
	if (dmr_write_mapping(dev, offset) < 0)
		return -1;

	/* Write shadow table */
	if (dmr_write_shadow(dev, offset) < 0)
		return -1;

	/* Write bitmap blocks */
	if (dmr_write_bitmap(dev, offset) < 0)
		return -1;

	/* Write super block */
	if (dmr_write_super(dev, 1, offset, 0, false) < 0)
		return -1;

	return 0;
}

/*
 * Format a device.
 */
int dmr_format(struct dmr_dev *dev)
{
	unsigned int max_nr_chunks, headroom;
	struct blk_zone *smr_zone0;
	__u8 *map_buf;
	int i;

	/* calculate location of metadata blocks */
	if (dmr_locate_metadata(dev, 0) < 0)
		return -1;
	max_nr_chunks = dev->nr_chunks;

	/*
	 * --reserve: leave headroom in the chunk address space so that a
	 * replacement SSD slightly smaller than the original can still be
	 * recovered onto. The headroom is computed from the cache zone
	 * boundary (all SSD zones, including metadata), which dmr_locate_metadata()
	 * has just computed.
	 */
	headroom = DIV_ROUND_UP(dev->nr_cache_zones * dev->reserve_pct, 100);
	if (dev->reserve_pct > 0 && headroom == 0)
		headroom = 1;
	if (headroom >= max_nr_chunks)
		headroom = max_nr_chunks ? max_nr_chunks - 1 : 0;
	if (headroom > 0) {
		if (dmr_locate_metadata(dev, max_nr_chunks - headroom) < 0)
			return -1;
		/*
		 * Shrinking nr_chunks can shrink nr_meta_zones too, which
		 * raises the maximum chunk count for the *final* layout.
		 * dmr_check_sb() recomputes that maximum from the on-disk
		 * geometry and asserts nr_chunks == max - headroom_zones, so
		 * store the headroom relative to the final layout, not to the
		 * initial estimate.
		 */
		max_nr_chunks = dev->nr_usable_zones -
			((dev->nr_meta_zones * 2) + dev->nr_reserved_seq);
		if (max_nr_chunks < dev->nr_chunks) {
			fprintf(stderr,
				"Internal error: chunk count %u exceeds the "
				"maximum %u for the final layout\n",
				dev->nr_chunks, max_nr_chunks);
			return -1;
		}
		dev->headroom_zones = max_nr_chunks - dev->nr_chunks;
	}

	{
		if (uuid_is_null(dev->uuid))
			uuid_generate_random(dev->uuid);
		for (i = 0; i < dev->nr_bdev; i++) {
			if (uuid_is_null(dev->bdev[i].uuid))
				uuid_generate_random(dev->bdev[i].uuid);
		}
	}

	dmr_get_label(dev, dev->label, false);

	/*
	 * Recovery checkpoint support: only when the first zone of the SMR
	 * device is a conventional zone, so that the ping-pong slots can be
	 * rewritten in place. The checkpoint must fit in that single zone and
	 * the per-map-block CRC array must fit in the 4KB checkpoint SB.
	 */
	dev->features = 0;
	smr_zone0 = &dev->zones[dmr_block_zone_id(dev,
						 dev->bdev[1].block_offset)];
	if (dmr_zone_conv(smr_zone0)) {
		if (!dmr_ckpt_map_blocks_valid(dev->nr_map_blocks,
					       dev->nr_shadow_blocks,
					       dev->zone_nr_blocks)) {
			fprintf(stderr,
				"Warning: mapping table does not fit in the "
				"checkpoint area, disabling recovery "
				"checkpoint\n");
		} else {
			dev->features |= DMR_FEAT_CKPT;
		}
	} else {
		fprintf(stderr,
			"Warning: the first zone of %s is not a conventional "
			"zone, disabling recovery checkpoint (this device "
			"cannot be recovered from after losing %s)\n",
			dev->bdev[1].name, dev->bdev[0].name);
	}

	if (dev->flags & DMR_VERBOSE) {
		unsigned int nr_data_zones, nr_cache_zones;

		printf("Format metadata %d:\n", dev->sb_version);
		{
			char dev_uuid[UUID_STR_LEN];

			uuid_unparse(dev->uuid, dev_uuid);
			printf("  DM-Rtier UUID %s\n", dev_uuid);
			printf("  DM-Rtier Label %s\n", dev->label);
			for (i = 0; i < dev->nr_bdev; i++) {
				struct dmr_block_dev *bdev = &dev->bdev[i];
				char bdev_uuid[UUID_STR_LEN];

				uuid_unparse(bdev->uuid, bdev_uuid);
				printf("  Device %s UUID %s\n",
				       bdev->name, bdev_uuid);
				printf("  Device %s block offset %llu\n",
				       bdev->name, bdev->block_offset);
			}
		}
		printf("  %u useble zones\n",
		       dev->nr_usable_zones);
		printf("  Primary meta-data set: %u metadata blocks from block %llu (zone %u)\n",
		       dev->nr_meta_blocks,
		       dev->sb_block,
		       dmr_zone_id(dev, dev->sb_zone));
		printf("    Super block at block %llu and %llu\n",
		       dev->sb_block,
		       dev->sb_block + (dev->nr_meta_zones * dev->zone_nr_blocks));
		printf("    %u chunk mapping table blocks\n",
		       dev->nr_map_blocks);
		printf("    %u bitmap blocks\n",
		       dev->nr_bitmap_blocks);
		printf("    Using %u zones per meta-data set (%u total)\n",
		       dev->nr_meta_zones,
		       dev->total_nr_meta_zones);

		/*
		 * Usable cache zones, for display only: dev->nr_cache_zones is
		 * the plain SSD zone count and is mirrored into the initial
		 * recovery checkpoint further down, so it must not be
		 * decremented here.
		 */
		nr_cache_zones = dev->nr_cache_zones - dev->total_nr_meta_zones;
		nr_data_zones = dev->nr_usable_zones
			- (dev->total_nr_meta_zones + nr_cache_zones +
			dev->nr_reserved_seq);
		printf("  %u data chunks capacity\n",
		       dev->nr_chunks);
		printf("    %u cache zone%s\n",
		       nr_cache_zones,
		       nr_cache_zones > 1 ? "s" : "");
		printf("    %u data zone%s\n",
		       nr_data_zones,
		       nr_data_zones > 1 ? "s" : "");
		printf("  %u sequential zone%s reserved for reclaim\n",
		       dev->nr_reserved_seq,
		       dev->nr_reserved_seq > 1 ? "s" : "");

	}

	/* Ready to write: first reset all zones */
	printf("Resetting sequential zones\n");
	if (dmr_reset_zones(dev) < 0)
		return -1;

	/* Write primary metadata set */
	printf("Writing primary metadata set\n");
	if (dmr_write_meta(dev, 0) < 0)
		return -1;

	/* Write secondary metadata set */
	printf("Writing secondary metadata set\n");
	if (dmr_write_meta(dev,
			   dev->zone_nr_blocks * dev->nr_meta_zones) < 0)
		return -1;

	{
		printf("Writing tertiary metadata\n");
		for (i = 1; i < dev->nr_bdev; i++) {
			if (dmr_write_super(dev, 0,
					    dev->bdev[i].block_offset,
					    dev->features, true) < 0)
				return -1;
		}
	}

	/* Write the initial recovery checkpoint (empty map, gen 0). */
	if (dev->features & DMR_FEAT_CKPT) {
		__u8 *shadow_buf;

		map_buf = malloc(dev->nr_map_blocks * DMR_BLOCK_SIZE);
		shadow_buf = malloc(dev->nr_shadow_blocks * DMR_BLOCK_SIZE);
		if (!map_buf || !shadow_buf) {
			fprintf(stderr, "Not enough memory\n");
			free(map_buf);
			free(shadow_buf);
			return -1;
		}
		{
			unsigned int e;

			for (e = 0; e < dev->nr_map_blocks * DMR_MAP_ENTRIES;
			     e++) {
				struct dm_rtier_map *map =
					(struct dm_rtier_map *)map_buf + e;
				map->dzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				map->bzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
			}
		}
		/* All shadow entries "no shadow": the 0xFF sentinel, never
		 * a zeroed table (0 would read as "zone 0 shadows"). */
		memset(shadow_buf, 0xff, dev->nr_shadow_blocks * DMR_BLOCK_SIZE);
		printf("Writing initial recovery checkpoint\n");
		if (dmr_write_ckpt_slot(dev, map_buf, shadow_buf, 0, 0) < 0 ||
		    dmr_write_ckpt_slot(dev, map_buf, shadow_buf, 0, 1) < 0) {
			fprintf(stderr,
				"Failed to write initial recovery checkpoint\n");
			free(map_buf);
			free(shadow_buf);
			return -1;
		}
		free(map_buf);
		free(shadow_buf);
	}

	if (dmr_sync_dev(dev))
		return -1;

	printf("Done.\n");

	return 0;
}

