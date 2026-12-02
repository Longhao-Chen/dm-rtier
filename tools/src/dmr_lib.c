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
#include <ctype.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <asm/byteorder.h>

#include <libudev.h>

/*
 * For super block checksum (CRC32)
 */
#define CRCPOLY_LE 0xedb88320

__u32 dmr_crc32(__u32 crc, const void *buf, size_t length)
{
        unsigned char *p = (unsigned char *)buf;
	int i;

	while (length--) {
		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^ ((crc & 1) ? CRCPOLY_LE : 0);
	}

	return crc;
}

/*
 * Get the kernel version to check for the ALL zone reset operation support
 * in kernel versions 5.4 and above.
 */
static void dmr_get_kern_ver(int *major, int *minor)
{
	struct utsname buffer;
	long ver[2];
	int i = 0;
	char *p;

	*major = 0;
	*minor = 0;

	if (uname(&buffer) != 0)
		return;

	p = buffer.release;
	while (*p && i < 2) {
		if (isdigit(*p)) {
			ver[i] = strtol(p, &p, 10);
			i++;
		} else {
			p++;
		}
	}

	*major = ver[0];
	*minor = ver[1];
}

/*
 * Check that the device supports reset all zones operation.
 * For now, simply exclude DM devices as that operation is never
 * supported on these devices.
 */
static bool dmr_bdev_has_reset_all(struct dmr_block_dev *bdev)
{
	char path[PATH_MAX];
	struct stat st;
	int len, major, minor;

	/* Regular (cache) devices do not have reset operation */
	if (bdev->type == DMR_TYPE_REGULAR)
		return false;

	/* The kernel implements reset ALL operation from verion 5.4 */
	dmr_get_kern_ver(&major, &minor);
	if (major < 5 || (major == 5 && minor < 4))
		return false;

	/* Check if this is a DM device */
	len = snprintf(path, sizeof(path),
		       "/sys/block/%s/dm/name",
		       bdev->name);
	if (len >= PATH_MAX)
		return false;

	return stat(path, &st) != 0;
}

/*
 * Reset all zones of a device.
 */
static int dmr_reset_all_zones(struct dmr_dev *dev,
			       struct blk_zone *zone)
{
	struct dmr_block_dev *bdev;
	struct blk_zone_range range;
	__u64 zone_sector;
	unsigned int i;
	int ret;

	bdev = dmr_sector_to_bdev(dev, dmr_zone_sector(zone), &zone_sector);
	if (zone_sector != 0 || !dmr_bdev_has_reset_all(bdev))
		return 0;

	range.sector = 0;
	range.nr_sectors = bdev->capacity;

	ret = ioctl(bdev->fd, BLKRESETZONE, &range);
	if (ret != 0)
		return ret;

	for (i = 0; i < bdev->nr_zones; i++, zone++) {
		if (dmr_zone_seq_req(zone) || dmr_zone_seq_pref(zone)) {
			zone->wp = zone->start;
			zone->cond = BLK_ZONE_COND_EMPTY;
		}
	}

	return bdev->nr_zones;
}

/*
 * Reset a zone.
 */
int dmr_reset_zone(struct dmr_dev *dev, struct blk_zone *zone)
{
	struct dmr_block_dev *bdev;
	struct blk_zone_range range;
	__u64 zone_sector;

	if (!dmr_zone_seq_req(zone) && !dmr_zone_seq_pref(zone))
		return 0;

	bdev = dmr_sector_to_bdev(dev, dmr_zone_sector(zone), &zone_sector);

	/* Non empty sequential zone: reset */
	range.sector = zone_sector;
	range.nr_sectors = dmr_zone_length(zone);
	if (ioctl(bdev->fd, BLKRESETZONE, &range) < 0) {
		fprintf(stderr,
			"%s: Reset zone %u failed %d (%s)\n",
			bdev->name,
			dmr_zone_id(dev, zone),
			errno, strerror(errno));
		return -1;
	}

	zone->wp = zone->start;
	zone->cond = BLK_ZONE_COND_EMPTY;

	return 0;
}

