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

#include <stdlib.h>
#include <string.h>
#include <asm/byteorder.h>

/*
 * Copy one metadata set to the other.
 */
static int dmr_repair_sync_meta(struct dmr_dev *dev,
				struct dmr_meta_set *src_mset,
				struct dmr_meta_set *dst_mset)
{
	struct dm_rtier_super *src_sb, *dst_sb;
	__u8 *buf = src_mset->buf;
	__u64 dst_sb_offset = 0;
	unsigned int b, norm_meta_blocks;
	int ret;

	/*
	 * No "nothing to do" early return based on flags/generation: the
	 * caller compares (and may then repair) the source set after the
	 * pair was read, so equal generations no longer imply identical
	 * content. The copy is idempotent and is the durability step that
	 * must follow every repair.
	 */

	/*
	 * The dev->nr_* geometry fields hold the values of the last super
	 * block checked, not of the chosen source set. Latch the layout
	 * from the source super block itself so that a destination claiming
	 * a different layout cannot redirect the super block write into the
	 * middle of the source metadata area or truncate the block copy.
	 */
	if (!(src_mset->flags & DMR_MSET_SB_VALID)) {
		fprintf(stderr,
			"Sync %s metadata set: source superblock invalid\n",
			(src_mset->id == 0) ? "primary" : "secondary");
		return -1;
	}
	ret = dmr_read_block(dev, src_mset->sb_block, src_mset->buf);
	if (ret != 0)
		return -1;
	src_sb = (struct dm_rtier_super *)src_mset->buf;

	dev->nr_map_blocks = __le32_to_cpu(src_sb->nr_map_blocks);
	dev->nr_shadow_blocks = __le32_to_cpu(src_sb->nr_shadow_blocks);
	dev->nr_bitmap_blocks = __le32_to_cpu(src_sb->nr_bitmap_blocks);
	/*
	 * Normalize nr_meta_blocks exactly as dmr_check_sb() and the
	 * kernel's rtier_check_sb() do: the layout is the super block plus
	 * the map, the shadow table and the bitmaps. Both sides deliberately
	 * tolerate a *larger* raw value ("extra tail blocks"), and using the
	 * raw value here would place the destination super block at a
	 * non-canonical zone (the kernel locates the secondary set from the
	 * normalized nr_meta_zones) and copy the extra tail blocks past the
	 * destination set's extent - for the secondary set that is the data
	 * area.
	 */
	norm_meta_blocks = 1 + dev->nr_map_blocks + dev->nr_shadow_blocks +
		dev->nr_bitmap_blocks;
	if (__le32_to_cpu(src_sb->nr_meta_blocks) < norm_meta_blocks) {
		fprintf(stderr,
			"Sync %s metadata set: superblock records %u metadata "
			"blocks, the layout needs at least %u\n",
			(src_mset->id == 0) ? "primary" : "secondary",
			__le32_to_cpu(src_sb->nr_meta_blocks),
			norm_meta_blocks);
		return -1;
	}
	dev->nr_meta_blocks = norm_meta_blocks;
	dev->nr_meta_zones = DIV_ROUND_UP(dev->nr_meta_blocks,
					  dev->zone_nr_blocks);
	dev->nr_chunks = __le32_to_cpu(src_sb->nr_chunks);
	dev->nr_reserved_seq = __le32_to_cpu(src_sb->nr_reserved_seq);
	dev->headroom_zones = __le32_to_cpu(src_sb->headroom_zones);

