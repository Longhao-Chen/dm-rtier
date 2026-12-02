// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Recovery from the SMR-side mapping mirror: rebuild the primary/secondary
 * metadata sets on a replacement SSD from the recovery checkpoint stored in
 * the tertiary metadata zone of the SMR device.
 */
#include "dmr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <asm/byteorder.h>

/* Per-chunk classification of the rebuilt map, reported by --dry-run. */
struct dmr_recover_stats {
	unsigned int	recovered;	/* mapped to an SMR data zone */
	unsigned int	shadow_recovered; /* SSD chunk saved by its shadow */
	unsigned int	shadow_rejected; /* shadow rescue refused:
					  * collision with the mirror map
					  * (stale/torn entry) or an empty
					  * (already reset) shadow zone */
	unsigned int	unmapped;	/* unmapped in the checkpoint already */
	unsigned int	dropped_ssd;	/* lived on the lost SSD */
	unsigned int	dropped_zone;	/* zone offline or read-only */
	unsigned int	stale;		/* had an SSD write buffer (bzone) */
};

static struct dmr_block_dev *recover_smr(struct dmr_dev *dev)
{
	return &dev->bdev[dev->nr_bdev - 1];
}

/*
 * Checkpoint blocks must be addressed device-locally: the global block
 * numbering depends on the (unknown) geometry of the replacement SSD.
 * dmr_read_block() subtracts the same block_offset again, so the effective
 * address is the device-local one.
 */
static __u64 recover_local_block(struct dmr_dev *dev, __u64 local)
{
	return recover_smr(dev)->block_offset + local;
}

/*
 * Read and validate the tertiary super block (device-local block 0 of the
 * SMR device). Only magic, version and CRC are checked: the geometric fields
 * are informational for the tertiary copy.
 */
int dmr_recover_read_tertiary(struct dmr_dev *dev,
			      struct dm_rtier_super *tsb, bool *valid)
{
	struct dm_rtier_super *sb;
	__u8 *buf;
	__u32 stored, calc;
	int ret = 0;

	*valid = false;

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	if (dmr_read_block(dev, recover_local_block(dev, 0), buf) != 0) {
		free(buf);
		return 0;
	}

	sb = (struct dm_rtier_super *)buf;
	if (__le32_to_cpu(sb->magic) != DMR_MAGIC ||
	    __le32_to_cpu(sb->version) != DMR_META_VER) {
		free(buf);
		return 0;
	}

	stored = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	calc = dmr_crc32(__le64_to_cpu(sb->gen), buf, DMR_BLOCK_SIZE);
	if (calc == stored) {
		memcpy(tsb, sb, sizeof(*tsb));
		tsb->crc = __cpu_to_le32(stored);
		*valid = true;
	}

	free(buf);
	return ret;
}

/*
 * Read and validate one checkpoint slot (super block + map mirror +
 * shadow mirror). Returns 0 and fills @ckpt/@map_buf/@shadow_buf on
 * success.
 */
static int recover_read_slot(struct dmr_dev *dev, unsigned int nr_map_blocks,
			     unsigned int nr_shadow_blocks,
			     unsigned int slot,
			     struct dm_rtier_ckpt_super *ckpt, __u8 *map_buf,
			     __u8 *shadow_buf)
{
	struct dm_rtier_ckpt_super *sb;
	unsigned int nr_crc_blocks;
	unsigned int nr_mirror = nr_map_blocks + nr_shadow_blocks;
	__u32 *crc_buf;
	__u32 stored, calc;
	__u64 gen;
	__u8 *buf;
	unsigned int i;
	int ret = -1;

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	nr_crc_blocks = dmr_ckpt_nr_crc_blocks(nr_map_blocks,
					       nr_shadow_blocks);
	crc_buf = malloc((size_t)nr_crc_blocks * DMR_BLOCK_SIZE);
	if (!crc_buf) {
		fprintf(stderr, "Not enough memory\n");
		free(buf);
		return -1;
	}

	if (dmr_read_block(dev,
			   recover_local_block(dev,
				dmr_ckpt_slot_sb(nr_map_blocks,
						 nr_shadow_blocks, slot)),
			   buf) != 0)
		goto out;

	sb = (struct dm_rtier_ckpt_super *)buf;

	if (__le32_to_cpu(sb->magic) != DMR_CKPT_MAGIC ||
	    __le32_to_cpu(sb->version) != DMR_CKPT_VER)
		goto out;

	gen = __le64_to_cpu(sb->gen);
	stored = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	calc = dmr_crc32(gen, buf, DMR_BLOCK_SIZE);
	if (calc != stored)
		goto out;

	/*
	 * Self-consistency (design §4 step 1b): the slot addresses were derived
	 * from @nr_map_blocks/@nr_shadow_blocks, and the map size must match
	 * the chunk count. Otherwise we would read the mirrors at the wrong
	 * offset or size the buffers inconsistently with the consumers.
	 */
	if (__le32_to_cpu(sb->nr_map_blocks) != nr_map_blocks ||
	    __le32_to_cpu(sb->nr_shadow_blocks) != nr_shadow_blocks)
		goto out;
	if (DIV_ROUND_UP(__le32_to_cpu(sb->nr_chunks), DMR_MAP_ENTRIES) !=
	    nr_map_blocks)
		goto out;
	/*
	 * Same consistency guard as the map side: the shadow mirror is
	 * consumed as nr_chunks entries (host-order conversion and the
	 * rebuild/dump passes index it by chunk), while the buffer and
	 * the slot addresses are sized from nr_shadow_blocks. A
	 * self-consistent super block whose chunk count exceeds the
	 * shadow mirror would overflow the heap.
	 */
	if (DIV_ROUND_UP(__le32_to_cpu(sb->nr_chunks), DMR_SHADOW_ENTRIES) !=
	    nr_shadow_blocks)
		goto out;

	/* Read the CRC array. */
	for (i = 0; i < nr_crc_blocks; i++) {
		if (dmr_read_block(dev,
				   recover_local_block(dev,
					dmr_ckpt_slot_crc(nr_map_blocks,
							  nr_shadow_blocks,
							  slot, i)),
				   (__u8 *)crc_buf +
				   (i << DMR_BLOCK_SHIFT)) != 0)
			goto out;
	}

	for (i = 0; i < nr_mirror; i++) {
		__u64 mblock;

		if (i < nr_map_blocks)
			mblock = dmr_ckpt_slot_map(nr_map_blocks,
						   nr_shadow_blocks,
						   slot, i);
		else
			mblock = dmr_ckpt_slot_shadow(nr_map_blocks,
						      nr_shadow_blocks,
						      slot,
						      i - nr_map_blocks);
		if (i < nr_map_blocks) {
			if (dmr_read_block(dev, recover_local_block(dev,
								   mblock),
					   map_buf +
					   (i << DMR_BLOCK_SHIFT)) != 0)
				goto out;
			if (dmr_crc32(0, map_buf + (i << DMR_BLOCK_SHIFT),
				      DMR_BLOCK_SIZE) !=
			    __le32_to_cpu(crc_buf[i]))
				goto out;
		} else {
			if (dmr_read_block(dev, recover_local_block(dev,
								   mblock),
					   shadow_buf +
					   ((i - nr_map_blocks) <<
					    DMR_BLOCK_SHIFT)) != 0)
				goto out;
			if (dmr_crc32(0, shadow_buf +
				      ((i - nr_map_blocks) <<
				       DMR_BLOCK_SHIFT),
				      DMR_BLOCK_SIZE) !=
			    __le32_to_cpu(crc_buf[i]))
				goto out;
		}
	}

	*ckpt = *sb;
	ckpt->crc = __cpu_to_le32(stored);
	ret = 0;
out:
	free(crc_buf);
	free(buf);
	return ret;
}

