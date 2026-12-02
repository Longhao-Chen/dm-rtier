// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"
#include "dm-rtier-meta-gen.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * Check super block.
 */
static int rtier_check_sb(struct rtier_metadata *zmd, struct rtier_sb *dsb,
			bool tertiary)
{
	struct rtier_super *sb = dsb->sb;
	struct rtier_dev *dev = dsb->dev;
	unsigned int nr_meta_zones, nr_data_zones;
	u32 crc, stored_crc;
	u64 gen, sb_block;

	if (le32_to_cpu(sb->magic) != RTIER_MAGIC) {
		rtier_dev_err(dev, "Invalid meta magic (needed 0x%08x, got 0x%08x)",
			    RTIER_MAGIC, le32_to_cpu(sb->magic));
		return -ENXIO;
	}

	zmd->sb_version = le32_to_cpu(sb->version);
	if (zmd->sb_version != RTIER_META_VER) {
		rtier_dev_err(dev, "Invalid meta version (needed %d, got %d)",
			    RTIER_META_VER, zmd->sb_version);
		return -EINVAL;
	}

	gen = le64_to_cpu(sb->gen);
	stored_crc = le32_to_cpu(sb->crc);
	sb->crc = 0;
	crc = crc32_le(gen, (unsigned char *)sb, RTIER_BLOCK_SIZE);
	if (crc != stored_crc) {
		rtier_dev_err(dev, "Invalid checksum (needed 0x%08x, got 0x%08x)",
			    crc, stored_crc);
		return -ENXIO;
	}

	sb_block = le64_to_cpu(sb->sb_block);
	/*
	 * The tertiary super block position is derived (always zone 0 of the
	 * zoned device), so its on-disk sb_block is informational only: a
	 * recovery onto a different-sized SSD changes the zone-id boundary and
	 * therefore the value format wrote. Skip the position check for it.
	 */
	if (!tertiary &&
	    sb_block != (u64)dsb->zone->id << zmd->zone_nr_blocks_shift) {
		rtier_dev_err(dev, "Invalid superblock position (is %llu expected %llu)",
			    sb_block, (u64)dsb->zone->id << zmd->zone_nr_blocks_shift);
		return -EINVAL;
	}

	/*
	 * Geometry contract, validated for *every* copy including the
	 * tertiary one: the check used to sit after the tertiary early-return
	 * below, so a tertiary super block with a different (or unusable) zone
	 * size was silently accepted.
	 */
	/*
	 * Zone size cross-check. The super block position is itself a
	 * function of the zone size, so by the time this runs the geometry
	 * that located this block is already proven consistent with it -
	 * this check exists to *diagnose* a geometry that is only
	 * coincidentally addressable, and to reject a non-zoned secondary
	 * device whose format never recorded a zone size (there is no
	 * hardware zone size to fall back on there).
	 *
	 * A zoned secondary device must keep tolerating 0: every super
	 * block written before this field existed has 0 in what was then
	 * reserved padding, and its zone size is taken from the hardware
	 * anyway. Rejecting it would lock out every pre-existing device.
	 */
	{
		unsigned int sb_znb = le32_to_cpu(sb->zone_nr_blocks);

		if (!sb_znb &&
		    (zmd->dev[1].flags & RTIER_BDEV_REGULAR)) {
			rtier_dev_err(dev, "Super block does not record the zone size "
				    "(the secondary device is not zoned; reformat with a zone size)");
			zmd->sb_geom_violation = true;
			return -EINVAL;
		}
		if (sb_znb && sb_znb != (unsigned int)zmd->zone_nr_blocks) {
			rtier_dev_err(dev, "Zone size mismatch (super block %u blocks, running %u)",
				    sb_znb, (unsigned int)zmd->zone_nr_blocks);
			zmd->sb_geom_violation = true;
			return -EINVAL;
		}
	}

	{
		uuid_t sb_uuid;

		import_uuid(&sb_uuid, sb->rtier_uuid);
		if (uuid_is_null(&sb_uuid)) {
			rtier_dev_err(dev, "NULL DM-Rtier uuid");
			return -ENXIO;
		} else if (uuid_is_null(&zmd->uuid)) {
			uuid_copy(&zmd->uuid, &sb_uuid);
		} else if (!uuid_equal(&zmd->uuid, &sb_uuid)) {
			rtier_dev_err(dev, "mismatching DM-Rtier uuid, is %pUl expected %pUl",
				    &sb_uuid, &zmd->uuid);
			return -ENXIO;
		}
		/*
		 * The on-disk label is a 32-byte field that dmradm writes
		 * NUL-terminated (labels are capped at 31 characters). It
		 * is untrusted input: a CRC-valid super block from a
		 * foreign writer or crafted metadata may fill all 32
		 * bytes without a NUL, and running strlen()/strcmp() on
		 * it would over-read the field - the fortified strlen()
		 * panics inside the constructor on the 33rd byte
		 * (module reference leak, reboot required). Validate the
		 * field bounded instead and refuse the malformed label:
		 * a NUL-less label violates the format's own writer
		 * contract, so refusing beats guessing (the same
		 * discipline as the torn-set loader).
		 */
		if (!memchr(sb->rtier_label, 0, BDEVNAME_SIZE)) {
			rtier_dev_err(dev, "Invalid DM-Rtier label "
				      "(not NUL-terminated)");
			return -ENXIO;
		}
		if (!zmd->label[0]) {
			memcpy(zmd->label, sb->rtier_label, BDEVNAME_SIZE);
			/* Belt-and-braces: keep the in-memory name a valid
			 * C string even when a conforming label's NUL
			 * sits at the very last byte. */
			zmd->label[BDEVNAME_SIZE - 1] = '\0';
		} else if (memcmp(zmd->label, sb->rtier_label,
				   BDEVNAME_SIZE)) {
			if (tertiary) {
				/*
				 * The tertiary super block is a redundant
				 * identity mirror on the zoned device: a
				 * crash between dmradm relabel's multi-
				 * block writes (primary/secondary first,
				 * tertiary last) can leave it with the
				 * previous label while the pair already
				 * carries the new one. The pair is the
				 * authoritative identity (a set-level
				 * label mismatch merely marks that set
				 * bad and the load-time set recovery
				 * heals it) and the uuid check above
				 * already binds both devices to one
				 * target, so a stale tertiary label is
				 * tolerated with a warning instead of
				 * refusing the load - refusing would
				 * strand the target until a manual
				 * relabel rerun.
				 */
				rtier_dev_warn(dev, "Tertiary DM-Rtier "
					       "label mismatch (is %.*s "
					       "expected %.*s) - "
					       "tolerated, run dmradm "
					       "relabel to converge",
					       BDEVNAME_SIZE,
					       sb->rtier_label,
					       BDEVNAME_SIZE, zmd->label);
			} else {
				rtier_dev_err(dev,
					     "mismatching DM-Rtier label, "
					     "is %.*s expected %.*s",
					     BDEVNAME_SIZE, sb->rtier_label,
					     BDEVNAME_SIZE, zmd->label);
				return -ENXIO;
			}
		}
		import_uuid(&dev->uuid, sb->dev_uuid);
		if (uuid_is_null(&dev->uuid)) {
			rtier_dev_err(dev, "NULL device uuid");
			return -ENXIO;
		}

		if (tertiary) {
			/*
			 * The tertiary super block is authoritative for the
			 * feature flags (notably the recovery checkpoint bit).
			 * Its nr_map_blocks is saved so the checkpoint slot
			 * addresses derived from it can be cross-checked (R11).
			 */
			zmd->features = le32_to_cpu(sb->features);
			zmd->ckpt_nr_map_blocks = le32_to_cpu(sb->nr_map_blocks);
			zmd->ckpt_nr_shadow_blocks =
				le32_to_cpu(sb->nr_shadow_blocks);

			/*
			 * Generation number should be 0, but it doesn't
			 * really matter if it isn't.
			 */
			if (gen != 0)
				rtier_dev_warn(dev, "Invalid generation %llu",
					    gen);
			return 0;
		}
	}

	/*
	 * Format-time capacity headroom, preserved across superblock rewrites.
	 * Only the primary/secondary super blocks are authoritative for it: the
	 * tertiary copy is not updated by a recovery onto a different-sized
	 * SSD, and latching its value here would let the next metadata flush
	 * write a stale headroom into the primary set.
	 */
	zmd->headroom_zones = le32_to_cpu(sb->headroom_zones);

	nr_meta_zones = (le32_to_cpu(sb->nr_meta_blocks) + zmd->zone_nr_blocks - 1)
		>> zmd->zone_nr_blocks_shift;
	if (!nr_meta_zones || nr_meta_zones >= zmd->nr_cache_zones) {
		rtier_dev_err(dev, "Invalid number of metadata blocks");
		return -ENXIO;
	}

	/*
	 * The metadata set must hold the super block, the map, the shadow
	 * table and every bitmap: a smaller nr_meta_blocks would let the
	 * bitmap addressing run past the metadata area and the set
	 * recovery copy would not copy the tail.
	 */
	if (le32_to_cpu(sb->nr_meta_blocks) <
	    1 + le32_to_cpu(sb->nr_map_blocks) +
	    le32_to_cpu(sb->nr_shadow_blocks) +
	    le32_to_cpu(sb->nr_bitmap_blocks)) {
		rtier_dev_err(dev, "Invalid number of metadata blocks");
		return -ENXIO;
	}

	if (!le32_to_cpu(sb->nr_reserved_seq) ||
	    le32_to_cpu(sb->nr_reserved_seq) >= (zmd->nr_useable_zones - nr_meta_zones)) {
		rtier_dev_err(dev, "Invalid number of reserved sequential zones");
		return -ENXIO;
	}

	/*
	 * Check the sum before subtracting: when the metadata and reserved
	 * zones exceed nr_useable_zones the unsigned subtraction below would
	 * wrap around and accept an oversized nr_chunks (upstream lacks this
	 * check).
	 */
	if ((nr_meta_zones * 2 + le32_to_cpu(sb->nr_reserved_seq)) >
	    zmd->nr_useable_zones) {
		rtier_dev_err(dev, "Invalid number of metadata and reserved zones");
		return -ENXIO;
	}

	nr_data_zones = zmd->nr_useable_zones -
		(nr_meta_zones * 2 + le32_to_cpu(sb->nr_reserved_seq));
	if (le32_to_cpu(sb->nr_chunks) > nr_data_zones) {
		rtier_dev_err(dev, "Invalid number of chunks %u / %u",
			    le32_to_cpu(sb->nr_chunks), nr_data_zones);
		return -ENXIO;
	}

	/*
	 * The mapping table block count must match the chunk count exactly
	 * (the shared formula, same check as the shadow count below and as
	 * the tool's dmr_check_sb()). A smaller nr_map_blocks would make
	 * rtier_load_mapping() write past the end of its block array; a
	 * larger one would leave NULL holes in the array that
	 * rtier_ckpt_copy_map() dereferences unconditionally (ctr-context
	 * NULL deref). Upstream lacks this check.
	 */
	if (le32_to_cpu(sb->nr_map_blocks) !=
	    DIV_ROUND_UP(le32_to_cpu(sb->nr_chunks), RTIER_MAP_ENTRIES)) {
		rtier_dev_err(dev, "Invalid number of map blocks %u for %u chunks",
			    le32_to_cpu(sb->nr_map_blocks),
			    le32_to_cpu(sb->nr_chunks));
		return -ENXIO;
	}

	/*
	 * The shadow table block count must match the shared source
	 * formula (dm-rtier-tier-shadow.h): nr_chunks entries of 4
	 * bytes each, rounded up to 4KB blocks. Same check in the tool
	 * (dmr_check_sb()).
	 */
	if (le32_to_cpu(sb->nr_shadow_blocks) !=
	    rtier_shadow_nr_blocks(le32_to_cpu(sb->nr_chunks))) {
		rtier_dev_err(dev, "Invalid number of shadow blocks %u for %u chunks",
			    le32_to_cpu(sb->nr_shadow_blocks),
			    le32_to_cpu(sb->nr_chunks));
		return -ENXIO;
	}

	/*
	 * The zone bitmap block count must match the geometry-derived
	 * stride (one range per zone id), the same formula as the tool's
	 * dmr_check_sb(). The count is informational for runtime
	 * addressing (dm-rtier-bitmap.c derives the stride from the map
	 * and shadow counts and the zone id), but a shrunk value used to
	 * load silently and was then echoed back by every flush and
	 * checkpoint write while dmradm --check rejected the same super
	 * block - reject it here for kernel/tool parity.
	 */
	if (le32_to_cpu(sb->nr_bitmap_blocks) !=
	    zmd->nr_zones * zmd->zone_nr_bitmap_blocks) {
		rtier_dev_err(dev, "Invalid number of bitmap blocks %u (expected %u)",
			    le32_to_cpu(sb->nr_bitmap_blocks),
			    zmd->nr_zones * zmd->zone_nr_bitmap_blocks);
		return -ENXIO;
	}

	/* OK */
	zmd->nr_meta_blocks = le32_to_cpu(sb->nr_meta_blocks);
	zmd->nr_reserved_seq = le32_to_cpu(sb->nr_reserved_seq);
	zmd->nr_chunks = le32_to_cpu(sb->nr_chunks);
	zmd->nr_map_blocks = le32_to_cpu(sb->nr_map_blocks);
	zmd->nr_shadow_blocks = le32_to_cpu(sb->nr_shadow_blocks);
	zmd->nr_bitmap_blocks = le32_to_cpu(sb->nr_bitmap_blocks);
	zmd->nr_meta_zones = nr_meta_zones;
	zmd->nr_data_zones = nr_data_zones;

	return 0;
}