	/*
	 * If the destination super block is valid, its layout must match the
	 * source's: a CRC-valid super block claiming a different layout
	 * would make this sync write the new super block inside the source
	 * metadata area and copy a wrong number of blocks. Refuse rather
	 * than overwrite a good metadata set.
	 */
	if (dst_mset->flags & DMR_MSET_SB_VALID) {
		ret = dmr_read_block(dev, dst_mset->sb_block, dst_mset->buf);
		if (ret != 0)
			return -1;
		dst_sb = (struct dm_rtier_super *)dst_mset->buf;
		if (__le32_to_cpu(src_sb->nr_meta_blocks) !=
		    __le32_to_cpu(dst_sb->nr_meta_blocks) ||
		    __le32_to_cpu(src_sb->nr_reserved_seq) !=
		    __le32_to_cpu(dst_sb->nr_reserved_seq) ||
		    __le32_to_cpu(src_sb->nr_chunks) !=
		    __le32_to_cpu(dst_sb->nr_chunks) ||
		    __le32_to_cpu(src_sb->nr_map_blocks) !=
		    __le32_to_cpu(dst_sb->nr_map_blocks) ||
		    __le32_to_cpu(src_sb->nr_shadow_blocks) !=
		    __le32_to_cpu(dst_sb->nr_shadow_blocks) ||
		    __le32_to_cpu(src_sb->nr_bitmap_blocks) !=
		    __le32_to_cpu(dst_sb->nr_bitmap_blocks) ||
		    __le32_to_cpu(src_sb->headroom_zones) !=
		    __le32_to_cpu(dst_sb->headroom_zones)) {
			fprintf(stderr,
				"Sync %s metadata set to %s: layouts differ, "
				"not overwriting\n",
				(src_mset->id == 0) ? "primary" : "secondary",
				(dst_mset->id == 0) ? "primary" : "secondary");
			return -1;
		}
	}

	dmr_msg(dev, 0,
		"Syncing %s metadata set to %s metadata set...\n",
		(src_mset->id == 0) ? "primary" : "secondary",
		(dst_mset->id == 0) ? "primary" : "secondary");

	/*
	 * Copy the blocks first and commit with the destination super block
	 * last, exactly like the kernel's rtier_recover_mblocks(): the super
	 * block generation is the commit marker (shared/dm-rtier-meta-gen.h),
	 * so a transient error or crash in the middle must leave the
	 * destination super block stale, never a committed super block over
	 * unwritten blocks (which would manufacture exactly the
	 * equal-generation + inconsistent-content state the loader refuses).
	 */
	/* Copy blocks (using the super block buffer) */
	for(b = 1; b < dev->nr_meta_blocks; b++) {

		ret = dmr_read_block(dev, src_mset->sb_block + b, buf);
		if (ret != 0)
			return -1;

		ret = dmr_write_block(dev, dst_mset->sb_block + b, buf);
		if (ret != 0)
			return -1;

	}

	/* Make the copied blocks durable before committing the set. */
	ret = dmr_sync_dev(dev);
	if (ret != 0)
		return -1;

	/*
	 * Commit with the destination super block, one generation below the
	 * source (rtier_meta_recover_gen()): the loader keeps preferring the
	 * intact source set and the staggered delta of exactly 1 is restored.
	 * A zero source generation (never-flushed format state) recovers to
	 * zero - equal generations with identical content, which the loader's
	 * tie branch accepts.
	 */
	if (dst_mset->id != 0)
		dst_sb_offset = dev->zone_nr_blocks * dev->nr_meta_zones;
	ret = dmr_write_super(dev, src_mset->gen ? src_mset->gen - 1 : 0,
			      dst_sb_offset, 0, false);
	if (ret != 0)
		return -1;

	return 0;
}

/*
 * Check and repair a device metadata.
 */