/*
 * Load the recovery checkpoint: determine nr_map_blocks and
 * nr_shadow_blocks from the tertiary super block (or, in degraded
 * mode, from slot A) and read the two slots, choosing the valid one
 * with the highest generation.
 */
enum dmr_ckpt_state dmr_recover_load_ckpt(struct dmr_dev *dev,
					  struct dmr_recover_ckpt *rc,
					  bool allow_missing)
{
	struct dm_rtier_super tsb;
	struct dm_rtier_ckpt_super ckpt[2];
	__u8 *map[2] = { NULL, NULL };
	__u8 *shadow[2] = { NULL, NULL };
	bool tertiary_valid = false;
	unsigned int nr_map_blocks = 0;
	unsigned int nr_shadow_blocks = 0;
	int valid[2] = { 0, 0 };
	int chosen = -1;
	unsigned int i;
	enum dmr_ckpt_state state = DMR_CKPT_DAMAGED;

	memset(rc, 0, sizeof(*rc));

	if (dmr_recover_read_tertiary(dev, &tsb, &tertiary_valid) != 0)
		return DMR_CKPT_ERROR;

	rc->tertiary_valid = tertiary_valid;
	rc->features = tertiary_valid ? __le32_to_cpu(tsb.features) : 0;

	/*
	 * The feature bit must be tested before the slots are looked at: on a
	 * device where the checkpoint was never enabled the slot area holds
	 * whatever was there before, and reporting that as "damaged" would
	 * hide the real reason (design §4 step 1a).
	 */
	if (tertiary_valid && !(rc->features & DMR_FEAT_CKPT))
		return DMR_CKPT_NEVER_ENABLED;

	if (tertiary_valid) {
		nr_map_blocks = __le32_to_cpu(tsb.nr_map_blocks);
		nr_shadow_blocks = __le32_to_cpu(tsb.nr_shadow_blocks);
	} else if (allow_missing) {
		/*
		 * Degraded mode: the tertiary super block is the only copy of
		 * the feature flags and of the target identity on the SMR, so
		 * every cross-check against it is lost. Take nr_map_blocks
		 * and nr_shadow_blocks from slot A instead, but only after
		 * validating that slot completely (magic, version and CRC).
		 */
		struct dm_rtier_ckpt_super a;
		__u8 *abuf = malloc(DMR_BLOCK_SIZE);
		__u32 stored, calc;

		if (!abuf) {
			fprintf(stderr, "Not enough memory\n");
			return DMR_CKPT_ERROR;
		}
		if (dmr_read_block(dev, recover_local_block(dev, 1),
				   abuf) == 0) {
			memcpy(&a, abuf, sizeof(a));
			stored = __le32_to_cpu(a.crc);
			((struct dm_rtier_ckpt_super *)abuf)->crc = 0;
			calc = dmr_crc32(__le64_to_cpu(a.gen), abuf,
					 DMR_BLOCK_SIZE);
			if (__le32_to_cpu(a.magic) == DMR_CKPT_MAGIC &&
			    __le32_to_cpu(a.version) == DMR_CKPT_VER &&
			    calc == stored &&
			    /*
			     * Self-consistency before trusting the sizes
			     * (design §4 step 1b, applied to the degraded
			     * source too): the map and shadow mirror sizes
			     * must match the chunk count they are indexed
			     * by, otherwise the buffers allocated below
			     * and the conversion loops would disagree.
			     */
			    DIV_ROUND_UP(__le32_to_cpu(a.nr_chunks),
					 DMR_MAP_ENTRIES) ==
			    __le32_to_cpu(a.nr_map_blocks) &&
			    DIV_ROUND_UP(__le32_to_cpu(a.nr_chunks),
					 DMR_SHADOW_ENTRIES) ==
			    __le32_to_cpu(a.nr_shadow_blocks)) {
				nr_map_blocks = __le32_to_cpu(a.nr_map_blocks);
				nr_shadow_blocks =
					__le32_to_cpu(a.nr_shadow_blocks);
			}
		}
		free(abuf);

		if (nr_map_blocks)
			fprintf(stderr,
				"WARNING: the tertiary super block is invalid. "
				"Proceeding from checkpoint slot A alone: the "
				"feature flags and the target identity stored "
				"on the SMR cannot be cross-checked. Make sure "
				"%s really is the SMR device of this target.\n",
				recover_smr(dev)->path);
	}

	if (!nr_map_blocks) {
		if (!tertiary_valid && !allow_missing)
			return DMR_CKPT_NO_TERTIARY;
		return DMR_CKPT_DAMAGED;
	}

	/*
	 * nr_map_blocks/nr_shadow_blocks come from disk and are used to size
	 * buffers and to derive slot addresses: reject out-of-range values
	 * before either.
	 */
	if (!dmr_ckpt_map_blocks_valid(nr_map_blocks, nr_shadow_blocks,
				       dev->zone_nr_blocks)) {
		fprintf(stderr,
			"Invalid checkpoint mapping table size %u/%u\n",
			nr_map_blocks, nr_shadow_blocks);
		return DMR_CKPT_DAMAGED;
	}

	rc->nr_map_blocks = nr_map_blocks;
	rc->nr_shadow_blocks = nr_shadow_blocks;

	for (i = 0; i < 2; i++) {
		map[i] = malloc((size_t)nr_map_blocks * DMR_BLOCK_SIZE);
		shadow[i] = malloc((size_t)nr_shadow_blocks * DMR_BLOCK_SIZE);
		if (!map[i] || !shadow[i]) {
			fprintf(stderr, "Not enough memory\n");
			state = DMR_CKPT_ERROR;
			goto out;
		}
		if (recover_read_slot(dev, nr_map_blocks, nr_shadow_blocks, i,
				      &ckpt[i], map[i], shadow[i]) == 0)
			valid[i] = 1;
	}

	if (valid[0] && valid[1])
		chosen = (__le64_to_cpu(ckpt[0].gen) >=
			  __le64_to_cpu(ckpt[1].gen)) ? 0 : 1;
	else if (valid[0])
		chosen = 0;
	else if (valid[1])
		chosen = 1;

	if (chosen < 0) {
		state = DMR_CKPT_DAMAGED;
		goto out;
	}

	/*
	 * Confirm that the checkpoint belongs to the same target as the
	 * tertiary super block (design §4 step 1). In degraded mode there is
	 * nothing to compare against.
	 *
	 * The uuid is the authoritative identity: a relabel rewrites only
	 * the label (tertiary copy included), and dmradm relabel now also
	 * refreshes the checkpoint slot headers - but a checkpoint written
	 * before that fix (or left stale by a torn relabel) still carries
	 * the previous label. Refusing it would block the intact data of
	 * the same target behind a cosmetic field, so a label-only
	 * difference with a matching uuid is a warning, not an error.
	 */
	if (tertiary_valid &&
	    memcmp(tsb.dmr_uuid, ckpt[chosen].rtier_uuid, DMR_UUID_LEN) != 0) {
		fprintf(stderr,
			"Checkpoint identity does not match the tertiary "
			"super block\n");
		state = DMR_CKPT_DAMAGED;
		goto out;
	}
	if (tertiary_valid &&
	    memcmp(tsb.dmr_label, ckpt[chosen].label, DMR_LABEL_LEN) != 0) {
		fprintf(stderr,
			"warning: checkpoint label differs from the tertiary "
			"label (uuid matches; recovery proceeds - run "
			"dmradm relabel to converge the labels)\n");
	}

	rc->ckpt = ckpt[chosen];
	rc->map_buf = map[chosen];
	rc->shadow_buf = shadow[chosen];
	map[chosen] = NULL;
	shadow[chosen] = NULL;
	state = DMR_CKPT_OK;
out:
	for (i = 0; i < 2; i++) {
		free(map[i]);
		free(shadow[i]);
	}
	return state;
}