/*
 * Read the first or second super block from disk.
 */
static int rtier_read_sb(struct rtier_metadata *zmd, struct rtier_sb *sb, int set)
{
	rtier_zmd_debug(zmd, "read superblock set %d dev %pg block %llu",
		      set, sb->dev->bdev, sb->block);

	return rtier_rdwr_block(sb->dev, REQ_OP_READ,
			      sb->block, sb->mblk->page);
}

/*
 * Determine the position of the secondary super blocks on disk.
 * This is used only if a corruption of the primary super block
 * is detected.
 */
static int rtier_lookup_secondary_sb(struct rtier_metadata *zmd)
{
	unsigned int zone_nr_blocks = zmd->zone_nr_blocks;
	struct rtier_mblock *mblk;
	unsigned int zone_id = zmd->sb[0].zone->id;
	int i;

	/* Allocate a block */
	mblk = rtier_alloc_mblock(zmd, 0);
	if (!mblk)
		return -ENOMEM;

	zmd->sb[1].mblk = mblk;
	zmd->sb[1].sb = mblk->data;

	/* Bad first super block: search for the second one. The metadata
	 * sets live on the regular device, so the search domain is its
	 * emulated zone count (nr_cache_zones), not the SMR side - the
	 * SMR conventional zones are in the sequential pool and, on a
	 * purely sequential SMR, would stop the search before the real
	 * secondary super block.
	 */
	zmd->sb[1].block = zmd->sb[0].block + zone_nr_blocks;
	zmd->sb[1].zone = rtier_get(zmd, zone_id + 1);
	zmd->sb[1].dev = zmd->sb[0].dev;
	for (i = 1; i < zmd->nr_cache_zones; i++) {
		if (rtier_read_sb(zmd, &zmd->sb[1], 1) != 0)
			break;
		if (le32_to_cpu(zmd->sb[1].sb->magic) == RTIER_MAGIC)
			return 0;
		/* Advance block and zone in lockstep: the zone must track
		 * the block. Deriving it from the current zone (not from
		 * the loop index) keeps them together - the index lags the
		 * block by one and breaks rtier_check_sb()'s position check
		 * on metadata sets spanning more than one zone. */
		zmd->sb[1].block += zone_nr_blocks;
		zmd->sb[1].zone = rtier_get(zmd, zmd->sb[1].zone->id + 1);
	}

	rtier_free_mblock(zmd, mblk);
	zmd->sb[1].mblk = NULL;
	zmd->sb[1].zone = NULL;
	zmd->sb[1].dev = NULL;

	return -EIO;
}

