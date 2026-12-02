// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * Recovery checkpoint mirroring tunables. Both are 0644 so tests can switch
 * them at runtime without reloading the module.
 */
static bool ckpt_disable;
module_param(ckpt_disable, bool, 0644);
MODULE_PARM_DESC(ckpt_disable,
		 "Disable recovery checkpoint mirroring (0=on, 1=off)");

bool rtier_ckpt_disable(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.ckpt_disable);
}

void rtier_ckpt_disable_set(struct rtier_metadata *zmd, bool v)
{
	WRITE_ONCE(zmd->params.ckpt_disable, v);
}


static unsigned int ckpt_interval_ms = 60000;
module_param(ckpt_interval_ms, uint, 0644);
MODULE_PARM_DESC(ckpt_interval_ms,
		 "Minimum interval between recovery checkpoints in ms (0=no throttle)");

unsigned int rtier_ckpt_interval_ms(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.ckpt_interval_ms);
}

void rtier_ckpt_interval_ms_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.ckpt_interval_ms, v);
}


/*
 * Recovery checkpoint mirroring.
 *
 * The checkpoint is stored in the tertiary metadata zone (zone 0) of the
 * secondary (zoned) device, using device-local 4KB blocks: block 0 is the
 * tertiary super block, followed by two ping-pong slots (A then B). Each
 * slot (v2 layout) holds a checkpoint super block, a verbatim copy of the
 * chunk mapping table (nr_map_blocks blocks), a verbatim copy of the
 * shadow table (nr_shadow_blocks blocks) and the per-block CRC array in
 * its own blocks (one u32 per mirrored block). The CRC array moved out
 * of the 4KB checkpoint super block in v2, which removed the old
 * 896-map-block cap: the only bound is now the zone capacity.
 */

/* Number of 4KB blocks the per-block CRC array occupies. */
static inline unsigned int rtier_ckpt_nr_crc_blocks(
					unsigned int nr_map_blocks,
					unsigned int nr_shadow_blocks)
{
	return DIV_ROUND_UP(((unsigned long long)nr_map_blocks +
			     (unsigned long long)nr_shadow_blocks) * 4,
			    RTIER_BLOCK_SIZE);
}

/*
 * Per-block CRC entries: one u32 per mirrored block, 1024 per 4KB
 * page. The CRC array is one individually allocated page per block
 * (ckpt_crc_pages): every access MUST address it page by page. The
 * pages are not virtually contiguous - a single-page memset or a
 * linear index would write past the first page once the mirror
 * exceeds 1024 blocks (reachable: the v2 layout only bounds the
 * mirror by the tertiary zone capacity, ~8000 blocks), silently
 * corrupting whatever page follows in the direct map (no fault, no
 * report), and the verify path would then compare against the wrong
 * memory. Keep the index arithmetic next to the layout formula so
 * the two can never drift apart.
 */
#define RTIER_CKPT_CRC_ENTRIES		(RTIER_BLOCK_SIZE / sizeof(__le32))
#define RTIER_CKPT_CRC_ENTRIES_SHIFT	ilog2(RTIER_CKPT_CRC_ENTRIES)
#define RTIER_CKPT_CRC_ENTRIES_MASK	(RTIER_CKPT_CRC_ENTRIES - 1)

static_assert(RTIER_CKPT_CRC_ENTRIES * sizeof(__le32) == RTIER_BLOCK_SIZE,
	      "per-block CRC entries must fill one 4KB page exactly");

/* Number of 4KB blocks occupied by one checkpoint slot. */
static inline unsigned int rtier_ckpt_slot_blocks(
					unsigned int nr_map_blocks,
					unsigned int nr_shadow_blocks)
{
	return 1 + nr_map_blocks + nr_shadow_blocks +
		rtier_ckpt_nr_crc_blocks(nr_map_blocks, nr_shadow_blocks);
}

static inline unsigned int rtier_ckpt_slot_sb(unsigned int nr_map_blocks,
					      unsigned int nr_shadow_blocks,
					      unsigned int slot)
{
	if (slot == 0)
		return 1;
	return 1 + rtier_ckpt_slot_blocks(nr_map_blocks, nr_shadow_blocks);
}