/*
 * Reset all zones of a device.
 */
int dmr_reset_zones(struct dmr_dev *dev)
{
	struct blk_zone *zone;
	unsigned int i = 0;
	int ret;

	while (i < dev->nr_zones) {
		zone = &dev->zones[i];

		/*
		 * Try reset all zones of the current bdev. If the device does
		 * not support this operation, continue resetting the device
		 * zones one at a time.
		 */
		ret = dmr_reset_all_zones(dev, zone);
		if (ret > 0) {
			i += ret;
			continue;
		}

		if (dmr_reset_zone(dev, zone) < 0)
			return -1;

		i++;
	}

	return 0;
}

/*
 * Determine location and amount of metadata blocks.
 *
 * @nr_chunks_override, when non-zero, forces the number of chunks instead of
 * using the maximum that fits on the device. This is used by --reserve at
 * format time and by --recover-from-smr to rebuild the layout from a saved
 * checkpoint. The layout is always derived from nr_chunks in the fixed order
 * nr_chunks -> nr_map_blocks -> nr_bitmap_blocks -> nr_meta_blocks ->
 * nr_meta_zones -> total_nr_meta_zones.
 */
int dmr_locate_metadata(struct dmr_dev *dev, unsigned int nr_chunks_override)
{
	struct blk_zone *zone;
	unsigned int i = 0;
	unsigned int nr_meta_blocks, nr_map_blocks;
	unsigned int nr_chunks, nr_meta_zones;
	unsigned int nr_bitmap_zones;
	unsigned int nr_data_zones;

	if (dev->flags & DMR_VERBOSE)
		printf("Locating metadata...\n");

	dev->nr_usable_zones = 0;
	dev->max_nr_meta_zones = 0;
	dev->last_meta_zone = 0;
	dev->nr_cache_zones = 0;

	/* Count usable zones */
	for (i = 0; i < dev->nr_zones; i++) {

		zone = &dev->zones[i];

		if (dmr_zone_is_cache(dev, zone)) {
			if (dev->sb_zone == NULL) {
				dev->sb_zone = zone;
				dev->last_meta_zone = i;
				dev->max_nr_meta_zones = 1;
			} else if (dev->last_meta_zone == (i - 1)) {
				dev->last_meta_zone = i;
				dev->max_nr_meta_zones++;
			}
			dev->nr_cache_zones++;
			dev->nr_usable_zones++;
			continue;
		}

		/*
		 * dmr_zone_is_usable() is the single source of truth for
		 * what counts as usable (must stay in sync with the
		 * kernel's rtier_init_zone()): only read-only, offline and
		 * zoned-device runt zones fail it. The messages below just
		 * classify the reason. A regular-device (SSD) runt still
		 * counts as usable - the kernel's rtier_emulate_zones()
		 * increments nr_useable_zones before marking the zone
		 * OFFLINE - so it passes the check above.
		 */
		if (!dmr_zone_is_usable(dev, zone)) {
			if (dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY)
				printf("  Ignoring read-only zone %u\n",
				       dmr_zone_id(dev, zone));
			else if (dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE)
				printf("  Ignoring offline zone %u\n",
				       dmr_zone_id(dev, zone));
			else
				printf("  Ignoring runt zone %u\n",
				       dmr_zone_id(dev, zone));
			continue;
		}
		dev->nr_usable_zones++;
	}

	/*
	 * Cache zones are mandatory: at least 3
	 * (two for metadata and one for bufferring random writes).
	 */
	if (dev->nr_cache_zones < 3) {
		fprintf(stderr,
			"%s: Not enough cache zones found\n",
			dev->label);
		return -1;
	}

	/*
	 * It does not make sense to have more reserved
	 * sequential zones than cache zones.
	 */
	if (dev->nr_reserved_seq > dev->nr_cache_zones)
		dev->nr_reserved_seq = dev->nr_cache_zones - 1;
	if (dev->nr_reserved_seq >= dev->nr_usable_zones) {
		fprintf(stderr,
			"%s: Not enough usable zones found\n",
			dev->label);
		return -1;
	}

	dev->sb_block = dmr_sect2blk(dmr_zone_sector(dev->sb_zone));

	/*
	 * To facilitate addressing of the bitmap blocks, create
	 * one bitmap per zone, including meta zones and unusable
	 * read-only and offline zones.
	 */
	dev->zone_nr_bitmap_blocks =
		dev->zone_nr_blocks >> (DMR_BLOCK_SHIFT + 3);
	if (!dev->zone_nr_bitmap_blocks)
		dev->zone_nr_bitmap_blocks = 1;
	dev->nr_bitmap_blocks = dev->nr_zones * dev->zone_nr_bitmap_blocks;
	nr_bitmap_zones = (dev->nr_bitmap_blocks + dev->zone_nr_blocks - 1)
		/ dev->zone_nr_blocks;

	if ((nr_bitmap_zones + dev->nr_reserved_seq) > dev->nr_usable_zones) {
		fprintf(stderr,
			"%s: Not enough zones\n",
			dev->label);
		return -1;
	}

	if (nr_chunks_override) {
		/* nr_chunks is given: derive the layout directly. */
		nr_chunks = nr_chunks_override;
	} else {
		/*
		 * Not counting the mapping table, the maximum number of
		 * chunks is the number of usable zones minus the bitmap
		 * zones and the number of reserved zones.
		 */
		nr_chunks = dev->nr_usable_zones -
			(nr_bitmap_zones + dev->nr_reserved_seq);

		/* Get a first estimate of the mapping table size. */
		nr_map_blocks = DIV_ROUND_UP(nr_chunks, DMR_MAP_ENTRIES);

		/*
		 * And then a first estimate of the number of metadata
		 * zones (we need 2 sets of metadata, each holding the
		 * super block, the map, the shadow table and the
		 * bitmaps).
		 */
		nr_meta_blocks = 1 + nr_map_blocks +
			DIV_ROUND_UP(nr_chunks, DMR_SHADOW_ENTRIES) +
			dev->nr_bitmap_blocks;
		nr_meta_zones = ((nr_meta_blocks + dev->zone_nr_blocks - 1)
				 / dev->zone_nr_blocks);
		dev->total_nr_meta_zones = nr_meta_zones << 1;

		if (dev->total_nr_meta_zones > dev->nr_cache_zones) {
			fprintf(stderr,
				"%s: Insufficient number of cache zones "
				"(need %u, have %u)\n",
				dev->label,
				dev->total_nr_meta_zones,
				dev->nr_cache_zones);
			return -1;
		}

		/*
		 * Fix the number of chunks so that everything fits on the
		 * drive.
		 */
		nr_chunks = dev->nr_usable_zones -
			(dev->total_nr_meta_zones + dev->nr_reserved_seq);
	}

	/* Derive the full layout from nr_chunks. */
	dev->nr_chunks = nr_chunks;
	if (!dev->nr_chunks) {
		/*
		 * No room for even one data chunk (e.g. a zoned device with a
		 * single full zone plus a runt, or a regular device too small to
		 * hold the metadata). Refuse cleanly instead of writing an
		 * empty mapping table.
		 */
		fprintf(stderr,
			"%s: Not enough zones for a data chunk\n",
			dev->label);
		return -1;
	}
	dev->nr_map_blocks = DIV_ROUND_UP(dev->nr_chunks, DMR_MAP_ENTRIES);
	dev->nr_shadow_blocks = DIV_ROUND_UP(dev->nr_chunks,
					     DMR_SHADOW_ENTRIES);
	dev->map_block = dev->sb_block + 1;
	dev->shadow_block = dev->map_block + dev->nr_map_blocks;
	dev->bitmap_block = dev->shadow_block + dev->nr_shadow_blocks;

	dev->nr_meta_blocks = 1 + dev->nr_map_blocks +
		dev->nr_shadow_blocks + dev->nr_bitmap_blocks;
	dev->nr_meta_zones = ((dev->nr_meta_blocks + dev->zone_nr_blocks - 1)
			 / dev->zone_nr_blocks);
	dev->total_nr_meta_zones = dev->nr_meta_zones << 1;

	if (dev->total_nr_meta_zones > dev->nr_cache_zones) {
		fprintf(stderr,
			"%s: Insufficient number of cache zones "
			"(need %u, have %u)\n",
			dev->label,
			dev->total_nr_meta_zones,
			dev->nr_cache_zones);
		return -1;
	}

	/*
	 * The bio write path allocates only cache zones on the regular
	 * device (the RND fallback on the zoned device is being removed
	 * with the degraded layout). Without at least one usable cache
	 * zone, the very first write would wait for a free cache zone
	 * forever. Refuse such layouts here, mirroring the kernel's
	 * accounting exactly: the usable cache count excludes the two
	 * metadata sets and the regular-device runt (it is marked
	 * OFFLINE).
	 */
	{
		unsigned int nr_cache_data;

		nr_cache_data = dev->nr_cache_zones -
			dev->total_nr_meta_zones;
		if (dev->bdev[0].runt_sectors && nr_cache_data)
			nr_cache_data--;

		if (!nr_cache_data) {
			fprintf(stderr,
				"%s: No random data zones available: the "
				"cache is fully consumed by metadata\n",
				dev->label);
			return -1;
		}
	}

	if (nr_chunks_override) {
		/*
		 * A forced nr_chunks must still fit in the available data
		 * zones, otherwise the mapping table would overrun the zone.
		 * Compare before subtracting: when the metadata and reserved
		 * zones exceed nr_usable_zones the unsigned subtraction below
		 * would wrap around and silently pass the check.
		 */
		if ((dev->total_nr_meta_zones + dev->nr_reserved_seq) >
		    dev->nr_usable_zones) {
			fprintf(stderr,
				"%s: Not enough zones\n",
				dev->label);
			return -1;
		}
		nr_data_zones = dev->nr_usable_zones -
			(dev->total_nr_meta_zones + dev->nr_reserved_seq);
		if (nr_chunks > nr_data_zones) {
			fprintf(stderr,
				"%s: Not enough zones for %u chunks "
				"(max %u)\n",
				dev->label, nr_chunks, nr_data_zones);
			return -1;
		}
	}

	return 0;
}