/*
 * Read a super block from disk.
 */
static int rtier_get_sb(struct rtier_metadata *zmd, struct rtier_sb *sb, int set)
{
	struct rtier_mblock *mblk;
	int ret;

	/* Allocate a block */
	mblk = rtier_alloc_mblock(zmd, 0);
	if (!mblk)
		return -ENOMEM;

	sb->mblk = mblk;
	sb->sb = mblk->data;

	/* Read super block */
	ret = rtier_read_sb(zmd, sb, set);
	if (ret) {
		rtier_free_mblock(zmd, mblk);
		sb->mblk = NULL;
		return ret;
	}

	return 0;
}

/*
 * Recover a metadata set.
 */
static int rtier_recover_mblocks(struct rtier_metadata *zmd, unsigned int dst_set)
{
	unsigned int src_set = dst_set ^ 0x1;
	struct page *page;
	int i, ret;

	rtier_dev_warn(zmd->sb[dst_set].dev,
		     "Metadata set %u invalid: recovering", dst_set);

	if (dst_set == 0)
		zmd->sb[0].block = rtier_start_block(zmd, zmd->sb[0].zone);
	else
		zmd->sb[1].block = rtier_start_block(zmd, zmd->sb[1].zone);

	page = alloc_page(GFP_NOIO);
	if (!page)
		return -ENOMEM;

	/* Copy metadata blocks */
	for (i = 1; i < zmd->nr_meta_blocks; i++) {
		ret = rtier_rdwr_block(zmd->sb[src_set].dev, REQ_OP_READ,
				     zmd->sb[src_set].block + i, page);
		if (ret)
			goto out;
		ret = rtier_rdwr_block(zmd->sb[dst_set].dev, REQ_OP_WRITE,
				     zmd->sb[dst_set].block + i, page);
		if (ret)
			goto out;
	}

	/* Finalize with the super block */
	if (!zmd->sb[dst_set].mblk) {
		zmd->sb[dst_set].mblk = rtier_alloc_mblock(zmd, 0);
		if (!zmd->sb[dst_set].mblk) {
			ret = -ENOMEM;
			goto out;
		}
		zmd->sb[dst_set].sb = zmd->sb[dst_set].mblk->data;
	}

	/*
	 * Recovered copy: the destination gets the source's content and one
	 * generation below it (staggered arithmetic), so a later load keeps
	 * preferring the intact source set and the C-regime generation
	 * delta of exactly 1 is restored. A zero source generation
	 * (never-flushed format state) recovers to zero: equal generations,
	 * identical content - the loader's tie branch accepts it.
	 */
	ret = rtier_write_sb(zmd, dst_set,
			     rtier_meta_recover_gen(
				     le64_to_cpu(zmd->sb[src_set].sb->gen)));
out:
	__free_pages(page, 0);

	return ret;
}

