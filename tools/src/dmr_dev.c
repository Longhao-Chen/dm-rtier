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
#include <libgen.h>
#include <assert.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <mntent.h>
#include <dirent.h>
#include <asm/byteorder.h>

#include <blkid/blkid.h>

/*
 * Get the block device from a block number.
 */
struct dmr_block_dev *dmr_block_to_bdev(struct dmr_dev *dev,
					__u64 block, __u64 *ret_block)
{
	struct dmr_block_dev *best = NULL;
	__u64 best_offset = 0;
	int i;

	/*
	 * The device array is ordered regular-first, but with the zoned device
	 * placed first in the global address space its block_offset (0) is
	 * smaller than the regular device's. Select the device with the largest
	 * block_offset that is <= block, rather than the first hit in array
	 * order, so that both layouts resolve correctly.
	 */
	for (i = 0; i < dev->nr_bdev; i++) {
		if (block >= dev->bdev[i].block_offset &&
		    (!best || dev->bdev[i].block_offset > best_offset)) {
			best = &dev->bdev[i];
			best_offset = dev->bdev[i].block_offset;
		}
	}

	if (ret_block)
		*ret_block = best ? block - best_offset : (__u64)-1;

	return best;
}

/*
 * Get the block device from a sector number.
 */
struct dmr_block_dev *dmr_sector_to_bdev(struct dmr_dev *dev,
					 __u64 sector, __u64 *ret_sector)
{
	struct dmr_block_dev *best = NULL;
	__u64 best_offset = 0;
	__u64 sector_offset;
	int i;

	for (i = 0; i < dev->nr_bdev; i++) {
		sector_offset = dmr_blk2sect(dev->bdev[i].block_offset);
		if (sector >= sector_offset &&
		    (!best || sector_offset > best_offset)) {
			best = &dev->bdev[i];
			best_offset = sector_offset;
		}
	}

	if (ret_sector)
		*ret_sector = best ? sector - best_offset : (__u64)-1;

	return best;
}

unsigned int dmr_block_zone_id(struct dmr_dev *dev, __u64 block)
{
	return block / dev->zone_nr_blocks;
}

/*
 * Test if the device is mounted.
 */
static int dmr_bdev_mounted(struct dmr_block_dev *bdev)
{
	struct mntent *mnt = NULL;
	FILE *file = NULL;

	file = setmntent("/proc/mounts", "r");
	if (file == NULL)
		return 0;

	while ((mnt = getmntent(file)) != NULL) {
		if (strcmp(bdev->path, mnt->mnt_fsname) == 0)
			break;
	}
	endmntent(file);

	return mnt ? 1 : 0;
}

/*
 * Test if the device is already used as a target backend.
 */
static int dmr_bdev_busy(struct dmr_block_dev *bdev, char *holder)
{
	char path[128];
	struct dirent **namelist;
	int n, ret = 0;

	snprintf(path, sizeof(path),
		 "/sys/class/block/%s/holders",
		 bdev->name);

	n = scandir(path, &namelist, NULL, alphasort);
	if (n < 0) {
		fprintf(stderr, "scandir %s failed\n", path);
		return -1;
	}

	while (n--) {
		if (strcmp(namelist[n]->d_name, "..") != 0 &&
		    strcmp(namelist[n]->d_name, ".") != 0) {
			if (holder)
				strncpy(holder, namelist[n]->d_name, PATH_MAX);
			ret = 1;
		}
		free(namelist[n]);
	}
	free(namelist);

	return ret;
}

/*
 * Check if a device is a partition.
 */
static int dmr_bdev_is_partition(struct dmr_block_dev *bdev)
{
	char str[PATH_MAX] = {};
	FILE *file;
	int len;

	len = snprintf(str, sizeof(str),
		       "/sys/class/block/%s/partition",
		       bdev->name);
	if (len >= PATH_MAX) {
		fprintf(stderr, "name %s failed: %s\n", str,
			strerror(ENAMETOOLONG));
		return -1;
	}

	file = fopen(str, "r");
	if (!file) {
		if (errno != ENOENT)
			return -1;
		return 0;
	}

	fclose(file);

	return 1;
}

/*
 * Get a zoned block device model (host-aware or howt-managed).
 */
static int dmr_get_bdev_model(struct dmr_block_dev *bdev)
{
	char str[PATH_MAX] = {};
	FILE *file;
	int res;
	int len;

	/* Cache devices could be partitions. Check that */
	res = dmr_bdev_is_partition(bdev);
	if (res < 0)
		return res;

	if (res) {
		/* This is a partition: only regular devices can have one */
		bdev->type = DMR_TYPE_REGULAR;
		return 0;
	}

	/* Check that this is a zoned block device */
	len = snprintf(str, sizeof(str),
		       "/sys/block/%s/queue/zoned",
		       bdev->name);

	/* Indicates truncation */
	if (len >= PATH_MAX) {
		fprintf(stderr, "name %s failed: %s\n", str,
			strerror(ENAMETOOLONG));
		return -1;
	}

	file = fopen(str, "r");
	if (!file) {
		fprintf(stderr, "Open %s failed\n", str);
		return -1;
	}
	memset(str, 0, sizeof(str));
	res = fscanf(file, "%s", str);
	fclose(file);

	if (res != 1) {
		fprintf(stderr, "Invalid file %s format\n", str);
		return -1;
	}

	if (strcmp(str, "host-aware") == 0)
		bdev->type = DMR_TYPE_ZONED_HA;
	else if (strcmp(str, "host-managed") == 0)
		bdev->type = DMR_TYPE_ZONED_HM;
	else
		bdev->type = DMR_TYPE_REGULAR;

	return 0;
}