/*
 * Recovery checkpoint helpers.
 *
 * The checkpoint is stored in the tertiary metadata zone of the secondary
 * (zoned) device, using device-local 4KB blocks (see dmr_ckpt_slot_sb() in
 * dmr.h). Through the full two-device model the tool addresses it with the
 * global block number (smr->block_offset + local block).
 */

static struct dmr_block_dev *dmr_smr_bdev(struct dmr_dev *dev)
{
	return &dev->bdev[dev->nr_bdev - 1];
}

static __u64 dmr_ckpt_block(struct dmr_dev *dev, __u64 local)
{
	return dmr_smr_bdev(dev)->block_offset + local;
}

/*
 * Write one checkpoint slot (v2 layout): the map mirror and the shadow
 * mirror blocks first, then the per-block CRC array, then a device
 * flush, then the checkpoint super block last. This ordering is what
 * makes a torn write detectable: if we crash before the SB write, the
 * old SB (old generation) no longer matches the new mirrors and CRC
 * array, so the slot is rejected and the other slot is used.
 */
int dmr_write_ckpt_slot(struct dmr_dev *dev, __u8 *map_buf,
			__u8 *shadow_buf, __u64 gen, unsigned int slot)
{
	struct dmr_block_dev *smr = dmr_smr_bdev(dev);
	struct dm_rtier_ckpt_super *ckpt;
	unsigned int nr_map_blocks = dev->nr_map_blocks;
	unsigned int nr_shadow_blocks = dev->nr_shadow_blocks;
	unsigned int nr_crc_blocks;
	__u32 crc;
	__u8 *crc_buf = NULL, *sb_buf;
	__u64 local;
	unsigned int i;
	int ret = -1;

	/*
	 * The only bound on the mirror size is the tertiary zone capacity:
	 * an out-of-range combination would overflow the zone (and the
	 * per-block CRC array it contains). Refuse rather than corrupt
	 * the tertiary zone.
	 */
	if (!dmr_ckpt_map_blocks_valid(nr_map_blocks, nr_shadow_blocks,
				       dev->zone_nr_blocks)) {
		fprintf(stderr, "Invalid checkpoint mapping table size %u\n",
			nr_map_blocks);
		return -1;
	}

	nr_crc_blocks = dmr_ckpt_nr_crc_blocks(nr_map_blocks,
					       nr_shadow_blocks);

	sb_buf = malloc(DMR_BLOCK_SIZE);
	if (!sb_buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	memset(sb_buf, 0, DMR_BLOCK_SIZE);

	crc_buf = malloc((size_t)nr_crc_blocks * DMR_BLOCK_SIZE);
	if (!crc_buf) {
		fprintf(stderr, "Not enough memory\n");
		free(sb_buf);
		return -1;
	}

	/* Write the map mirror. */
	for (i = 0; i < nr_map_blocks; i++) {
		local = dmr_ckpt_slot_map(nr_map_blocks, nr_shadow_blocks,
					  slot, i);
		ret = dmr_write_block(dev, dmr_ckpt_block(dev, local),
				      map_buf + (i << DMR_BLOCK_SHIFT));
		if (ret != 0)
			goto out;
	}

	/* Write the shadow table mirror. */
	for (i = 0; i < nr_shadow_blocks; i++) {
		local = dmr_ckpt_slot_shadow(nr_map_blocks, nr_shadow_blocks,
					     slot, i);
		ret = dmr_write_block(dev, dmr_ckpt_block(dev, local),
				      shadow_buf + (i << DMR_BLOCK_SHIFT));
		if (ret != 0)
			goto out;
	}

	/* Per-block CRC array, seed 0: one u32 per mirrored block. The
	 * entries are written little-endian (the readers and the kernel
	 * checkpoint writer all treat the array as __le32). */
	memset(crc_buf, 0, (size_t)nr_crc_blocks * DMR_BLOCK_SIZE);
	for (i = 0; i < nr_map_blocks; i++) {
		crc = dmr_crc32(0, map_buf + (i << DMR_BLOCK_SHIFT),
				DMR_BLOCK_SIZE);
		((__le32 *)crc_buf)[i] = __cpu_to_le32(crc);
	}
	for (i = 0; i < nr_shadow_blocks; i++) {
		crc = dmr_crc32(0, shadow_buf + (i << DMR_BLOCK_SHIFT),
				DMR_BLOCK_SIZE);
		((__le32 *)crc_buf)[nr_map_blocks + i] = __cpu_to_le32(crc);
	}
	for (i = 0; i < nr_crc_blocks; i++) {
		local = dmr_ckpt_slot_crc(nr_map_blocks, nr_shadow_blocks,
					  slot, i);
		ret = dmr_write_block(dev, dmr_ckpt_block(dev, local),
				      crc_buf + (i << DMR_BLOCK_SHIFT));
		if (ret != 0)
			goto out;
	}

	/* Flush the mirrors before committing the checkpoint SB. */
	if (fsync(smr->fd) != 0) {
		fprintf(stderr, "%s: fsync failed %d (%s)\n", smr->name,
			errno, strerror(errno));
		ret = -1;
		goto out;
	}

	/* Fill and commit the checkpoint SB last. */
	ckpt = (struct dm_rtier_ckpt_super *)sb_buf;
	ckpt->magic = __cpu_to_le32(DMR_CKPT_MAGIC);
	ckpt->version = __cpu_to_le32(DMR_CKPT_VER);
	ckpt->gen = __cpu_to_le64(gen);
	ckpt->nr_chunks = __cpu_to_le32(dev->nr_chunks);
	ckpt->nr_map_blocks = __cpu_to_le32(nr_map_blocks);
	ckpt->nr_shadow_blocks = __cpu_to_le32(nr_shadow_blocks);
	ckpt->nr_bitmap_blocks = __cpu_to_le32(dev->nr_bitmap_blocks);
	ckpt->nr_reserved_seq = __cpu_to_le32(dev->nr_reserved_seq);
	ckpt->nr_meta_blocks = __cpu_to_le32(dev->nr_meta_blocks);
	ckpt->nr_cache_zones = __cpu_to_le32(dev->nr_cache_zones);
	ckpt->zone_nr_blocks = __cpu_to_le32(dev->zone_nr_blocks);
	ckpt->nr_zoned_zones = __cpu_to_le32(smr->nr_zones);
	memcpy(ckpt->rtier_uuid, dev->uuid, DMR_UUID_LEN);
	memcpy(ckpt->label, dev->label, DMR_LABEL_LEN);
	ckpt->timestamp = __cpu_to_le64((__u64)time(NULL));

	ckpt->crc = 0;
	ckpt->crc = __cpu_to_le32(dmr_crc32(gen, sb_buf, DMR_BLOCK_SIZE));
	local = dmr_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot);
	ret = dmr_write_block(dev, dmr_ckpt_block(dev, local), sb_buf);
	/* A completed write may still be in the device's volatile cache.
	 * Do not let the caller replace the other slot until this SB is durable. */
	if (ret == 0 && fsync(smr->fd) != 0) {
		fprintf(stderr, "%s: checkpoint superblock fsync failed: %s\n",
			smr->name, strerror(errno));
		ret = -1;
	}

out:
	free(crc_buf);
	free(sb_buf);
	return ret;
}