/*
 * Byte-compare the two metadata sets' mblocks (blocks 1..nr_meta_blocks-1,
 * skipping the super blocks, which legitimately differ). Returns true when
 * identical; false on any difference or read error. Only meaningful when
 * both sets carry equal super block generations: staggered-generation
 * disks never reach it, while equal-generation (legacy / fresh-format /
 * post-repair) disks must pass it to load - a difference there means a
 * crash partially overwrote one set with a batch that was never committed,
 * and neither set may be trusted.
 */
static bool rtier_meta_sets_identical(struct rtier_metadata *zmd)
{
	struct page *p0, *p1;
	bool same = true;
	unsigned int b;

	p0 = alloc_page(GFP_NOIO);
	p1 = alloc_page(GFP_NOIO);
	if (!p0 || !p1) {
		if (p0)
			__free_page(p0);
		if (p1)
			__free_page(p1);
		return false;
	}

	for (b = 1; b < zmd->nr_meta_blocks; b++) {
		if (rtier_rdwr_block(zmd->sb[0].dev, REQ_OP_READ,
				     zmd->sb[0].block + b, p0) ||
		    rtier_rdwr_block(zmd->sb[1].dev, REQ_OP_READ,
				     zmd->sb[1].block + b, p1)) {
			same = false;
			break;
		}
		if (memcmp(page_address(p0), page_address(p1),
			   RTIER_BLOCK_SIZE)) {
			same = false;
			break;
		}
	}

	__free_page(p0);
	__free_page(p1);
	return same;
}