/* Report a checkpoint load failure, distinguishing the three states. */
static void recover_report_state(struct dmr_dev *dev,
				 enum dmr_ckpt_state state)
{
	switch (state) {
	case DMR_CKPT_NEVER_ENABLED:
		fprintf(stderr,
			"Checkpoint was never enabled on this device: cannot "
			"recover from SMR\n");
		break;
	case DMR_CKPT_NO_TERTIARY:
		fprintf(stderr,
			"Tertiary super block invalid; use "
			"--allow-missing-tertiary to recover from the "
			"checkpoint slots alone\n");
		break;
	case DMR_CKPT_DAMAGED:
		fprintf(stderr, "Recovery checkpoint damaged\n");
		break;
	case DMR_CKPT_ERROR:
		fprintf(stderr, "Failed to read the recovery checkpoint\n");
		break;
	case DMR_CKPT_OK:
		break;
	}
	(void) dev;
}

/*
 * Minimal replacement SSD capacity, in zones. nr_meta_zones depends on
 * nr_bitmap_blocks, which depends on the total zone count, which depends on
 * the SSD size again: there is no closed form, so iterate from the SMR-only
 * baseline (the bitmap grows very slowly, a couple of passes converge).
 *
 * The recovered layout must hold the FULL nr_chunks chunk address space
 * (dmr_locate_metadata() demands nr_chunks <= usable - meta - reserved),
 * so the requirement is shadow-independent: a chunk rescued by its
 * shadow occupies its SMR zone like any other chunk and neither
 * changes the chunk count nor the usable-zone accounting. Deducting
 * the shadowed chunks from the estimate would understate the true
 * minimum (an earlier deduction was unsound - corrected on
 * review). The floor when the SMR absorbs every data chunk is
 * 2*nr_meta_zones (the metadata sets always live on the SSD), never
 * 1.
 */
int dmr_recover_min_ssd_zones(struct dmr_dev *dev,
			      struct dm_rtier_ckpt_super *ckpt,
			      unsigned int *out)
{
	unsigned int nr_chunks = __le32_to_cpu(ckpt->nr_chunks);
	unsigned int nr_reserved = __le32_to_cpu(ckpt->nr_reserved_seq);
	unsigned int smr_zones = __le32_to_cpu(ckpt->nr_zoned_zones);
	unsigned int zone_nr_bitmap_blocks;
	unsigned int nr_map_blocks;
	unsigned int smr_usable;
	unsigned int min_ssd = 0;
	unsigned int pass;

	/*
	 * Entry guard rather than caller discipline: this function divides
	 * by dev->zone_nr_blocks below (nr_meta_zones) and is called from
	 * four places, two of them inside the same printf. A non-zoned
	 * device leaves that field zero unless the geometry was seeded from
	 * the checkpoint super block first; the shift below would quietly
	 * clamp the zero to "one bitmap block" and hide the fault until the
	 * division becomes an integer divide-by-zero (SIGFPE) - the same
	 * failure shape dmradm --status -w had.
	 */
	if (!dev->zone_nr_blocks) {
		fprintf(stderr,
			"Cannot compute the minimum capacity device size: "
			"the zone size is unknown\n");
		return -1;
	}

	zone_nr_bitmap_blocks = dev->zone_nr_blocks >> (DMR_BLOCK_SHIFT + 3);
	if (!zone_nr_bitmap_blocks)
		zone_nr_bitmap_blocks = 1;

	nr_map_blocks = DIV_ROUND_UP(nr_chunks, DMR_MAP_ENTRIES);

	/*
	 * Zone 0 of the SMR holds the tertiary metadata, so it is not usable
	 * for data. Be conservative and do not count it. A runt (shorter
	 * last) zone is never usable either, so subtract it as well - but
	 * only if it actually exists: subtracting it unconditionally would
	 * overstate the minimum on the (common) aligned path.
	 */
	smr_usable = smr_zones > 1 ? smr_zones - 1 : 0;
	if (recover_smr(dev)->runt_sectors && smr_usable > 0)
		smr_usable--;

	for (pass = 0; pass < 4; pass++) {
		unsigned int total = smr_zones + min_ssd;
		unsigned int nr_bitmap_blocks = total * zone_nr_bitmap_blocks;
		unsigned int nr_meta_blocks =
			1 + nr_map_blocks +
			DIV_ROUND_UP(nr_chunks, DMR_SHADOW_ENTRIES) +
			nr_bitmap_blocks;
		unsigned int nr_meta_zones =
			DIV_ROUND_UP(nr_meta_blocks, dev->zone_nr_blocks);
		unsigned int data_overflow;
		unsigned int next;

		/*
		 * The SSD must hold the two metadata sets plus every
		 * data chunk the SMR cannot absorb (data zones beyond
		 * smr_usable minus the reserved zones). The floor is
		 * 2*nr_meta_zones, never 1: the metadata sets always
		 * live on the SSD.
		 */
		data_overflow = nr_chunks + nr_reserved > smr_usable ?
			nr_chunks + nr_reserved - smr_usable : 0;
		next = 2 * nr_meta_zones + data_overflow;
		if (next <= min_ssd)
			break;
		min_ssd = next;
	}

	/*
	 * Ask for one zone more than the strict minimum: a trailing partial
	 * zone on the replacement SSD still counts as usable (the kernel's
	 * rtier_emulate_zones() increments nr_useable_zones before marking the
	 * runt OFFLINE, and dmr_locate_metadata() mirrors that), but it is not
	 * allocatable, so one extra zone keeps the minimum from understating
	 * the real requirement. This "+1" concerns the SSD only and is
	 * independent of the SMR runt deduction above.
	 */
	*out = min_ssd + 1;

	return 0;
}