static inline unsigned int rtier_ckpt_slot_map(unsigned int nr_map_blocks,
					       unsigned int nr_shadow_blocks,
					       unsigned int slot,
					       unsigned int i)
{
	return rtier_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot) +
		1 + i;
}

static inline unsigned int rtier_ckpt_slot_shadow(
					unsigned int nr_map_blocks,
					unsigned int nr_shadow_blocks,
					unsigned int slot, unsigned int i)
{
	return rtier_ckpt_slot_map(nr_map_blocks, nr_shadow_blocks, slot,
				   nr_map_blocks) + i;
}

static inline unsigned int rtier_ckpt_slot_crc(unsigned int nr_map_blocks,
					       unsigned int nr_shadow_blocks,
					       unsigned int slot,
					       unsigned int i)
{
	return rtier_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot) +
		1 + nr_map_blocks + nr_shadow_blocks + i;
}

/* Total number of blocks used by both checkpoint slots plus the tertiary SB. */
static inline unsigned int rtier_ckpt_nr_blocks(unsigned int nr_map_blocks,
						unsigned int nr_shadow_blocks)
{
	return 1 + 2 * rtier_ckpt_slot_blocks(nr_map_blocks,
					      nr_shadow_blocks);
}

/* True if the map changed since the last successful checkpoint write. */
static bool rtier_ckpt_pending(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->ckpt_committed_seq) !=
	       READ_ONCE(zmd->ckpt_done_seq);
}

static bool rtier_ckpt_throttled(struct rtier_metadata *zmd)
{
	if (!rtier_ckpt_interval_ms(zmd))
		return false;

	return time_before(jiffies,
			   zmd->ckpt_last_write +
			   msecs_to_jiffies(rtier_ckpt_interval_ms(zmd)));
}

/* Snapshot the in-memory map and shadow table into the private
 * checkpoint buffer. */
static void rtier_ckpt_copy_map(struct rtier_metadata *zmd)
{
	unsigned int i;
	unsigned int nr = zmd->nr_map_blocks + zmd->nr_shadow_blocks;

	for (i = 0; i < nr; i++)
		memcpy(page_address(zmd->ckpt_map_pages[i]),
		       zmd->map_mblk[i]->data, RTIER_BLOCK_SIZE);
}

/*
 * Fill the checkpoint super block from the current metadata state. The map
 * and shadow mirrors (and their per-block CRC array) must already be in
 * the private buffers.
 * @gen is the generation the slot being written will carry; it is not
 * committed to zmd until the write succeeds.
 */
static void rtier_ckpt_prepare(struct rtier_metadata *zmd, u64 gen)
{
	struct rtier_ckpt_super *ckpt = page_address(zmd->ckpt_sb_page);
	unsigned int nr = zmd->nr_map_blocks;
	unsigned int nr_shadow = zmd->nr_shadow_blocks;
	unsigned int nr_mirror = nr + nr_shadow;
	unsigned int i;

	memset(ckpt, 0, RTIER_BLOCK_SIZE);
	/* The CRC array is page-per-block, not one contiguous buffer. */
	for (i = 0; i < zmd->ckpt_nr_crc_blocks; i++)
		memset(page_address(zmd->ckpt_crc_pages[i]), 0,
		       RTIER_BLOCK_SIZE);

	ckpt->magic = cpu_to_le32(RTIER_CKPT_MAGIC);
	ckpt->version = cpu_to_le32(RTIER_CKPT_VER);
	ckpt->gen = cpu_to_le64(gen);
	ckpt->nr_chunks = cpu_to_le32(zmd->nr_chunks);
	ckpt->nr_map_blocks = cpu_to_le32(nr);
	ckpt->nr_shadow_blocks = cpu_to_le32(nr_shadow);
	ckpt->nr_bitmap_blocks = cpu_to_le32(zmd->nr_bitmap_blocks);
	ckpt->nr_reserved_seq = cpu_to_le32(zmd->nr_reserved_seq);
	ckpt->nr_meta_blocks = cpu_to_le32(zmd->nr_meta_blocks);
	/* SSD zone count (not a zone-id boundary), never
	 * rtier_nr_cache_zones(). */
	ckpt->nr_cache_zones = cpu_to_le32(zmd->nr_cache_zones);
	ckpt->zone_nr_blocks = cpu_to_le32(zmd->zone_nr_blocks);
	ckpt->nr_zoned_zones = cpu_to_le32(zmd->dev[1].nr_zones);
	export_uuid(ckpt->rtier_uuid, &zmd->uuid);
	memcpy(ckpt->label, zmd->label, BDEVNAME_SIZE);
	ckpt->timestamp = cpu_to_le64(ktime_get_real_seconds());

	for (i = 0; i < nr_mirror; i++) {
		__le32 *crcp = (__le32 *)page_address(
			zmd->ckpt_crc_pages[i >>
					  RTIER_CKPT_CRC_ENTRIES_SHIFT]);

		crcp[i & RTIER_CKPT_CRC_ENTRIES_MASK] =
			cpu_to_le32(crc32_le(0,
				page_address(zmd->ckpt_map_pages[i]),
				RTIER_BLOCK_SIZE));
	}

	ckpt->crc = 0;
	ckpt->crc = cpu_to_le32(crc32_le(gen, (u8 *)ckpt, RTIER_BLOCK_SIZE));
}