/*
 * Get device capacity and zone size.
 */
static int dmr_get_bdev_capacity(struct dmr_block_dev *bdev)
{
	char str[128];
	FILE *file;
	int res;

	/* Get capacity */
	if (ioctl(bdev->fd, BLKGETSIZE64, &bdev->capacity) < 0) {
		fprintf(stderr,
			"%s: Get capacity failed %d (%s)\n",
			bdev->path, errno, strerror(errno));
		return -1;
	}
	bdev->capacity >>= 9;

	if (bdev->type == DMR_TYPE_REGULAR)
		return 0;

	/* Get zone size */
	snprintf(str, sizeof(str),
		 "/sys/block/%s/queue/chunk_sectors",
		 bdev->name);
	file = fopen(str, "r");
	if (!file) {
		fprintf(stderr, "Open %s failed\n", str);
		return -1;
	}

	memset(str, 0, sizeof(str));
	res = fscanf(file, "%s", str);
	fclose(file);

	if (res != 1) {
		fprintf(stderr, "Invalid file %s format\n", str);
		return -1;
	}

	bdev->zone_nr_sectors = atol(str);
	if (!bdev->zone_nr_sectors ||
	    (bdev->zone_nr_sectors & DMR_BLOCK_SECTORS_MASK)) {
		fprintf(stderr,
			"%s: Invalid zone size\n",
			bdev->path);
		return -1;
	}
	bdev->zone_nr_blocks = dmr_sect2blk(bdev->zone_nr_sectors);

	/* Record a runt (shorter last) zone, if any. */
	bdev->runt_sectors = bdev->capacity % bdev->zone_nr_sectors;

	/*
	 * A runt zone is supported: it occupies a global zone id and a bitmap
	 * slot but is never usable nor allocatable, matching the kernel (which
	 * marks it OFFLINE). The global address space is quantized to
	 * nr_zones × zone_nr_sectors, so the runt leaves a gap between the SMR
	 * end and the SSD offset that no zone ever falls into.
	 */
	if (bdev->capacity < bdev->zone_nr_sectors) {
		fprintf(stderr,
			"%s: capacity %llu sectors is smaller than the zone "
			"size %zu sectors: no room for a complete zone\n",
			bdev->path,
			(unsigned long long)bdev->capacity,
			bdev->zone_nr_sectors);
		return -1;
	}

	/* Get number of zones (the runt zone counts). */
	bdev->nr_zones = DIV_ROUND_UP(bdev->capacity, bdev->zone_nr_sectors);
	if (!bdev->nr_zones) {
		fprintf(stderr, "%s: invalid number of zones\n", bdev->path);
		return -1;
	}
	if (bdev->nr_zones > DMR_MAX_ZONES) {
		fprintf(stderr,
			"%s: %u zones exceeds the supported maximum (%u): the "
			"zone size is too small for this device\n",
			bdev->path, bdev->nr_zones, DMR_MAX_ZONES);
		return -1;
	}

	return 0;
}

/* Defined below (direct-IO bounce buffer). */
static __u8 *dmr_malloc_buf(size_t size);

/*
 * Fill in a regular (non-zoned) device's zone geometry from an explicit
 * zone size. Devices with a hardware zone size get this from
 * dmr_get_bdev_capacity(); a non-zoned secondary device has no
 * chunk_sectors to read, so its zone size comes from the metadata (or from
 * --zone-size) and has to be injected here. Mirrors the kernel's
 * rtier_fixup_devices() arithmetic exactly, including counting the runt
 * (DIV_ROUND_UP) and rejecting a device smaller than one zone.
 */
int dmr_set_bdev_zone_size(struct dmr_block_dev *bdev, size_t zone_nr_sectors)
{
	/*
	 * The geometry derives a shift/mask from this value, so it must be a
	 * nonzero power of two (in sectors: a power-of-two block count makes
	 * it a power of two here too). Mirrors rtier_fixup_devices().
	 */
	if (!zone_nr_sectors ||
	    (zone_nr_sectors & DMR_BLOCK_SECTORS_MASK) ||
	    (zone_nr_sectors & (zone_nr_sectors - 1))) {
		fprintf(stderr, "%s: Invalid zone size %zu sectors "
			"(a power of two is required)\n",
			bdev->path, zone_nr_sectors);
		return -1;
	}

	if (bdev->capacity < zone_nr_sectors) {
		fprintf(stderr,
			"%s: capacity %llu sectors is smaller than the zone "
			"size %zu sectors: no room for a complete zone\n",
			bdev->path,
			(unsigned long long)bdev->capacity,
			zone_nr_sectors);
		return -1;
	}

	bdev->zone_nr_sectors = zone_nr_sectors;
	bdev->zone_nr_blocks = dmr_sect2blk(zone_nr_sectors);
	bdev->runt_sectors = bdev->capacity % zone_nr_sectors;
	bdev->nr_zones = DIV_ROUND_UP(bdev->capacity, zone_nr_sectors);
	if (!bdev->nr_zones) {
		fprintf(stderr, "%s: invalid number of zones\n", bdev->path);
		return -1;
	}
	/*
	 * A tiny --zone-size (or a crafted super block) would otherwise ask
	 * for an unbounded zone descriptor array. The kernel enforces the
	 * same bound (RTIER_MAX_ZONES) when it derives this count.
	 */
	if (bdev->nr_zones > DMR_MAX_ZONES) {
		fprintf(stderr,
			"%s: %u zones exceeds the supported maximum (%u): the "
			"zone size is too small for this device\n",
			bdev->path, bdev->nr_zones, DMR_MAX_ZONES);
		return -1;
	}

	return 0;
}