int dmr_repair(struct dmr_dev *dev)
{
	struct dmr_meta_set mset[3];
	struct dmr_meta_set *check_mset;
	bool tertiary_ok;
	int id, ret;

	/* Init */
	memset(mset, 0, sizeof(struct dmr_meta_set) * 3);
	mset[1].id = 1;
	mset[2].id = 2;
	mset[2].flags = DMR_MSET_VALID;
	dev->flags |= DMR_REPAIR;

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

	/*
	 * Equal-generation sets must be byte-identical (shared/dm-rtier-meta-gen.h
	 * / kernel load.c): a loader that finds them different cannot tell which
	 * set a crash tore, and repairing the wrong one would overwrite the
	 * intact copy with a batch that mixes two generations. Refuse instead
	 * of silently picking a side; a genuinely torn pair needs an explicit
	 * recovery decision (recover-from-smr or a manual set choice).
	 */
	if ((mset[0].flags & DMR_MSET_SB_VALID) &&
	    (mset[1].flags & DMR_MSET_SB_VALID) &&
	    mset[0].gen == mset[1].gen) {
		if (dmr_compare_meta(dev, &mset[0], &mset[1]) != 0)
			return -1;
		if (mset[1].error_count && dev->force_set < 0) {
			dmr_err(dev, 0,
				"Equal-generation metadata sets differ: refusing "
				"to repair (one set was torn by a crash; pass "
				"--force-set=0|1 to keep one set)\n");
			return -1;
		}
	}

	dmr_msg(dev, 0,
		"Using %s metadata set for checks\n",
		(check_mset->id == 0) ? "primary" : "secondary");

	/* The dev->nr_* fields currently hold the last-checked set's geometry;
	 * latch the selected set's own layout before its map is read, exactly
	 * as dmr_check() does. Without it a divergent pair is validated (and
	 * then "repaired") against the wrong set's chunk count. */
	if (dmr_check_latch_layout(dev, check_mset) != 0)
		return -1;

	ret = dmr_check_meta(dev, check_mset);

	if (ret != 0) {
		fprintf(stderr,
			"Check %s metadata set failed\n",
			(check_mset->id == 0) ? "primary" : "secondary");
		goto out;
	}

	/* A missing or damaged tertiary is tolerated, but never use its
	 * feature flags or try to repair a checkpoint without it. */
	tertiary_ok = dmr_check_tertiary_superblocks(dev) == 0;
	if (!tertiary_ok)
		fprintf(stderr,
			"Warning: tertiary super block check failed; "
			"recovery checkpoint validation/refresh skipped\n");

	if (check_mset->total_error_count)
		/* Errors found and fixed: sync metadata sets */
		dmr_msg(dev, 0,
			"%u error%s found and repaired\n",
			check_mset->total_error_count,
			dmr_plural(check_mset->total_error_count));

	/*
	 * If errors where found, we need to fix also the other metadata set.
	 * We also need to sync the metadata sets if the generations are
	 * different, even if no error was found.
	 */
	if (check_mset->id == 0)
		id = 1;
	else
		id = 0;
	ret = dmr_repair_sync_meta(dev, check_mset, &mset[id]);
	if (ret != 0) {
		fprintf(stderr,
			"Sync %s metadata set to %s metadata set failed\n",
			(check_mset->id == 0) ? "primary" : "secondary",
			(id == 0) ? "primary" : "secondary");
		goto out;
	}

	/* The checkpoint must not get ahead of the durable SSD metadata. */
	ret = dmr_sync_dev(dev);
	if (ret == 0 && tertiary_ok)
		ret = dmr_check_ckpt(dev, check_mset->map_buf,
				     check_mset->shadow_buf);

out:
	free(check_mset->map_buf);
	free(check_mset->shadow_buf);
	return ret;
}

/*
 * Change a device label.
 */