/*
 * --dump-ckpt <smr>: print the checkpoint summary, read-only.
 */
int dmr_dump_ckpt(struct dmr_dev *dev)
{
	struct dmr_recover_ckpt rc;
	struct dm_rtier_ckpt_super *ckpt;
	struct dm_rtier_map *map;
	unsigned int i, nr_chunks, mapped = 0, stale = 0, min_zones;
	enum dmr_ckpt_state state;

	/*
	 * Always try the degraded path so that a broken tertiary super block
	 * can still be reported together with the state of the slots.
	 */
	state = dmr_recover_load_ckpt(dev, &rc, true);

	printf("Tertiary super block: %s\n",
	       rc.tertiary_valid ? "valid" : "INVALID");

	if (state != DMR_CKPT_OK) {
		switch (state) {
		case DMR_CKPT_NEVER_ENABLED:
			printf("Checkpoint: never enabled on this device\n");
			break;
		case DMR_CKPT_NO_TERTIARY:
		case DMR_CKPT_DAMAGED:
			printf("Checkpoint: damaged (no valid slot)\n");
			break;
		default:
			printf("Checkpoint: unreadable\n");
			break;
		}
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}

	ckpt = &rc.ckpt;
	nr_chunks = __le32_to_cpu(ckpt->nr_chunks);

	/*
	 * Seed the device geometry from the checkpoint super block, which
	 * records the zone size (unlike the case of a non-zoned device,
	 * whose dmr_open_bdev() leaves the field zero). Everything below -
	 * dmr_recover_min_ssd_zones() and the MiB conversion of its result
	 * - divides by or multiplies with it, so the seed must happen
	 * before them.
	 */
	if (__le32_to_cpu(ckpt->zone_nr_blocks)) {
		dev->zone_nr_blocks = __le32_to_cpu(ckpt->zone_nr_blocks);
		dev->zone_nr_sectors = dmr_blk2sect(dev->zone_nr_blocks);
	}

	/*
	 * The shadow mirror is consumed by the stats below in host
	 * order. */
	{
		__u32 *sh = (__u32 *)rc.shadow_buf;
		unsigned int e;

		for (e = 0; e < nr_chunks; e++)
			sh[e] = __le32_to_cpu(sh[e]);
	}

	map = (struct dm_rtier_map *)rc.map_buf;
	{
		/* Host order after the in-place conversion above: read
		 * the entries directly (a __le32_to_cpu() here would
		 * double-convert). */
		__u32 *sh = (__u32 *)rc.shadow_buf;
		unsigned int shadowed = 0;

		for (i = 0; i < nr_chunks; i++) {
			__u32 dzone = __le32_to_cpu(map[i].dzone_id);
			__u32 bzone = __le32_to_cpu(map[i].bzone_id);

			if (dzone != DMR_MAP_UNMAPPED)
				mapped++;
			if (bzone != DMR_MAP_UNMAPPED)
				stale++;
			if (sh[i] != DMR_MAP_UNMAPPED)
				shadowed++;
		}
		if (dmr_recover_min_ssd_zones(dev, ckpt, &min_zones) != 0) {
			/*
			 * The checkpoint does not record a zone size, so the
			 * minimum capacity cannot be derived. Report it and
			 * fail: a fabricated "~0 zones" would be worse than
			 * no answer.
			 */
			printf("  minimum replacement SSD: unknown "
			       "(the checkpoint does not record a zone size)\n");
			free(rc.map_buf);
			free(rc.shadow_buf);
			return 1;
		}

		printf("Checkpoint: valid (generation %llu, timestamp %llu)\n",
		       (unsigned long long)__le64_to_cpu(ckpt->gen),
		       (unsigned long long)__le64_to_cpu(ckpt->timestamp));
		printf("  features: 0x%x%s\n", rc.features,
		       (rc.features & DMR_FEAT_CKPT) ? " (CKPT)" : "");
		printf("  chunks: %u (mapped %u, known stale %u)\n",
		       nr_chunks, mapped, stale);
		printf("  shadow entries: %u\n", shadowed);
		printf("  nr_cache_zones: %u\n",
		       __le32_to_cpu(ckpt->nr_cache_zones));
		printf("  nr_reserved_seq: %u\n",
		       __le32_to_cpu(ckpt->nr_reserved_seq));
		printf("  zone_nr_blocks: %u\n",
		       __le32_to_cpu(ckpt->zone_nr_blocks));
		printf("  nr_zoned_zones: %u\n",
		       __le32_to_cpu(ckpt->nr_zoned_zones));
		printf("  diagnostic: nr_map_blocks %u, nr_shadow_blocks %u, "
		       "nr_bitmap_blocks %u, nr_meta_blocks %u\n",
		       __le32_to_cpu(ckpt->nr_map_blocks),
		       __le32_to_cpu(ckpt->nr_shadow_blocks),
		       __le32_to_cpu(ckpt->nr_bitmap_blocks),
		       __le32_to_cpu(ckpt->nr_meta_blocks));
		printf("  minimum replacement SSD: ~%u zones (%llu MiB)\n",
		       min_zones,
		       (unsigned long long)(((__u64)min_zones *
					     dev->zone_nr_sectors) >> 11));
	}

	free(rc.map_buf);
	free(rc.shadow_buf);
	return 0;
}

