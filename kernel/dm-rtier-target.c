// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier.h"

#include <linux/module.h>
#include <linux/xarray.h>
#include <linux/debugfs.h>

#ifdef CONFIG_RTIER_TRACE
#include "dm-rtier-trace-state.h"
#include "dm-rtier-trace.h"
#endif

#define	DM_MSG_PREFIX		"rtier"

#define RTIER_MIN_BIOS		8192

/*
 * Test-only fault injection (the tier_debug_* family convention): when
 * set, the next rtier_check_bdev() on any device marks it dying, which
 * makes the dying-device paths constructible from userspace - the
 * real triggers (media-change check_events, queue dying at device
 * removal) are unreachable on stacked/dm devices, so the discard
 * worker's finish path, the workers' DYING early-returns and the
 * -EIO write rejection were previously untestable (see t22). This is
 * a debug knob only: it must never be set outside the test suite, and
 * the suite restores it via set_module_param.
 */
static unsigned int tier_debug_bdev_dying;
module_param(tier_debug_bdev_dying, uint, 0644);
MODULE_PARM_DESC(tier_debug_bdev_dying,
		 "Debug: force the next rtier_check_bdev() to mark the device dying");


/*
 * Zone BIO context.
 */
struct rtier_bioctx {
	struct rtier_dev		*dev;
	struct dm_zone		*zone;
	struct bio		*bio;
	struct rtier_target	*fua_target; /* only set for REQ_FUA */
	refcount_t		ref;
	int			write_slot;
};

/*
 * Chunk work descriptor.
 *
 * The is_inline flag implements the INLINE marker protocol of the
 * bio hot path: while it is set, the
 * chunk's BIOs are processed inline in the submitter context (fast
 * path) and any concurrent BIO for the same chunk must only
 * bio_list_add() and must NEVER queue_work() the chunk work - the
 * inline handler performs the hand-over when it finishes. "Queued"
 * is not "waiting": a BIO queued while the fast path runs can be
 * picked up by the worker the moment the hand-over queues the work,
 * so queue_work() during the inline window would break the
 * per-chunk serialization that sequential-zone write pointer
 * advancement depends on.
 *
 * Locking: the per-chunk state
 * (bio_list, is_inline, the reference decrement) is serialized by
 * the per-cw spinlock; the chunk tree (an xarray) is looked up
 * lock-free (xa_load is RCU-safe) and only written by the atomic
 * xa_cmpxchg (creation) and xa_erase (final put). The reference
 * count is incremented with refcount_inc_not_zero() under no lock
 * (the RCU read-side keeps the object alive until the increment
 * either succeeds or fails - a failed increment means the object is
 * being torn down and the caller retries the lookup). The put side
 * runs under cw->lock; when it hits zero it releases the lock,
 * erases the tree entry and frees the cw via kfree_rcu() so any
 * concurrent lock-free lookup holds a valid object for its whole
 * critical section. This is the corrected successor of the first
 * split attempt (a missing spin_unlock on the worker
 * finalize deadlocked - see rtier_chunk_work()).
 */

/*
 * Number of chunk-tree shards. Each shard is its own xarray with its
 * own internal spinlock (xa_lock): the per-bio chunk-work create
 * (xa_cmpxchg) and teardown (xa_erase) hammer that lock, so splitting
 * the tree divides the nj8 contention by this count. A power of two
 * keeps the chunk -> shard map a cheap mask.
 */
#define RTIER_CHUNK_TREE_SHARDS	32

struct dm_chunk_work {
	struct work_struct	work;
	refcount_t		refcount;
	struct rtier_target	*target;
	unsigned int		chunk;
	struct bio_list		bio_list;
	bool			is_inline;
	spinlock_t		lock;
	struct rcu_head		rcu;
};

/*
 * Inline fast-path processing outcome of rtier_handle_bio_fastpath().
 * The two DEFER outcomes only report the hand-back (unwind + queue
 * the bio at the list head + per-bio reference): the queue_work()
 * hand-over, the is_inline clear and the creation-reference put are
 * all done exactly once by the finalize in rtier_queue_chunk_work()
 * (the single hand-over point).
 */
enum rtier_inline_result {
	RTIER_INLINE_DONE,	/* bio fully processed inline */
	RTIER_INLINE_DEFER,	/* handed back; the finalize hands over */
};

/*
 * Target descriptor.
 */
#define RTIER_MAX_CTR_PARAMS	18
#define RTIER_CTR_PARAM_LEN	64

struct rtier_target {
	struct dm_dev		**ddev;
	unsigned int		nr_ddevs;

	unsigned int		flags;

	/*
	 * ctr-time key=value parameter overrides, echoed verbatim by
	 * STATUSTYPE_TABLE so "dmsetup table" -> reload round-trips the
	 * overrides. Runtime "param" messages change
	 * the live values in rtier_metadata but never touch this table
	 * snapshot, so a reload reverts to the ctr-time overrides (or
	 * the global defaults when the table carries none).
	 */
	char			ctr_params[RTIER_MAX_CTR_PARAMS]
						[RTIER_CTR_PARAM_LEN];
	unsigned int		nr_ctr_params;

	/*
	 * ctr zone_size_mb= for a non-zoned secondary device, 0 when
	 * absent. Parsed before rtier_fixup_devices() (which needs the
	 * zone size to derive the zone layout) - the generic key=value
	 * loop runs far too late for that.
	 */
	unsigned int		zone_size_mb;

	/*
	 * Where the effective zone size came from (RTIER_ZONE_SZ_*), set by
	 * rtier_fixup_devices(). Attested by the status geometry segment:
	 * a wrong geometry is otherwise indistinguishable from a blank or
	 * foreign device (the super block position is derived from the
	 * zone size, so the read just fails elsewhere).
	 */
	unsigned int		zone_size_src;

	/* Zoned block device information */
	struct rtier_dev		*dev;

	/* For metadata handling */
	struct rtier_metadata     *metadata;

	/* Per-target heat debugfs file; removed in dtr
	 * BEFORE rtier_promote_dtr() frees the heat array. */
	struct dentry		*heat_debugfs;

	/* For chunk work: sharded xarray, looked up lock-free and only
	 * written via xa_cmpxchg/xa_erase; the per-chunk state lives
	 * under each cw's own spinlock (see struct dm_chunk_work). The
	 * shards split the xarray's internal mutation lock so the
	 * per-bio create/teardown does not contend on a single lock. */
	struct xarray		chunk_rxtree[RTIER_CHUNK_TREE_SHARDS];
	struct workqueue_struct *chunk_wq;

	/*
	 * Bio hot-path accounting (status debug segment "bio-path").
	 * Plain WRITE_ONCE counters, one increment per BIO at its
	 * outcome point: benign-race diagnostics, never read for
	 * correctness.
	 * fast = processed inline, slow = processed by the worker
	 * without an inline attempt, defer/defer_write = read/write
	 * inline attempts handed to the worker. inline_us is the
	 * cumulative ktime spent inside the inline handler, paid only
	 * by the fast path.
	 */
	unsigned long long	bio_fast;
	unsigned long long	bio_slow;
	unsigned long long	bio_defer;
	unsigned long long	bio_defer_write;
	u64			bio_inline_us;

	/*
	 * Chunk-work lifecycle accounting (status debug segment
	 * "cw-work", appended after "bio-path"): create = a new cw was
	 * allocated and published (xa_cmpxchg won), reuse = a bio found
	 * an existing cw (xa_load hit), collide = a fresh cw lost the
	 * xa_cmpxchg race and was freed without publication, destroy =
	 * a cw's refcount hit zero and its xarray entry was erased.
	 * create/reuse/collide answer "is the chunk work churned per
	 * bio or amortised across them"; destroy is the teardown
	 * cross-check. Plain WRITE_ONCE counters, benign-race
	 * diagnostics (never read for correctness).
	 */
	unsigned long long	cw_create;
	unsigned long long	cw_reuse;
	unsigned long long	cw_collide;
	unsigned long long	cw_destroy;

	/*
	 * Path B per-chunk reader/writer high-water marks (status debug
	 * segment "pathb", appended after "cw-work", tokens readers-hi /
	 * writers-hi): the peak number of concurrent inline readers and
	 * pending writers on any one chunk. Maintained with a benign-race
	 * READ_ONCE/WRITE_ONCE max-update (a concurrent update may be
	 * lost, only the high water mark is a diagnostic). readers_peak
	 * == 0 means read sharing never took effect; writers_peak > 1
	 * means writer contention.
	 */
	unsigned int		readers_peak;
	unsigned int		writers_peak;

	/* For cloned BIOs to zones */
	struct bio_set		bio_set;

	/* For flush */
	spinlock_t		flush_lock;
	struct bio_list		flush_list;
	struct delayed_work	flush_work;
	struct workqueue_struct *flush_wq;
};

/*
 * Map a chunk to its chunk-tree shard. The mapping is stable (it only
 * depends on the chunk id), so the cw stored in a shard is always
 * erased from that same shard.
 */
static inline struct xarray *rtier_chunk_xa(struct rtier_target *rtier,
					    unsigned int chunk)
{
	return &rtier->chunk_rxtree[chunk % RTIER_CHUNK_TREE_SHARDS];
}

static void rtier_queue_flush_bio(struct rtier_target *rtier, struct bio *bio)
{
	unsigned long flags;

	/* A completed FUA write may arrive from lower BIO endio. */
	spin_lock_irqsave(&rtier->flush_lock, flags);
	bio_list_add(&rtier->flush_list, bio);
	spin_unlock_irqrestore(&rtier->flush_lock, flags);
	mod_delayed_work(rtier->flush_wq, &rtier->flush_work, 0);
}

/*
 * Target BIO completion.
 */
static inline void rtier_bio_endio(struct bio *bio, blk_status_t status)
{
	struct rtier_bioctx *bioctx =
		dm_per_bio_data(bio, sizeof(struct rtier_bioctx));

	if (status != BLK_STS_OK && bio->bi_status == BLK_STS_OK)
		bio->bi_status = status;
	if (bioctx->dev && bio->bi_status != BLK_STS_OK)
		bioctx->dev->flags |= RTIER_CHECK_BDEV;

	if (refcount_dec_and_test(&bioctx->ref)) {
		struct dm_zone *zone = bioctx->zone;

		if (zone) {
			if (bio->bi_status != BLK_STS_OK &&
			    bio_op(bio) == REQ_OP_WRITE &&
			    rtier_is_seq(zone))
				set_bit(RTIER_SEQ_WRITE_ERR, &zone->flags);
			rtier_deactivate_zone(zone);
		}
		if (unlikely((bio->bi_opf & REQ_FUA) && !bio->bi_status))
			rtier_queue_flush_bio(bioctx->fua_target, bio);
		else
			bio_endio(bio);
	}
}

/*
 * Completion callback for an internally cloned target BIO. This terminates the
 * target BIO when there are no more references to its context.
 */
static void rtier_clone_endio(struct bio *clone)
{
	struct rtier_bioctx *bioctx = clone->bi_private;
	blk_status_t status = clone->bi_status;

	/* A write has one destination; read clones can span both devices. */
	if (bioctx->write_slot)
		rtier_data_write_end(bioctx->dev->metadata, bioctx->write_slot, status);
	bio_put(clone);
	rtier_bio_endio(bioctx->bio, status);
}

/*
 * Issue a clone of a target BIO. The clone may only partially process the
 * original target BIO.
 */
static int rtier_submit_bio(struct rtier_target *rtier, struct dm_zone *zone,
			  struct bio *bio, sector_t chunk_block,
			  unsigned int nr_blocks)
{
	struct rtier_bioctx *bioctx =
		dm_per_bio_data(bio, sizeof(struct rtier_bioctx));
	struct rtier_dev *dev = zone->dev;
	struct bio *clone;

	if (dev->flags & RTIER_BDEV_DYING)
		return -EIO;

	clone = bio_alloc_clone(dev->bdev, bio, GFP_NOIO, &rtier->bio_set);
	if (!clone)
		return -ENOMEM;


	bioctx->dev = dev;
	clone->bi_iter.bi_sector =
		rtier_start_sect(rtier->metadata, zone) + rtier_blk2sect(chunk_block);
	clone->bi_iter.bi_size = rtier_blk2sect(nr_blocks) << SECTOR_SHIFT;
	clone->bi_end_io = rtier_clone_endio;
	clone->bi_private = bioctx;
	/* The target-level postflush covers both the data and its map. */
	clone->bi_opf &= ~REQ_FUA;

	bio_advance(bio, clone->bi_iter.bi_size);

	refcount_inc(&bioctx->ref);
	if (bio_op(clone) == REQ_OP_WRITE)
		bioctx->write_slot = rtier_data_write_start(zone);
	submit_bio_noacct(clone);

	if (bio_op(bio) == REQ_OP_WRITE && rtier_is_seq(zone))
		zone->wp_block += nr_blocks;

	return 0;
}

/*
 * Zero out pages of discarded blocks accessed by a read BIO.
 */
static void rtier_handle_read_zero(struct rtier_target *rtier, struct bio *bio,
				 sector_t chunk_block, unsigned int nr_blocks)
{
	unsigned int size = nr_blocks << RTIER_BLOCK_SHIFT;

	/* Clear nr_blocks */
	swap(bio->bi_iter.bi_size, size);
	zero_fill_bio(bio);
	swap(bio->bi_iter.bi_size, size);

	bio_advance(bio, size);
}

/*
 * Process a read BIO.
 */