int dmr_relabel(struct dmr_dev *dev)
{
	struct dmr_meta_set mset[3];
	int i, ret;

	/* Init */
	memset(mset, 0, sizeof(struct dmr_meta_set) * 3);
	mset[1].id = 1;
	mset[2].id = 2;

	/* Check superblocks */
	ret = dmr_check_superblocks(dev, mset);
	if (ret != 0) {
		fprintf(stderr,
			"Check device superblocks failed\n");
		return -1;
	}

	ret = dmr_check_tertiary_superblocks(dev);
	if (ret == 0)
		mset[2].flags |= DMR_MSET_VALID;

	if (!(mset[0].flags & DMR_MSET_VALID) ||
	    !(mset[1].flags & DMR_MSET_VALID) ||
	    !(mset[2].flags & DMR_MSET_VALID))
		goto err;

	dmr_get_label(dev, dev->new_label, false);
	if (strcmp((char *)dev->label, dev->new_label) == 0) {
		printf("Device label already set to %s\n",
		       dev->new_label);
		return 0;
	}

	printf("Relabeling from %s to %s\n",
	       dev->label, dev->new_label);

	memcpy(dev->label, dev->new_label, DMR_LABEL_LEN);

	/*
	 * Each super block must be written with its OWN set's geometry:
	 * dmr_check_superblocks() leaves dev->nr_* holding the *last* set it
	 * checked (the secondary), so writing the primary without latching
	 * would copy the secondary's layout into the primary. The secondary's
	 * position, on the other hand, is fixed by the primary's extent - use
	 * the block dmr_check_superblocks() found and verified.
	 */
	if (dmr_check_latch_layout(dev, &mset[0]) != 0)
		goto err;

	/* Update primary super block */
	ret = dmr_write_super(dev, mset[0].gen, 0, 0, false);
	if (ret) {
		fprintf(stderr, "Relabel primary super block failed\n");
		goto err;
	}

	/*
	 * Make the primary write durable before the secondary is
	 * issued: without an intermediate sync a crash can persist the
	 * two equal-generation super blocks in either order. Any prefix
	 * of the write sequence still loads - a set whose label differs
	 * is marked bad and healed by the load-time set recovery, and a
	 * stale tertiary label is tolerated by the loader (uuid binding
	 * is authoritative; dmradm --check flags the stale tertiary and
	 * a relabel rerun converges it) - but the sync keeps which
	 * label survives deterministic and shrinks the window to a
	 * single torn block, which the per-block CRC already fences.
	 */
	if (dmr_sync_dev(dev))
		goto err;

	if (dmr_check_latch_layout(dev, &mset[1]) != 0)
		goto err;

	/* Update secondary super block, at the block the check verified. */
	ret = dmr_write_super(dev, mset[1].gen,
			      mset[1].sb_block - dev->sb_block, 0, false);
	if (ret) {
		fprintf(stderr, "Relabel secondary super block failed\n");
		goto err;
	}

	{
		/* Update tertiary super blocks (preserve the features). */
		for (i = 1; i < dev->nr_bdev; i++) {
			ret = dmr_write_super(dev, 0,
					      dev->bdev[i].block_offset,
					      dev->features, true);
			if (ret) {
				fprintf(stderr,
					"Relabel tertiary super block failed\n");
				goto err;
			}
		}
	}

	/*
	 * Refresh the label of the recovery checkpoint slot super blocks on
	 * the zoned device (dmr_recover() compares the checkpoint identity -
	 * uuid AND label - against the tertiary super block). Leaving the
	 * previous label behind makes dmradm --recover-from-smr refuse an
	 * otherwise intact checkpoint after a relabel: the tertiary copy
	 * carries the new label while the slot headers (written by the
	 * kernel checkpoint) still carry the old one. Only the label field
	 * is rewritten - generation, uuid and every other field stay - and
	 * the header CRC is recomputed (the same dmr_crc32(gen, ...) the
	 * kernel checkpoint writer and all readers use). A slot whose
	 * header does not validate (never written, torn, or a device
	 * without the checkpoint feature) is left alone: recovery could
	 * not use it anyway.
	 */
	{
		struct dmr_block_dev *smr = &dev->bdev[dev->nr_bdev - 1];
		struct dm_rtier_ckpt_super *ckpt;
		__u8 *sb_buf;
		int slot;

		/* The checkpoint slot addresses are derived from the *primary*
		 * set's map/shadow block counts (that is what the kernel's
		 * checkpoint writer uses); latch it before walking the slots. */
		if (dmr_check_latch_layout(dev, &mset[0]) != 0)
			goto err;

		sb_buf = malloc(DMR_BLOCK_SIZE);
		if (!sb_buf) {
			fprintf(stderr, "Not enough memory\n");
			goto err;
		}
		for (slot = 0; slot < 2; slot++) {
			__u64 local = dmr_ckpt_slot_sb(dev->nr_map_blocks,
						       dev->nr_shadow_blocks,
						       slot);
			__u64 gen;
			__u32 stored;

			if (dmr_read_block(dev, smr->block_offset + local,
					   sb_buf) != 0)
				continue;
			ckpt = (struct dm_rtier_ckpt_super *)sb_buf;
			if (__le32_to_cpu(ckpt->magic) != DMR_CKPT_MAGIC ||
			    __le32_to_cpu(ckpt->version) != DMR_CKPT_VER)
				continue;
			stored = __le32_to_cpu(ckpt->crc);
			gen = __le64_to_cpu(ckpt->gen);
			ckpt->crc = 0;
			if (dmr_crc32(gen, sb_buf, DMR_BLOCK_SIZE) != stored)
				continue;	/* torn slot: leave for ckpt/repair */

			memcpy(ckpt->label, dev->label, DMR_LABEL_LEN);
			ckpt->crc = 0;
			ckpt->crc = __cpu_to_le32(dmr_crc32(gen, sb_buf,
							   DMR_BLOCK_SIZE));
			if (dmr_write_block(dev, smr->block_offset + local,
					    sb_buf) != 0) {
				fprintf(stderr,
					"Relabel checkpoint slot %d failed\n",
					slot);
				free(sb_buf);
				goto err;
			}
		}
		free(sb_buf);
	}

	if (dmr_sync_dev(dev))
		return -1;

	return 0;

err:
	dmr_msg(dev, 0, "Check and repair required\n");

	return -1;
}