/*
 * Probe a device's local block 0 for a dm-rtier super block.
 *
 * The super block address is a function of the zone size, so on a device
 * with no hardware zone size (a non-zoned secondary device) the geometry
 * cannot be computed before the zone size is known. Both copies of interest
 * live at local block 0 of their own device (the primary on the first
 * device, the tertiary on the secondary one), so one 4KB read settles it
 * with no geometry at all. Mirrors the kernel's rtier_probe_secondary_sb().
 */
int dmr_probe_sb(struct dmr_block_dev *bdev, struct dmr_sb_probe *out)
{
	/*
	 * Every device but the metadata one is opened O_DIRECT, so the read
	 * buffer must be page aligned: a stack buffer would fail the read
	 * with EINVAL and silently send every caller down its fallback
	 * path (the same bug class the --status -w geometry seed had).
	 */
	__u8 *buf = dmr_malloc_buf(DMR_BLOCK_SIZE);
	struct dm_rtier_super *sb;
	__u64 gen, sb_block;
	__u32 crc, stored_crc;
	int ret = -1;

	memset(out, 0, sizeof(*out));

	if (!buf || bdev->fd < 0)
		goto out;
	sb = (struct dm_rtier_super *)buf;

	if (pread(bdev->fd, buf, DMR_BLOCK_SIZE, 0) != DMR_BLOCK_SIZE)
		goto out;

	if (__le32_to_cpu(sb->magic) != DMR_MAGIC)
		goto out;

	gen = __le64_to_cpu(sb->gen);
	stored_crc = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	crc = dmr_crc32(gen, sb, DMR_BLOCK_SIZE);
	sb->crc = __cpu_to_le32(stored_crc);
	if (crc != stored_crc)
		goto out;

	sb_block = __le64_to_cpu(sb->sb_block);
	out->sb_block = sb_block;
	out->is_tertiary = (sb_block == 0);
	out->zone_nr_blocks = __le32_to_cpu(sb->zone_nr_blocks);

	/*
	 * Mirror the kernel's rtier_probe_secondary_sb(): only a nonzero
	 * power-of-two block count is usable. A corrupt or foreign value
	 * (say 1000) would otherwise be fed into the geometry and fail far
	 * away (misaligned super block location) instead of being reported
	 * as "the metadata is not usable".
	 */
	if (out->zone_nr_blocks &&
	    (out->zone_nr_blocks & (out->zone_nr_blocks - 1)))
		out->zone_nr_blocks = 0;

	ret = 0;
out:
	free(buf);
	return ret;
}

/*
 * Print a device zone information.
 */
static void dmr_print_zone(struct dmr_dev *dev,
			   struct dmr_block_dev *bdev,
			   struct blk_zone *zone)
{

	if (dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY) {
		printf("Zone %06u (%s): readonly %s zone\n",
		       dmr_zone_id(dev, zone), bdev->name,
		       dmr_zone_cond_str(zone));
		return;
	}

	if (dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE) {
		printf("Zone %06u (%s): offline %s zone\n",
		       dmr_zone_id(dev, zone), bdev->name,
		       dmr_zone_cond_str(zone));
		return;
	}

	if (dmr_zone_conv(zone)) {
		printf("Zone %06u (%s): Conventional, cond 0x%x (%s), "
		       "sector %llu, %llu sectors\n",
		       dmr_zone_id(dev, zone), bdev->name,
		       dmr_zone_cond(zone),
		       dmr_zone_cond_str(zone),
		       dmr_zone_sector(zone),
		       dmr_zone_length(zone));
		return;
	}

	printf("Zone %06u (%s): type 0x%x (%s), cond 0x%x (%s), need_reset %d, "
	       "non_seq %d, sector %llu, %llu sectors, wp sector %llu\n",
	       dmr_zone_id(dev, zone), bdev->name,
	       dmr_zone_type(zone),
	       dmr_zone_type_str(zone),
	       dmr_zone_cond(zone),
	       dmr_zone_cond_str(zone),
	       dmr_zone_need_reset(zone),
	       dmr_zone_non_seq(zone),
	       dmr_zone_sector(zone),
	       dmr_zone_length(zone),
	       dmr_zone_wp_sector(zone));
}

#ifdef HAVE_BLK_ZONE_REP_V2
__u64 dmr_zone_capacity(struct blk_zone *blkz)
{
	/*
	 * If dmradm was compiled using a system supporting zone capacity but
	 * is executed on another system without zone capacity support, the
	 * capacity field will always be reported as 0. In this case, simply
	 * return the zone length.
	 */
	if (!blkz->capacity)
		return dmr_zone_length(blkz);
	return blkz->capacity;
}
#else
__u64 dmr_zone_capacity(struct blk_zone *blkz)
{
	return dmr_zone_length(blkz);
}
#endif

#define DMR_REPORT_ZONES_BUFSZ	524288

/*
 * Get a device zone configuration.
 */