/*
 * Read and validate one checkpoint slot. On success the slot's super block is
 * copied to @ckpt, the map mirror (nr_map_blocks blocks) to @map_buf and the
 * shadow mirror (nr_shadow_blocks blocks) to @shadow_buf.
 */
static int dmr_read_ckpt_slot(struct dmr_dev *dev, unsigned int slot,
			      struct dm_rtier_ckpt_super *ckpt,
			      __u8 *map_buf, __u8 *shadow_buf,
			      unsigned int nr_map_blocks,
			      unsigned int nr_shadow_blocks)
{
	struct dm_rtier_ckpt_super *sb;
	unsigned int nr_crc_blocks;
	__u32 *crc_buf = NULL;
	__u32 stored_crc, calc_crc;
	__u64 gen;
	__u8 *sb_buf;
	__u64 local;
	unsigned int i;
	int ret = -ENODATA;

	sb_buf = malloc(DMR_BLOCK_SIZE);
	if (!sb_buf) {
		fprintf(stderr, "Not enough memory\n");
		return -ENOMEM;
	}
	nr_crc_blocks = dmr_ckpt_nr_crc_blocks(nr_map_blocks,
					       nr_shadow_blocks);
	crc_buf = malloc((size_t)nr_crc_blocks * DMR_BLOCK_SIZE);
	if (!crc_buf) {
		fprintf(stderr, "Not enough memory\n");
		free(sb_buf);
		return -ENOMEM;
	}

	local = dmr_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot);
	if (dmr_read_block(dev, dmr_ckpt_block(dev, local), sb_buf) != 0) {
		ret = -EIO;
		goto out;
	}

	sb = (struct dm_rtier_ckpt_super *)sb_buf;

	if (__le32_to_cpu(sb->magic) != DMR_CKPT_MAGIC)
		goto out;
	if (__le32_to_cpu(sb->version) != DMR_CKPT_VER)
		goto out;

	gen = __le64_to_cpu(sb->gen);
	stored_crc = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	calc_crc = dmr_crc32(gen, sb_buf, DMR_BLOCK_SIZE);
	if (calc_crc != stored_crc)
		goto out;

	/*
	 * A slot at the expected offset is not a usable recovery copy if
	 * the UUID or capacity geometry does not match the validated pair.
	 * Do not preserve such a slot instead of the one we can recover from.
	 */
	if (__le32_to_cpu(sb->nr_map_blocks) != nr_map_blocks ||
	    __le32_to_cpu(sb->nr_shadow_blocks) != nr_shadow_blocks ||
	    __le32_to_cpu(sb->zone_nr_blocks) != dev->zone_nr_blocks ||
	    __le32_to_cpu(sb->nr_zoned_zones) != dmr_smr_bdev(dev)->nr_zones ||
	    memcmp(sb->rtier_uuid, dev->uuid, DMR_UUID_LEN) != 0)
		goto out;

	/* Read the CRC array. */
	for (i = 0; i < nr_crc_blocks; i++) {
		local = dmr_ckpt_slot_crc(nr_map_blocks, nr_shadow_blocks,
					  slot, i);
		if (dmr_read_block(dev, dmr_ckpt_block(dev, local),
				   (__u8 *)crc_buf +
				   (i << DMR_BLOCK_SHIFT)) != 0) {
			ret = -EIO;
			goto out;
		}
	}

	/* Read the map mirror and check each block against its CRC. */
	for (i = 0; i < nr_map_blocks; i++) {
		local = dmr_ckpt_slot_map(nr_map_blocks, nr_shadow_blocks,
					  slot, i);
		if (dmr_read_block(dev, dmr_ckpt_block(dev, local),
				   map_buf + (i << DMR_BLOCK_SHIFT)) != 0) {
			ret = -EIO;
			goto out;
		}
		if (dmr_crc32(0, map_buf + (i << DMR_BLOCK_SHIFT),
			      DMR_BLOCK_SIZE) != __le32_to_cpu(crc_buf[i]))
			goto out;
	}

	/* Read the shadow mirror and check each block against its CRC. */
	for (i = 0; i < nr_shadow_blocks; i++) {
		local = dmr_ckpt_slot_shadow(nr_map_blocks, nr_shadow_blocks,
					     slot, i);
		if (dmr_read_block(dev, dmr_ckpt_block(dev, local),
				   shadow_buf + (i << DMR_BLOCK_SHIFT)) != 0) {
			ret = -EIO;
			goto out;
		}
		if (dmr_crc32(0, shadow_buf + (i << DMR_BLOCK_SHIFT),
			      DMR_BLOCK_SIZE) !=
		    __le32_to_cpu(crc_buf[nr_map_blocks + i]))
			goto out;
	}

	*ckpt = *sb;
	ckpt->crc = __cpu_to_le32(stored_crc);
	ret = 0;