/* Read or write the map+shadow mirror of a slot with a few large
 * multi-page BIOs. */
static int rtier_ckpt_rdwr_map(struct rtier_metadata *zmd,
			       struct rtier_dev *smr, unsigned int slot,
			       enum req_op op)
{
	unsigned int nr = zmd->nr_map_blocks + zmd->nr_shadow_blocks;
	sector_t base = rtier_ckpt_slot_map(zmd->nr_map_blocks,
					    zmd->nr_shadow_blocks, slot, 0);
	unsigned int done = 0;
	int ret = 0;

	while (done < nr) {
		unsigned int chunk = min_t(unsigned int, nr - done, 256);
		struct bio *bio;
		unsigned int i;

		bio = bio_alloc(smr->bdev, chunk,
				op | REQ_SYNC | REQ_META | REQ_PRIO,
				GFP_NOIO);
		if (!bio)
			return -ENOMEM;
		bio->bi_iter.bi_sector = rtier_blk2sect(base + done);
		for (i = 0; i < chunk; i++)
			__bio_add_page(bio, zmd->ckpt_map_pages[done + i],
				       RTIER_BLOCK_SIZE, 0);
		ret = submit_bio_wait(bio);
		bio_put(bio);
		if (ret)
			break;
		done += chunk;
	}

	if (ret)
		rtier_check_bdev(smr);
	return ret;
}

/* Read or write the per-block CRC array of a slot. */
static int rtier_ckpt_rdwr_crc(struct rtier_metadata *zmd,
			       struct rtier_dev *smr, unsigned int slot,
			       enum req_op op)
{
	sector_t base = rtier_ckpt_slot_crc(zmd->nr_map_blocks,
					    zmd->nr_shadow_blocks, slot, 0);
	unsigned int nr = zmd->ckpt_nr_crc_blocks;
	unsigned int done = 0;
	int ret = 0;

	while (done < nr) {
		struct bio *bio;

		bio = bio_alloc(smr->bdev, 1,
				op | REQ_SYNC | REQ_META | REQ_PRIO,
				GFP_NOIO);
		if (!bio) {
			/* Same guard and return as rtier_ckpt_rdwr_map(): the
			 * checkpoint work runs on WQ_MEM_RECLAIM with GFP_NOIO,
			 * so an allocation failure is possible and must not
			 * fault. Not a device error - do not rtier_check_bdev(). */
			return -ENOMEM;
		}
		bio->bi_iter.bi_sector = rtier_blk2sect(base + done);
		__bio_add_page(bio, zmd->ckpt_crc_pages[done],
			       RTIER_BLOCK_SIZE, 0);
		ret = submit_bio_wait(bio);
		bio_put(bio);
		if (ret)
			break;
		done++;
	}

	if (ret)
		rtier_check_bdev(smr);
	return ret;
}

static int rtier_ckpt_write_map(struct rtier_metadata *zmd,
				struct rtier_dev *smr, unsigned int slot)
{
	return rtier_ckpt_rdwr_map(zmd, smr, slot, REQ_OP_WRITE);
}