/*
 * Validate the geometry of the live SMR device against the checkpoint.
 */
static int recover_check_geometry(struct dmr_dev *dev,
				  struct dm_rtier_ckpt_super *ckpt)
{
	struct dmr_block_dev *smr = recover_smr(dev);

	if (dev->zone_nr_blocks != __le32_to_cpu(ckpt->zone_nr_blocks)) {
		fprintf(stderr,
			"SMR zone size mismatch (device %zu, checkpoint %u)\n",
			dev->zone_nr_blocks,
			__le32_to_cpu(ckpt->zone_nr_blocks));
		return -1;
	}

	if (smr->nr_zones != __le32_to_cpu(ckpt->nr_zoned_zones)) {
		fprintf(stderr,
			"SMR zone count mismatch (device %u, checkpoint %u)\n",
			smr->nr_zones, __le32_to_cpu(ckpt->nr_zoned_zones));
		return -1;
	}

	return 0;
}

/* Set the valid bits of a zone in the reconstructed bitmap. */
static void recover_set_zone_bitmap(struct dmr_dev *dev, __u8 *bitmap_buf,
				    struct blk_zone *zone)
{
	unsigned int zone_id = dmr_zone_id(dev, zone);
	__u8 *bm = bitmap_buf +
		zone_id * dev->zone_nr_bitmap_blocks * DMR_BLOCK_SIZE;
	unsigned int wp_block, b;
	unsigned int zone_blocks = dev->zone_nr_blocks;

	/*
	 * Sequential zones: valid up to the write pointer. Conventional data
	 * zones (other than the tertiary zone 0) have no write pointer, so the
	 * whole zone is valid. Software sequential zones (conventional, non
	 * zone 0) likewise fall through to "whole zone valid": recovery has no
	 * bitmap to read (it died with the SSD, and the checkpoint mirrors map
	 * + shadow only), so a soft wp cannot be derived - same approximation
	 * as the historical RND recovery, guarded by the checksum upper layer.
	 *
	 * A runt zone is physically shorter: never mark blocks beyond its real
	 * length valid, even on the "whole zone valid" path.
	 */
	if (dmr_zone_is_runt(dev, zone))
		zone_blocks = dmr_sect2blk(dmr_zone_length(zone));

	if (dmr_zone_seq_req(zone) || dmr_zone_seq_pref(zone)) {
		wp_block = dmr_zone_wp_block(dev, zone);
		for (b = 0; b < wp_block; b++)
			dmr_set_bit(bm, b);
	} else {
		for (b = 0; b < zone_blocks; b++)
			dmr_set_bit(bm, b);
	}
}

/*
 * Rebuild the chunk mapping table and the zone bitmaps for the new geometry.
 * Returns the two buffers, allocated by the caller through calloc().
 *
 * The shadow table mirror gives the v2 data recovery: a chunk whose
 * dzone lived on the lost SSD but whose shadow entry validates (per
 * the §3.3 normalization, adapted to the mirror-only world) is
 * remapped directly to its shadow zone - the data on the SMR is the
 * authoritative copy, so the chunk is really recovered, not dropped.
 * The rebuilt shadow table itself is all-UNMAPPED: once the shadow
 * zone became the chunk's dzone, its shadow identity dissolves.
 *
 * Normalization rejections degrade the chunk, never abort the
 * recovery: an entry
 * pointing at a zone the mirror map already references (a stale or
 * torn entry - impossible in a consistent mirror, reachable with a
 * torn shadow-table copy) or at a zone that was reset after the
 * mirror was taken (EMPTY: the data is physically gone - the §3.3
 * "weight > 0" condition, which the mirror-only world cannot read
 * from a bitmap the recovery does not have) drops the chunk as
 * dropped_ssd and counts it shadow_rejected. Structural duplicates
 * inside the mirror map itself still reject the whole recovery
 * (unchanged §4.3 discipline).
 */
static int recover_rebuild(struct dmr_dev *dev,
			   struct dm_rtier_ckpt_super *ckpt, __u8 *ckpt_map,
			   __u8 *ckpt_shadow,
			   __u8 **map_out, __u8 **bitmap_out,
			   struct dmr_recover_stats *st)
{
	struct dm_rtier_map *src = (struct dm_rtier_map *)ckpt_map;
	/* Host order: dmr_recover() converts the shadow mirror in place. */
	__u32 *shadow_src = (__u32 *)ckpt_shadow;
	struct dm_rtier_map *map;
	__u8 *bitmap;
	unsigned char *refs;	/* zones referenced: mirror map + rescues */
	unsigned char *rescued;	/* chunk was remapped onto its shadow */
	unsigned int nr_chunks = __le32_to_cpu(ckpt->nr_chunks);
	unsigned int nr_zoned_zones = __le32_to_cpu(ckpt->nr_zoned_zones);
	unsigned int c, nr_entries;

	nr_entries = dev->nr_map_blocks * DMR_MAP_ENTRIES;

	map = calloc(dev->nr_map_blocks, DMR_BLOCK_SIZE);
	if (!map)
		return -1;
	bitmap = calloc(dev->nr_bitmap_blocks, DMR_BLOCK_SIZE);
	if (!bitmap) {
		free(map);
		return -1;
	}
	refs = calloc(dev->nr_zones, 1);
	if (!refs) {
		free(map);
		free(bitmap);
		return -1;
	}
	rescued = calloc(nr_chunks, 1);
	if (!rescued) {
		free(map);
		free(bitmap);
		free(refs);
		return -1;
	}

	/*
	 * Pre-mark the SMR zones referenced by the checkpoint's own
	 * map: a shadow zone cannot be mapped while its entry lives,
	 * so a shadow entry pointing at one of them is a stale/torn
	 * mirror artifact and the rescue is refused (the zone already
	 * belongs to another chunk). Buffer zones are marked too: a
	 * stale entry pointing at another chunk's write buffer must
	 * not hand that chunk someone else's buffered data.
	 */
	for (c = 0; c < nr_chunks; c++) {
		__u32 dzone_id = __le32_to_cpu(src[c].dzone_id);
		__u32 bzone_id = __le32_to_cpu(src[c].bzone_id);

		if (dzone_id >= 1 && dzone_id < nr_zoned_zones)
			refs[dzone_id] = 1;
		if (bzone_id >= 1 && bzone_id < nr_zoned_zones)
			refs[bzone_id] = 1;
	}