out:
	free(crc_buf);
	free(sb_buf);
	return ret;
}

/*
 * Read both checkpoint slots and return the valid one with the highest
 * generation number, returning its slot index. Return -ENODATA only
 * when both slots were read and found invalid; abort on an I/O error
 * rather than assume the unreadable slot is safe to overwrite.
 * @map_buf must hold nr_map_blocks blocks and @shadow_buf nr_shadow_blocks.
 */
int dmr_read_ckpt(struct dmr_dev *dev, struct dm_rtier_ckpt_super *ckpt,
		  __u8 *map_buf, __u8 *shadow_buf)
{
	struct dm_rtier_ckpt_super ckpt_slot[2];
	__u8 *map_slot[2] = { NULL, NULL };
	__u8 *shadow_slot[2] = { NULL, NULL };
	unsigned int nr_map_blocks = dev->nr_map_blocks;
	unsigned int nr_shadow_blocks = dev->nr_shadow_blocks;
	int valid[2] = { 0, 0 };
	int chosen = -1;
	int i, ret;

	if (!dmr_ckpt_map_blocks_valid(nr_map_blocks, nr_shadow_blocks,
				       dev->zone_nr_blocks)) {
		fprintf(stderr, "Invalid checkpoint mapping table size %u\n",
			nr_map_blocks);
		return -EINVAL;
	}

	for (i = 0; i < 2; i++) {
		map_slot[i] = malloc(nr_map_blocks * DMR_BLOCK_SIZE);
		shadow_slot[i] = malloc(nr_shadow_blocks * DMR_BLOCK_SIZE);
		if (!map_slot[i] || !shadow_slot[i]) {
			fprintf(stderr, "Not enough memory\n");
			ret = -ENOMEM;
			goto out;
		}
		ret = dmr_read_ckpt_slot(dev, i, &ckpt_slot[i], map_slot[i],
					shadow_slot[i], nr_map_blocks,
					nr_shadow_blocks);
		if (ret == 0)
			valid[i] = 1;
		else if (ret != -ENODATA)
			goto out;
	}

	if (valid[0] && valid[1])
		chosen = (__le64_to_cpu(ckpt_slot[0].gen) >=
			  __le64_to_cpu(ckpt_slot[1].gen)) ? 0 : 1;
	else if (valid[0])
		chosen = 0;
	else if (valid[1])
		chosen = 1;

	if (chosen < 0) {
		ret = -ENODATA;
		goto out;
	}

	*ckpt = ckpt_slot[chosen];
	memcpy(map_buf, map_slot[chosen], nr_map_blocks * DMR_BLOCK_SIZE);
	memcpy(shadow_buf, shadow_slot[chosen],
	       nr_shadow_blocks * DMR_BLOCK_SIZE);
	ret = chosen;
out:
	for (i = 0; i < 2; i++) {
		free(map_slot[i]);
		free(shadow_slot[i]);
	}
	return ret;
}