/*
 * Write a full checkpoint slot: map and shadow mirrors, then the CRC
 * array, then a flush, then the checkpoint super block. This ordering
 * makes a torn write detectable: any crash before the SB write leaves
 * the old SB's generation over mirrors whose per-block CRC no longer
 * matches, so the slot is rejected and the other one is used.
 */
static int rtier_ckpt_write(struct rtier_metadata *zmd,
			    struct rtier_dev *smr, unsigned int slot)
{
	int ret;

	ret = rtier_ckpt_write_map(zmd, smr, slot);
	if (ret)
		return ret;

	ret = rtier_ckpt_rdwr_crc(zmd, smr, slot, REQ_OP_WRITE);
	if (ret)
		return ret;

	ret = blkdev_issue_flush(smr->bdev);
	if (ret)
		return ret;

	ret = rtier_rdwr_block(smr, REQ_OP_WRITE,
			       rtier_ckpt_slot_sb(zmd->nr_map_blocks,
						  zmd->nr_shadow_blocks, slot),
			       zmd->ckpt_sb_page);
	if (ret)
		return ret;

	/* Do not retire the old slot while this SB may still be volatile. */
	return blkdev_issue_flush(smr->bdev);
}

/*
 * Perform one full checkpoint write to the inactive slot. Called with no
 * metadata locks held; it takes the metadata write lock and the flush lock
 * briefly to snapshot the map and then submits I/O outside of them.
 * Serialized by ckpt_lock.
 */
static int rtier_ckpt_do(struct rtier_metadata *zmd)
{
	struct rtier_dev *smr = &zmd->dev[1];
	unsigned int slot;
	u64 gen, seq;
	int ret;

	if (rtier_bdev_is_dying(smr))
		return -EIO;

	mutex_lock(&zmd->ckpt_lock);

	/*
	 * mblk_sem locks out the target I/O path, mblk_flush_lock locks out
	 * reclaim (which updates the mapping table without taking mblk_sem).
	 * Both are needed for a consistent snapshot; the lock order matches
	 * rtier_flush_metadata().
	 */
	down_write(&zmd->mblk_sem);
	rtier_lock_flush(zmd);

	seq = zmd->ckpt_map_seq;
	if (READ_ONCE(zmd->flush_failed) ||
	    seq != zmd->ckpt_committed_seq) {
		rtier_unlock_flush(zmd);
		up_write(&zmd->mblk_sem);
		mutex_unlock(&zmd->ckpt_lock);
		return -EAGAIN;
	}
	slot = zmd->ckpt_slot ^ 1;
	gen = zmd->ckpt_gen + 1;
	rtier_ckpt_copy_map(zmd);

	rtier_unlock_flush(zmd);
	up_write(&zmd->mblk_sem);

	rtier_ckpt_prepare(zmd, gen);
	ret = rtier_ckpt_write(zmd, smr, slot);
	if (ret == 0) {
		/*
		 * Only commit the new slot and generation once the write has
		 * landed: on failure the previous slot must stay active so the
		 * next attempt does not overwrite the last good snapshot, and
		 * the pending state must survive so mirroring resumes.
		 */
		zmd->ckpt_slot = slot;
		WRITE_ONCE(zmd->ckpt_gen, gen);
		WRITE_ONCE(zmd->ckpt_done_seq, seq);
		WRITE_ONCE(zmd->ckpt_last_write, jiffies);
	} else {
		rtier_zmd_warn(zmd, "recovery checkpoint write failed %d",
			       ret);
	}

	mutex_unlock(&zmd->ckpt_lock);

	return ret;
}

/* Queue an asynchronous checkpoint write, honouring the throttle. */
void rtier_ckpt_schedule(struct rtier_metadata *zmd)
{
	if (!zmd->ckpt_enabled || rtier_ckpt_disable(zmd))
		return;
	if (!rtier_ckpt_pending(zmd))
		return;
	if (rtier_ckpt_throttled(zmd))
		return;

	queue_work(zmd->ckpt_wq, &zmd->ckpt_work);
}