int dmr_get_dev_zones(struct dmr_dev *dev)
{
	struct blk_zone_report *rep = NULL;
	unsigned int rep_max_zones;
	struct blk_zone *blkz;
	unsigned int i, nr_zones;
	int ret = -1, d;

	dev->nr_zones = 0;
	for (d = 0; d < dev->nr_bdev; d++)
		dev->nr_zones += dev->bdev[d].nr_zones;

	/* Allocate zone array */
	dev->zones = calloc(dev->nr_zones, sizeof(struct blk_zone));
	if (!dev->zones) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	/* Get a buffer for zone report */
	rep = malloc(DMR_REPORT_ZONES_BUFSZ);
	if (!rep) {
		fprintf(stderr, "Not enough memory\n");
		goto out;
	}
	rep_max_zones =
		(DMR_REPORT_ZONES_BUFSZ - sizeof(struct blk_zone_report))
		/ sizeof(struct blk_zone);

	nr_zones = 0;

	/*
	 * Walk each device separately, from its own local sector 0, and place
	 * each reported zone at blk2sect(block_offset) + local start. With the
	 * zoned device first in the global space, the gap left by a runt zone
	 * sits between the two devices and no zone ever falls into it, so no
	 * code ever addresses the gap. Devices are visited in ascending
	 * block_offset order (the zoned device has offset 0 and comes first
	 * even though the array is regular-first).
	 */
	{
		bool *visited = calloc(dev->nr_bdev, sizeof(bool));

		if (!visited) {
			fprintf(stderr, "Not enough memory\n");
			goto out;
		}

		for (d = 0; d < dev->nr_bdev; d++) {
			struct dmr_block_dev *bdev = NULL;
			__u64 sector_offset;
			unsigned int dev_zones = 0;
			int e, bdev_idx = -1;

			for (e = 0; e < dev->nr_bdev; e++) {
				if (visited[e])
					continue;
				if (bdev_idx < 0 ||
				    dev->bdev[e].block_offset <
				    dev->bdev[bdev_idx].block_offset)
					bdev_idx = e;
			}
			bdev = &dev->bdev[bdev_idx];
			visited[bdev_idx] = true;
			sector_offset = dmr_blk2sect(bdev->block_offset);

			if (bdev->type == DMR_TYPE_REGULAR) {
				/*
				 * Emulate zone information. The type tells the
				 * two emulated roles apart: the first (cache)
				 * device's zones are UNKNOWN and are claimed by
				 * dmr_zone_is_cache(); a non-zoned secondary
				 * device's zones are CONVENTIONAL (device-local
				 * zone 0 = the tertiary/checkpoint home, the
				 * rest = software sequential zones), mirroring
				 * rtier_emulate_secondary_zones(). Both are
				 * wp-less and NOT_WP: the runt zone is NOT
				 * marked OFFLINE here, because it is counted as
				 * usable (dmr_zone_is_usable() dispatches on the
				 * device being zoned) and "not allocatable" is a
				 * separate predicate (dmr_zone_is_runt()). Marking
				 * it OFFLINE would make the tool count one zone
				 * fewer than the kernel.
				 */
				bool cache_dev = (bdev == &dev->bdev[0]);
				__u64 local;

				for (local = 0; local < bdev->capacity;
				     local += dev->zone_nr_sectors) {
					__u64 zone_len = dev->zone_nr_sectors;

					if (local + zone_len > bdev->capacity)
						zone_len = bdev->capacity - local;
					blkz = &dev->zones[nr_zones];
					blkz->start = sector_offset + local;
					blkz->len = zone_len;
					blkz->wp = (__u64)-1;
					blkz->type = cache_dev ?
						BLK_ZONE_TYPE_UNKNOWN :
						BLK_ZONE_TYPE_CONVENTIONAL;
					blkz->cond = BLK_ZONE_COND_NOT_WP;
					if (dev->flags & DMR_VVERBOSE)
						dmr_print_zone(dev, bdev, blkz);
					nr_zones++;
					dev_zones++;
				}
			} else {
				__u64 local = 0;

				/* Get zone information */
				while (local < bdev->capacity) {
					memset(rep, 0, DMR_REPORT_ZONES_BUFSZ);
					rep->sector = local;
					rep->nr_zones = rep_max_zones;
					if (dev->flags & DMR_VVERBOSE)
						printf("%s: report zones sector %llu zones %u start %u\n",
						       bdev->name, rep->sector,
						       rep->nr_zones, nr_zones);
					ret = ioctl(bdev->fd, BLKREPORTZONE, rep);
					if (ret != 0) {
						fprintf(stderr,
							"%s: Get zone information failed %d (%s)\n",
							bdev->name, errno,
							strerror(errno));
						goto out;
					}

					if (!rep->nr_zones) {
						fprintf(stderr,
							"%s: No zone reported at local sector %llu\n",
							bdev->name, local);
						ret = -1;
						goto out;
					}

					blkz = (struct blk_zone *)(rep + 1);
					for (i = 0; i < rep->nr_zones; i++) {

						/*
						 * Only the last zone of a device may be
						 * short (runt). This check still uses
						 * the device-local start, which is the
						 * value reported by the kernel: the
						 * global shift below happens later.
						 */
						if (dmr_zone_length(blkz) != dev->zone_nr_sectors &&
						    dmr_zone_sector(blkz) + dmr_zone_length(blkz) != bdev->capacity) {
							fprintf(stderr,
								"%s: Invalid zone %u size\n",
								bdev->name,
								dmr_zone_id(dev, blkz));
							ret = -1;
							goto out;
						}

						/* Check zone capacity */
						if (dmr_zone_capacity(blkz) < dmr_zone_length(blkz)) {
							fprintf(stderr,
								"%s: Unsupported device with zone "
								"capacity smaller than zone size\n",
								bdev->name);
							ret = -1;
							goto out;
						}

						if (nr_zones >= dev->nr_zones) {
							fprintf(stderr,
								"%s: Invalid zone %u start %llu\n",
								bdev->name, nr_zones,
								blkz->start);
							ret = -1;
							goto out;
						}
						blkz->start += sector_offset;
						/*
						 * Do not shift an invalid write pointer position:
						 * the kernel reports ULLONG_MAX for zones that have
						 * no valid write pointer (conventional, full,
						 * read-only and offline zones).
						 */
						if (blkz->wp != (__u64)-1)
							blkz->wp += sector_offset;
						if (dev->flags & DMR_VVERBOSE)
							dmr_print_zone(dev, bdev, blkz);

						dev->zones[nr_zones] = *blkz;
						nr_zones++;
						dev_zones++;

						local = dmr_zone_sector(blkz) +
							dmr_zone_length(blkz) -
							sector_offset;
						blkz++;
					}
				}
			}

			if (dev_zones != bdev->nr_zones) {
				fprintf(stderr,
					"%s: Invalid number of zones (expected %u, got %u)\n",
					bdev->name, bdev->nr_zones, dev_zones);
				ret = -1;
				goto out;
			}
	}

		free(visited);
	}

	if (dev->nr_zones != nr_zones) {
		fprintf(stderr,
			"%s: Invalid number of zones (expected %u, got %u)\n",
			dev->label,
			dev->nr_zones, nr_zones);
		ret = -1;
		goto out;
	}

	ret = 0;

out:
	free(rep);

	return ret;
}