static int rtier_handle_read(struct rtier_target *rtier, struct dm_zone *zone,
			   struct bio *bio, struct rtier_bitmap_pins *pins)
{
	struct rtier_metadata *zmd = rtier->metadata;
	sector_t chunk_block = rtier_chunk_block(zmd, rtier_bio_block(bio));
	unsigned int nr_blocks = rtier_bio_blocks(bio);
	sector_t end_block = chunk_block + nr_blocks;
	struct dm_zone *rzone, *bzone;
	int ret;

	/* Read into unmapped chunks need only zeroing the BIO buffer */
	if (!zone) {
		zero_fill_bio(bio);
		return 0;
	}

	DMDEBUG("(%s): READ chunk %llu -> %s zone %u, block %llu, %u blocks",
		rtier_metadata_label(zmd),
		(unsigned long long)rtier_bio_chunk(zmd, bio),
		(rtier_is_cache(zone) ? "CACHE" : "SEQ"),
		zone->id,
		(unsigned long long)chunk_block, nr_blocks);

	/* Check block validity to determine the read location */
	bzone = zone->bzone;
	while (chunk_block < end_block) {
		nr_blocks = 0;
		/*
		 * The wp gate is a fast-path bound: for a healthy hardware
		 * sequential zone nothing at or after the write pointer can
		 * be valid. A read-only/offline zone reports wp == -1 and
		 * its wp_block is clamped to 0, so the gate would skip the
		 * bitmap entirely and zero-fill live data. Order them
		 * bitmap-authoritative (the same rescue rule that keeps the
		 * mapping readable).
		 */
		if (rtier_is_cache(zone) || rtier_is_seq_soft(zone) ||
		    rtier_is_readonly(zone) || rtier_is_offline(zone) ||
		    chunk_block < zone->wp_block) {
			/* Test block validity in the data zone */
			ret = rtier_block_valid(zmd, zone, chunk_block, pins);
			if (ret < 0)
				return ret;
			if (ret > 0) {
				/* Read data zone blocks */
				nr_blocks = ret;
				rzone = zone;
			}
		}

		/*
		 * No valid blocks found in the data zone.
		 * Check the buffer zone, if there is one.
		 */
		if (!nr_blocks && bzone) {
			ret = rtier_block_valid(zmd, bzone, chunk_block, pins);
			if (ret < 0)
				return ret;
			if (ret > 0) {
				/* Read buffer zone blocks */
				nr_blocks = ret;
				rzone = bzone;
			}
		}

		if (nr_blocks) {
			/* Valid blocks found: read them */
			nr_blocks = min_t(unsigned int, nr_blocks,
					  end_block - chunk_block);
			ret = rtier_submit_bio(rtier, rzone, bio,
					     chunk_block, nr_blocks);
			if (ret)
				return ret;
			chunk_block += nr_blocks;
		} else {
			/* No valid block: zeroout the current BIO block */
			rtier_handle_read_zero(rtier, bio, chunk_block, 1);
			chunk_block++;
		}
	}

	return 0;
}

/*
 * Write blocks directly in a data zone, at the write pointer.
 * If a buffer zone is assigned, invalidate the blocks written
 * in place.
 */
static int rtier_handle_direct_write(struct rtier_target *rtier,
				   struct dm_zone *zone, struct bio *bio,
				   sector_t chunk_block,
				   unsigned int nr_blocks,
				   struct rtier_bitmap_pins *pins)
{
	struct rtier_metadata *zmd = rtier->metadata;
	struct dm_zone *bzone = zone->bzone;
	int ret;

	if (rtier_is_readonly(zone))
		return -EROFS;

	/* Submit write */
	ret = rtier_submit_bio(rtier, zone, bio, chunk_block, nr_blocks);
	if (ret)
		return ret;

	/*
	 * Validate the blocks in the data zone and invalidate
	 * in the buffer zone, if there is one.
	 */
	ret = rtier_validate_blocks(zmd, zone, chunk_block, nr_blocks, pins);
	if (ret == 0 && bzone)
		ret = rtier_invalidate_blocks(zmd, bzone, chunk_block,
					      nr_blocks, pins);

	return ret;
}

/*
 * Write blocks in the buffer zone of @zone.
 * If no buffer zone is assigned yet, get one.
 * Called with @zone write locked.
 */
static int rtier_handle_buffered_write(struct rtier_target *rtier,
				     struct dm_zone *zone, struct bio *bio,
				     sector_t chunk_block,
				     unsigned int nr_blocks,
				     struct rtier_bitmap_pins *pins)
{
	struct rtier_metadata *zmd = rtier->metadata;
	struct dm_zone *bzone;
	int ret;

	/*
	 * Read-only rescue: a chunk mapped to a zone that degraded after
	 * the last mount stays readable, but no new data may be buffered
	 * for it. Mirror the direct-write check; reclaim can still copy
	 * existing buffer data to a writable zone and free this one.
	 */
	if (rtier_is_readonly(zone))
		return -EROFS;

	/* Get the buffer zone. One will be allocated if needed */
	bzone = rtier_get_chunk_buffer(zmd, zone);
	if (IS_ERR(bzone))
		return PTR_ERR(bzone);

	if (rtier_is_readonly(bzone))
		return -EROFS;

	/* Submit write */
	ret = rtier_submit_bio(rtier, bzone, bio, chunk_block, nr_blocks);
	if (ret)
		return ret;

	/*
	 * Validate the blocks in the buffer zone
	 * and invalidate in the data zone. Unreachable for software
	 * sequential zones (they write direct, never buffer).
	 */
	ret = rtier_validate_blocks(zmd, bzone, chunk_block, nr_blocks,
				     pins);
	if (ret == 0 && chunk_block < zone->wp_block)
		ret = rtier_invalidate_blocks(zmd, zone, chunk_block,
					      nr_blocks, pins);

	return ret;
}

/*
 * Process a write BIO.
 */
static int rtier_handle_write(struct rtier_target *rtier, struct dm_zone *zone,
			    struct bio *bio, struct rtier_bitmap_pins *pins)
{
	struct rtier_metadata *zmd = rtier->metadata;
	sector_t chunk_block = rtier_chunk_block(zmd, rtier_bio_block(bio));
	unsigned int nr_blocks = rtier_bio_blocks(bio);

	if (!zone)
		return -ENOSPC;

	DMDEBUG("(%s): WRITE chunk %llu -> %s zone %u, block %llu, %u blocks",
		rtier_metadata_label(zmd),
		(unsigned long long)rtier_bio_chunk(zmd, bio),
		(rtier_is_cache(zone) ? "CACHE" : "SEQ"),
		zone->id,
		(unsigned long long)chunk_block, nr_blocks);

	if (rtier_is_cache(zone) || rtier_is_seq_soft(zone) ||
	    chunk_block == zone->wp_block) {
		/*
		 * zone is a cache/software-sequential zone (random write)
		 * or it is a hardware sequential zone
		 * and the BIO is aligned to the zone write pointer:
		 * direct write the zone.
		 */
		return rtier_handle_direct_write(rtier, zone, bio,
					       chunk_block, nr_blocks, pins);
	}

	/*
	 * This is an unaligned write in a sequential zone:
	 * use buffered write.
	 */
	return rtier_handle_buffered_write(rtier, zone, bio, chunk_block,
					 nr_blocks, pins);
}

/*
 * Process a discard BIO.
 */
static int rtier_handle_discard(struct rtier_target *rtier, struct dm_zone *zone,
			      struct bio *bio, bool preflight,
			      struct rtier_bitmap_pins *pins)
{
	struct rtier_metadata *zmd = rtier->metadata;
	struct dm_zone *szone = NULL;
	sector_t block = rtier_bio_block(bio);
	unsigned int nr_blocks = rtier_bio_blocks(bio);
	sector_t chunk_block = rtier_chunk_block(zmd, block);
	int ret = 0;

	/* For unmapped chunks, there is nothing to do */
	if (!zone)
		return 0;

	if (rtier_is_readonly(zone))
		return -EROFS;

	DMDEBUG("(%s): DISCARD chunk %llu -> zone %u, block %llu, %u blocks",
		rtier_metadata_label(rtier->metadata),
		(unsigned long long)rtier_bio_chunk(zmd, bio),
		zone->id,
		(unsigned long long)chunk_block, nr_blocks);

	/*
	 * Shadow hit-rate observation for cache-resident chunks, before
	 * the cache bitmap invalidation: counts the discard exactly once
	 * (a P4 defer below returns before the count; the worker replay
	 * counts) and pins the chunk's shadow (lookup -> pin atomic
	 * inside). A discard does NOT kill the shadow
	 * (a mixed workload would lose every shadow instantly); the
	 * deleted blocks are mirrored into the shadow bitmap instead
	 * so that a later zero-writeback eviction cannot resurrect
	 * them. The metadata read lock is held by rtier_handle_bio()
	 * around this whole chunk work; with a shadow hit, the flush
	 * lock is nested (reclaim-commit discipline) so that the
	 * cache and shadow bitmap invalidations below land in the
	 * same flush batch - a crash between the two would otherwise
	 * leave a state where the eviction reads the shadow bitmap
	 * and resurrects deleted blocks.
	 */
	if (rtier_is_cache(zone)) {
		szone = rtier_promote_cache_discard(zmd,
						    rtier_bio_chunk(zmd,
								    bio),
						    preflight, pins);
		if (IS_ERR(szone)) {
			/* P4: the shadow
			 * bitmap was cold, hand the bio to the worker
			 * with nothing invalidated and no flush lock
			 * taken. */
			ret = PTR_ERR(szone);
			goto out;
		}
		/*
		 * Exactly one discard observation: a P4 preflight defer
		 * returned above (the worker replay counts), while an
		 * inline success and the worker path count here.
		 */
		rtier_promote_discard_observed(zmd);
		if (szone)
			rtier_lock_flush(zmd);
	}

	/* A cold bitmap on any copy must leave all copies unchanged. The
	 * inline path already owns the exact pages via its preflight. */
	if (!pins && (zone->bzone || szone)) {
		struct dm_zone *data = zone;

		if (rtier_is_seq(zone) && chunk_block >= zone->wp_block)
			data = NULL;
		ret = rtier_discard_blocks_all(zmd, data, zone->bzone, szone,
					       chunk_block, nr_blocks);
		if (szone) {
			rtier_deactivate_zone(szone);
			rtier_unlock_flush(zmd);
		}
		return ret;
	}

	if (rtier_is_cache(zone) || rtier_is_seq_soft(zone) ||
	    chunk_block < zone->wp_block)
		ret = rtier_invalidate_blocks(zmd, zone, chunk_block,
					      nr_blocks, pins);
	if (ret == 0 && zone->bzone)
		ret = rtier_invalidate_blocks(zmd, zone->bzone,
					    chunk_block, nr_blocks, pins);

	if (szone) {
		/*
		 * Mirror the deleted blocks into the shadow bitmap. A
		 * shadow-side invalidation error is propagated: the
		 * authoritative cache bitmap was already cleared, so a
		 * silent success would leave the eviction able to
		 * resurrect the deleted blocks (P1 torn).
		 */
		if (ret == 0)
			ret = rtier_promote_cache_discard_end(zmd, szone,
							      chunk_block,
							      nr_blocks,
							      pins);
		else
			rtier_deactivate_zone(szone);
		rtier_unlock_flush(zmd);
	}

out:
	return ret;
}

/*
 * Process a BIO.
 */
static void rtier_handle_bio(struct rtier_target *rtier, struct dm_chunk_work *cw,
			   struct bio *bio)
{
	struct rtier_bioctx *bioctx =
		dm_per_bio_data(bio, sizeof(struct rtier_bioctx));
	struct rtier_metadata *zmd = rtier->metadata;
	struct dm_zone *zone;
	int ret;

	rtier_lock_metadata(zmd);

	/*
	 * Get the data zone mapping the chunk. There may be no
	 * mapping for read and discard. If a mapping is obtained,
	 + the zone returned will be set to active state.
	 */
	zone = rtier_get_chunk_mapping(zmd, rtier_bio_chunk(zmd, bio),
				     bio_op(bio), false, NULL);
	if (IS_ERR(zone)) {
		ret = PTR_ERR(zone);
		goto out;
	}

	/* Process the BIO */
	if (zone) {
		rtier_activate_zone(zone);
		bioctx->zone = zone;
		/*
		 * One observation per bio: the mapping path no longer
		 * observes, so a bio deferred to this worker cannot be
		 * counted on the inline attempt and again here.
		 */
		rtier_promote_bio_observe(zmd, zone, zone->chunk,
					  bio_op(bio));
	}

	switch (bio_op(bio)) {
	case REQ_OP_READ:
		ret = rtier_handle_read(rtier, zone, bio, NULL);
		break;
	case REQ_OP_WRITE:
		ret = rtier_handle_write(rtier, zone, bio, NULL);
		break;
	case REQ_OP_DISCARD:
	case REQ_OP_WRITE_ZEROES:
		ret = rtier_handle_discard(rtier, zone, bio, false, NULL);
		break;
	default:
		DMERR("(%s): Unsupported BIO operation 0x%x",
		      rtier_metadata_label(rtier->metadata), bio_op(bio));
		ret = -EIO;
	}

	/*
	 * Release the chunk mapping. This will check that the mapping
	 * is still valid, that is, that the zone used still has valid blocks.
	 */
	if (zone)
		rtier_put_chunk_mapping(zmd, zone);
out:
	rtier_bio_endio(bio, errno_to_blk_status(ret));

	rtier_unlock_metadata(zmd);
}

/*
 * Increment a chunk reference counter.
 */
static inline void rtier_get_chunk_work(struct dm_chunk_work *cw)
{
	/*
	 * Fourth increment point: unlike the three
	 * lock-free refcount_inc_not_zero() sites, every caller here
	 * already holds a live reference (the bio or the queued work), so
	 * refcount is always >= 1. A hand-over bug would saturate the
	 * refcount (0xC0000000) and leak the cw rather than free it early
	 * - the safe failure mode, which is why this stays a plain
	 * refcount_inc() and not inc_not_zero().
	 */
	refcount_inc(&cw->refcount);
}