static void rtier_ckpt_work(struct work_struct *work)
{
	struct rtier_metadata *zmd =
		container_of(work, struct rtier_metadata, ckpt_work);

	if (!zmd->ckpt_enabled || rtier_ckpt_disable(zmd))
		return;

	/* Retry failures or an uncommitted map at the next metadata flush,
	 * rather than spinning immediately when the throttle is disabled. */
	if (!rtier_ckpt_do(zmd))
		rtier_ckpt_schedule(zmd);
}

/*
 * Force a synchronous checkpoint write, bypassing the throttle. Used by the
 * target message interface and by suspend/dtr to persist a final checkpoint.
 * Returns -ENODEV when mirroring is not active, so that a caller such as
 * "dmsetup message <dev> 0 ckpt" cannot mistake "nothing was written" for
 * success.
 */
int rtier_ckpt_sync(struct rtier_metadata *zmd)
{
	if (!zmd->ckpt_enabled || rtier_ckpt_disable(zmd))
		return -ENODEV;

	return rtier_ckpt_do(zmd);
}

/* Cancel any queued asynchronous checkpoint write. */
void rtier_ckpt_cancel(struct rtier_metadata *zmd)
{
	if (zmd->ckpt_wq)
		cancel_work_sync(&zmd->ckpt_work);
}

/* Report the checkpoint mirroring state for rtier_status(). */
void rtier_ckpt_status(struct rtier_metadata *zmd, bool *enabled,
		       unsigned long long *gen, unsigned long long *age_ms)
{
	unsigned long last_write;

	/*
	 * Read the status fields locklessly. ckpt_enabled is only ever written
	 * in init/free, and ckpt_gen/ckpt_last_write only in the commit block
	 * of rtier_ckpt_do() (paired with WRITE_ONCE below). Taking ckpt_lock
	 * here would block a status query behind an in-flight checkpoint
	 * write, which can be slow or hang on a misbehaving device.
	 */
	*enabled = READ_ONCE(zmd->ckpt_enabled) && !rtier_ckpt_disable(zmd);
	*gen = READ_ONCE(zmd->ckpt_gen);
	last_write = READ_ONCE(zmd->ckpt_last_write);
	/*
	 * ULLONG_MAX means "no checkpoint written this session", so that the
	 * caller can distinguish it from a checkpoint that was just written
	 * (age 0).
	 */
	*age_ms = last_write ?
		jiffies_to_msecs(jiffies - last_write) : ULLONG_MAX;
}

/*
 * Free the checkpoint buffers. Mirroring is disabled and the workqueue
 * destroyed (which waits for a running or queued write) before any buffer is
 * released, so this may be called while a checkpoint write is in flight.
 */
void rtier_ckpt_free(struct rtier_metadata *zmd)
{
	unsigned int i;
	unsigned int nr = zmd->nr_map_blocks + zmd->nr_shadow_blocks;

	WRITE_ONCE(zmd->ckpt_enabled, false);

	if (zmd->ckpt_wq) {
		destroy_workqueue(zmd->ckpt_wq);
		zmd->ckpt_wq = NULL;
	}
	if (zmd->ckpt_map_pages) {
		for (i = 0; i < nr; i++) {
			if (zmd->ckpt_map_pages[i])
				__free_page(zmd->ckpt_map_pages[i]);
		}
		kfree(zmd->ckpt_map_pages);
		zmd->ckpt_map_pages = NULL;
	}
	if (zmd->ckpt_crc_pages) {
		for (i = 0; i < zmd->ckpt_nr_crc_blocks; i++) {
			if (zmd->ckpt_crc_pages[i])
				__free_page(zmd->ckpt_crc_pages[i]);
		}
		kfree(zmd->ckpt_crc_pages);
		zmd->ckpt_crc_pages = NULL;
	}
	if (zmd->ckpt_sb_page) {
		__free_page(zmd->ckpt_sb_page);
		zmd->ckpt_sb_page = NULL;
	}
}

/*
 * Geometry recorded in an on-disk checkpoint, used at mount time to decide
 * whether the mirror is up to date with the live device.
 */
struct rtier_ckpt_info {
	u64		gen;
	unsigned int	nr_cache_zones;
	unsigned int	zone_nr_blocks;
	unsigned int	nr_zoned_zones;
};