	/*
	 * With the zoned device placed first in the global zone-id space, its
	 * data zone ids are stable (0..nr_zoned_zones-1) and never shift when
	 * the replacement SSD differs in size. Keep SMR-side chunks verbatim
	 * and drop the chunks that lived on the lost SSD (dzone_id >=
	 * nr_zoned_zones); there is no delta to apply. A dropped SSD chunk
	 * with a valid shadow entry is remapped to its shadow zone instead
	 * (v2 data recovery).
	 */
	for (c = 0; c < nr_entries; c++) {
		__u32 dzone_id;

		if (c >= nr_chunks) {
			map[c].dzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			map[c].bzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			continue;
		}

		dzone_id = __le32_to_cpu(src[c].dzone_id);

		if (__le32_to_cpu(src[c].bzone_id) != DMR_MAP_UNMAPPED)
			st->stale++;

		if (dzone_id == DMR_MAP_UNMAPPED) {
			map[c].dzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			map[c].bzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			st->unmapped++;
			continue;
		}

		if (dzone_id >= nr_zoned_zones) {
			/*
			 * Chunk lived on the lost SSD. Try the shadow:
			 * entry present, on the SMR (not the tertiary
			 * zone) and not referenced by the mirror map or
			 * by another rescue. The rescue marks the zone
			 * so a second entry pointing at it is refused
			 * too.
			 */
			__u32 sid = shadow_src[c];

			if (sid >= 1 && sid < nr_zoned_zones &&
			    !refs[sid]) {
				map[c].dzone_id = __cpu_to_le32(sid);
				map[c].bzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				refs[sid] = 1;
				rescued[c] = 1;
				continue;
			}

			if (sid >= 1 && sid < nr_zoned_zones)
				st->shadow_rejected++;

			/* No usable shadow: drop it. */
			map[c].dzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			map[c].bzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
			st->dropped_ssd++;
			continue;
		}

		/* SMR-side zone: keep it verbatim. */
		map[c].dzone_id = __cpu_to_le32(dzone_id);
		map[c].bzone_id = __cpu_to_le32(DMR_MAP_UNMAPPED);
		st->recovered++;
	}
	free(refs);

	/* Validate the rebuilt map (§4.3) and set the bitmap of the zones that
	 * are actually referenced. Structural errors reject the recovery;
	 * physical errors (offline/readonly) unmapped the chunk and continue. */
	{
		unsigned int *seen = calloc(dev->nr_zones, sizeof(unsigned int));

		if (!seen) {
			free(map);
			free(bitmap);
			free(rescued);
			return -1;
		}

		for (c = 0; c < nr_chunks; c++) {
			__u32 dzone_id = __le32_to_cpu(map[c].dzone_id);
			struct blk_zone *zone;

			if (dzone_id == DMR_MAP_UNMAPPED)
				continue;

			/* SMR-side data zone: after the tertiary zone 0. */
			if (dzone_id < 1 || dzone_id >= nr_zoned_zones) {
				fprintf(stderr,
					"Chunk %u: data zone %u out of "
					"the SMR data range\n", c, dzone_id);
				free(seen);
				free(map);
				free(bitmap);
				free(rescued);
				return -1;
			}
			if (seen[dzone_id]) {
				fprintf(stderr,
					"Chunk %u: duplicate data zone %u\n",
					c, dzone_id);
				free(seen);
				free(map);
				free(bitmap);
				free(rescued);
				return -1;
			}
			/*
			 * Recovery is the explicit destructive rescue path.
			 * Unlike --check/--start, which keep a mapped
			 * read-only zone readable, a recovered layout cannot
			 * rely on a physically failed zone staying writable,
			 * so offline/read-only/runt chunks are dropped.
			 */
			seen[dzone_id] = 1;

			zone = &dev->zones[dzone_id];
			if (dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE ||
			    dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY ||
			    dmr_zone_is_runt(dev, zone)) {
				/* Physical error: drop this chunk. */
				fprintf(stderr,
					"Chunk %u: zone %u offline/read-only/"
					"runt, unmapping\n", c, dzone_id);
				map[c].dzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				map[c].bzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				/* A shadow-rescued chunk that cannot be
				 * kept counts as dropped-ssd (its data
				 * lived on the SSD); a kept SMR chunk
				 * goes back out of the recovered
				 * count. */
				if (rescued[c])
					st->dropped_ssd++;
				else
					st->recovered--;
				st->dropped_zone++;
				continue;
			}

			/*
			 * The mirror's §3.3 "weight > 0" condition,
			 * mirror-world equivalent, for rescued chunks
			 * only: the recovery has no zone bitmaps to
			 * read (they died with the SSD), but an EMPTY
			 * shadow zone means the reset already happened
			 * - the data is physically gone. Rescuing it
			 * would report the chunk as recovered while it
			 * reads zeros, so degrade instead (the "reset
			 * not done yet" torn state is physically
			 * indistinguishable from a healthy shadow and
			 * stays covered by the checksum-upper-layer
			 * contract). A non-rescued chunk keeps its own
			 * dzone verbatim: an empty mapped zone is
			 * impossible in a consistent checkpoint and,
			 * if corrupted, the zone's empty bitmap simply
			 * mirrors the physical state.
			 */
			if (rescued[c] && dmr_zone_empty(zone)) {
				fprintf(stderr,
					"Chunk %u: shadow zone %u is empty "
					"(reset after the checkpoint), "
					"unmapping\n", c, dzone_id);
				map[c].dzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				map[c].bzone_id =
					__cpu_to_le32(DMR_MAP_UNMAPPED);
				st->dropped_ssd++;
				st->shadow_rejected++;
				continue;
			}

			if (rescued[c]) {
				/* The chunk was rescued by its shadow:
				 * reclassify it (it was neither counted
				 * by the recovered nor by the dropped
				 * path above). */
				st->shadow_recovered++;
			}

			recover_set_zone_bitmap(dev, bitmap, zone);
		}

		free(seen);
	}

	free(rescued);
	*map_out = (__u8 *)map;
	*bitmap_out = bitmap;
	return 0;
}