/*
 * Decrement a chunk work reference count; the caller holds cw->lock.
 * On zero the lock is released, the xarray entry erased and the cw
 * freed after a grace period (kfree_rcu covers any lock-free lookup
 * still holding the pointer). Returns true when the cw was released
 * (lock dropped, object must not be touched), false when it still
 * lives and the caller keeps the lock - EVERY caller must pair the
 * false return with spin_unlock(&cw->lock): the first split attempt
 * missed exactly that pairing on the worker finalize and deadlocked
 * the whole chunk path.
 */
static bool rtier_put_chunk_work_locked(struct dm_chunk_work *cw)
{
	if (refcount_dec_and_test(&cw->refcount)) {
		spin_unlock(&cw->lock);
		WARN_ON(!bio_list_empty(&cw->bio_list));
		xa_erase(rtier_chunk_xa(cw->target, cw->chunk), cw->chunk);
		WRITE_ONCE(cw->target->cw_destroy, cw->target->cw_destroy + 1);
		kfree_rcu(cw, rcu);
		return true;
	}

	return false;
}

/*
 * Inline (fast path) processing of a BIO, executed in the submitter
 * context instead of the chunk worker. This is the D1/D2b shape of the
 * hot path: the inline path never performs
 * any I/O it has to wait for. The get_chunk_mapping preflight refuses
 * the two submit-then-wait spots (P1/P6) with -EAGAIN, and every
 * bitmap block the bio may touch is pinned into the metadata cache by
 * the preflight below (the range law: pin to the zone end, because the
 * validity scan reads to the zone end) - with the references held, all
 * rtier_get_mblock() calls inside are pure cache hits.
 *
 * On failure of either, the bio is handed to the worker WITHOUT any
 * partial processing (the pinning runs before rtier_handle_read, the
 * bi_iter is untouched), so the worker replay is lossless and sees
 * exactly the historical slow path (preflight false).
 *
 * DEFER only reports the hand-back. cw is NULL for the path-B read
 * (the read creates no chunk work): the defer exit then queues nothing
 * here and the caller creates a cw on the spot (§4.5). For a write
 * (cw non-NULL) the defer exit queues onto that cw and the hand-over
 * (queue_work + is_inline clear + creation-reference put) happens
 * exactly once in the rtier_queue_chunk_work() finalize.
 */
static enum rtier_inline_result rtier_handle_bio_fastpath(struct rtier_target *rtier,
							  struct dm_chunk_work *cw,
							  struct bio *bio)
{
	struct rtier_bioctx *bioctx =
		dm_per_bio_data(bio, sizeof(struct rtier_bioctx));
	struct rtier_metadata *zmd = rtier->metadata;
	/*
	 * One shared pin pool for the dzone, bzone and shadow bitmap
	 * blocks: the capacity bound covers their sum, and a single
	 * struct keeps the stack frame of this inline path below the
	 * kernel frame-size warning.
	 */
	struct rtier_bitmap_pins pins = { .nr = 0 };
	enum req_op op = bio_op(bio);
	sector_t chunk_block;
	struct dm_zone *zone;
	int ret;

	/* A previous split can have left its lower clone on this task's
	 * bio_list. Do not block a later split behind a flush that is
	 * draining that clone: the submitter must get to unwind first. */
	if (!rtier_try_lock_metadata(zmd))
		goto defer;

	chunk_block = rtier_chunk_block(zmd, rtier_bio_block(bio));

	zone = rtier_get_chunk_mapping(zmd, rtier_bio_chunk(zmd, bio),
				     op, true, &pins);
	if (zone == ERR_PTR(-EAGAIN)) {
		/* Defer exit 1 (P1/P2/P6): the mapping was not
		 * obtained, nothing was activated for the bio context,
		 * bioctx->zone is still NULL (P2 unwinds its own
		 * activation inside). No unwind besides the metadata
		 * unlock. */
		rtier_unlock_metadata(zmd);
		goto defer;
	}
	if (IS_ERR(zone)) {
		ret = PTR_ERR(zone);
		goto out_endio;
	}

	if (zone) {
		/* Same activation bookkeeping as the worker path */
		rtier_activate_zone(zone);
		bioctx->zone = zone;

		/*
		 * D2b shape checks: the
		 * buffered write path (P5, not yet inline) and the
		 * sequential discard path always defer. A direct
		 * write's bitmap touch set equals the read one (the
		 * dzone validate plus the bzone invalidate).
		 */
		if (op == REQ_OP_WRITE && rtier_is_seq(zone) &&
		    chunk_block != zone->wp_block)
			goto defer_unwind;
		if ((op == REQ_OP_DISCARD || op == REQ_OP_WRITE_ZEROES) &&
		    !rtier_is_cache(zone))
			goto defer_unwind;

		/*
		 * Preflight pinning (P3). The zone is active and
		 * per-chunk serialization holds, so zone->bzone is
		 * stable here. Pin the dzone range; only pin the bzone
		 * range if the dzone pinning succeeded (a bzone failure
		 * defers and releases the dzone pins too).
		 */
		if (!rtier_bitmap_pins_acquire(zmd, zone, chunk_block,
					       &pins) ||
		    (zone->bzone &&
		     !rtier_bitmap_pins_acquire(zmd, zone->bzone,
						chunk_block, &pins)))
			goto defer_unwind;

		switch (op) {
		case REQ_OP_READ:
			ret = rtier_handle_read(rtier, zone, bio, &pins);
			break;
		case REQ_OP_WRITE:
			ret = rtier_handle_write(rtier, zone, bio, &pins);
			break;
		case REQ_OP_DISCARD:
		case REQ_OP_WRITE_ZEROES:
			ret = rtier_handle_discard(rtier, zone, bio, true,
						   &pins);
			break;
		default:
			ret = -EIO;
		}
		if (ret == -EAGAIN) {
			/* P4 (shadow bitmap cold inside the discard
			 * path): nothing was invalidated. */
			rtier_bitmap_pins_release(zmd, &pins);
			goto defer_unwind_late;
		}

		/*
		 * Exactly one observation per bio, after all inline defer
		 * decisions and before the mapping is put. The chunk comes
		 * from the dzone: rtier_handle_*() has advanced the bio
		 * iter, so rtier_bio_chunk() would be wrong here.
		 */
		rtier_promote_bio_observe(zmd, zone, zone->chunk, op);

		rtier_bitmap_pins_release(zmd, &pins);
		rtier_put_chunk_mapping(zmd, zone);
	} else {
		/* Unmapped chunk: reads zero-fill, discards are no-ops
		 * (discard bios carry no data pages - zero-filling them
		 * would be an oops); writes cannot get here (they
		 * allocate a zone on the mapping path). */
		if (op == REQ_OP_READ)
			ret = rtier_handle_read(rtier, zone, bio, &pins);
		else
			ret = 0;
	}

out_endio:
	rtier_bio_endio(bio, errno_to_blk_status(ret));
	rtier_unlock_metadata(zmd);

	return RTIER_INLINE_DONE;

defer_unwind_late:
	/*
	 * Defer exit 2 (P4 form): the bio context activation was
	 * taken above and the pins were already released by the
	 * caller branch; unwind the two activations in the safe
	 * order (put first at refcount 2 - the lru branch, never the
	 * free branch - then the explicit deactivate).
	 */
	bioctx->zone = NULL;
	rtier_put_chunk_mapping(zmd, zone);
	rtier_deactivate_zone(zone);
	rtier_unlock_metadata(zmd);
	goto defer;

defer_unwind:
	rtier_bitmap_pins_release(zmd, &pins);
	/*
	 * Defer exit 2: unwind the two activations (get_chunk_mapping
	 * +1 and the bioctx +1) in the reference order that keeps the
	 * free branch unreachable: put_chunk_mapping first (refcount
	 * 2 -> 1, the lru branch is taken, never the free branch,
	 * whose sequential-zone reset is a submit+wait - W6), then
	 * the explicit deactivate (1 -> 0). The opposite order would
	 * make put see the last reference and could free an empty
	 * sequential zone inline. bioctx->zone is cleared first so no
	 * later completion can touch the stale zone.
	 */
	bioctx->zone = NULL;
	rtier_put_chunk_mapping(zmd, zone);
	rtier_deactivate_zone(zone);
	rtier_unlock_metadata(zmd);
	goto defer;

defer:
	/*
	 * Single hand-back point: queue the untouched bio at the list
	 * head (before the BIOs that arrived while the fast path ran,
	 * preserving arrival order) and take the per-bio reference
	 * (the slow-path accounting). The queue_work hand-over is the
	 * finalize's job - doing it here too would double-put the
	 * creation reference. With a cw (write path) the cw is the one
	 * this fast path just created, so it cannot go away while its
	 * creation reference is outstanding; without a cw (read path,
	 * path B) the caller creates one on the spot (§4.5) - nothing
	 * to queue onto here.
	 */
	if (cw) {
		spin_lock(&cw->lock);
		bio_list_add_head(&cw->bio_list, bio);
		rtier_get_chunk_work(cw);
		spin_unlock(&cw->lock);
	}

	return RTIER_INLINE_DEFER;
}

/*
 * Chunk BIO work function.
 */
static void rtier_chunk_work(struct work_struct *work)
{
	struct dm_chunk_work *cw = container_of(work, struct dm_chunk_work, work);
	struct rtier_target *rtier = cw->target;
	atomic_t *writers = rtier_chunk_writers(rtier->metadata);
	struct bio *bio;

	spin_lock(&cw->lock);

	/* Process the chunk BIOs */
	while ((bio = bio_list_pop(&cw->bio_list))) {
		bool was_writer = rtier_chunk_op_is_writer(bio_op(bio));

		spin_unlock(&cw->lock);
		rtier_handle_bio(rtier, cw, bio);
		spin_lock(&cw->lock);
		/* Writer done in the worker: the single writer-count
		 * decrement (§4.7, never re-acquired). */
		if (was_writer)
			atomic_dec(&writers[cw->chunk]);
		if (rtier_put_chunk_work_locked(cw))
			return;	/* cw freed: nothing left to do */
	}

	/* Queueing the work incremented the work refcount. The false
	 * return keeps the lock held: the pairing unlock below is
	 * mandatory - see rtier_put_chunk_work_locked(). */
	if (!rtier_put_chunk_work_locked(cw))
		spin_unlock(&cw->lock);
}

/*
 * Flush work.
 */
static void rtier_flush_work(struct work_struct *work)
{
	struct rtier_target *rtier = container_of(work, struct rtier_target, flush_work.work);
	struct bio_list batch;
	struct bio *bio;
	unsigned long flags;
	int ret;

	/* A request arriving after the cut needs its own barrier. Its
	 * enqueue path uses mod_delayed_work(0) to schedule the next run. */
	spin_lock_irqsave(&rtier->flush_lock, flags);
	batch = rtier->flush_list;
	bio_list_init(&rtier->flush_list);
	spin_unlock_irqrestore(&rtier->flush_lock, flags);

	ret = rtier_flush_metadata(rtier->metadata);
	if (ret)
		DMDEBUG("(%s): Metadata flush failed, rc=%d",
			rtier_metadata_label(rtier->metadata), ret);

	while ((bio = bio_list_pop(&batch))) {
		bio->bi_status = errno_to_blk_status(ret);
		bio_endio(bio);
	}

	queue_delayed_work(rtier->flush_wq, &rtier->flush_work,
			   rtier_flush_period(rtier->metadata) * HZ);
}

/*
 * Get a chunk work and start it to process a new BIO (path B, TODO
 * section 4.3-4.7). Reads no longer create a chunk work: they run
 * inline under a per-chunk readers counter (read_acquire/release);
 * only writers, deferred reads and non-fast ops create a chunk work.
 *
 * Hot-path rationale (deviation from upstream): the workqueue pool
 * lock is the measured throughput ceiling of the target (perf on a
 * 80-core host attributes ~12% of all CPU to pool->lock contention in
 * rtier_map -> queue_work_on, and the queue -> worker scheduling hop
 * costs 8-16us per BIO on a d1 load), while the per-chunk work only
 * ever serializes one chunk. The per-bio chunk-work create/teardown is
 * the measured inline-read CPU cost (the cw-work counters: create ~=
 * fast ~= destroy), so a read skips it entirely and the writers counter
 * alone provides the read/write mutual exclusion. Upstream never grew
 * this path; the two hazards upstream hit when doing work inside dmz_map
 * (fs_reclaim recursion from allocations under chunk_lock, commit
 * 2d0b2d64d325 "dm zoned: avoid triggering reclaim from inside dmz_map()",
 * and GFP_KERNEL/GFP_NOFS allocations in the I/O path, commit
 * 4218a9554653 "dm zoned: use GFP_NOIO in I/O path") are both already
 * handled here: every allocation made in this context is GFP_NOIO and
 * the inline processing runs with chunk_lock released, so no new lock
 * nesting or allocation discipline is introduced relative to the worker
 * context. The remaining risk - the block layer deferring bios submitted
 * inside submit_bio and any submit-then-wait pattern - is excluded
 * structurally: the inline path pins all its bitmap blocks first and
 * never initiates a metadata read (see rtier_handle_bio_fastpath()).
 */
/*
 * Wake a chunk worker after the last reader released a chunk: a queued
 * writer (or a deferred read) must now be handed to the worker, since
 * no reader is in flight. The !is_inline gate is mandatory: the last
 * reader's release and this wake are not serialized with a new inline
 * writer, so is_inline may be true here (the inline writer's finalize
 * hand-over is then the wake-up path, I4).
 */