/* Read and validate one checkpoint slot's super block. */
static int rtier_ckpt_read_sb(struct rtier_metadata *zmd,
			      struct rtier_dev *smr, unsigned int slot,
			      struct rtier_ckpt_info *info)
{
	struct rtier_ckpt_super *ckpt = page_address(zmd->ckpt_sb_page);
	u32 stored, calc;
	u64 gen;
	int ret;

	ret = rtier_rdwr_block(smr, REQ_OP_READ,
			       rtier_ckpt_slot_sb(zmd->nr_map_blocks,
						  zmd->nr_shadow_blocks,
						  slot),
			       zmd->ckpt_sb_page);
	if (ret)
		return ret;

	if (le32_to_cpu(ckpt->magic) != RTIER_CKPT_MAGIC ||
	    le32_to_cpu(ckpt->version) != RTIER_CKPT_VER)
		return -EINVAL;

	gen = le64_to_cpu(ckpt->gen);
	stored = le32_to_cpu(ckpt->crc);
	ckpt->crc = 0;
	calc = crc32_le(gen, (u8 *)ckpt, RTIER_BLOCK_SIZE);
	if (calc != stored)
		return -EINVAL;

	/*
	 * The slot addresses were derived from zmd->nr_map_blocks and
	 * zmd->nr_shadow_blocks; a slot describing different sizes means
	 * we read at the wrong offset.
	 */
	if (le32_to_cpu(ckpt->nr_map_blocks) != zmd->nr_map_blocks ||
	    le32_to_cpu(ckpt->nr_shadow_blocks) != zmd->nr_shadow_blocks)
		return -EINVAL;

	info->gen = gen;
	info->nr_cache_zones = le32_to_cpu(ckpt->nr_cache_zones);
	info->zone_nr_blocks = le32_to_cpu(ckpt->zone_nr_blocks);
	info->nr_zoned_zones = le32_to_cpu(ckpt->nr_zoned_zones);
	return 0;
}

/*
 * Verify the per-block CRCs of a slot whose super block already validated.
 * This is what detects a torn write (mirror blocks written, super block not,
 * or the reverse): the CRC array in the slot will not match the mirror
 * blocks actually stored in that slot. Clobbers the private mirror and CRC
 * buffers, so it must only be called before mirroring starts.
 */
static int rtier_ckpt_verify_map(struct rtier_metadata *zmd,
				 struct rtier_dev *smr, unsigned int slot)
{
	unsigned int nr = zmd->nr_map_blocks + zmd->nr_shadow_blocks;
	unsigned int i;
	int ret;

	/* The super block of @slot must still be in the private buffer. */
	ret = rtier_ckpt_rdwr_crc(zmd, smr, slot, REQ_OP_READ);
	if (ret)
		return ret;
	ret = rtier_ckpt_rdwr_map(zmd, smr, slot, REQ_OP_READ);
	if (ret)
		return ret;

	for (i = 0; i < nr; i++) {
		/* Page-per-block CRC addressing, see the entry constants. */
		__le32 *crcp = (__le32 *)page_address(
			zmd->ckpt_crc_pages[i >>
					  RTIER_CKPT_CRC_ENTRIES_SHIFT]);

		if (crc32_le(0, page_address(zmd->ckpt_map_pages[i]),
			     RTIER_BLOCK_SIZE) !=
		    le32_to_cpu(crcp[i & RTIER_CKPT_CRC_ENTRIES_MASK]))
			return -EINVAL;
	}

	return 0;
}

static bool rtier_ckpt_map_empty(struct rtier_metadata *zmd)
{
	unsigned int i, e, chunk = 0;

	for (i = 0; i < zmd->nr_map_blocks && chunk < zmd->nr_chunks; i++) {
		struct rtier_map *map = zmd->map_mblk[i]->data;

		for (e = 0; e < RTIER_MAP_ENTRIES && chunk < zmd->nr_chunks;
		     e++, chunk++) {
			if (le32_to_cpu(map[e].dzone_id) != RTIER_MAP_UNMAPPED)
				return false;
		}
	}
	return true;
}