/*
 * Get a device information.
 */
static int dmr_get_bdev_info(struct dmr_block_dev *bdev)
{
	if (dmr_get_bdev_model(bdev) < 0)
		return -1;

	if (dmr_get_bdev_capacity(bdev) < 0)
		return -1;

	return 0;
}

/*
 * Use libblkid to check for existing file systems on the disk.
 * Return -1 on error, 0 if something valid is detected on the disk
 * and 1 if the disk appears to be unused.
 */
static int dmr_check_overwrite(struct dmr_block_dev *bdev)
{
	const char *type;
	blkid_probe pr;
	__le32 magic_le = 0;
	int ret = -1;

	/*
	 * libblkid does not recognise this project's own metadata (it has
	 * no filesystem/partition signature), so a --format without
	 * --force used to wipe an existing dm-rtier pair silently. Probe
	 * the local block 0 (primary super block on the regular device,
	 * tertiary on the zoned one) for the magic before asking blkid.
	 */
	{
		int fd = open(bdev->path, O_RDONLY | O_LARGEFILE);
		ssize_t n;

		if (fd >= 0) {
			n = pread(fd, &magic_le, sizeof(magic_le), 0);
			close(fd);
			if (n == (ssize_t)sizeof(magic_le) &&
			    __le32_to_cpu(magic_le) == DMR_MAGIC) {
				fprintf(stderr,
					"%s contains dm-rtier metadata; "
					"use the --force option to "
					"overwrite\n", bdev->path);
				return 0;
			}
		}
	}

	pr = blkid_new_probe_from_filename(bdev->path);
	if (!pr)
		goto out;

	ret = blkid_probe_enable_superblocks(pr, 1);
	if (ret < 0)
		goto out;

	ret = blkid_probe_enable_partitions(pr, 1);
	if (ret < 0)
		goto out;

	ret = blkid_do_fullprobe(pr);
	if (ret < 0 || ret == 1) {
		/* 1 means that nothing was found */
		goto out;
	}

	/* Analyze what was found on the disk */
	ret = blkid_probe_lookup_value(pr, "TYPE", &type, NULL);
	if (ret == 0) {
		fprintf(stderr,
			"%s appears to contain an existing filesystem (%s)\n",
			bdev->path, type);
		goto out;
	}

	ret = blkid_probe_lookup_value(pr, "PTTYPE", &type, NULL);
	if (ret == 0) {
		fprintf(stderr,
			"%s appears to contain a partition table (%s)\n",
			bdev->path, type);
		goto out;
	}

	fprintf(stderr,
		"%s appears to contain something according to blkid\n",
		bdev->path);
	ret = 0;

out:
	if (pr)
		blkid_free_probe(pr);

	if (ret == 0)
		fprintf(stderr, "Use the --force option to overwrite\n");
	else if (ret < 0)
		fprintf(stderr,
			"%s: probe failed, cannot detect existing filesystem\n",
			bdev->name);

	return ret;
}

/*
 * Open a device.
 */