static void rtier_chunk_wake(struct rtier_target *rtier, unsigned int chunk)
{
	struct dm_chunk_work *cw;

retry:
	rcu_read_lock();
	cw = xa_load(rtier_chunk_xa(rtier, chunk), chunk);
	if (!cw) {
		rcu_read_unlock();
		return;
	}
	if (!refcount_inc_not_zero(&cw->refcount)) {
		rcu_read_unlock();
		goto retry;
	}
	rcu_read_unlock();

	spin_lock(&cw->lock);
	if (!cw->is_inline && !bio_list_empty(&cw->bio_list)) {
		if (queue_work(rtier->chunk_wq, &cw->work))
			rtier_get_chunk_work(cw);
	}
	if (!rtier_put_chunk_work_locked(cw))
		spin_unlock(&cw->lock);
}

static int rtier_queue_chunk_work(struct rtier_target *rtier, struct bio *bio)
{
	struct rtier_metadata *zmd = rtier->metadata;
	atomic_t *readers = rtier_chunk_readers(zmd);
	atomic_t *writers = rtier_chunk_writers(zmd);
	unsigned int chunk = rtier_bio_chunk(zmd, bio);
	enum req_op op = bio_op(bio);
	bool writer = rtier_chunk_op_is_writer(op);
	struct dm_chunk_work *cw;
	enum rtier_inline_result res;
	void *old;

	/*
	 * Path B read (no chunk work): the readers counter serializes
	 * reads against writers; a writer pending/flying makes the read
	 * fall through to the queue path (double gate below).
	 */
	if (op == REQ_OP_READ) {
		if (!rtier_chunk_read_acquire(&readers[chunk], &writers[chunk]))
			goto queue;
		if (READ_ONCE(rtier->readers_peak) <
		    (unsigned int)atomic_read(&readers[chunk]))
			WRITE_ONCE(rtier->readers_peak,
				   atomic_read(&readers[chunk]));

		{
			u64 t0 = ktime_get();

			res = rtier_handle_bio_fastpath(rtier, NULL, bio);
			WRITE_ONCE(rtier->bio_inline_us,
				   rtier->bio_inline_us +
				   ktime_to_us(ktime_sub(ktime_get(), t0)));
		}
		if (res == RTIER_INLINE_DONE) {
			WRITE_ONCE(rtier->bio_fast, rtier->bio_fast + 1);
			if (rtier_chunk_read_release(&readers[chunk]))
				rtier_chunk_wake(rtier, chunk);
			return 0;
		}
		/*
		 * This release may be the last reader: a queued writer is
		 * then waiting for the reader count to drain. Wake it
		 * before the deferred read creates/reuses its own cw - the
		 * deferred read's double gate covers its own worker, but a
		 * writer queued on a separate cw (or the -ENOMEM path
		 * below) would otherwise stall until a later bio.
		 */
		if (rtier_chunk_read_release(&readers[chunk]))
			rtier_chunk_wake(rtier, chunk);
		/* Read deferred inline: create a cw on the spot (§4.5). */
		goto defer_no_cw;
	}

queue:
	/* Writer role: the single writer-count increment (§4.4). The
	 * acq_rel increment orders the W++ store before the later reader
	 * re-check (the double gate), closing the store-buffering race
	 * with rtier_chunk_read_acquire() on weakly-ordered architectures
	 * (no-op on x86). */
	if (writer) {
		(void)atomic_inc_return(&writers[chunk]);
		if (READ_ONCE(rtier->writers_peak) <
		    (unsigned int)atomic_read(&writers[chunk]))
			WRITE_ONCE(rtier->writers_peak,
				   atomic_read(&writers[chunk]));
	}

retry:
	/*
	 * Lock-free lookup: xa_load is RCU-safe, but its internal RCU
	 * read-side ends when it returns - the outer rcu_read_lock()
	 * spans the load AND the refcount_inc_not_zero so an erasing
	 * xa_erase + kfree_rcu cannot free the cw in between.
	 */
	rcu_read_lock();
	cw = xa_load(rtier_chunk_xa(rtier, chunk), chunk);
	if (cw && !refcount_inc_not_zero(&cw->refcount)) {
		/* A zero refcount means the object is being torn down -
		 * retry the lookup. */
		rcu_read_unlock();
		goto retry;
	}
	rcu_read_unlock();
	if (cw) {
		WRITE_ONCE(rtier->cw_reuse, rtier->cw_reuse + 1);

		spin_lock(&cw->lock);
		bio_list_add(&cw->bio_list, bio);
		/* Double gate + readers re-check (I5 lost-wakeup). */
		if (!cw->is_inline &&
		    atomic_read(&readers[chunk]) == 0) {
			if (queue_work(rtier->chunk_wq, &cw->work))
				rtier_get_chunk_work(cw);
		}
		spin_unlock(&cw->lock);
		WRITE_ONCE(rtier->bio_slow, rtier->bio_slow + 1);
		return 0;
	}

	/*
	 * No chunk work: create one. Decide the inline branch BEFORE the
	 * xarray publication: is_inline must be visible the moment the cw
	 * lands in the tree. A concurrent lookup that saw is_inline ==
	 * false would queue_work and run the worker concurrently with our
	 * inline processing, breaking per-chunk serialization (I2/I3).
	 * The decision is stable: writers[] was already incremented above,
	 * so no new reader can join and readers can only drain.
	 */
	cw = kmalloc_obj(struct dm_chunk_work, GFP_NOIO);
	if (unlikely(!cw)) {
		if (writer)
			atomic_dec(&writers[chunk]);
		return -ENOMEM;
	}
	INIT_WORK(&cw->work, rtier_chunk_work);
	refcount_set(&cw->refcount, 1);
	spin_lock_init(&cw->lock);
	cw->target = rtier;
	cw->chunk = chunk;
	bio_list_init(&cw->bio_list);
	cw->is_inline = writer && atomic_read(&readers[chunk]) == 0;

	old = xa_cmpxchg(rtier_chunk_xa(rtier, chunk), chunk, NULL, cw, GFP_NOIO);
	if (xa_is_err(old)) {
		kfree(cw);
		if (writer)
			atomic_dec(&writers[chunk]);
		return xa_err(old);
	}
	if (old) {
		kfree(cw);
		WRITE_ONCE(rtier->cw_collide, rtier->cw_collide + 1);
		goto retry;
	}
	WRITE_ONCE(rtier->cw_create, rtier->cw_create + 1);

	/* Case A: a writer with no reader in flight -> inline D2b. */
	if (cw->is_inline) {
		u64 t0 = ktime_get();

		res = rtier_handle_bio_fastpath(rtier, cw, bio);
		WRITE_ONCE(rtier->bio_inline_us,
			   rtier->bio_inline_us +
			   ktime_to_us(ktime_sub(ktime_get(), t0)));

		if (res == RTIER_INLINE_DONE) {
			WRITE_ONCE(rtier->bio_fast, rtier->bio_fast + 1);
			/* Writer done inline: the single decrement (§4.7). */
			atomic_dec(&writers[chunk]);
		} else {
			WRITE_ONCE(rtier->bio_defer_write,
				   rtier->bio_defer_write + 1);
			/* writers stays: the worker decrements it (§4.7). */
		}

		/* Finalize: hand-over + is_inline clear + creation put. */
		spin_lock(&cw->lock);
		if (!bio_list_empty(&cw->bio_list)) {
			if (queue_work(rtier->chunk_wq, &cw->work))
				rtier_get_chunk_work(cw);
		}
		cw->is_inline = false;
		if (!rtier_put_chunk_work_locked(cw))
			spin_unlock(&cw->lock);
		return 0;
	}

	/* Queue path (writer with readers in flight, or non-fast op). */
	spin_lock(&cw->lock);
	bio_list_add(&cw->bio_list, bio);
	if (!cw->is_inline && atomic_read(&readers[chunk]) == 0) {
		if (queue_work(rtier->chunk_wq, &cw->work))
			rtier_get_chunk_work(cw);
	}
	spin_unlock(&cw->lock);
	WRITE_ONCE(rtier->bio_slow, rtier->bio_slow + 1);
	return 0;

defer_no_cw:
	/*
	 * Read deferred inline (§4.5): hand the read to a chunk worker.
	 * Reuse an existing cw (the read joins the chunk's bio list at
	 * the head, preserving arrival order), else create one on the
	 * spot. The creation reference IS this bio's per-bio reference,
	 * so the create case takes no extra get; the reuse case takes
	 * the per-bio reference with refcount_inc_not_zero. The double
	 * gate wakes the worker here.
	 */
retry_defer:
	rcu_read_lock();
	cw = xa_load(rtier_chunk_xa(rtier, chunk), chunk);
	if (cw && !refcount_inc_not_zero(&cw->refcount)) {
		rcu_read_unlock();
		goto retry_defer;
	}
	rcu_read_unlock();
	if (cw) {
		WRITE_ONCE(rtier->cw_reuse, rtier->cw_reuse + 1);
		spin_lock(&cw->lock);
		bio_list_add_head(&cw->bio_list, bio);
		if (!cw->is_inline && atomic_read(&readers[chunk]) == 0) {
			if (queue_work(rtier->chunk_wq, &cw->work))
				rtier_get_chunk_work(cw);
		}
		spin_unlock(&cw->lock);
		WRITE_ONCE(rtier->bio_defer, rtier->bio_defer + 1);
		return 0;
	}

	/* No chunk work: create one on the spot (is_inline = false). */
	cw = kmalloc_obj(struct dm_chunk_work, GFP_NOIO);
	if (unlikely(!cw))
		return -ENOMEM;
	INIT_WORK(&cw->work, rtier_chunk_work);
	refcount_set(&cw->refcount, 1);
	spin_lock_init(&cw->lock);
	cw->target = rtier;
	cw->chunk = chunk;
	bio_list_init(&cw->bio_list);
	cw->is_inline = false;

	old = xa_cmpxchg(rtier_chunk_xa(rtier, chunk), chunk, NULL,
			 cw, GFP_NOIO);
	if (xa_is_err(old)) {
		kfree(cw);
		return xa_err(old);
	}
	if (old) {
		kfree(cw);
		WRITE_ONCE(rtier->cw_collide, rtier->cw_collide + 1);
		goto retry_defer;
	}
	WRITE_ONCE(rtier->cw_create, rtier->cw_create + 1);

	spin_lock(&cw->lock);
	bio_list_add_head(&cw->bio_list, bio);
	if (!cw->is_inline && atomic_read(&readers[chunk]) == 0) {
		if (queue_work(rtier->chunk_wq, &cw->work))
			rtier_get_chunk_work(cw);
	}
	spin_unlock(&cw->lock);
	WRITE_ONCE(rtier->bio_defer, rtier->bio_defer + 1);
	return 0;
}
/*
 * Check if the backing device is being removed. If it's on the way out,
 * start failing I/O. Reclaim and metadata components also call this
 * function to cleanly abort operation in the event of such failure.
 */
bool rtier_bdev_is_dying(struct rtier_dev *rtier_dev)
{
	if (rtier_dev->flags & RTIER_BDEV_DYING)
		return true;

	if (rtier_dev->flags & RTIER_CHECK_BDEV)
		return !rtier_check_bdev(rtier_dev);

	if (blk_queue_dying(bdev_get_queue(rtier_dev->bdev))) {
		rtier_dev_warn(rtier_dev, "Backing device queue dying");
		rtier_dev->flags |= RTIER_BDEV_DYING;
	}

	return rtier_dev->flags & RTIER_BDEV_DYING;
}

/*
 * Check the backing device availability. This detects such events as
 * backing device going offline due to errors, media removals, etc.
 * This check is less efficient than rtier_bdev_is_dying() and should
 * only be performed as a part of error handling.
 */
bool rtier_check_bdev(struct rtier_dev *rtier_dev)
{
	struct gendisk *disk;

	rtier_dev->flags &= ~RTIER_CHECK_BDEV;

	if (rtier_bdev_is_dying(rtier_dev))
		return false;

	disk = rtier_dev->bdev->bd_disk;
	if (disk->fops->check_events &&
	    disk->fops->check_events(disk, 0) & DISK_EVENT_MEDIA_CHANGE) {
		rtier_dev_warn(rtier_dev, "Backing device offline");
		rtier_dev->flags |= RTIER_BDEV_DYING;
	}

	/*
	 * Fault injection hook (test-only): mark the device dying so
	 * the dying-device paths are constructible from userspace.
	 * Must stay at the END of the real check so the test sees the
	 * exact production code path up to this point.
	 */
	if (tier_debug_bdev_dying) {
		rtier_dev_warn(rtier_dev,
			       "Backing device forced dying (debug)");
		rtier_dev->flags |= RTIER_BDEV_DYING;
	}

	return !(rtier_dev->flags & RTIER_BDEV_DYING);
}

/*
 * Process a new BIO.
 */
#ifdef CONFIG_RTIER_TRACE
static u8 rtier_trace_op(struct bio *bio)
{
	switch (bio_op(bio)) {
	case REQ_OP_READ:
		return DMRT_OP_READ;
	case REQ_OP_WRITE:
		return DMRT_OP_WRITE;
	case REQ_OP_DISCARD:
		return DMRT_OP_DISCARD;
	case REQ_OP_WRITE_ZEROES:
		return DMRT_OP_WRITE_ZEROES;
	case REQ_OP_FLUSH:
		return DMRT_OP_FLUSH;
	default:
		return DMRT_OP_OTHER;
	}
}