/*
 * Initialize the recovery checkpoint mirroring. Called after the mapping table
 * has been loaded. Failure to enable mirroring is not fatal: it degrades to
 * running without a checkpoint.
 */
void rtier_ckpt_init(struct rtier_metadata *zmd)
{
	struct rtier_dev *smr = &zmd->dev[1];
	struct rtier_ckpt_info info[2];
	struct dm_zone *zone0;
	int valid[2] = { 0, 0 };
	bool force = false;
	unsigned int i;
	int ret;

	/* Copy the module-parameter defaults first: this runs during
	 * metadata load (before rtier_ctr's per-domain copy), so the
	 * checkpoint switch and throttle are read from the target's own
	 * copy right away. */
	rtier_ckpt_params_ctr(zmd);

	WRITE_ONCE(zmd->ckpt_enabled, false);

	if (rtier_ckpt_disable(zmd))
		return;
	if (!(zmd->features & RTIER_FEAT_CKPT))
		return;

	/* R11: slot addresses derive from nr_map_blocks and
	 * nr_shadow_blocks, which must agree between the primary and
	 * tertiary super blocks. */
	if (zmd->ckpt_nr_map_blocks != zmd->nr_map_blocks ||
	    zmd->ckpt_nr_shadow_blocks != zmd->nr_shadow_blocks) {
		rtier_zmd_warn(zmd,
			       "checkpoint map size mismatch (%u/%u != %u/%u), disabling mirror",
			       zmd->ckpt_nr_map_blocks,
			       zmd->ckpt_nr_shadow_blocks,
			       zmd->nr_map_blocks, zmd->nr_shadow_blocks);
		return;
	}

	/*
	 * Both slots (SB + map mirror + shadow mirror + CRC array) plus
	 * the tertiary super block must fit in zone 0 of the secondary
	 * device: writing past it would land in a data zone. This is
	 * the only upper bound on the mirror size since the CRC array
	 * moved out of the 4KB checkpoint SB (the old 896-map-block
	 * cap is gone).
	 */
	if (rtier_ckpt_nr_blocks(zmd->nr_map_blocks,
				 zmd->nr_shadow_blocks) >
	    zmd->zone_nr_blocks) {
		rtier_zmd_warn(zmd,
			       "checkpoint does not fit in one zone (%u > %llu), disabling mirror",
			       rtier_ckpt_nr_blocks(zmd->nr_map_blocks,
						    zmd->nr_shadow_blocks),
			       (u64)zmd->zone_nr_blocks);
		return;
	}

	/* Zone 0 of the SMR device must be random (conventional). */
	zone0 = rtier_get(zmd, zmd->dev[1].zone_offset);
	if (!zone0 || !rtier_is_rnd(zone0)) {
		rtier_zmd_warn(zmd,
			       "SMR zone 0 not random, disabling mirror");
		return;
	}

	/* Allocate private buffers. */
	zmd->ckpt_nr_crc_blocks =
		rtier_ckpt_nr_crc_blocks(zmd->nr_map_blocks,
					 zmd->nr_shadow_blocks);
	zmd->ckpt_map_pages = kcalloc(zmd->nr_map_blocks +
					      zmd->nr_shadow_blocks,
				      sizeof(struct page *), GFP_NOIO);
	if (!zmd->ckpt_map_pages)
		goto out_nomem;
	for (i = 0; i < zmd->nr_map_blocks + zmd->nr_shadow_blocks; i++) {
		zmd->ckpt_map_pages[i] = alloc_page(GFP_NOIO);
		if (!zmd->ckpt_map_pages[i])
			goto out_nomem;
	}
	zmd->ckpt_crc_pages = kcalloc(zmd->ckpt_nr_crc_blocks,
				      sizeof(struct page *), GFP_NOIO);
	if (!zmd->ckpt_crc_pages)
		goto out_nomem;
	for (i = 0; i < zmd->ckpt_nr_crc_blocks; i++) {
		zmd->ckpt_crc_pages[i] = alloc_page(GFP_NOIO);
		if (!zmd->ckpt_crc_pages[i])
			goto out_nomem;
	}
	zmd->ckpt_sb_page = alloc_page(GFP_NOIO);
	if (!zmd->ckpt_sb_page)
		goto out_nomem;

	zmd->ckpt_wq = alloc_ordered_workqueue("rtier_ckpt_%s", WQ_MEM_RECLAIM,
					       zmd->label);
	if (!zmd->ckpt_wq)
		goto out_nomem;
	INIT_WORK(&zmd->ckpt_work, rtier_ckpt_work);

	/* Determine the active slot and generation. */
	for (i = 0; i < 2; i++) {
		ret = rtier_ckpt_read_sb(zmd, smr, i, &info[i]);
		valid[i] = (ret == 0);
	}

	/*
	 * Verify the map mirror of the slot we would keep. A torn write leaves
	 * a super block whose per-block CRC array does not match the map blocks
	 * in that slot; such a slot must not be treated as the current
	 * checkpoint. Check the highest generation first, then fall back.
	 */
	while (valid[0] || valid[1]) {
		unsigned int slot;

		if (valid[0] && valid[1])
			slot = (info[0].gen >= info[1].gen) ? 0 : 1;
		else
			slot = valid[0] ? 0 : 1;

		/* Re-read so the slot's CRC array is in the scratch buffer. */
		if (rtier_ckpt_read_sb(zmd, smr, slot, &info[slot]) == 0 &&
		    rtier_ckpt_verify_map(zmd, smr, slot) == 0)
			break;

		rtier_zmd_warn(zmd, "recovery checkpoint slot %u is torn",
			       slot);
		valid[slot] = 0;
	}

	if (valid[0] && valid[1])
		zmd->ckpt_slot = (info[0].gen >= info[1].gen) ? 0 : 1;
	else if (valid[0])
		zmd->ckpt_slot = 0;
	else
		zmd->ckpt_slot = 1;
	WRITE_ONCE(zmd->ckpt_gen,
		   valid[zmd->ckpt_slot] ? info[zmd->ckpt_slot].gen : 0);
	WRITE_ONCE(zmd->ckpt_last_write, 0);
	zmd->ckpt_map_seq = 0;
	zmd->ckpt_done_seq = 0;

	WRITE_ONCE(zmd->ckpt_enabled, true);

	/*
	 * Force a first checkpoint when there is no valid checkpoint yet, when
	 * a valid checkpoint is only the format-time empty one but the map is
	 * already populated, or when the checkpoint describes a different
	 * geometry (e.g. after a recovery onto a different-sized SSD).
	 */
	if (!valid[0] && !valid[1]) {
		force = true;
	} else if (zmd->ckpt_gen == 0 && !rtier_ckpt_map_empty(zmd)) {
		force = true;
	} else {
		struct rtier_ckpt_info *cur = &info[zmd->ckpt_slot];

		if (cur->nr_cache_zones != zmd->nr_cache_zones ||
		    cur->zone_nr_blocks != zmd->zone_nr_blocks ||
		    cur->nr_zoned_zones != zmd->dev[1].nr_zones)
			force = true;
	}

	rtier_zmd_info(zmd, "recovery checkpoint mirroring enabled");

	/*
	 * These are forced points: write immediately rather than waiting for
	 * the throttle window, so that the device is never left running for a
	 * minute with a missing or stale mirror.
	 */
	if (force) {
		zmd->ckpt_map_seq++;
		/* At this point the map came from the selected on-disk set,
		 * before promotion normalization and before I/O is enabled.
		 * Leave any dirty map to the first successful metadata commit. */
		if (list_empty(&zmd->mblk_dirty_list)) {
			zmd->ckpt_committed_seq = zmd->ckpt_map_seq;
			if (rtier_ckpt_do(zmd) != 0)
				rtier_zmd_warn(zmd,
				       "initial recovery checkpoint write failed");
		}
	}

	return;

out_nomem:
	rtier_zmd_warn(zmd,
		       "not enough memory for checkpoint mirroring, disabling mirror");
	rtier_ckpt_free(zmd);
}

void rtier_ckpt_params_ctr(struct rtier_metadata *zmd)
{
	rtier_ckpt_disable_set(zmd, ckpt_disable);
	rtier_ckpt_interval_ms_set(zmd, ckpt_interval_ms);
}