int dmr_open_bdev(struct dmr_block_dev *bdev, enum dmr_op op, int flags)
{
	int open_flags = O_RDWR | O_LARGEFILE;
	struct stat st;
	int ret;

	bdev->name = basename(bdev->path);
	bdev->direct_io = false;

	/* Check that this is a block device */
	if (stat(bdev->path, &st) < 0) {
		fprintf(stderr,
			"Get %s stat failed %d (%s)\n",
			bdev->path,
			errno, strerror(errno));
		return -1;
	}

	if (!S_ISBLK(st.st_mode)) {
		fprintf(stderr,
			"%s is not a block device\n",
			bdev->path);
		return -1;
	}

	switch (op) {
	case DMR_OP_FORMAT:
		if (!(flags & DMR_OVERWRITE)) {
			/* Check for existing valid content */
			ret = dmr_check_overwrite(bdev);
			if (ret <= 0)
				return -1;
		}
		break;
	case DMR_OP_REPAIR:
	case DMR_OP_RELABEL:
	case DMR_OP_CHECK:
	case DMR_OP_START:
	case DMR_OP_STOP:
		break;
	case DMR_OP_RECOVER:
		if (flags & DMR_METADATA_BDEV) {
			/*
			 * New SSD: format-style open, with overwrite check.
			 * A dry run writes nothing, so it must not demand the
			 * destructive-overwrite confirmation: --dry-run is the
			 * "look before you commit" step of the procedure.
			 */
			if (!(flags & (DMR_OVERWRITE | DMR_DRY_RUN))) {
				ret = dmr_check_overwrite(bdev);
				if (ret <= 0)
					return -1;
			}
			if (flags & DMR_DRY_RUN)
				open_flags = O_RDONLY | O_LARGEFILE;
		} else {
			/* SMR: read-only. */
			open_flags = O_RDONLY | O_LARGEFILE;
		}
		break;
	case DMR_OP_DUMP:
		/* SMR: read-only. */
		open_flags = O_RDONLY | O_LARGEFILE;
		break;
	case DMR_OP_DUMP_META:
		/*
		 * Debug dump: strictly read-only. The busy check below is
		 * skipped for this operation (a live target's backing
		 * devices always have a holder, which must not prevent a
		 * read-only inspection); the dump itself warns about the
		 * possible torn read-back instead.
		 */
		open_flags = O_RDONLY | O_LARGEFILE;
		break;
	default:
		fprintf(stderr, "Invalid operation\n");
		return -1;
	}

	/*
	 * Block devices other than the first one (which stores the metadata)
	 * may have no conventional zones at all, so both reads and writes of
	 * the tertiary super block and of the recovery checkpoint must use
	 * direct I/O: buffered access to a sequential zone is not reliable -
	 * a buffered read can return zeros for data that is on the medium.
	 * dmr_read_block()/dmr_write_block() bounce through an aligned buffer,
	 * so callers do not have to care.
	 */
	if (!(flags & DMR_METADATA_BDEV)) {
		open_flags |= O_DIRECT;
		bdev->direct_io = true;
	}

	if (dmr_bdev_mounted(bdev)) {
		fprintf(stderr,
			"%s is mounted\n",
			bdev->path);
		return -1;
	}

	/*
	 * The busy (holder) check is skipped for the read-only dump
	 * operation: inspecting the backing devices of a live target is
	 * the point of dumping a half-dead system, and the open is
	 * read-only. All write paths keep the refusal.
	 */
	if (op != DMR_OP_DUMP_META) {
		if (dmr_bdev_busy(bdev, NULL)) {
			fprintf(stderr,
				"%s is in use\n",
				bdev->path);
			return -1;
		}
	}

	/* Open device */
	bdev->fd = open(bdev->path, open_flags);
	if (bdev->fd < 0) {
		fprintf(stderr,
			"Open %s failed %d (%s)\n",
			bdev->path,
			errno, strerror(errno));
		return -1;
	}

	/* Get device capacity and zone configuration */
	if (dmr_get_bdev_info(bdev) < 0) {
		dmr_close_bdev(bdev);
		return -1;
	}

	return 0;
}

/*
 * Get the holder of a device
 */
int dmr_get_bdev_holder(struct dmr_block_dev *bdev, char *holder)
{
	struct stat st;

	bdev->name = basename(bdev->path);

	/* Check that this is a block device */
	if (stat(bdev->path, &st) < 0) {
		fprintf(stderr,
			"Get %s stat failed %d (%s)\n",
			bdev->path,
			errno, strerror(errno));
		return -1;
	}

	if (!S_ISBLK(st.st_mode)) {
		fprintf(stderr,
			"%s is not a block device\n",
			bdev->path);
		return -1;
	}

	if (dmr_bdev_mounted(bdev)) {
		fprintf(stderr,
			"%s is mounted\n",
			bdev->path);
		return -1;
	}

	if (!dmr_bdev_busy(bdev, holder))
		memset(holder, 0, PATH_MAX);

	return 0;
}

/*
 * Close an open device.
 */
void dmr_close_bdev(struct dmr_block_dev *bdev)
{
	if (bdev->fd >= 0) {
		close(bdev->fd);
		bdev->fd = -1;
	}
}

/*
 * Allocate a page aligned buffer suitable for direct IOs.
 */
static __u8 *dmr_malloc_buf(size_t size)
{
	void *buf;

	if (posix_memalign(&buf, sysconf(_SC_PAGESIZE), size))
		return NULL;

	return buf;
}

/*
 * Read a metadata block.
 */