static void rtier_trace_dispatch_fill(struct rtier_metadata *zmd,
				      struct dmrt_trace_snapshot *ts,
				      struct bio *bio)
{
	ts->chunk = rtier_bio_chunk(zmd, bio);
	ts->block = rtier_chunk_block(zmd, rtier_bio_block(bio));
	ts->nr_blocks = rtier_bio_blocks(bio);
	ts->op = rtier_trace_op(bio);
	ts->flags = (bio->bi_opf & REQ_FUA) ? DMRT_F_FUA : 0;
}
#endif

static int rtier_map(struct dm_target *ti, struct bio *bio)
{
	struct rtier_target *rtier = ti->private;
	struct rtier_metadata *zmd = rtier->metadata;
	struct rtier_bioctx *bioctx = dm_per_bio_data(bio, sizeof(struct rtier_bioctx));
	sector_t sector = bio->bi_iter.bi_sector;
	unsigned int nr_sectors = bio_sectors(bio);
	sector_t chunk_sector;
	int ret;
#ifdef CONFIG_RTIER_TRACE
	struct dmrt_trace_snapshot ts;
	bool trace_on;

	trace_on = rtier_trace_dispatch_snapshot(zmd, &ts);
	if (trace_on)
		rtier_trace_dispatch_fill(zmd, &ts, bio);
#endif

	if (rtier_dev_is_dying(zmd)) {
#ifdef CONFIG_RTIER_TRACE
		if (trace_on)
			rtier_trace_dispatch_emit(zmd, &ts,
						  DMRT_DISPATCH_KILL);
#endif
		return DM_MAPIO_KILL;
	}

	DMDEBUG("(%s): BIO op %d sector %llu + %u => chunk %llu, block %llu, %u blocks",
		rtier_metadata_label(zmd),
		bio_op(bio), (unsigned long long)sector, nr_sectors,
		(unsigned long long)rtier_bio_chunk(zmd, bio),
		(unsigned long long)rtier_chunk_block(zmd, rtier_bio_block(bio)),
		(unsigned int)rtier_bio_blocks(bio));

	if (!nr_sectors && bio_op(bio) != REQ_OP_WRITE) {
#ifdef CONFIG_RTIER_TRACE
		if (trace_on)
			rtier_trace_dispatch_emit(zmd, &ts,
						  DMRT_DISPATCH_REMAP);
#endif
		return DM_MAPIO_REMAPPED;
	}

	/* The BIO should be block aligned */
	if ((nr_sectors & RTIER_BLOCK_SECTORS_MASK) || (sector & RTIER_BLOCK_SECTORS_MASK)) {
#ifdef CONFIG_RTIER_TRACE
		if (trace_on)
			rtier_trace_dispatch_emit(zmd, &ts,
						  DMRT_DISPATCH_KILL);
#endif
		return DM_MAPIO_KILL;
	}

	/* Initialize the BIO context */
	bioctx->dev = NULL;
	bioctx->zone = NULL;
	bioctx->bio = bio;
	bioctx->write_slot = 0;
	refcount_set(&bioctx->ref, 1);

	/* DM sends preflush as an empty write; FUA data waits on endio. */
	if (!nr_sectors && bio_op(bio) == REQ_OP_WRITE) {
		rtier_queue_flush_bio(rtier, bio);
#ifdef CONFIG_RTIER_TRACE
		if (trace_on)
			rtier_trace_dispatch_emit(zmd, &ts,
						  DMRT_DISPATCH_EMPTY_FLUSH);
#endif
		return DM_MAPIO_SUBMITTED;
	}
	if (bio->bi_opf & REQ_FUA)
		bioctx->fua_target = rtier;

	/* Split zone BIOs to fit entirely into a zone */
	chunk_sector = sector & (rtier_zone_nr_sectors(zmd) - 1);
	if (chunk_sector + nr_sectors > rtier_zone_nr_sectors(zmd))
		dm_accept_partial_bio(bio, rtier_zone_nr_sectors(zmd) - chunk_sector);
#ifdef CONFIG_RTIER_TRACE
	if (trace_on)
		rtier_trace_dispatch_fill(zmd, &ts, bio);
#endif

	/* Now ready to handle this BIO */
	ret = rtier_queue_chunk_work(rtier, bio);
	if (ret) {
#ifdef CONFIG_RTIER_TRACE
		if (trace_on)
			rtier_trace_dispatch_emit(zmd, &ts,
						  DMRT_DISPATCH_REQUEUE);
#endif
		DMERR_LIMIT("(%s): BIO op %d, can't process chunk %llu, err %i",
			rtier_metadata_label(zmd),
			bio_op(bio), (u64)rtier_bio_chunk(zmd, bio),
			ret);
		return DM_MAPIO_REQUEUE;
	}

#ifdef CONFIG_RTIER_TRACE
	if (trace_on)
		rtier_trace_dispatch_emit(zmd, &ts, DMRT_DISPATCH_OK);
#endif
	return DM_MAPIO_SUBMITTED;
}

/*
 * Get zoned device information.
 */
static int rtier_get_zoned_device(struct dm_target *ti, char *path, int idx)
{
	struct rtier_target *rtier = ti->private;
	struct dm_dev *ddev;
	struct rtier_dev *dev;
	int ret;
	struct block_device *bdev;

	/* Get the target device */
	ret = dm_get_device(ti, path, dm_table_get_mode(ti->table), &ddev);
	if (ret) {
		ti->error = "Get target device failed";
		return ret;
	}

	bdev = ddev->bdev;
	if (idx == 0) {
		if (bdev_is_zoned(bdev)) {
			ti->error = "First device must be a regular device";
			goto err;
		}
		dev = &rtier->dev[idx];
		dev->flags = RTIER_BDEV_REGULAR;
	} else {
		/*
		 * The secondary (capacity) device may be zoned (SMR) or a
		 * plain block device (HDD). A non-zoned secondary device
		 * carries no hardware zone size, so its zone size comes
		 * from the metadata (see rtier_fixup_devices()); it is
		 * described as a "regular" device, exactly as the first
		 * device is - every zone-management path already keys on
		 * that flag.
		 */
		dev = &rtier->dev[idx];
		if (!bdev_is_zoned(bdev))
			dev->flags = RTIER_BDEV_REGULAR;
	}
	dev->bdev = bdev;
	dev->dev_idx = idx;

	dev->capacity = bdev_nr_sectors(bdev);
	if (ti->begin) {
		ti->error = "Partial mapping is not supported";
		goto err;
	}

	rtier->ddev[idx] = ddev;

	return 0;
err:
	dm_put_device(ti, ddev);
	return -EINVAL;
}

/*
 * Cleanup zoned device information.
 */
static void rtier_put_zoned_devices(struct dm_target *ti)
{
	struct rtier_target *rtier = ti->private;
	int i;

	for (i = 0; i < rtier->nr_ddevs; i++)
		if (rtier->ddev[i])
			dm_put_device(ti, rtier->ddev[i]);

	kfree(rtier->ddev);
}

/*
 * Default zone size (MiB) for a secondary device that has no hardware
 * zone size and no recorded one. Only reachable when the caller formats
 * with a raw "dmsetup table" and no zone_size_mb= parameter: dmradm
 * records the value it used and passes it back on every start. It must be
 * a power of two (the zone geometry derives shift/mask from it) and big
 * enough to hold both metadata sets.
 */
static unsigned int zone_size_mb_default = 64;
module_param_named(zone_size_mb, zone_size_mb_default, uint, 0444);
MODULE_PARM_DESC(zone_size_mb,
		 "Default zone size in MiB for a non-zoned secondary device (power of two)");

static int rtier_fixup_devices(struct dm_target *ti)
{
	struct rtier_target *rtier = ti->private;
	struct rtier_dev *reg_dev = &rtier->dev[0];
	struct rtier_dev *zoned_dev = &rtier->dev[1];
	sector_t zone_nr_sectors;
	unsigned int zone_nr_blocks = 0;

	/*
	 * The first device must be a regular block device; the second one
	 * is either a host-managed zoned device or a plain block device
	 * (an HDD) used as the capacity tier.
	 */
	if (!(reg_dev->flags & RTIER_BDEV_REGULAR)) {
		ti->error = "Primary disk is not a regular device";
		return -EINVAL;
	}

	if (!(zoned_dev->flags & RTIER_BDEV_REGULAR)) {
		/* Zoned (SMR): the hardware geometry is the authority. */
		rtier->zone_size_src = RTIER_ZONE_SZ_HW;
	} else {
		/*
		 * Non-zoned secondary device: there is no hardware zone
		 * size to read, so take it, in decreasing order of
		 * authority, from (1) the super block at the device's
		 * local block 0 - what the format actually used, (2) the
		 * ctr zone_size_mb= parameter, (3) the module default.
		 * The probe runs here and only here: a zoned secondary
		 * device must not probe, its tertiary super block is read
		 * again by rtier_load_sb() and the hardware answer is
		 * authoritative anyway.
		 *
		 * The value is cross-checked against the super block by
		 * rtier_check_sb() on every later load, so a wrong ctr
		 * parameter ends as a clean -EINVAL rather than as a
		 * silently wrong geometry.
		 */
		bool is_tertiary = false;

		if (rtier_probe_secondary_sb(zoned_dev, &zone_nr_blocks,
					     &is_tertiary) == 0) {
			/*
			 * The non-zoned secondary device must carry the
			 * *tertiary* copy (sb_block == 0). A primary copy here
			 * means the two devices were given in reverse order - a
			 * layout that would otherwise only be rejected later by
			 * the super block position check, with a much less
			 * actionable message.
			 */
			if (!is_tertiary) {
				ti->error = "Secondary device carries a primary super block (device order reversed?)";
				return -EINVAL;
			}
			/*
			 * The super block is authoritative. A contradicting
			 * ctr parameter must be refused rather than ignored:
			 * silently using the recorded value would leave a
			 * hand-written table running a geometry its author
			 * does not expect.
			 */
			if (rtier->zone_size_mb &&
			    rtier->zone_size_mb !=
				(zone_nr_blocks >> (20 - RTIER_BLOCK_SHIFT))) {
				ti->error = "zone_size_mb contradicts the super block";
				return -EINVAL;
			}
			rtier->zone_size_src = RTIER_ZONE_SZ_SB;
		} else if (rtier->zone_size_mb) {
			zone_nr_blocks = rtier->zone_size_mb <<
				(20 - RTIER_BLOCK_SHIFT);
			rtier->zone_size_src = RTIER_ZONE_SZ_CTR;
		} else {
			zone_nr_blocks = zone_size_mb_default <<
				(20 - RTIER_BLOCK_SHIFT);
			rtier->zone_size_src = RTIER_ZONE_SZ_DEFAULT;
		}
		if (!zone_nr_blocks || !is_power_of_2(zone_nr_blocks)) {
			ti->error = "Invalid zone size (a power of two is required)";
			return -EINVAL;
		}
		zone_nr_sectors = rtier_blk2sect(zone_nr_blocks);
		if (zone_nr_sectors > zoned_dev->capacity) {
			ti->error = "Zone size larger than the secondary device";
			return -EINVAL;
		}
		zoned_dev->zone_nr_sectors = zone_nr_sectors;
		zoned_dev->nr_zones =
			DIV_ROUND_UP_SECTOR_T(zoned_dev->capacity,
					      zoned_dev->zone_nr_sectors);

		reg_dev->zone_nr_sectors = zone_nr_sectors;
		reg_dev->nr_zones =
			DIV_ROUND_UP_SECTOR_T(reg_dev->capacity,
					      reg_dev->zone_nr_sectors);

		/*
		 * The zone size of a non-zoned secondary device comes from
		 * the metadata (or the ctr), so a corrupt-but-CRC-valid
		 * super block or a tiny ctr zone_size_mb can ask for an
		 * unbounded number of zone descriptors: rtier_init_zones()
		 * kzalloc()s one per zone, which under memory pressure is
		 * either a long ctr holding the module reference or an
		 * OOM kill. Bound the derived counts; 1M zones is 64 TiB
		 * at the 64 MiB default. The tool applies the same bound
		 * (DMR_MAX_ZONES, dmr.h) at format/recover time.
		 */
		if (zoned_dev->nr_zones > RTIER_MAX_ZONES ||
		    reg_dev->nr_zones > RTIER_MAX_ZONES) {
			ti->error = "Zone size yields too many zones";
			return -EINVAL;
		}
		zoned_dev->zone_offset = 0;
		reg_dev->zone_offset = zoned_dev->nr_zones;

		return 0;
	}

	zone_nr_sectors = bdev_zone_sectors(zoned_dev->bdev);
	zoned_dev->zone_nr_sectors = zone_nr_sectors;
	zoned_dev->nr_zones = bdev_nr_zones(zoned_dev->bdev);

	reg_dev->zone_nr_sectors = zone_nr_sectors;
	reg_dev->nr_zones =
		DIV_ROUND_UP_SECTOR_T(reg_dev->capacity, reg_dev->zone_nr_sectors);
	/*
	 * Global zone-id space: the zoned device comes first (ids 0..nr_zones-1)
	 * so that its data zone ids never move when the regular device is
	 * enlarged, and the regular (SSD) device follows. zoned_dev->zone_offset
	 * is a redundant store for a kzalloc'ed descriptor, but keep it for
	 * symmetry with reg_dev->zone_offset (and to match the upstream diff).
	 */
	zoned_dev->zone_offset = 0;
	reg_dev->zone_offset = zoned_dev->nr_zones;

	return 0;
}

/*
 * Setup target.
 */