/*
 * Get a block device serial number.
 */
static char *dmr_get_bdev_serial(struct dmr_block_dev *bdev)
{
	static struct udev *udev;
	struct udev_device *dev;
	const char *data;

        if (!udev)
                udev = udev_new();
        if (!udev)
		return NULL;

	dev = udev_device_new_from_subsystem_sysname(udev, "block", bdev->name);
        if (!dev)
		return NULL;

	data = udev_device_get_property_value(dev, "ID_SERIAL_SHORT");
	if (!data)
		data = udev_device_get_property_value(dev, "ID_SERIAL");
	if (!data)
		data = udev_device_get_property_value(dev, "ID_SCSI_SERIAL");
	if (!data)
		data = udev_device_get_property_value(dev, "SCSI_IDENT_SERIAL");
	if (!data)
		return NULL;

	return strdup(data);
}

/*
 * Generate a unique label from the metadata block device serial number.
 * Fallback to using the device name if the serial cannot be obtained.
 */
void dmr_get_label(struct dmr_dev *dev, char *label, bool check)
{
	struct dmr_block_dev *bdev = &dev->bdev[0];
	char path[128];
	struct stat st;

	/*
	 * If the user did not specify a label, generate one from a random
	 * UUID (meta ver 1) or from the dm-rtier UUID (meta ver 2).
	 * Test the first byte instead of strlen(): every in-tree caller
	 * passes a DMR_LABEL_LEN buffer that is NUL-terminated by
	 * construction, and a bounded test keeps this helper safe even
	 * if a future caller hands it a label copied from an untrusted
	 * (possibly NUL-less) on-disk field.
	 */
	if (!label[0]) {
		bdev->serial = dmr_get_bdev_serial(bdev);
		if (bdev->serial)
			snprintf(label, DMR_LABEL_LEN - 1,
				 "dmr-%s", bdev->serial);
		else
			snprintf(label, DMR_LABEL_LEN - 1,
				 "dmr-%s", bdev->name);
	}

	if (check) {
		/*
		 * In the unlikely event that the label is used already,
		 * fallback to using the first device name.
		 */
		snprintf(path, sizeof(path), "/dev/mapper/%s", label);
		if (!lstat(path, &st)) {
			fprintf(stderr,
				"WARNING %s: label %s is already used, "
				"relabelling to dmr-%s\n",
				dev->bdev[0].name, label,
				dev->bdev[0].name);
			snprintf(label, DMR_LABEL_LEN - 1,
				 "dmr-%s", dev->bdev[0].name);
		}
	}
}