int dmr_read_block(struct dmr_dev *dev, __u64 block, __u8 *buf)
{
	__u64 read_block;
	struct dmr_block_dev *bdev =
		dmr_block_to_bdev(dev, block, &read_block);
	ssize_t ret;
	__u8 *rdbuf = buf;

	if (bdev->direct_io) {
		/* bounce buffer */
		rdbuf = dmr_malloc_buf(DMR_BLOCK_SIZE);
		if (!rdbuf)
			return -1;
	}

	ret = pread(bdev->fd, (char *)rdbuf, DMR_BLOCK_SIZE,
		    read_block << DMR_BLOCK_SHIFT);

	if (ret != DMR_BLOCK_SIZE) {
		fprintf(stderr,
			"%s: Read block %llu failed %d (%s)\n",
			bdev->name,
			read_block,
			errno, strerror(errno));
		if (bdev->direct_io)
			free(rdbuf);
		return -1;
	}

	if (bdev->direct_io) {
		memcpy(buf, rdbuf, DMR_BLOCK_SIZE);
		free(rdbuf);
	}

	return 0;
}

/*
 * Write a metadata block.
 */
int dmr_write_block(struct dmr_dev *dev, __u64 block, __u8 *buf)
{
	__u64 write_block;
	struct dmr_block_dev *bdev =
		dmr_block_to_bdev(dev, block, &write_block);
	ssize_t ret;
	__u8 *wrbuf = buf;

	if (bdev->direct_io) {
		/* bounce buffer */
		wrbuf = dmr_malloc_buf(DMR_BLOCK_SIZE);
		if (!wrbuf)
			return -1;
		memcpy(wrbuf, buf, DMR_BLOCK_SIZE);
	}

	ret = pwrite(bdev->fd, (char *)wrbuf, DMR_BLOCK_SIZE,
		     write_block << DMR_BLOCK_SHIFT);

	if (bdev->direct_io)
		free(wrbuf);

	if (ret != DMR_BLOCK_SIZE) {
		fprintf(stderr,
			"%s: Write block %llu failed %d (%s)\n",
			bdev->name,
			block,
			errno, strerror(errno));
		return -1;
	}

	return 0;
}

/*
 * Device discovery helpers for single-device auto-pairing: given one member
 * of a dm-rtier device pair, locate the other by matching the target UUID
 * stored in both superblocks. Both copies are at local block 0 of their
 * device (the SSD's primary superblock and the SMR's tertiary superblock),
 * so no geometry is needed to read them.
 */