static int rtier_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct rtier_target *rtier;
	int ret, i;

	/* Check arguments: two devices plus optional key=value parameters. */
	if (argc < 2) {
		ti->error = "rtier requires 2 devices (regular + zoned)";
		return -EINVAL;
	}

	/* Allocate and initialize the target descriptor */
	rtier = kzalloc_obj(struct rtier_target);
	if (!rtier) {
		ti->error = "Unable to allocate the zoned target descriptor";
		return -ENOMEM;
	}
	rtier->dev = kzalloc_objs(struct rtier_dev, 2);
	if (!rtier->dev) {
		ti->error = "Unable to allocate the zoned device descriptors";
		kfree(rtier);
		return -ENOMEM;
	}
	rtier->ddev = kzalloc_objs(struct dm_dev *, 2);
	if (!rtier->ddev) {
		ti->error = "Unable to allocate the dm device descriptors";
		ret = -ENOMEM;
		goto err;
	}
	rtier->nr_ddevs = 2;

	ti->private = rtier;

	/*
	 * Pre-parse zone_size_mb= before the devices are fixed up: the
	 * generic key=value loop further down runs after the metadata is
	 * initialized, which is far too late for a value that the zone
	 * layout itself is derived from. Only a non-zoned secondary device
	 * consumes it (there it is a tie-break against the super block);
	 * on a zoned one the hardware geometry wins and the parameter is
	 * accepted but unused.
	 */
	for (i = 2; i < argc; i++) {
		char name[32], value[32];
		unsigned int mb;

		if (sscanf(argv[i], "%31[^=]=%31s", name, value) != 2)
			continue;
		if (strcmp(name, "zone_size_mb"))
			continue;
		if (kstrtouint(value, 10, &mb) || !mb) {
			ti->error = "Invalid zone_size_mb value";
			ret = -EINVAL;
			goto err_dev;
		}
		rtier->zone_size_mb = mb;
	}

	/* Get the target zoned block device */
	for (i = 0; i < 2; i++) {
		ret = rtier_get_zoned_device(ti, argv[i], i);
		if (ret)
			goto err_dev;
	}
	ret = rtier_fixup_devices(ti);
	if (ret)
		goto err_dev;

	/* Initialize metadata */
	ret = rtier_ctr_metadata(rtier->dev, rtier->nr_ddevs, &rtier->metadata,
			       dm_table_device_name(ti->table));
	if (ret) {
		ti->error = "Metadata initialization failed";
		goto err_dev;
	}

	/* Set target (no write same support) */
	ti->max_io_len = rtier_zone_nr_sectors(rtier->metadata);
	ti->num_flush_bios = 1;
	ti->num_discard_bios = 1;
	ti->num_write_zeroes_bios = 1;
	ti->per_io_data_size = sizeof(struct rtier_bioctx);
	ti->flush_supported = true;
	ti->discards_supported = true;

	/* The exposed capacity is the number of chunks that can be mapped */
	ti->len = (sector_t)rtier_nr_chunks(rtier->metadata) <<
		rtier_zone_nr_sectors_shift(rtier->metadata);

	/* Zone BIO */
	ret = bioset_init(&rtier->bio_set, RTIER_MIN_BIOS, 0, 0);
	if (ret) {
		ti->error = "Create BIO set failed";
		goto err_meta;
	}

	/* Chunk BIO work */
	for (i = 0; i < RTIER_CHUNK_TREE_SHARDS; i++)
		xa_init(&rtier->chunk_rxtree[i]);
	rtier->chunk_wq = alloc_workqueue("rtier_cwq_%s",
					WQ_MEM_RECLAIM | WQ_UNBOUND, 0,
					rtier_metadata_label(rtier->metadata));
	if (!rtier->chunk_wq) {
		ti->error = "Create chunk workqueue failed";
		ret = -ENOMEM;
		goto err_bio;
	}

	/* Flush work */
	spin_lock_init(&rtier->flush_lock);
	bio_list_init(&rtier->flush_list);
	INIT_DELAYED_WORK(&rtier->flush_work, rtier_flush_work);
	rtier->flush_wq = alloc_ordered_workqueue("rtier_fwq_%s", WQ_MEM_RECLAIM,
						rtier_metadata_label(rtier->metadata));
	if (!rtier->flush_wq) {
		ti->error = "Create flush workqueue failed";
		ret = -ENOMEM;
		goto err_cwq;
	}
	/*
	 * The flush period default must land in the target params BEFORE the
	 * flush work is armed: the arm below reads rtier_flush_period(), and
	 * arming it with the kzalloc zero would schedule an immediate flush
	 * and, if the worker ran before the params_ctr group further down,
	 * hot-spin the requeue at delay 0.
	 */
	rtier_flush_params_ctr(rtier->metadata);
	mod_delayed_work(rtier->flush_wq, &rtier->flush_work,
			 rtier_flush_period(rtier->metadata) * HZ);

	/*
	 * Initialize tiering promotion. Never fails: an initialization
	 * problem degrades to "promotion disabled" inside (see
	 * rtier_promote_ctr()), the target must not refuse to load
	 * because of an off-by-default feature.
	 *
	 * Must run BEFORE the reclaim initialization below: reclaim
	 * queues its work immediately (queue_delayed_work with delay 0)
	 * and its demotion path calls rtier_promote_shadow_take() on
	 * every cache-source eviction. Starting reclaim first would
	 * leave a window in which the promote lock is uninitialized and
	 * the shadow array is NULL while a demotion can already run
	 * (an oops in the reclaim worker leaks the module reference and
	 * can only be recovered by a reboot).
	 */
	rtier_promote_params_ctr(rtier->metadata);
	rtier_reclaim_params_ctr(rtier->metadata);
	rtier_discard_params_ctr(rtier->metadata);
	rtier_zone_params_ctr(rtier->metadata);

	/* Optional per-target key=value overrides (after the defaults). */
	for (i = 2; i < argc; i++) {
		char name[32], value[32];
		int prc;

		if (sscanf(argv[i], "%31[^=]=%31s", name, value) != 2) {
			ti->error = "Invalid parameter (expected key=value)";
			ret = -EINVAL;
			goto err_params;
		}
		/* Handled before rtier_fixup_devices(); not a runtime
		 * tunable, so it must not reach rtier_param_set() - but it
		 * still has to be remembered verbatim so STATUSTYPE_TABLE
		 * echoes it and the table round-trips (a reload without it
		 * would silently fall back to the module default). */
		if (!strcmp(name, "zone_size_mb")) {
			if (rtier->nr_ctr_params >= RTIER_MAX_CTR_PARAMS) {
				ti->error = "Too many key=value parameters (max 18)";
				ret = -EINVAL;
				goto err_params;
			}
			strscpy(rtier->ctr_params[rtier->nr_ctr_params++],
				argv[i], RTIER_CTR_PARAM_LEN);
			continue;
		}
		prc = rtier_param_set(rtier->metadata, name, value);
		if (prc) {
			ti->error = (prc == -ENODEV) ?
				"Unknown parameter name" :
				"Invalid parameter value";
			ret = -EINVAL;
			goto err_params;
		}
		/* Remember the verbatim key=value for STATUSTYPE_TABLE so the
		 * table round-trips the ctr overrides. */
		if (rtier->nr_ctr_params >= RTIER_MAX_CTR_PARAMS) {
			ti->error = "Too many key=value parameters (max 18)";
			ret = -EINVAL;
			goto err_params;
		}
		strscpy(rtier->ctr_params[rtier->nr_ctr_params++],
			argv[i], RTIER_CTR_PARAM_LEN);
	}

	rtier_promote_ctr(rtier->metadata);

	/* Initialize reclaim */
	for (i = 0; i < rtier->nr_ddevs; i++) {
		ret = rtier_ctr_reclaim(rtier->metadata, &rtier->dev[i]);
		if (ret) {
			ti->error = "Zone reclaim initialization failed";
			goto err_fwq;
		}
	}

	/* Per-target heat debugfs dump. Keyed by the
	 * metadata label, which is the DM device name the tool uses too
	 * (dm_device_name() is not final at ctr time). */
	rtier->heat_debugfs = rtier_heat_debugfs_create(rtier->metadata,
							rtier_metadata_label(rtier->metadata));

#ifdef CONFIG_RTIER_TRACE
	(void)rtier_trace_ctr(rtier->metadata,
			      rtier->dev[0].bdev->bd_dev);
#endif

	DMINFO("(%s): Target device: %llu 512-byte logical sectors (%llu blocks)",
	       rtier_metadata_label(rtier->metadata),
	       (unsigned long long)ti->len,
	       (unsigned long long)rtier_sect2blk(ti->len));

	return 0;
err_fwq:
	/*
	 * Terminate the reclaim works created so far before tearing the
	 * metadata down: rtier_ctr_reclaim() queues its delayed work
	 * immediately, so a leaked reclaim would run after
	 * rtier_dtr_metadata() freed the metadata and dereference it
	 * (upstream leaks the reclaims here). Also cancel the flush work:
	 * its timer was armed above, and destroying the workqueue with the
	 * timer pending would queue the work on freed memory. The
	 * promotion engine was initialized before the reclaim loop (see
	 * above) and must be released with the same quiesce-first
	 * discipline as the dtr path.
	 */
	for (i = 0; i < rtier->nr_ddevs; i++) {
		if (rtier_dev_reclaim(&rtier->dev[i])) {
			rtier_dtr_reclaim(rtier_dev_reclaim(&rtier->dev[i]));
			rtier_dev_reclaim_set(&rtier->dev[i], NULL);
		}
	}
	rtier_promote_dtr(rtier->metadata, false);
err_params:
	cancel_delayed_work_sync(&rtier->flush_work);
	destroy_workqueue(rtier->flush_wq);
err_cwq:
	destroy_workqueue(rtier->chunk_wq);
err_bio:
	bioset_exit(&rtier->bio_set);
err_meta:
	rtier_dtr_metadata(rtier->metadata);
err_dev:
	rtier_put_zoned_devices(ti);
err:
	kfree(rtier->dev);
	kfree(rtier);

	return ret;
}

/*
 * Cleanup target.
 */
static void rtier_dtr(struct dm_target *ti)
{
	struct rtier_target *rtier = ti->private;
	int i, ret;

	/* Remove the heat debugfs file first: debugfs_remove() blocks until
	 * in-flight reads release their debugfs_file_get() reference, so the
	 * promote engine's heat array (freed below) can never be read after
	 * it is freed (use-after-free prevention). */
	rtier_heat_debugfs_remove(rtier->heat_debugfs);
	rtier->heat_debugfs = NULL;

	destroy_workqueue(rtier->chunk_wq);

	/*
	 * Reclaims first, promotion second: the promotion engine's
	 * dispatch consults the reclaims (rtier_schedule_reclaim), so
	 * the reclaims must outlive any promotion activity. The pointers are cleared right after the
	 * free so a stray consumer hits the NULL guards instead of the
	 * freed structs (defense in depth - the DM core guarantees a
	 * suspend before dtr, which quiesces both).
	 */
	for (i = 0; i < rtier->nr_ddevs; i++) {
		rtier_dtr_reclaim(rtier_dev_reclaim(&rtier->dev[i]));
		rtier_dev_reclaim_set(&rtier->dev[i], NULL);
	}

	cancel_delayed_work_sync(&rtier->flush_work);
	destroy_workqueue(rtier->flush_wq);

	/*
	 * The discard stop bit is still set here: the DM core always runs
	 * a suspend (its own, if the device was not suspended already)
	 * before dtr. The flush below therefore does not splice staged
	 * zones into the discard queue and the discard worker exits
	 * immediately at its entry stop check - dtr deliberately issues
	 * no discard at all (dmsetup remove stays fast; the zones get
	 * their TRIM from the free path / a message after the next
	 * mount). Do not clear the stop bit to force a final trim: the
	 * device is going away, it would only slow the remove down.
	 *
	 * The flush runs BEFORE rtier_promote_dtr(): the promotion
	 * engine's dtr drain resets the zones still parked on its reset
	 * queue, and that reset must not precede the durability of the
	 * unmap that released them (the promote-commit ordering rule).
	 * With the flush first, every drained zone's unmap is already
	 * durable and the graceful-remove path leaves no wp > 0 residue
	 * behind (the zones a clean unload would otherwise strand are
	 * the same class a crash strands; both are then healed by the
	 * mount-time reset defense, but a graceful remove should not
	 * produce them in the first place).
	 */
	ret = rtier_flush_metadata(rtier->metadata);

	/* Quiesce and release the promotion engine before the metadata
	 * goes away: its worker must never outlive the metadata it
	 * points into (quiesce first, release later, see
	 * rtier_promote_dtr()). */
	rtier_promote_dtr(rtier->metadata, !ret);

	/*
	 * Persist a final checkpoint before tearing the mapping table down.
	 * First quiesce any queued asynchronous checkpoint write, then write
	 * a fresh one, and make sure no work is in flight before the buffers
	 * are released by rtier_dtr_metadata().
	 */
	rtier_ckpt_cancel(rtier->metadata);
	if (!ret)
		(void) rtier_ckpt_sync(rtier->metadata);
	rtier_ckpt_cancel(rtier->metadata);

#ifdef CONFIG_RTIER_TRACE
	/* All trace producers (chunk/reclaim/promote/ckpt) are stopped by
	 * now; drain file operations and producers before metadata is freed. */
	rtier_trace_dtr(rtier->metadata);
#endif

	rtier_dtr_metadata(rtier->metadata);

	bioset_exit(&rtier->bio_set);

	rtier_put_zoned_devices(ti);

	kfree(rtier->dev);
	kfree(rtier);
}

/*
 * Setup target request queue limits.
 */