/* Write one metadata set (map + shadow + bitmap + super block) at @offset. */
static int recover_write_meta(struct dmr_dev *dev, __u64 offset,
			      __u8 *map_buf, __u8 *bitmap_buf)
{
	unsigned int i;
	__u8 *shadow_buf;

	/*
	 * The rebuilt shadow table is all-UNMAPPED: a shadow that
	 * rescued its chunk became the chunk's dzone (its shadow
	 * identity dissolves on recovery, the entry is cleared).
	 */
	shadow_buf = malloc(dev->nr_shadow_blocks * DMR_BLOCK_SIZE);
	if (!shadow_buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}
	memset(shadow_buf, 0xff, dev->nr_shadow_blocks * DMR_BLOCK_SIZE);

	for (i = 0; i < dev->nr_map_blocks; i++) {
		if (dmr_write_block(dev, offset + dev->map_block + i,
				    map_buf + (i << DMR_BLOCK_SHIFT)) != 0)
			goto out;
	}
	for (i = 0; i < dev->nr_shadow_blocks; i++) {
		if (dmr_write_block(dev, offset + dev->shadow_block + i,
				    shadow_buf + (i << DMR_BLOCK_SHIFT)) != 0)
			goto out;
	}
	for (i = 0; i < dev->nr_bitmap_blocks; i++) {
		if (dmr_write_block(dev, offset + dev->bitmap_block + i,
				    bitmap_buf + (i << DMR_BLOCK_SHIFT)) != 0)
			goto out;
	}
	if (dmr_write_super(dev, 1, offset, 0, false) != 0)
		goto out;

	free(shadow_buf);
	return 0;
out:
	free(shadow_buf);
	return -1;
}

/*
 * Dump the tertiary super block block to a file before it is rewritten. The
 * block being overwritten is the only copy on the SMR device, so a failure
 * here aborts the recovery rather than proceeding without a backup.
 */
static int recover_backup_tertiary(struct dmr_dev *dev, const char *path)
{
	__u8 buf[DMR_BLOCK_SIZE];
	FILE *f;

	if (dmr_read_block(dev, recover_local_block(dev, 0), buf) != 0) {
		fprintf(stderr, "Read tertiary super block for backup failed\n");
		return -1;
	}

	f = fopen(path, "w");
	if (!f) {
		fprintf(stderr, "%s: open for backup failed %d (%s)\n",
			path, errno, strerror(errno));
		return -1;
	}
	if (fwrite(buf, DMR_BLOCK_SIZE, 1, f) != 1) {
		fprintf(stderr, "%s: write backup failed\n", path);
		fclose(f);
		return -1;
	}
	if (fclose(f) != 0) {
		fprintf(stderr, "%s: close backup failed %d (%s)\n",
			path, errno, strerror(errno));
		return -1;
	}

	printf("Saved the original tertiary super block to %s\n", path);
	return 0;
}

/* Rebuild the tertiary super block on the SMR (device-local block 0). This is
 * the controlled exception to opening the SMR read-only: only block 0 is
 * written, never any data zone. */
static int recover_write_tertiary(struct dmr_dev *dev,
				  struct dm_rtier_ckpt_super *ckpt,
				  __u32 features)
{
	struct dmr_block_dev *smr = recover_smr(dev);
	struct dm_rtier_super *sb;
	__u8 *buf;
	uuid_t dev_uuid;
	__u32 crc;
	ssize_t wr;
	int fd, ret = -1;

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf)
		return -1;
	memset(buf, 0, DMR_BLOCK_SIZE);

	sb = (struct dm_rtier_super *)buf;
	sb->magic = __cpu_to_le32(DMR_MAGIC);
	sb->version = __cpu_to_le32(DMR_META_VER);
	sb->gen = 0;
	/* smr->block_offset is 0 in the new layout, which is the correct
	 * global block of the tertiary super block. The kernel skips the
	 * sb_block position check for the tertiary SB, so a wrong value here
	 * would go unnoticed: keep this line correct on purpose. */
	sb->sb_block = __cpu_to_le64(smr->block_offset);
	sb->nr_meta_blocks = __cpu_to_le32(dev->nr_meta_blocks);
	sb->nr_reserved_seq = __cpu_to_le32(dev->nr_reserved_seq);
	sb->nr_chunks = __cpu_to_le32(dev->nr_chunks);
	sb->nr_map_blocks = __cpu_to_le32(dev->nr_map_blocks);
	sb->nr_bitmap_blocks = __cpu_to_le32(dev->nr_bitmap_blocks);
	sb->nr_shadow_blocks = __cpu_to_le32(dev->nr_shadow_blocks);
	/* The kernel cross-checks this on every copy, tertiary included, and
	 * it is the only zone size source for a non-zoned capacity device:
	 * leaving it zero (the memset) makes a recovered HDD-tier metadata
	 * set unloadable (-EINVAL). Same value dmr_write_super() records. */
	sb->zone_nr_blocks = __cpu_to_le32((__u32)dev->zone_nr_blocks);
	sb->features = __cpu_to_le32(features);
	sb->headroom_zones = __cpu_to_le32(dev->headroom_zones);
	memcpy(sb->dmr_uuid, ckpt->rtier_uuid, DMR_UUID_LEN);
	memcpy(sb->dmr_label, ckpt->label, DMR_LABEL_LEN);

	uuid_generate_random(dev_uuid);
	memcpy(sb->dev_uuid, dev_uuid, DMR_UUID_LEN);

	crc = dmr_crc32(0, buf, DMR_BLOCK_SIZE);
	sb->crc = __cpu_to_le32(crc);

	/* Open a separate read-write fd for the single block rewrite. */
	fd = open(smr->path, O_RDWR | O_LARGEFILE);
	if (fd < 0) {
		fprintf(stderr, "%s: Open for tertiary rewrite failed %d (%s)\n",
			smr->path, errno, strerror(errno));
		goto out;
	}
	wr = pwrite(fd, buf, DMR_BLOCK_SIZE, 0);
	if (wr != DMR_BLOCK_SIZE) {
		fprintf(stderr, "%s: Tertiary rewrite failed %d (%s)\n",
			smr->path, errno, strerror(errno));
		goto out_close;
	}
	if (fsync(fd) != 0) {
		fprintf(stderr, "%s: Tertiary rewrite fsync failed %d (%s)\n",
			smr->path, errno, strerror(errno));
		goto out_close;
	}
	ret = 0;
out_close:
	close(fd);
out:
	free(buf);
	return ret;
}

/*
 * --recover-from-smr <new-ssd> <smr>: rebuild the SSD metadata from the
 * checkpoint mirror.
 */