/* sysfs-only zoned check by device name: 1 zoned, 0 regular, -1 unknown. */
int dmr_bdev_name_is_zoned(const char *name)
{
	char path[128], str[32];
	FILE *f;
	int r;

	snprintf(path, sizeof(path), "/sys/class/block/%s/queue/zoned", name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	r = fscanf(f, "%31s", str);
	fclose(f);
	if (r != 1)
		return -1;
	if (!strcmp(str, "host-aware") || !strcmp(str, "host-managed"))
		return 1;
	return 0;
}

/* Whether a device is a device-mapper device: the kernel creates a
 * "dm" subdirectory in /sys/class/block/<name>/ for every DM device.
 * --status/--stop accept a DM device path (e.g. /dev/mapper/dmr-<label>)
 * directly and use its name as the target; the holders-based reverse
 * lookup only works for the backing (SSD/SMR) devices, whose holders
 * directory lists the DM device - a DM device itself holds nothing. */
int dmr_bdev_is_dm(const char *name)
{
	char path[128];
	struct stat st;

	snprintf(path, sizeof(path), "/sys/class/block/%s/dm", name);
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/*
 * Read the dm-rtier target UUID from the superblock at local block 0 of a
 * device. Returns 0 when a valid-magic superblock is present, -1 otherwise
 * (no magic, read error, or the device is unreadable).
 */
static int dmr_read_sb_uuid(const char *path, uuid_t *uuid)
{
	unsigned char buf[DMR_BLOCK_SIZE];
	struct dm_rtier_super *sb = (struct dm_rtier_super *)buf;
	int fd, ret = -1;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (pread(fd, buf, sizeof(buf), 0) != (ssize_t)sizeof(buf))
		goto out;
	if (__le32_to_cpu(sb->magic) != DMR_MAGIC)
		goto out;
	memcpy(uuid, sb->dmr_uuid, sizeof(uuid_t));
	ret = 0;
out:
	close(fd);
	return ret;
}

/*
 * Read the dm-rtier target label from the superblock at local block 0 of
 * a device. Returns 0 when a valid-magic superblock is present, -1
 * otherwise. The primary superblock (SSD local block 0) and the tertiary
 * superblock (SMR block 0) both carry the same label, so either backing
 * device works.
 *
 * The label is the debugfs heat-file key: the kernel keys
 * debugfs/dm-rtier/<label>/heat by the metadata label, not the DM device
 * name, so a manually-created DM device whose name differs from the label
 * still resolves its heat file via this read.
 */
int dmr_read_sb_label(const char *path, char *label, size_t len)
{
	unsigned char buf[DMR_BLOCK_SIZE];
	struct dm_rtier_super *sb = (struct dm_rtier_super *)buf;
	int fd, ret = -1;

	if (len < DMR_LABEL_LEN)
		return -1;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	if (pread(fd, buf, sizeof(buf), 0) != (ssize_t)sizeof(buf))
		goto out;
	if (__le32_to_cpu(sb->magic) != DMR_MAGIC)
		goto out;
	memcpy(label, sb->dmr_label, DMR_LABEL_LEN);
	label[DMR_LABEL_LEN - 1] = '\0';
	ret = 0;
out:
	close(fd);
	return ret;
}

/*
 * Find the partner device of a dm-rtier device pair given one member.
 *
 * given_path : the device the user provided.
 * given_zoned: 1 when it is the SMR (zoned), 0 when it is the SSD (regular).
 *
 * Fills *matches_out with strdup'd "/dev/<name>" paths of every device whose
 * superblock carries the same target UUID and the complementary role, and
 * *nr_out with the count. Returns 0 on a successful scan (0 matches is a
 * valid outcome), -1 on a scan error. The caller frees the array and its
 * strings.
 */
int dmr_find_partner(const char *given_path, int given_zoned,
		     char ***matches_out, unsigned int *nr_out,
		     bool *given_tertiary_out)
{
	struct dirent **namelist = NULL;
	char given_name[PATH_MAX];
	char **matches = NULL;
	unsigned int nr = 0;
	uuid_t given_uuid;
	bool given_tertiary = false;
	int n, i;

	*matches_out = NULL;
	*nr_out = 0;
	if (given_tertiary_out)
		*given_tertiary_out = false;

	strncpy(given_name, basename((char *)given_path),
		sizeof(given_name) - 1);
	given_name[sizeof(given_name) - 1] = '\0';

	if (dmr_read_sb_uuid(given_path, &given_uuid) != 0)
		return 0;

	/*
	 * For a non-zoned given device the pairing key is which super block
	 * copy it holds (primary = cache device, tertiary = capacity device),
	 * because zoned-ness cannot distinguish the two members of an
	 * ordinary HDD pair.
	 */
	if (!given_zoned) {
		struct dmr_sb_probe probe;
		struct dmr_block_dev given;

		memset(&given, 0, sizeof(given));
		given.path = (char *)given_path;
		given.name = given_name;
		given.fd = open(given_path, O_RDONLY | O_LARGEFILE);
		if (given.fd < 0)
			return 0;
		if (dmr_probe_sb(&given, &probe) != 0) {
			close(given.fd);
			return 0;
		}
		given_tertiary = probe.is_tertiary;
		close(given.fd);
		if (given_tertiary_out)
			*given_tertiary_out = given_tertiary;
	}

	n = scandir("/sys/class/block", &namelist, NULL, alphasort);
	if (n < 0)
		return -1;

	for (i = 0; i < n; i++) {
		const char *name = namelist[i]->d_name;
		char path[PATH_MAX];
		uuid_t cand_uuid;
		int cand_zoned;

		if (name[0] == '.')
			continue;
		if (!strcmp(name, given_name))
			continue;
		/* Device-mapper devices are virtual targets, never a partner
		 * (their block 0 is the mapped data, not a superblock). */
		if (!strncmp(name, "dm-", 3))
			continue;

		cand_zoned = dmr_bdev_name_is_zoned(name);
		if (cand_zoned < 0)
			continue;

		snprintf(path, sizeof(path), "/dev/%s", name);

		if (cand_zoned != given_zoned) {
			/* Complementary roles by device type (zoned pair). */
		} else if (!given_zoned) {
			/*
			 * Both devices are non-zoned (an ordinary HDD pair):
			 * zoned-ness cannot tell them apart, so the role comes
			 * from the super block copy each one carries - the
			 * primary copy lives on the cache device, the tertiary
			 * one on the capacity device (both at local block 0).
			 */
			struct dmr_sb_probe probe;
			struct dmr_block_dev cand;

			memset(&cand, 0, sizeof(cand));
			cand.path = path;
			cand.name = (char *)name;
			cand.fd = open(path, O_RDONLY | O_LARGEFILE);
			if (cand.fd < 0)
				continue;
			if (dmr_probe_sb(&cand, &probe) != 0 ||
			    probe.is_tertiary == given_tertiary) {
				close(cand.fd);
				continue;
			}
			close(cand.fd);
		} else {
			/* Same zoned-ness and the given device is zoned: not a
			 * partner (both zoned is not a supported layout). */
			continue;
		}

		if (dmr_read_sb_uuid(path, &cand_uuid) != 0)
			continue;
		if (memcmp(&given_uuid, &cand_uuid, sizeof(uuid_t)) != 0)
			continue;

		{
			char **tmp = realloc(matches, (nr + 1) * sizeof(char *));

			if (!tmp)
				goto oom;
			matches = tmp;
			matches[nr] = strdup(path);
			if (!matches[nr])
				goto oom;
			nr++;
		}
	}

	for (i = 0; i < n; i++)
		free(namelist[i]);
	free(namelist);

	*matches_out = matches;
	*nr_out = nr;

	return 0;

oom:
	for (i = 0; i < n; i++)
		free(namelist[i]);
	free(namelist);
	for (i = 0; i < (int)nr; i++)
		free(matches[i]);
	free(matches);
	*matches_out = NULL;
	*nr_out = 0;
	return -1;
}

/*
 * Flush the write cache of all block devices of a DM device.
 */
int dmr_sync_dev(struct dmr_dev *dev)
{
	struct dmr_block_dev *bdev;
	int i;

	/* Sync all disks */
	printf("Syncing disk%s\n", dev->nr_bdev > 1 ? "s" : "");

	for (i = 0; i < dev->nr_bdev; i++) {
		bdev = &dev->bdev[i];
		if (fsync(bdev->fd) < 0) {
			fprintf(stderr,
				"%s: fsync failed %d (%s)\n",
				bdev->name,
				errno, strerror(errno));
			return -1;
		}
	}

	return 0;
}