static void rtier_io_hints(struct dm_target *ti, struct queue_limits *limits)
{
	struct rtier_target *rtier = ti->private;
	unsigned int chunk_sectors = rtier_zone_nr_sectors(rtier->metadata);

	limits->logical_block_size = RTIER_BLOCK_SIZE;
	limits->physical_block_size = RTIER_BLOCK_SIZE;

	limits->io_min = RTIER_BLOCK_SIZE;
	limits->io_opt = RTIER_BLOCK_SIZE;

	limits->discard_alignment = 0;
	limits->discard_granularity = RTIER_BLOCK_SIZE;
	limits->max_hw_discard_sectors = chunk_sectors;
	limits->max_write_zeroes_sectors = chunk_sectors;

	/* FS hint to try to align to the device zone size */
	limits->chunk_sectors = chunk_sectors;
	limits->max_sectors = chunk_sectors;

	/* We are exposing a drive-managed zoned block device */
	limits->features &= ~BLK_FEAT_ZONED;
}

/*
 * Pass on ioctl to the backend device.
 */
static int rtier_prepare_ioctl(struct dm_target *ti, struct block_device **bdev,
			     unsigned int cmd, unsigned long arg, bool *forward)
{
	struct rtier_target *rtier = ti->private;
	struct rtier_dev *dev = &rtier->dev[0];

	if (!rtier_check_bdev(dev))
		return -EIO;

	*bdev = dev->bdev;

	return 0;
}

/*
 * Stop works on suspend.
 */
static void rtier_suspend(struct dm_target *ti)
{
	struct rtier_target *rtier = ti->private;
	int i, ret;

#ifdef CONFIG_RTIER_TRACE
	rtier_trace_set_active(rtier->metadata, false);
#endif

	/*
	 * Drain the chunk workqueue BEFORE stopping discard. A chunk worker
	 * that needs a cache zone waits in rtier_wait_for_free_zones() for
	 * a zone the discard worker has to release; with the stop bit set
	 * first the discard worker exits leaving those zones PENDING (the
	 * stop path keeps the pending bits for resume), so the chunk worker
	 * never wakes and this flush_workqueue() waits forever. That is
	 * reachable with "dmsetup suspend --noflush", which skips the DM
	 * core's in-flight-I/O drain and therefore runs this postsuspend
	 * hook while chunk work is still in flight. Draining the chunk
	 * workqueue first keeps the discard worker running (it clears
	 * pending bits and frees zones) so the chunk workers make progress.
	 */
	flush_workqueue(rtier->chunk_wq);
	for (i = 0; i < rtier->nr_ddevs; i++)
		rtier_suspend_reclaim(rtier_dev_reclaim(&rtier->dev[i]));
	/* Quiesce the promotion engine too (set bit -> cancel timer
	 * entries -> flush the in-flight worker), after the reclaim
	 * loop so no new request can appear from a running migration. */
	rtier_promote_suspend(rtier->metadata);
	/*
	 * Stop discard only now: the final metadata flush below must not
	 * splice staged zones into the discard queue after the discard
	 * workqueue was already flushed (the stop bit gates the splice).
	 * The worker exits at its next stop check and returns any remaining
	 * batch to the queue for resume.
	 */
	rtier_discard_suspend(rtier->metadata);
	/*
	 * Wait for the discard worker to drain its batch in flight: after
	 * this no discard I/O exists until resume. Bounded by the stop
	 * checks (at most one in-flight batch of <= cap zones).
	 */
	rtier_discard_flush(rtier->metadata);
	cancel_delayed_work_sync(&rtier->flush_work);

	/*
	 * Persist a final checkpoint on a clean suspend. The metadata must be
	 * flushed first so that the mirror never gets ahead of the on-SSD map
	 * (the checkpoint is a best-effort mirror that may lag, never lead).
	 * The splice into the discard queue is suppressed by the stop bit:
	 * staged zones stay staged and are drained by the next flush after
	 * resume (their unmap is made durable by this flush either way).
	 */
	ret = rtier_flush_metadata(rtier->metadata);

	/*
	 * That flush can unblock a metadata read lock and let a deferred
	 * write bio enqueue chunk work after the drain above.
	 * rtier_discard_flush() has already released the discard-pending
	 * zones, so those workers can get a free cache zone and make
	 * progress; drain them before the checkpoint and the teardown.
	 */
	flush_workqueue(rtier->chunk_wq);
	rtier_ckpt_cancel(rtier->metadata);
	if (!ret)
		(void) rtier_ckpt_sync(rtier->metadata);
	rtier_ckpt_cancel(rtier->metadata);
}

/*
 * Restart works on resume or if suspend failed.
 */
static void rtier_resume(struct dm_target *ti)
{
	struct rtier_target *rtier = ti->private;
	int i;

	/*
	 * Restart discard: clear the stop bit and requeue the worker so
	 * that zones left pending by the suspend are drained. Queueing the
	 * worker does nothing for staged zones (staging is only drained by
	 * a metadata flush), so shorten the flush delay when staging is
	 * not empty; otherwise keep the regular period to not change the
	 * normal-path flush behaviour.
	 */
	rtier_discard_resume(rtier->metadata);
	if (rtier_discard_nr_staged(rtier->metadata) > 0)
		queue_delayed_work(rtier->flush_wq, &rtier->flush_work, 0);
	else
		queue_delayed_work(rtier->flush_wq, &rtier->flush_work,
				   rtier_flush_period(rtier->metadata) * HZ);
	for (i = 0; i < rtier->nr_ddevs; i++)
		rtier_resume_reclaim(rtier_dev_reclaim(&rtier->dev[i]));
	/* Restart the promotion engine: clear its suspend bit, re-arm the
	 * scan at the normal period and kick the worker for the requests
	 * that stayed queued through the suspend. */
	rtier_promote_resume(rtier->metadata);
#ifdef CONFIG_RTIER_TRACE
	rtier_trace_set_active(rtier->metadata, true);
#endif
}

static int rtier_iterate_devices(struct dm_target *ti,
			       iterate_devices_callout_fn fn, void *data)
{
	struct rtier_target *rtier = ti->private;
	unsigned int zone_nr_sectors = rtier_zone_nr_sectors(rtier->metadata);
	sector_t capacity;
	int i, r = 0;

	for (i = 0; i < rtier->nr_ddevs; i++) {
		/*
		 * The zone size mask must be evaluated in sector_t: as a
		 * 32-bit unsigned it would truncate the capacity of devices
		 * of 2 TiB and more (upstream bug).
		 */
		capacity = rtier->dev[i].capacity & ~(sector_t)(zone_nr_sectors - 1);
		r = fn(ti, rtier->ddev[i], 0, capacity, data);
		if (r)
			break;
	}
	return r;
}