/*
 * Load the super blocks and select the active metadata set.
 */
int rtier_load_sb(struct rtier_metadata *zmd)
{
	bool sb_good[2] = {false, false};
	u64 sb_gen[2] = {0, 0};
	int ret;

	if (!zmd->sb[0].zone) {
		rtier_zmd_err(zmd, "Primary super block zone not set");
		return -ENXIO;
	}

	/* Read and check the primary super block */
	zmd->sb[0].block = rtier_start_block(zmd, zmd->sb[0].zone);
	zmd->sb[0].dev = zmd->sb[0].zone->dev;
	ret = rtier_get_sb(zmd, &zmd->sb[0], 0);
	if (ret) {
		rtier_dev_err(zmd->sb[0].dev, "Read primary super block failed");
		return ret;
	}

	ret = rtier_check_sb(zmd, &zmd->sb[0], false);

	/*
	 * A CRC-valid super block that violates the geometry contract is not
	 * corruption: the set-recovery fallback below looks for a usable
	 * copy of *damaged* metadata, and running it here would only replace
	 * this precise diagnosis with whatever the lookup fails with
	 * (observed as a misleading -EIO). Report the contract violation.
	 */
	if (zmd->sb_geom_violation)
		return ret;

	/* Read and check secondary super block */
	if (ret == 0) {
		sb_good[0] = true;
		if (!zmd->sb[1].zone) {
			unsigned int zone_id =
				zmd->sb[0].zone->id + zmd->nr_meta_zones;

			zmd->sb[1].zone = rtier_get(zmd, zone_id);
		}
		zmd->sb[1].block = rtier_start_block(zmd, zmd->sb[1].zone);
		zmd->sb[1].dev = zmd->sb[0].dev;
		ret = rtier_get_sb(zmd, &zmd->sb[1], 1);
	} else
		ret = rtier_lookup_secondary_sb(zmd);

	if (ret) {
		/*
		 * rtier_lookup_secondary_sb() clears sb[1].dev on failure, so
		 * the secondary device may be unknown at this point. Do not
		 * dereference it: this is reached whenever a device carries no
		 * valid metadata at all (e.g. a foreign or blank device).
		 * sb[0].dev is always set here, so report against it instead.
		 */
		rtier_dev_err(zmd->sb[1].dev ? : zmd->sb[0].dev,
			      "Read secondary super block failed");
		return ret;
	}

	ret = rtier_check_sb(zmd, &zmd->sb[1], false);
	if (ret == 0)
		sb_good[1] = true;

	/* Use highest generation sb first */
	if (!sb_good[0] && !sb_good[1]) {
		rtier_zmd_err(zmd, "No valid super block found");
		return -EIO;
	}

	if (sb_good[0])
		sb_gen[0] = le64_to_cpu(zmd->sb[0].sb->gen);
	else {
		ret = rtier_recover_mblocks(zmd, 0);
		if (ret) {
			rtier_dev_err(zmd->sb[0].dev,
				    "Recovery of superblock 0 failed");
			return -EIO;
		}
		/* Latch the generation the recovery actually wrote. */
		sb_gen[0] = le64_to_cpu(zmd->sb[0].sb->gen);
	}

	if (sb_good[1])
		sb_gen[1] = le64_to_cpu(zmd->sb[1].sb->gen);
	else {
		ret = rtier_recover_mblocks(zmd, 1);

		if (ret) {
			rtier_dev_err(zmd->sb[1].dev,
				    "Recovery of superblock 1 failed");
			return -EIO;
		}
		sb_gen[1] = le64_to_cpu(zmd->sb[1].sb->gen);
	}

	/*
	 * Staggered-generation selection (dm-rtier-meta-gen.h): use the
	 * set with the strictly higher generation - the log commits one
	 * generation above the primary and the primary completes two above
	 * its own value, so at every crash point the higher set is a
	 * complete committed batch and the two sets never tie.
	 *
	 * Equal generations are the legacy / transitional state (any
	 * pre-stagger flush, a fresh format, an offline repair copy, or a
	 * recovery that had nothing to advance). The permanent tie branch
	 * then requires the two sets to be byte-identical; a difference
	 * means a crash tore one of them and loading either could silently
	 * mix two batches - refuse instead of guessing.
	 */
	if (sb_gen[0] == sb_gen[1]) {
		bool identical = rtier_meta_sets_identical(zmd);

		if (!identical) {
			rtier_zmd_err(zmd,
				      "Equal-generation metadata sets "
				      "differ (torn by a crash?): refusing "
				      "to load - run dmradm check/repair");
			return -EIO;
		}
		rtier_dev_debug(zmd->sb[0].dev,
				"Equal-generation metadata sets identical "
				"(legacy state)");
	}
	{
		int sel = rtier_meta_choose(sb_gen[0], sb_gen[1], true);

		zmd->sb_gen = sb_gen[sel];
		zmd->mblk_primary = sel;
	}

	rtier_dev_debug(zmd->sb[zmd->mblk_primary].dev,
		      "Using super block %u (gen %llu)",
		      zmd->mblk_primary, zmd->sb_gen);

	{
		int i;
		struct rtier_sb *sb;

		sb = kzalloc_obj(struct rtier_sb);
		if (!sb)
			return -ENOMEM;
		for (i = 1; i < zmd->nr_devs; i++) {
			sb->block = 0;
			sb->zone = rtier_get(zmd, zmd->dev[i].zone_offset);
			sb->dev = &zmd->dev[i];
			if (!rtier_is_meta(sb->zone)) {
				rtier_dev_err(sb->dev,
					    "Tertiary super block zone %u not marked as metadata zone",
					    sb->zone->id);
				ret = -EINVAL;
				goto out_kfree;
			}
			ret = rtier_get_sb(zmd, sb, i + 1);
			if (ret) {
				rtier_dev_err(sb->dev,
					    "Read tertiary super block failed");
				/*
				 * rtier_get_sb() already released and NULLed
				 * sb->mblk on a read failure, and never
				 * allocated one on -ENOMEM - a second free
				 * here would hit NULL (or a stale pointer
				 * from a previous loop round).
				 */
				goto out_kfree;
			}
			ret = rtier_check_sb(zmd, sb, true);
			rtier_free_mblock(zmd, sb->mblk);
			if (ret == -EINVAL)
				goto out_kfree;
		}
out_kfree:
		kfree(sb);
	}
	return ret;
}