int dmr_recover(struct dmr_dev *dev)
{
	struct dmr_recover_ckpt rc;
	struct dmr_recover_stats st;
	struct dm_rtier_ckpt_super *ckpt;
	unsigned int max_new;
	__u8 *map_buf = NULL, *bitmap_buf = NULL;
	enum dmr_ckpt_state state;
	int ret = -1;

	memset(&st, 0, sizeof(st));

	state = dmr_recover_load_ckpt(dev, &rc,
				  !!(dev->flags & DMR_ALLOW_MISSING_TERTIARY));
	if (state != DMR_CKPT_OK) {
		recover_report_state(dev, state);
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}

	ckpt = &rc.ckpt;

	/*
	 * Convert the shadow mirror to host endian in place (scratch).
	 * From here on rc.shadow_buf / ckpt_shadow are HOST order:
	 * the rebuild pass and the reference checks read the entries
	 * directly - applying __le32_to_cpu() again would be a double
	 * conversion (identity on LE, corruption on BE).
	 */
	{
		__u32 *sh = (__u32 *)rc.shadow_buf;
		unsigned int e, nr = __le32_to_cpu(ckpt->nr_chunks);

		for (e = 0; e < nr; e++)
			sh[e] = __le32_to_cpu(sh[e]);
	}

	if (recover_check_geometry(dev, ckpt) != 0) {
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}

	/* Identity preserved from the checkpoint. */
	uuid_copy(dev->uuid, ckpt->rtier_uuid);
	memcpy(dev->label, ckpt->label, DMR_LABEL_LEN);
	dev->label[DMR_LABEL_LEN - 1] = '\0';
	dev->nr_reserved_seq = __le32_to_cpu(ckpt->nr_reserved_seq);
	if (!dev->nr_reserved_seq) {
		fprintf(stderr,
			"checkpoint has no reserved sequential zones\n");
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}
	dev->nr_chunks = __le32_to_cpu(ckpt->nr_chunks);
	dev->sb_version = DMR_META_VER;

	/* The new SSD needs a non-null device UUID. */
	if (uuid_is_null(dev->bdev[0].uuid))
		uuid_generate_random(dev->bdev[0].uuid);

	/* Recompute the layout for the new geometry from the saved nr_chunks. */
	if (dmr_locate_metadata(dev, dev->nr_chunks) < 0) {
		unsigned int min_zones;

		/*
		 * Compute once: this used to call the function twice inside
		 * one printf, which both duplicated the work and made an
		 * unknown-geometry failure (integer divide-by-zero) hit twice.
		 */
		if (dmr_recover_min_ssd_zones(dev, ckpt, &min_zones) != 0)
			min_zones = 0;
		fprintf(stderr,
			"The replacement SSD is too small: at least ~%u zones "
			"(%llu MiB) are needed\n",
			min_zones,
			(unsigned long long)(((__u64)min_zones *
					      dev->zone_nr_sectors) >> 11));
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}

	/*
	 * dmr_locate_metadata() already guarantees the layout fits, but
	 * compute defensively: with a wrapped-around subtraction below, the
	 * headroom written into the super block would be garbage. Compare
	 * before subtracting (as in dmr_format()).
	 */
	if ((dev->nr_meta_zones * 2 + dev->nr_reserved_seq) >
	    dev->nr_usable_zones) {
		fprintf(stderr,
			"Internal error: metadata layout exceeds the "
			"usable zones of the replacement SSD\n");
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}
	max_new = dev->nr_usable_zones -
		(dev->nr_meta_zones * 2 + dev->nr_reserved_seq);
	if (max_new < dev->nr_chunks) {
		fprintf(stderr,
			"Internal error: chunk count %u exceeds the "
			"maximum %u for the replacement SSD\n",
			dev->nr_chunks, max_new);
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}
	dev->headroom_zones = max_new - dev->nr_chunks;

	if (recover_rebuild(dev, ckpt, rc.map_buf, rc.shadow_buf,
			    &map_buf, &bitmap_buf, &st) != 0) {
		free(rc.map_buf);
		free(rc.shadow_buf);
		return 1;
	}

	printf("Chunks: %u recovered, %u recovered from their shadow, "
	       "%u shadow rescues rejected, %u already unmapped, "
	       "%u dropped (on the lost SSD), %u dropped "
	       "(zone offline/read-only)\n",
	       st.recovered, st.shadow_recovered, st.shadow_rejected,
	       st.unmapped, st.dropped_ssd, st.dropped_zone);
	printf("Known stale chunks (had an SSD write buffer): %u\n", st.stale);

	if (dev->flags & DMR_DRY_RUN) {
		printf("Dry run: nothing written.\n");
		printf("  Would write the primary and secondary metadata sets "
		       "on %s\n", dev->bdev[0].path);
		printf("  nr_chunks %u, nr_map_blocks %u, nr_bitmap_blocks %u, "
		       "nr_meta_blocks %u, nr_meta_zones %u\n",
		       dev->nr_chunks, dev->nr_map_blocks,
		       dev->nr_bitmap_blocks, dev->nr_meta_blocks,
		       dev->nr_meta_zones);
		if (!rc.tertiary_valid)
			printf("  Would also rewrite the SMR tertiary super "
			       "block (%s, device-local block 0)\n",
			       recover_smr(dev)->path);
		ret = 0;
		goto out;
	}

	/*
	 * The tertiary super block is the only copy on the SMR: dump it before
	 * it is overwritten. Refuse to proceed if the backup cannot be taken.
	 */
	if (!rc.tertiary_valid && dev->backup_tertiary) {
		if (recover_backup_tertiary(dev, dev->backup_tertiary) != 0)
			goto out;
	}

	/* Write both metadata sets, filling the whole metadata area. */
	printf("Writing primary metadata set\n");
	if (recover_write_meta(dev, 0, map_buf, bitmap_buf) != 0)
		goto out;
	printf("Writing secondary metadata set\n");
	if (recover_write_meta(dev, dev->zone_nr_blocks * dev->nr_meta_zones,
			       map_buf, bitmap_buf) != 0)
		goto out;

	/*
	 * Flush the new SSD metadata before touching the SMR: a tertiary super
	 * block claiming a consistent target must never become visible on top
	 * of a partially written metadata set.
	 */
	if (dmr_sync_dev(dev) != 0)
		goto out;

	if (!rc.tertiary_valid) {
		printf("Rebuilding tertiary super block\n");
		if (recover_write_tertiary(dev, ckpt, DMR_FEAT_CKPT) != 0)
			goto out;
	}

	printf("Recovered. Warning: only safe for checksum-based upper layers "
	       "(e.g. ZFS); ext4 or raw devices may read stale data. Run "
	       "'zpool scrub' and 'fstrim' after starting.\n");
	printf("Start with: dmradm --start %s %s\n",
	       dev->bdev[0].path, dev->bdev[1].path);
	ret = 0;
out:
	free(map_buf);
	free(bitmap_buf);
	free(rc.map_buf);
	free(rc.shadow_buf);
	return ret;
}