static void rtier_status(struct dm_target *ti, status_type_t type,
		       unsigned int status_flags, char *result,
		       unsigned int maxlen)
{
	struct rtier_target *rtier = ti->private;
	ssize_t sz = 0;
	char buf[BDEVNAME_SIZE];
	struct rtier_dev *dev;
	int i;

	switch (type) {
	case STATUSTYPE_INFO:
		DMEMIT("%u zones %u/%u cache",
		       rtier_nr_zones(rtier->metadata),
		       rtier_nr_unmap_cache_zones(rtier->metadata),
		       rtier_nr_cache_zones(rtier->metadata));
		for (i = 0; i < rtier->nr_ddevs; i++) {
			/*
			 * For a multi-device setup the first device
			 * contains only cache zones.
			 */
			if ((i == 0) &&
			    (rtier_nr_cache_zones(rtier->metadata) > 0))
				continue;
			DMEMIT(" %u/%u sequential",
			       rtier_nr_unmap_seq_zones(rtier->metadata, i),
			       rtier_nr_seq_zones(rtier->metadata, i));
		}
		{
			bool ckpt_on;
			unsigned long long ckpt_gen, ckpt_age;

			rtier_ckpt_status(rtier->metadata, &ckpt_on,
					  &ckpt_gen, &ckpt_age);
			DMEMIT(" ckpt %s gen %llu",
			       ckpt_on ? "on" : "off", ckpt_gen);
			if (ckpt_age == ULLONG_MAX)
				DMEMIT(" age N/A");
			else
				DMEMIT(" age %llu", ckpt_age);
		}
		{
			/*
			 * Discard accounting (appended last so that the
			 * zone/ckpt fields above keep their positions):
			 * "scanning" while a message-triggered full-disk
			 * scan is active, plus the pending (queued or in
			 * flight), staged (freed but not yet flushed) and
			 * peak (high-water mark of pending since load)
			 * zone counts.
			 */
			unsigned int disc_pending, disc_staged, disc_peak;
			bool disc_scan;

			rtier_discard_status(rtier->metadata, &disc_pending,
					     &disc_staged, &disc_peak,
					     &disc_scan);
			DMEMIT(" discard %s pending %u staged %u peak %u",
			       disc_scan ? "scanning" : "idle",
			       disc_pending, disc_staged, disc_peak);
		}
		{
			/*
			 * Debug extension, appended after the discard
			 * fields so that all existing parsers keep their
			 * positions: metadata block cache accounting, one
			 * reclaim segment per device and the sum of all
			 * zone weights. The dmradm --status parser treats
			 * this section as optional.
			 */
			unsigned int mblk_cached, mblk_dirty, mblk_min,
				mblk_max;
			unsigned long long weight_sum;

			rtier_mblk_status(rtier->metadata, &mblk_cached,
					  &mblk_dirty, &mblk_min, &mblk_max);
			DMEMIT(" mblocks %u cached %u dirty %u min %u max",
			       mblk_cached, mblk_dirty, mblk_min, mblk_max);
			for (i = 0; i < rtier->nr_ddevs; i++) {
				bool susp, kcopy;
				int kc_err;

				rtier_reclaim_status(rtier_dev_reclaim(&rtier->dev[i]),
						     &susp, &kcopy, &kc_err);
				DMEMIT(" reclaim dev%d %s", i,
				       susp ? "suspended" :
				       kcopy ? "busy" : "idle");
				if (kc_err)
					DMEMIT(" kc_err %d", kc_err);
			}
			rtier_weight_sum_status(rtier->metadata, &weight_sum);
			DMEMIT(" weight-sum %llu", weight_sum);
			{
				/*
				 * Tiering debug segment, appended after
				 * weight-sum so that all existing parsers
				 * keep their positions: the normalized
				 * high-water mark, the cache free
				 * percentage the reclaim decision is based
				 * on and whether the gate currently
				 * blocks reclaim. Computed on read; no
				 * state is stored. Skipped entirely when
				 * the layout has no cache zones (the gate
				 * does not apply there). The per-class
				 * cache byte accounting (SSD-resident
				 * data, buffer data, free space) is an
				 * append-only tail: older parsers stop
				 * after gated and ignore it.
				 */
				unsigned int tier_hwm, tier_free;
				bool tier_gated;
				unsigned long long tw_cache, tw_bzone,
					tw_free;

				if (rtier_tier_status(rtier->metadata,
						      &tier_hwm, &tier_free,
						      &tier_gated)) {
					rtier_tier_weight_status(
						rtier->metadata, &tw_cache,
						&tw_bzone, &tw_free);
					DMEMIT(" tier hwm %u free %u gated %s"
					       " cache-weight %llu"
					       " bzone-weight %llu"
					       " cache-free %llu",
					       tier_hwm, tier_free,
					       tier_gated ? "yes" : "no",
					       tw_cache, tw_bzone, tw_free);
				}
			}
			{
				/*
				 * Promotion debug segment, appended after
				 * the tier segment: cumulative counters,
				 * the last aging-pass heat sum snapshot,
				 * the kernel-computed effective switch
				 * states (eff-*) and the ctr degrade
				 * flag. Emitted when the master switch is
				 * on or any promote state is non-initial;
				 * the eff tokens take an eff- prefix so
				 * they cannot collide with the counter
				 * tokens of this segment or of the
				 * surrounding ones. The tail after
				 * degraded (queue occupancy, resident
				 * target count, the give-up/error/drop/
				 * drain counters, the scan-side gate
				 * counter and the suspend flag) is
				 * append-only: older parsers stop at
				 * degraded and ignore it.
				 */
				struct rtier_promote_status ps;
				unsigned int h;

				rtier_promote_status(rtier->metadata, &ps);
				if (ps.emitted) {

					DMEMIT(" promote scans %llu moved %llu"
					       " ghost %llu submits %llu"
					       " retries %llu aborts %llu"
					       " cooldowns %llu gated %llu"
					       " alloc_fail %llu"
					       " heat-sum %llu"
					       " eff-ghost %s eff-heat %s"
					       " eff-gate %s degraded %s"
					       " queued %llu resident %llu"
					       " gave-up %llu promote-err %llu"
					       " ghost-drops %llu drained %llu"
					       " gated-scan %llu suspended %s"
					       " batch-enq-fail %llu"
					       " ghost-hit-promoting %llu"
					       " ghost-hit-cooldown %llu"
					       " heat-hist",
					       ps.scans, ps.moved, ps.ghost,
					       ps.submits, ps.retries,
					       ps.aborts, ps.cooldowns,
					       ps.gated, ps.alloc_fail,
					       ps.heat_sum,
					       ps.eff_ghost ? "on" : "off",
					       ps.eff_heat ? "on" : "off",
					       ps.gate_open ? "open" : "closed",
					       ps.degraded ? "yes" : "no",
					       ps.queued, ps.resident,
					       ps.gave_up, ps.promote_err,
					       ps.ghost_drops, ps.drained,
					       ps.gated_scan,
					       ps.suspended ? "yes" : "no",
					       ps.batch_enq_fail,
					       ps.ghost_hit_promoting,
					       ps.ghost_hit_cooldown);
					for (h = 0; h < RTIER_HEAT_HIST_BUCKETS; h++)
						DMEMIT(" %u", ps.heat_hist[h]);
					DMEMIT(" heat-top");
					for (h = 0; h < ps.heat_top_nr; h++)
						DMEMIT(" %u:%u",
						       ps.heat_top[h].chunk,
						       ps.heat_top[h].heat);
				}
			}
			{
				/*
				 * Shadow debug segments, appended after
				 * the promote segment (append-only tail
				 * of the debug extension): the
				 * unconditional cache hit-rate
				 * observation (always emitted, like
				 * weight-sum) and the shadow state
				 * segment (emitted when the master
				 * tiering switch is on or any shadow
				 * state is non-initial).
				 */
				struct rtier_shadow_status ss;

				rtier_shadow_status(rtier->metadata, &ss);
				DMEMIT(" shadow-obs reads %llu writes %llu"
				       " discards %llu"
				       " smr-reads %llu smr-writes %llu",
				       ss.obs_reads, ss.obs_writes,
				       ss.obs_discards,
				       ss.smr_reads, ss.smr_writes);
				if (ss.emitted)
					DMEMIT(" shadow held %llu"
					       " evictions %llu invals %llu"
					       " reaped %llu eff %s"
					       " poisoned %llu",
					       ss.held, ss.evictions,
					       ss.invals, ss.reaped,
					       ss.eff ? "on" : "off",
					       ss.poisoned);
			}
			{
				/*
				 * Bio hot-path debug segment, appended
				 * last (append-only tail of the debug
				 * extension, after the shadow segments):
				 * fast = inline-completed BIOs, slow =
				 * BIOs the worker processed without an
				 * inline attempt, defer/defer-write =
				 * read/write inline attempts handed to
				 * the worker (the defer/fast ratio is
				 * the preflight miss rate, the core
				 * observability of D1/D2), inline_us =
				 * cumulative inline processing time.
				 * Plain WRITE_ONCE counters, read
				 * without locks (benign race, see
				 * struct rtier_target).
				 */
				DMEMIT(" bio-path fast %llu slow %llu"
				       " defer %llu defer-write %llu"
				       " inline_us %llu",
				       READ_ONCE(rtier->bio_fast),
				       READ_ONCE(rtier->bio_slow),
				       READ_ONCE(rtier->bio_defer),
				       READ_ONCE(rtier->bio_defer_write),
				       READ_ONCE(rtier->bio_inline_us));
			}
			{
				/*
				 * Chunk-work lifecycle debug segment,
				 * appended after "bio-path" (the
				 * append-only tail): create/reuse/
				 * collide/destroy, see the field
				 * comment in struct rtier_target.
				 * create vs reuse is the per-bio
				 * churn signal; destroy is the
				 * teardown cross-check. Plain
				 * WRITE_ONCE counters, benign race.
				 */
				DMEMIT(" cw-work create %llu reuse %llu"
				       " collide %llu destroy %llu",
				       READ_ONCE(rtier->cw_create),
				       READ_ONCE(rtier->cw_reuse),
				       READ_ONCE(rtier->cw_collide),
				       READ_ONCE(rtier->cw_destroy));
			}
			{
				/*
				 * Path B debug segment, appended after
				 * "cw-work" (the append-only tail):
				 * per-chunk reader/writer high-water
				 * marks. readers-hi == 0 means read
				 * sharing never took effect;
				 * writers-hi > 1 means writer
				 * contention (the t29 structural
				 * assertion truth source). Named "-hi"
				 * (not "-peak") to avoid colliding with
				 * the discard segment's "peak" token
				 * (the t22 disc_peak grep matches any
				 * "peak N").
				 */
				DMEMIT(" pathb readers-hi %u writers-hi %u",
				       READ_ONCE(rtier->readers_peak),
				       READ_ONCE(rtier->writers_peak));
			}
			{
				/*
				 * Unified migration segment, appended
				 * after "pathb" (the
				 * append-only tail): the single view over
				 * the fast reclaim + slow promote/swap
				 * time scales. promoted reuses the promote
				 * "moved" counter.
				 */
				struct rtier_migrate_status ms;

				rtier_migrate_status(rtier->metadata, &ms);
				if (ms.emitted)
					DMEMIT(" migrate promoted %llu"
					       " swapped %llu"
					       " cooldown-skip %llu"
					       " no-candidate %llu"
					       " vetoed %llu"
					       " swap-attempt %llu"
					       " swap-enq-fail %llu"
					       " swap-enq-cache %llu"
					       " swap-enq-reclaim %llu"
					       " swap-enq-queued %llu"
					       " swap-enq-full %llu"
					       " swap-enq-other %llu"
					       " ssd-read-sectors %llu"
					       " ssd-write-sectors %llu"
					       " emergency %s",
					       ms.promoted, ms.swapped,
					       ms.cooldown_skip,
					       ms.no_candidate, ms.vetoed,
					       ms.swap_attempts,
					       ms.swap_enq_fail,
					       ms.swap_enq_fail_cache,
					       ms.swap_enq_fail_reclaim,
					       ms.swap_enq_fail_queued,
					       ms.swap_enq_fail_full,
					       ms.swap_enq_fail_other,
					       ms.ssd_read_sectors,
					       ms.ssd_write_sectors,
					       ms.emergency ? "yes" : "no");
			}
			{
				/*
				 * Per-target parameter segment,
				 * appended after "migrate" at the
				 * very tail of the status string. Always
				 * emitted: these are the effective values
				 * the target actually uses, the source of
				 * truth --status reads. The three global
				 * debug hooks are absent here.
				 */
				struct rtier_params_status ps;

				rtier_params_status(rtier->metadata, &ps);
				DMEMIT(" param tier_enable %u"
				       " tier_promote_ghost %u"
				       " tier_promote_heat %u"
				       " tier_shadow %u"
				       " tier_shadow_pressure %u"
				       " tier_promote_free_hwm %u"
				       " tier_promote_heat_min %u"
				       " migrate_batch %u"
				       " tier_heat_age_period %u"
				       " reclaim_cache_free_hwm %u"
				       " reclaim_heartbeat %u"
				       " migrate_emergency_free_hwm %u"
				       " discard_batch_count %u"
				       " ckpt_disable %u"
				       " ckpt_interval_ms %u"
				       " lru_throttle_hz %u"
				       " flush_period %u"
				       " copy_throttle %u"
				       " swap_heat_margin %u",
				       ps.tier_enable,
				       ps.tier_promote_ghost,
				       ps.tier_promote_heat,
				       ps.tier_shadow,
				       ps.tier_shadow_pressure,
				       ps.tier_promote_free_hwm,
				       ps.tier_promote_heat_min,
				       ps.migrate_batch,
				       ps.tier_heat_age_period,
				       ps.reclaim_cache_free_hwm,
				       ps.reclaim_heartbeat,
				       ps.migrate_emergency_free_hwm,
				       ps.discard_batch_count,
				       ps.ckpt_disable,
				       ps.ckpt_interval_ms,
				       ps.lru_throttle_hz,
				       ps.flush_period,
				       ps.copy_throttle,
				       ps.swap_heat_margin);
			}
			{
				/*
				 * Live QoS segment: the copy
				 * engine's current ioprio class, throttle
				 * cap and in-flight job count per engine,
				 * appended after "param" at the very tail
				 * of the status string. Always emitted:
				 * the state exists whether or not a copy
				 * is running (an idle target reads its
				 * default class/throttle). The class is the
				 * enum rtier_qos_class value (0 user, 1
				 * reclaim, 2 promote, 3 emergency).
				 */
				struct rtier_qos_status qs;

				rtier_qos_status(rtier->metadata, &qs);
				DMEMIT(" qos"
				       " reclaim0 class %u throttle %u jobs %u"
				       " reclaim1 class %u throttle %u jobs %u"
				       " promote class %u throttle %u jobs %u",
				       qs.reclaim[0].qos_class,
				       qs.reclaim[0].throttle,
				       qs.reclaim[0].num_io_jobs,
				       qs.reclaim[1].qos_class,
				       qs.reclaim[1].throttle,
				       qs.reclaim[1].num_io_jobs,
				       qs.promote.qos_class,
				       qs.promote.throttle,
				       qs.promote.num_io_jobs);
			}
			{
				/*
				 * Geometry self-attestation, appended
				 * after "qos" at the very tail of the
				 * status string. This segment exists
				 * because the super block position is
				 * itself a function of the zone size: a
				 * wrong ctr zone_size_mb= does not
				 * produce a geometry error, it makes the
				 * loader read an unrelated block and fail
				 * there, indistinguishable from a blank or
				 * foreign device. Without this segment the
				 * effective geometry is unobservable.
				 */
				static const char * const src[] = {
					"zoned-hw", "sb", "ctr-param", "default"
				};
				unsigned int s = rtier->zone_size_src;

				if (s >= ARRAY_SIZE(src))
					s = ARRAY_SIZE(src) - 1;
				DMEMIT(" geometry zone-blocks %u zone-mb %u src %s secondary %s",
				       rtier_zone_nr_blocks(rtier->metadata),
				       rtier_zone_nr_blocks(rtier->metadata) >>
					(20 - RTIER_BLOCK_SHIFT),
				       src[s],
				       (rtier->dev[1].flags & RTIER_BDEV_REGULAR) ?
				       "regular" : "zoned");
			}
		}
		break;
	case STATUSTYPE_TABLE:
		dev = &rtier->dev[0];
		format_dev_t(buf, dev->bdev->bd_dev);
		DMEMIT("%s", buf);
		for (i = 1; i < rtier->nr_ddevs; i++) {
			dev = &rtier->dev[i];
			format_dev_t(buf, dev->bdev->bd_dev);
			DMEMIT(" %s", buf);
		}
		/* Echo the ctr-time key=value overrides so the table is
		 * self-describing and round-trips through "dmsetup table"
		 * -> reload. */
		for (i = 0; i < rtier->nr_ctr_params; i++)
			DMEMIT(" %s", rtier->ctr_params[i]);
		break;
	case STATUSTYPE_IMA:
		*result = '\0';
		break;
	}
}

static int rtier_message(struct dm_target *ti, unsigned int argc, char **argv,
		       char *result, unsigned int maxlen)
{
	struct rtier_target *rtier = ti->private;
	int r = -EINVAL;

	if (!strcasecmp(argv[0], "reclaim")) {
		int i;

		for (i = 0; i < rtier->nr_ddevs; i++)
			rtier_schedule_reclaim(rtier_dev_reclaim(&rtier->dev[i]));
		r = 0;
	} else if (!strcasecmp(argv[0], "discard")) {
		/*
		 * Explicit full-disk trim of the free cache space. Never
		 * done automatically at load time (a live reload reads
		 * metadata that may lag the still-active old instance);
		 * this message is the opt-in. See rtier_discard_message().
		 */
		r = rtier_discard_message(rtier->metadata);
	} else if (!strcasecmp(argv[0], "ckpt")) {
		/*
		 * Synchronous checkpoint write: only return after the
		 * checkpoint has reached disk, reporting the result.
		 */
		r = rtier_ckpt_sync(rtier->metadata);
		if (r == -EAGAIN) {
			/* Only an uncommitted map requires an SSD barrier. */
			r = rtier_flush_metadata(rtier->metadata);
			if (!r)
				r = rtier_ckpt_sync(rtier->metadata);
		}
	} else if (!strcasecmp(argv[0], "param")) {
		/*
		 * Per-target runtime tunable: "param <name> <value>".
		 * The value is written to the target's own copy (a reload
		 * or a restart reverts it to the module-parameter default).
		 * No explicit re-arm/drain here: tier_enable turning 0 is
		 * drained lazily by the promote scan's master-switch-off
		 * branch on the next period, and tier_heat_age_period only
		 * affects the next arming (the same semantics as the old
		 * callback-less sysfs module parameters).
		 */
		if (argc != 3) {
			DMERR("param requires a name and a value");
			r = -EINVAL;
		} else if (rtier_param_set(rtier->metadata, argv[1],
					  argv[2])) {
			DMERR("unknown or invalid parameter %s", argv[1]);
			r = -EINVAL;
		} else {
			r = 0;
		}
	} else
		DMERR("unrecognized message %s", argv[0]);
	return r;
}

static struct target_type rtier_target = {
	.name		 = "rtier",
	.version	 = {1, 0, 0},
	.features	 = DM_TARGET_SINGLETON | DM_TARGET_MIXED_ZONED_MODEL,
	.module		 = THIS_MODULE,
	.ctr		 = rtier_ctr,
	.dtr		 = rtier_dtr,
	.map		 = rtier_map,
	.io_hints	 = rtier_io_hints,
	.prepare_ioctl	 = rtier_prepare_ioctl,
	.postsuspend	 = rtier_suspend,
	.resume		 = rtier_resume,
	.iterate_devices = rtier_iterate_devices,
	.status		 = rtier_status,
	.message	 = rtier_message,
};

static int __init dm_rtier_init(void)
{
	int r;

	/* Heat debugfs directory before the target registers: a target
	 * created during registration must find the directory ready. */
	r = rtier_heat_debugfs_init();
	if (r)
		return r;
#ifdef CONFIG_RTIER_TRACE
	(void)rtier_trace_init();
#endif
	r = dm_register_target(&rtier_target);
	if (r) {
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_exit();
#endif
		rtier_heat_debugfs_exit();
		return r;
	}

	return 0;
}

static void __exit dm_rtier_exit(void)
{
	dm_unregister_target(&rtier_target);
#ifdef CONFIG_RTIER_TRACE
	rtier_trace_exit();
#endif
	rtier_heat_debugfs_exit();
}

module_init(dm_rtier_init);
module_exit(dm_rtier_exit);

MODULE_DESCRIPTION(DM_NAME " rtier target for zoned block devices");
MODULE_AUTHOR("Longhao Chen <longhao.chen@outlook.com>");
MODULE_LICENSE("GPL");
