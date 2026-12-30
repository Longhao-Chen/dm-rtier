// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier.h"
#include "dm-rtier-internal.h"
#ifdef CONFIG_RTIER_TRACE
#include "dm-rtier-trace-state.h"
#include "dm-rtier-trace.h"
#endif
#include "dm-rtier-tier-heat.h"

#include <linux/module.h>
#include <linux/delay.h>

#define	DM_MSG_PREFIX		"rtier reclaim"

struct rtier_reclaim {
	struct rtier_metadata     *metadata;

	struct delayed_work	work;
	struct workqueue_struct *wq;

	/*
	 * Copy infrastructure: client, completion bit and error status
	 * in one context shared with the promotion engine
	 * (dm-rtier-promote.c). Single-flight per context: this wq is an
	 * ordered workqueue, so only one copy is in flight per context
	 * at any time; the promotion engine embeds its own context with
	 * its own client. Never pass &zrc->copy_ctx to the promotion
	 * paths (double waiter on the same completion bit = data read
	 * as valid while still in flight).
	 */
	struct rtier_copy_ctx	copy_ctx;

	int			dev_idx;

	/*
	 * Consecutive reclaim-attempt failures: a demotion that failed
	 * while its zone stays allocated (bitmap read/alloc errors,
	 * copy/validate errors, -ENOSPC) or a pass interrupted by a
	 * waiting bio (TERMINATE -> -EINTR). rtier_reclaim_work() retries
	 * those at delay 0 a bounded number of times for real errors, or
	 * after a short delay for -EINTR (the copy loop has no progress
	 * pointer here, so -EINTR made no progress), and then backs off
	 * to the heartbeat until a pass succeeds - an unbounded delay-0
	 * retry of a persistent error spins the kworker. Reset on
	 * success; -EINTR counts toward the same bound so a waiter that
	 * keeps losing the map_lock race cannot keep the worker spinning.
	 */
	unsigned int		err_streak;

	unsigned long		flags;
};

/*
 * Reclaim state flags.
 */
enum {
	RTIER_RECLAIM_KCOPY,

	/*
	 * Reclaim is suspended: all three self-requeue sources (the
	 * gate-closed branch in rtier_reclaim_work(),
	 * rtier_should_reclaim() and rtier_schedule_reclaim()) must check
	 * this bit and stay quiet, otherwise the work keeps rescheduling
	 * itself while the target is suspended
	 * (cancel_delayed_work_sync() only cancels the queued instance,
	 * not the re-queue of a running one).
	 */
	RTIER_RECLAIM_SUSPEND,

	/*
	 * One-shot forced demotion (the swap's evict side):
	 * bypasses the tiering gate for a single reclaim pass, so the slow
	 * promote path can evict one coldest victim while in-band (net-zero
	 * against its promote side). Cleared by rtier_reclaim_work() once
	 * the pass completes.
	 */
	RTIER_RECLAIM_FORCE,
};

/*
 * Bounded delay-0 retry for a failed reclaim attempt (see
 * rtier_reclaim_work()). Chosen small and below the DMERR_LIMIT burst
 * (10 lines / 5 s) so a bounded burst of abort logs is never suppressed:
 * the real-error test counts them. After this many consecutive failures
 * the worker backs off to the heartbeat until a pass succeeds.
 */
#define RTIER_RECLAIM_ERR_STREAK_MAX	4

/*
 * A reclaim pass interrupted by a waiter's TERMINATE (-EINTR) has made
 * no progress: unlike a promote copy it passes progress == NULL. The
 * worker must not requeue at delay 0 and immediately pick the same zone
 * again before the waiter clears TERMINATE and takes the map lock;
 * short delay lets the waiter finish the handoff. Repeated -EINTR
 * counts toward RTIER_RECLAIM_ERR_STREAK_MAX and then falls back to the
 * heartbeat.
 */
#define RTIER_RECLAIM_EINTR_DELAY	(HZ / 20)

/*
 * Tiering: cache (SSD) free percentage above which reclaim stops even
 * when idle, so that hot data stays resident on the SSD. 0 disables the
 * gate (legacy behaviour: idle reclaim always runs); values above 100
 * are clamped to 100 by rtier_reclaim_hwm_norm(). 0644 so tests can
 * change it at runtime (via set_module_param, restored on exit).
 */
static unsigned int reclaim_cache_free_hwm = 20;
module_param(reclaim_cache_free_hwm, uint, 0644);
MODULE_PARM_DESC(reclaim_cache_free_hwm,
		 "Stop reclaim while the cache free percentage is at or above this mark (0 disables the gate)");

/*
 * Reclaim work heartbeat: the requeue period in seconds
 * when the reclaim worker has nothing to do (or the tiering gate is
 * closed). Replaces the RTIER_IDLE_PERIOD compile-time constant so it
 * is runtime-tunable per target. Clamped to [1, 3600] by
 * rtier_reclaim_heartbeat_norm() (0 would requeue at delay 0 and
 * hot-spin a kworker).
 */
static unsigned int reclaim_heartbeat = 10;
module_param(reclaim_heartbeat, uint, 0644);
MODULE_PARM_DESC(reclaim_heartbeat,
		 "Reclaim work heartbeat requeue period in seconds (clamped to 1..3600)");

/*
 * Copy-engine absolute bandwidth cap: the token-bucket
 * throttle percent applied to the reclaim copy and the promote copy.
 * 100 disables the limit. Clamped to [1, 100]: 0 would stop all copy
 * I/O. Replaces the RTIER_COPY_THROTTLE_DEFAULT constant. Both engines
 * re-read the per-target value at copy time (reclaim per pass, promote
 * per request), so a runtime "param" message takes effect immediately.
 */
static unsigned int copy_throttle = 90;
module_param(copy_throttle, uint, 0644);
MODULE_PARM_DESC(copy_throttle,
		 "Copy-engine absolute bandwidth cap percent (clamped to 1..100)");

unsigned int rtier_copy_throttle(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.copy_throttle);
}

void rtier_copy_throttle_set(struct rtier_metadata *zmd, unsigned int v)
{
	if (v < 1)
		v = 1;
	else if (v > 100)
		v = 100;
	WRITE_ONCE(zmd->params.copy_throttle, v);
}

/*
 * Emergency free threshold: below this cache free
 * percentage the slow promote/swap path stands down and the fast
 * reclaim goes full-throttle. 0 disables the emergency mode. Must be
 * strictly below the reclaim floor to be meaningful (it is only checked
 * when the direction is already EVICT).
 */
static unsigned int migrate_emergency_free_hwm = 10;
module_param(migrate_emergency_free_hwm, uint, 0644);
MODULE_PARM_DESC(migrate_emergency_free_hwm,
		 "Emergency free percentage: below it promotion/swap stop and reclaim goes full-throttle (0 disables)");

unsigned int rtier_migrate_emergency_free_hwm(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.migrate_emergency_free_hwm);
}

void rtier_migrate_emergency_free_hwm_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.migrate_emergency_free_hwm,
		   rtier_migrate_hwm_norm(v));
}


/*
 * Emergency mode state: true while the cache free
 * percentage is below the emergency threshold. Both the fast reclaim
 * (full-throttle) and the slow promote/swap (stand down) consult it.
 *
 * Enforcement (2.3/2.4): the emergency threshold must stay strictly
 * below the reclaim floor so "emergency" implies EVICT - but only when
 * the floor is non-zero (a gate-off floor already forces EVICT
 * everywhere, so the threshold is unconstrained there). A degraded
 * nr_cache == 0 layout has no cache to be low and is skipped; a zero
 * threshold disables it.
 */
bool rtier_migrate_emergency_now(struct rtier_metadata *zmd)
{
	unsigned int nr_cache = rtier_nr_cache_zones(zmd);
	unsigned int emergency = rtier_migrate_emergency_free_hwm(zmd);
	unsigned int reclaim = rtier_reclaim_cache_free_hwm(zmd);

	if (!nr_cache || !emergency)
		return false;
	if (reclaim && emergency >= reclaim)
		return false;

	return rtier_migrate_emergency(
		rtier_migrate_free_pct(rtier_nr_unmap_cache_zones(zmd),
				       nr_cache),
		emergency);
}

/*
 * Debug-only copy slice for the promotion tests (blocks; 0 = no
 * limit). When set, the shared copy loop yields with -EINTR after
 * copying at most that many blocks per call - deterministically, even
 * when the whole zone was copied - so tests can stretch a 64 MiB copy
 * over several rounds and exercise the -EINTR resume/cooldown
 * protocol without racing real TERMINATE interrupts. Only effective
 * for calls with a progress pointer (the promotion path): the reclaim
 * call sites all pass NULL and are structurally immune, otherwise
 * setting this to 1 would stall every reclaim migration (copy one
 * block, synthetic -EINTR, delay-0 requeue hot spin, zero progress).
 * 0644 with set_module_param discipline: tests must restore 0.
 */
static unsigned int tier_debug_copy_slice = 0;
module_param(tier_debug_copy_slice, uint, 0644);
MODULE_PARM_DESC(tier_debug_copy_slice,
		 "Debug only: promote copies yield -EINTR after at most this many blocks per call (0 = no limit)");

/*
 * Debug only: fail the source-bitmap invalidation of a cache-source
 * demotion commit (rtier_reclaim_rnd_data). Value semantics: 1 injects
 * -EBUSY - the original meaning, which the reclaim worker classifies as
 * "back off to the heartbeat" - so tests observe the abort state (source
 * still mapped, data intact, redundant target reset) without repeated
 * full copies. Any other N injects -errno N (5 = -EIO), so tests can
 * exercise the REAL-error classification (bounded delay-0 retry, then
 * heartbeat back-off) without a real metadata read failure. 0644 with
 * set_module_param discipline: tests must restore 0.
 */
static unsigned int tier_debug_reclaim_invalidate_fail = 0;
module_param(tier_debug_reclaim_invalidate_fail, uint, 0644);
MODULE_PARM_DESC(tier_debug_reclaim_invalidate_fail,
		 "Debug only: fail cache-demotion source bitmap invalidation (1 = -EBUSY, N = -errno N, 4096 = second page, 0 = off)");

/*
 * The reclaim gate mark, exposed for the promotion engine: promotion
 * is disabled entirely while the mark is 0 (the gate is off, reclaim
 * reclaims everything, promotion would ping-pong with it).
 */
unsigned int rtier_reclaim_cache_free_hwm(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.reclaim_cache_free_hwm);
}

void rtier_reclaim_cache_free_hwm_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.reclaim_cache_free_hwm, rtier_reclaim_hwm_norm(v));
}

/*
 * Reclaim work heartbeat getter/setter: the per-target
 * requeue period in seconds. The setter runs the value through the
 * shared [1, 3600] clamp so a message-supplied value is always sane
 * before the work multiplies it by HZ.
 */
unsigned int rtier_reclaim_heartbeat(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.reclaim_heartbeat);
}

void rtier_reclaim_heartbeat_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.reclaim_heartbeat,
		   rtier_reclaim_heartbeat_norm(v));
}


/*
 * Align a sequential zone write pointer to chunk_block.
 */
static int rtier_reclaim_align_wp(struct rtier_metadata *zmd,
				  struct dm_zone *zone, sector_t block)
{
	struct rtier_dev *dev = zone->dev;
	sector_t wp_block = zone->wp_block;
	unsigned int nr_blocks;
	int ret;

	if (wp_block == block)
		return 0;

	if (wp_block > block)
		return -EIO;

	/*
	 * Zeroout the space between the write
	 * pointer and the requested position.
	 */
	nr_blocks = block - wp_block;
	ret = blk_zone_issue_zeroout(dev->bdev,
			rtier_start_sect(zmd, zone) + rtier_blk2sect(wp_block),
			rtier_blk2sect(nr_blocks), GFP_NOIO);
	if (ret) {
		rtier_dev_err(dev,
			    "Align zone %u wp %llu to %llu (wp+%u) blocks failed %d",
			    zone->id, (unsigned long long)wp_block,
			    (unsigned long long)block, nr_blocks, ret);
		rtier_check_bdev(dev);
		return ret;
	}

	zone->wp_block = block;

	return 0;
}

/*
 * Copy-engine token bucket: the in-process reproduction
 * of dm-kcopyd's io_job_start()/io_job_finish() rate-limit accounting,
 * so the absolute bandwidth cap survives the kcopyd removal. The
 * decision arithmetic is rtier_throttle_limited() from dm-rtier-qos.h
 * (shared with the unit tests); only the counter accounting and the
 * sleep retry live here.
 *
 * Unlike kcopyd, no spinlock: each context is single-flight (driven by
 * its own ordered workqueue) and its throttle value is written by the
 * same worker that runs the copy, so there is no concurrent access.
 * The decay keeps the two jiffies counters bounded (32-bit wrap).
 */
#define RTIER_COPY_ACCOUNT_INTERVAL_SHIFT	4	/* HZ=1000: 16 jiffies */
#define RTIER_COPY_SLEEP_USEC			100000
#define RTIER_COPY_MAX_SLEEPS			10

static void rtier_copy_throttle_start(struct rtier_copy_ctx *ctx)
{
	unsigned int throttle, now, difference;
	int slept = 0;

	if (ctx->throttle >= 100)
		goto skip;

try_again:
	throttle = READ_ONCE(ctx->throttle);
	now = jiffies;
	difference = now - ctx->last_jiffies;
	ctx->last_jiffies = now;
	if (ctx->num_io_jobs)
		ctx->io_period += difference;
	ctx->total_period += difference;

	if (ctx->io_period > ctx->total_period)
		ctx->io_period = ctx->total_period;

	if (ctx->total_period >=
	    (1U << RTIER_COPY_ACCOUNT_INTERVAL_SHIFT)) {
		int shift = fls(ctx->total_period >>
				RTIER_COPY_ACCOUNT_INTERVAL_SHIFT);

		ctx->total_period >>= shift;
		ctx->io_period >>= shift;
	}

	if (rtier_throttle_limited(throttle, ctx->io_period,
				   ctx->total_period) &&
	    slept < RTIER_COPY_MAX_SLEEPS) {
		slept++;
		fsleep(RTIER_COPY_SLEEP_USEC);
		goto try_again;
	}

skip:
	ctx->num_io_jobs++;
}

static void rtier_copy_throttle_finish(struct rtier_copy_ctx *ctx)
{
	unsigned int now, difference;

	ctx->num_io_jobs--;

	if (READ_ONCE(ctx->throttle) >= 100)
		return;

	if (!ctx->num_io_jobs) {
		now = jiffies;
		difference = now - ctx->last_jiffies;
		ctx->last_jiffies = now;
		ctx->io_period += difference;
		ctx->total_period += difference;

		if (ctx->io_period > ctx->total_period)
			ctx->io_period = ctx->total_period;
	}
}

/*
 * Per-device reclaim state for rtier_status(). The flag bits are read
 * without locking: a status snapshot may race with a state change and
 * report the previous state, which is fine for an observation (the
 * same applies to kc_err).
 */
void rtier_reclaim_status(struct rtier_reclaim *zrc, bool *suspended,
			  bool *kcopy, int *kc_err)
{
	*suspended = test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags);
	*kcopy = test_bit(RTIER_RECLAIM_KCOPY, &zrc->copy_ctx.flags);
	*kc_err = zrc->copy_ctx.err;
}

/*
 * Live QoS snapshot for the "qos" status segment. Defined
 * in the reclaim file because struct rtier_reclaim (and thus the
 * reclaim copy context) is private to it; the promote copy context is
 * reachable through zmd->migrate.promote (dm-rtier-internal.h). Reads
 * each engine's qos_class / throttle / in-flight jobs without locks
 * (benign race, like every other runtime getter): the throttle value is
 * written by the same ordered worker that runs the copy, so a snapshot
 * may report the previous round's value, which is fine for observation.
 */
void rtier_qos_status(struct rtier_metadata *zmd, struct rtier_qos_status *st)
{
	struct rtier_reclaim *zrc;
	int i;

	memset(st, 0, sizeof(*st));

	for (i = 0; i < zmd->nr_devs && i < ARRAY_SIZE(st->reclaim); i++) {
		zrc = rtier_dev_reclaim(&zmd->dev[i]);
		if (!zrc)
			continue;
		st->reclaim[i].qos_class = zrc->copy_ctx.qos_class;
		st->reclaim[i].throttle = READ_ONCE(zrc->copy_ctx.throttle);
		st->reclaim[i].num_io_jobs = zrc->copy_ctx.num_io_jobs;
	}

	st->promote.qos_class = zmd->migrate.promote.copy_ctx.qos_class;
	st->promote.throttle = READ_ONCE(zmd->migrate.promote.copy_ctx.throttle);
	st->promote.num_io_jobs = zmd->migrate.promote.copy_ctx.num_io_jobs;
}

/* The copy loop uses the return code, not the per-region result bitmaps. */
static inline int rtier_copy_io(struct dm_io_request *req,
				struct dm_io_region *where, unsigned short ioprio)
{
#ifdef RTIER_DM_IO_HAS_UNSUP_BITS
	return dm_io(req, 1, where, NULL, NULL, ioprio);
#else
	return dm_io(req, 1, where, NULL, ioprio);
#endif
}

/*
 * Copy one valid run of src_zone into dst_zone in buf_blocks-sized
 * chunks, reading the source into the bounce buffer and writing the
 * buffer to the destination, both via dm_io() with the context's
 * ioprio class. The single dm_kcopyd_copy call (which internally
 * did this read-then-write with its own page pool and a hardcoded
 * IOPRIO_DEFAULT) is replaced with this direct loop so the copy
 * can carry an explicit ioprio.
 *
 * A hard-sequential destination is written strictly in block order
 * (done only increases), so the chunking preserves the sequential-write
 * requirement; the caller's rtier_reclaim_align_wp() zeroed the gap
 * before the run and advances wp_block only after the whole run
 * succeeds. A mid-run write failure therefore leaves wp_block at the
 * run start while the hardware write pointer has already advanced past
 * the chunks that did land: the next attempt's align_wp() sees
 * wp_block == block and returns without re-zeroing, so the retry write
 * lands below the hardware pointer and is rejected - the chunk cannot
 * self-heal a partial write and needs a ZONE_RESET (the same recovery
 * limitation kcopyd's DM_KCOPYD_WRITE_SEQ had; no data is lost because
 * the source zone is only unmapped after a full successful copy).
 * The RTIER_RECLAIM_KCOPY bit brackets each dm_io() so the status
 * segment still observes "busy" while a copy is in flight.
 */
static int rtier_copy_region(struct rtier_copy_ctx *ctx,
			     struct dm_zone *src_zone,
			     struct dm_zone *dst_zone,
			     sector_t block, sector_t nr_blocks)
{
	struct rtier_metadata *zmd = src_zone->dev->metadata;
	struct rtier_promote *promote = &zmd->migrate.promote;
	struct dm_io_request io_req = {
		.mem.type = DM_IO_VMA,
		.mem.ptr.vma = ctx->buf,
		.notify.fn = NULL,	/* synchronous */
		.client = ctx->io_client,
	};
	struct dm_io_region where;
	sector_t src_block = rtier_start_block(zmd, src_zone);
	sector_t dst_block = rtier_start_block(zmd, dst_zone);
	unsigned short ioprio = rtier_qos_ioprio(ctx->qos_class);
	sector_t done = 0;
	int ret;

	ctx->err = 0;

	while (done < nr_blocks) {
		sector_t chunk = min_t(sector_t, nr_blocks - done,
				       ctx->buf_blocks);

		/* Read the source chunk into the bounce buffer. */
		rtier_copy_throttle_start(ctx);
		set_bit(RTIER_RECLAIM_KCOPY, &ctx->flags);
		io_req.bi_opf = REQ_OP_READ;
		where.bdev = src_zone->dev->bdev;
		where.sector = rtier_blk2sect(src_block + block + done);
		where.count = rtier_blk2sect(chunk);
		ret = rtier_copy_io(&io_req, &where, ioprio);
		clear_bit(RTIER_RECLAIM_KCOPY, &ctx->flags);
		rtier_copy_throttle_finish(ctx);
		if (ret) {
			ctx->err = ret;
			return ret;
		}
		if (rtier_is_cache(src_zone))
			WRITE_ONCE(promote->ssd_read_sectors,
				   READ_ONCE(promote->ssd_read_sectors) +
				   rtier_blk2sect(chunk));

		/* Write the bounce buffer out to the destination chunk. */
		rtier_copy_throttle_start(ctx);
		set_bit(RTIER_RECLAIM_KCOPY, &ctx->flags);
		io_req.bi_opf = REQ_OP_WRITE;
		where.bdev = dst_zone->dev->bdev;
		where.sector = rtier_blk2sect(dst_block + block + done);
		where.count = rtier_blk2sect(chunk);
		ret = rtier_copy_io(&io_req, &where, ioprio);
		clear_bit(RTIER_RECLAIM_KCOPY, &ctx->flags);
		rtier_copy_throttle_finish(ctx);
		if (ret) {
			ctx->err = ret;
			return ret;
		}
		if (rtier_is_cache(dst_zone))
			WRITE_ONCE(promote->ssd_write_sectors,
				   READ_ONCE(promote->ssd_write_sectors) +
				   rtier_blk2sect(chunk));

		done += chunk;
	}

	return 0;
}

/*
 * Copy valid blocks of src_zone into dst_zone.
 *
 * progress == NULL copies from block 0 and reports nothing (the
 * reclaim call sites); the promotion engine passes its per-request
 * progress field: the copy resumes from *progress and stores the last
 * completed block there, so a -EINTR (TERMINATE interrupt or debug
 * copy slice) resumes monotonically instead of restarting from zero.
 * The metadata is derived from the source zone's device: src and dst
 * always belong to the same metadata in both engines.
 */
int rtier_reclaim_copy(struct rtier_copy_ctx *ctx,
		       struct dm_zone *src_zone, struct dm_zone *dst_zone,
		       sector_t *progress)
{
	struct rtier_metadata *zmd = src_zone->dev->metadata;
	sector_t block = 0, end_block;
	sector_t nr_blocks;
	sector_t copied = 0;
	int ret;

	/*
	 * A hardware sequential source's write pointer is a usable copy
	 * length only while it is meaningful. Read-only/offline zones
	 * report wp == -1 and their wp_block is clamped to 0; using it as
	 * the length would copy nothing while the bitmap transfer still
	 * marks the destination valid - silent corruption. Fall back to the
	 * bitmap-driven full range: the degraded zone is still readable for
	 * the rescue copy.
	 */
	if (rtier_is_seq(src_zone) &&
	    !rtier_is_readonly(src_zone) && !rtier_is_offline(src_zone))
		end_block = src_zone->wp_block;
	else
		end_block = rtier_zone_nr_blocks(zmd);

	if (progress)
		block = *progress;

	while (block < end_block) {
		if (src_zone->dev->flags & RTIER_BDEV_DYING)
			return -EIO;
		if (dst_zone->dev->flags & RTIER_BDEV_DYING)
			return -EIO;

		if (rtier_reclaim_should_terminate(src_zone))
			return -EINTR;

		/* Get a valid region from the source zone */
		ret = rtier_first_valid_block(zmd, src_zone, &block);
		if (ret <= 0)
			return ret;
		nr_blocks = ret;
		/*
		 * Debug copy slice: cap the region so that at most slice
		 * blocks are copied per call. Without the cap a single
		 * contiguous run (the whole zone in the common case)
		 * would be copied in one region and the yield below would
		 * only add one pointless -EINTR round on top. progress
		 * == NULL (reclaim) never reaches this.
		 */
		if (progress &&
		    rtier_tier_slice_active(tier_debug_copy_slice, true)) {
			sector_t left = tier_debug_copy_slice - copied;

			if (nr_blocks > left)
				nr_blocks = left;
		}

		/*
		 * If we are writing in a sequential zone, we must make sure
		 * that writes are sequential. So Zeroout any eventual hole
		 * between writes.
		 */
		if (rtier_is_seq(dst_zone)) {
			ret = rtier_reclaim_align_wp(zmd, dst_zone, block);
			if (ret)
				return ret;
		}

		/* Copy the valid region (chunked read-then-write). */
		ret = rtier_copy_region(ctx, src_zone, dst_zone, block,
					nr_blocks);
		if (ret)
			return ret;

		block += nr_blocks;
		copied += nr_blocks;
		if (rtier_is_seq(dst_zone))
			dst_zone->wp_block = block;
		if (progress) {
			*progress = block;
			/*
			 * Debug copy slice: yield after at most slice
			 * blocks per call, unconditionally - even when
			 * the whole zone was copied - so tests can
			 * deterministically exercise the -EINTR resume
			 * protocol. progress == NULL (reclaim) never
			 * reaches this: see tier_debug_copy_slice.
			 */
			if (rtier_tier_slice_active(tier_debug_copy_slice,
						    true) &&
			    copied >= tier_debug_copy_slice)
				return -EINTR;
		}
	}

	return 0;
}

/*
 * Move valid blocks of dzone buffer zone into dzone (after its write pointer)
 * and free the buffer zone.
 */
static int rtier_reclaim_buf(struct rtier_reclaim *zrc, struct dm_zone *dzone)
{
	struct dm_zone *bzone = dzone->bzone;
	sector_t chunk_block = dzone->wp_block;
	struct rtier_metadata *zmd = zrc->metadata;
	int ret;

	DMDEBUG("(%s/%u): Chunk %u, move buf zone %u (weight %u) to data zone %u (weight %u)",
		rtier_metadata_label(zmd), zrc->dev_idx,
		dzone->chunk, bzone->id, rtier_weight(bzone),
		dzone->id, rtier_weight(dzone));

	/* Copy to the capacity tier and make it durable before retiring bzone. */
	ret = rtier_reclaim_copy(&zrc->copy_ctx, bzone, dzone, NULL);
	if (!ret && rtier_weight(bzone))
		ret = blkdev_issue_flush(dzone->dev->bdev);
	if (ret < 0)
		return ret;

	rtier_lock_flush(zmd);

	/* Publish the merge and clear the source only after both are prepared. */
	ret = rtier_move_valid_blocks(zmd, bzone, dzone, chunk_block);
	if (ret == 0) {
		rtier_lock_map(zmd);
		rtier_unmap_zone(zmd, bzone);
		rtier_unlock_zone_reclaim(dzone);
		rtier_retire_zone(zmd, bzone);
		rtier_unlock_map(zmd);
	} else {
		DMERR_LIMIT("(%s): buffer zone %u bitmap move failed, "
			    "err %d - buffer kept",
			    rtier_metadata_label(zmd), bzone->id, ret);
	}

	rtier_unlock_flush(zmd);

	return ret;
}

/*
 * Merge valid blocks of dzone into its buffer zone and free dzone
 * (the source free is deferred to the flush-first reset worker,
 * rtier_promote_reset_defer, when the promotion engine is up - see the
 * commit below; with no reset worker release still waits on commit).
 *
 * Exported in ctx form for the promotion engine: this is the "promote
 * a buffered sequential chunk" commit sequence (merge into the cache
 * buffer zone, which makes the chunk SSD-resident), single-sourced
 * with the reclaim path so the two can never drift apart. Unlock
 * asymmetry: on success the commit sequence unlocks the zone reclaim
 * bit itself (inside rtier_unmap_zone's map_lock section, before the
 * free, mirroring the reclaim order); on failure it does NOT unlock -
 * the caller must unlock the zone (a uniform unlock here could clear a
 * lock the zone gained from reclaim while we waited, letting two
 * writers touch one zone).
 */
int rtier_reclaim_seq_data(struct rtier_copy_ctx *ctx, struct dm_zone *dzone,
			   sector_t *progress)
{
	unsigned int chunk = dzone->chunk;
	struct dm_zone *bzone = dzone->bzone;
	struct rtier_metadata *zmd = dzone->dev->metadata;
	int ret = 0;

	DMDEBUG("(%s/%u): Chunk %u, move data zone %u (weight %u) to buf zone %u (weight %u)",
		rtier_metadata_label(zmd), dzone->dev->dev_idx,
		chunk, dzone->id, rtier_weight(dzone),
		bzone->id, rtier_weight(bzone));

	/* Flush data zone into the buffer zone */
	ret = rtier_reclaim_copy(ctx, dzone, bzone, progress);
	if (ret < 0)
		return ret;

	rtier_lock_flush(zmd);

	/* Publish the merge and clear the source only after both are prepared. */
	ret = rtier_move_valid_blocks(zmd, dzone, bzone, 0);
	if (ret) {
		DMERR_LIMIT("(%s): data zone %u bitmap move failed, "
			    "err %d - commit aborted",
			    rtier_metadata_label(zmd), dzone->id, ret);
		goto out_unlock_flush;
	}

	/* Free the data zone and remap the chunk to the buffer zone. */
	rtier_lock_map(zmd);
	rtier_unmap_zone(zmd, bzone);
	rtier_unmap_zone(zmd, dzone);
	rtier_unlock_zone_reclaim(dzone);
	rtier_retire_zone(zmd, dzone);
	rtier_map_zone(zmd, bzone, chunk);
	rtier_unlock_map(zmd);

out_unlock_flush:
	rtier_unlock_flush(zmd);

	return ret;
}

/*
 * Move valid blocks of the cache zone dzone into a free sequential zone.
 * Once blocks are moved, remap the zone chunk to the sequential zone.
 *
 * A cache-source demotion first tries the chunk's shadow: consuming it
 * is a zero-writeback eviction (the shadow bitmap already equals the
 * authoritative data, no copy, no new sequential zone). The shadow
 * table entry is cleared and the zone removed from the shadow list
 * under map_lock; the remap below switches the chunk onto the shadow
 * zone and the cache zone goes through the regular free path (discard
 * pipeline). The crash-consistency order is the same as the copy path
 * and strictly simpler (no mid-copy state): a crash before the flush
 * rolls back to "cache mapped + entry present" and the mount
 * normalization accepts the shadow again.
 */
#ifdef CONFIG_RTIER_TRACE
/* Immutable per-reclaim request identity captured while the candidate is
 * still owned by this worker. Helpers receive it by value/pointer and never
 * read trace fields back from a retired/reusable dzone. */
struct rtier_reclaim_trace_id {
	u64	request_id;
	u64	session_id;
	u64	generation;
	u32	chunk;
	u32	zone_id;
};
#endif

static int rtier_reclaim_rnd_data(struct rtier_reclaim *zrc,
				  struct dm_zone *dzone
#ifdef CONFIG_RTIER_TRACE
				  , const struct rtier_reclaim_trace_id *tid
#endif
				  )
{
	unsigned int chunk = dzone->chunk;
	struct dm_zone *szone = NULL;
	struct dm_zone *shadow_zone = NULL;
	struct rtier_metadata *zmd = zrc->metadata;
	int ret;
	int alloc_flags = RTIER_ALLOC_SEQ;

#ifdef CONFIG_RTIER_TRACE
	unsigned int trace_src_weight = rtier_weight(dzone);

	rtier_trace_reclaim_bound(zmd, tid->request_id, tid->session_id,
				  tid->generation, chunk, dzone->id,
				  RTIER_PROMOTE_UNMAPPED,
				  (u64)trace_src_weight << RTIER_BLOCK_SHIFT,
				  trace_src_weight, 0, DMRT_RA_START,
				  DMRT_ORIGIN_RECLAIM,
				  DMRT_REASON_RECLAIM, 0);
#endif

	/*
	 * Shadow consumption hook, before the sequential zone
	 * allocation. The flush lock is taken first (flush -> map
	 * order, the same nesting as the commit sections below): the
	 * take clears the shadow table entry, and that write must not
	 * tear a concurrent checkpoint snapshot (the snapshot copies
	 * the shadow table under the flush lock - a torn copy could
	 * plant a garbage entry in the mirror). The take itself only
	 * needs promote->lock internally; the map lock is held for the
	 * allocation fallback and the list discipline.
	 */
	rtier_lock_flush(zmd);
	rtier_lock_map(zmd);
	if (rtier_is_cache(dzone))
		shadow_zone = rtier_promote_shadow_take(zmd, chunk);
	if (!shadow_zone) {
		/* Get a free sequential zone */
		szone = rtier_alloc_zone(zmd, zrc->dev_idx,
				       alloc_flags | RTIER_ALLOC_RECLAIM);
	}
	rtier_unlock_map(zmd);
	rtier_unlock_flush(zmd);
	if (!szone && !shadow_zone) {
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_reclaim_bound(zmd, tid->request_id,
					  tid->session_id, tid->generation, chunk,
					  dzone->id, RTIER_PROMOTE_UNMAPPED,
					  0, trace_src_weight, 0,
					  DMRT_RA_ERROR,
					  DMRT_ORIGIN_RECLAIM,
					  DMRT_REASON_RECLAIM, -ENOSPC);
#endif
		return -ENOSPC;
	}

	DMDEBUG("(%s/%u): Chunk %u, move cache zone %u (weight %u) to %s zone %u",
		rtier_metadata_label(zmd), zrc->dev_idx, chunk,
		dzone->id, rtier_weight(dzone),
		shadow_zone ? "shadow" : "seq",
		shadow_zone ? shadow_zone->id : szone->id);

	if (shadow_zone) {
		/*
		 * Zero-writeback eviction: no copy and no bitmap
		 * transfer - the shadow bitmap already equals the
		 * authoritative data.
		 */
		ret = 0;
		rtier_lock_flush(zmd);
	} else {
		/* Flush the cache zone into the sequential zone */
		ret = rtier_reclaim_copy(&zrc->copy_ctx, dzone, szone, NULL);
		/* The copy is synchronous but might only be in the drive cache. */
		if (!ret)
			ret = blkdev_issue_flush(szone->dev->bdev);

		rtier_lock_flush(zmd);

		if (ret == 0) {
			/* Validate copied blocks */
			ret = rtier_copy_valid_blocks(zmd, dzone, szone);
		}
	}
	if (ret) {
		/*
		 * Copy/validate failed before any map change. Discard the
		 * redundant sequential target through the pin-first reset
		 * path: a partial bitmap copy must never be reset/freed
		 * with stale valid bits.
		 */
		rtier_lock_map(zmd);
		if (szone)
			rtier_promote_redundant_reset(zmd, szone);
		rtier_unlock_map(zmd);
	} else {
		/*
		 * Free the data zone and remap the chunk. Clear the source
		 * bitmap first: if that fails, abort before unmapping.
		 * Freeing a cache dzone with a stale bitmap would put valid
		 * bits for blocks that are no longer mapped onto the free
		 * list; cache zones are not covered by the mount orphan
		 * sweep, so a later reuse could reclaim/serve garbage. On
		 * abort the chunk stays on dzone (data intact) and the
		 * prepared seq target or consumed shadow is quarantined.
		 */
		unsigned int inject = READ_ONCE(tier_debug_reclaim_invalidate_fail);

		if (inject && inject != MAX_ERRNO + 1) {
			ret = inject == 1 ? -EBUSY :
				(inject <= MAX_ERRNO ? -(int)inject : -EINVAL);
		} else {
			ret = rtier_invalidate_reclaim_source(zmd, dzone,
						inject == MAX_ERRNO + 1);
		}
		if (ret) {
			DMERR_LIMIT("(%s): cache zone %u bitmap invalidation "
				    "failed, err %d - demotion aborted",
				    rtier_metadata_label(zmd), dzone->id, ret);
			rtier_lock_map(zmd);
			rtier_promote_redundant_reset(zmd,
					shadow_zone ? shadow_zone : szone);
			rtier_unlock_map(zmd);
			/* The caller unlocks dzone's reclaim lock. */
		} else {
			rtier_lock_map(zmd);
			rtier_unmap_zone(zmd, dzone);
			rtier_unlock_zone_reclaim(dzone);
			rtier_retire_zone(zmd, dzone);
#ifdef CONFIG_RTIER_TRACE
			/* COPY_DONE must describe the data actually copied.
			 * dzone weight is zero after invalidate; use the saved
			 * pre-invalidate weight. A shadow target is a zero-copy
			 * reuse and must not be reported as a copy. */
			rtier_trace_reclaim_bound(zmd,
				tid->request_id,
				tid->session_id,
				tid->generation,
				chunk, dzone->id,
				shadow_zone ? shadow_zone->id : szone->id,
				shadow_zone ? 0 :
					(u64)trace_src_weight <<
					RTIER_BLOCK_SHIFT,
				shadow_zone ? 0 : trace_src_weight, 0,
				shadow_zone ? DMRT_RA_REUSE : DMRT_RA_COPY_DONE,
				DMRT_ORIGIN_RECLAIM, DMRT_REASON_RECLAIM, 0);
#endif
			rtier_map_zone(zmd,
				       shadow_zone ? shadow_zone : szone,
				       chunk);
#ifdef CONFIG_RTIER_TRACE
			rtier_trace_reclaim_bound(zmd,
				tid->request_id,
				tid->session_id,
				tid->generation,
				chunk, dzone->id,
				shadow_zone ? shadow_zone->id : szone->id,
				shadow_zone ? 0 :
					(u64)trace_src_weight <<
					RTIER_BLOCK_SHIFT,
				shadow_zone ? 0 : trace_src_weight, 0,
				DMRT_RA_RETIRE, DMRT_ORIGIN_RECLAIM,
				DMRT_REASON_RECLAIM, 0);
#endif
			/*
			 * Ghost entry for tiering promotion: only a cache-source
			 * migration is a demotion (rtier_reclaim_rnd_data() is
			 * only ever called for a cache dzone; the rnd data class
			 * is dead) so it is the only push point.
			 * reclaim_buf() and reclaim_seq_data() are not tiering
			 * changes either (the chunk stays SMR-resident or is
			 * elevated as a side effect) and deliberately do not
			 * push.
			 */
			if (rtier_is_cache(dzone)) {
				rtier_promote_push(zmd, chunk);
				/* Record the demotion for the per-chunk cooldown
				 *: a cache-source demotion is a
				 * tiering change in the OUT direction. */
				rtier_migrate_record(zmd, chunk,
						     RTIER_MIGRATE_DIR_OUT);
			}
			rtier_unlock_map(zmd);
		}
	}

	rtier_unlock_flush(zmd);
#ifdef CONFIG_RTIER_TRACE
	if (ret)
		rtier_trace_reclaim_bound(zmd, tid->request_id,
				    tid->session_id,
				    tid->generation, chunk,
				    dzone->id, RTIER_PROMOTE_UNMAPPED, 0,
				    trace_src_weight, 0, DMRT_RA_ERROR,
				    DMRT_ORIGIN_RECLAIM,
				    DMRT_REASON_RECLAIM,
				    (s8)(ret < -128 ? -128 :
					 ret > 127 ? 127 : ret));
#endif

	return ret;
}

/*
 * Reclaim an empty zone (weight == 0): unmap it and release it. Data
 * zones of both classes reach this helper - a cache zone whose chunk
 * was fully discarded, or a sequential zone a
 * bio-side discard fully invalidated: both are kept mapped by the
 * discard bio path (the zone stays active at put time)
 * and are released here.
 *
 * Commit the unmap before making the zone allocatable or resetting it.
 * The same rule applies to SSD and software-sequential zones: a new
 * write could overwrite data still referenced by the last durable map.
 */
static void rtier_reclaim_empty(struct rtier_reclaim *zrc,
				struct dm_zone *dzone
#ifdef CONFIG_RTIER_TRACE
				, const struct rtier_reclaim_trace_id *tid
#endif
				)
{
	struct rtier_metadata *zmd = zrc->metadata;

#ifdef CONFIG_RTIER_TRACE
	u64 trace_chunk = tid->chunk;
	u64 trace_zone = tid->zone_id;
	u64 trace_sid = tid->session_id;
	u64 trace_gen = tid->generation;
#endif
	rtier_lock_flush(zmd);
	rtier_lock_map(zmd);
	rtier_unmap_zone(zmd, dzone);
	rtier_unlock_zone_reclaim(dzone);
	rtier_retire_zone(zmd, dzone);
	rtier_unlock_map(zmd);
	rtier_unlock_flush(zmd);
#ifdef CONFIG_RTIER_TRACE
	rtier_trace_reclaim_bound(zmd, tid->request_id, trace_sid,
			    trace_gen, trace_chunk, trace_zone,
			    RTIER_PROMOTE_UNMAPPED, 0, 0, 0,
			    DMRT_RA_RETIRE, DMRT_ORIGIN_RECLAIM,
			    DMRT_REASON_RECLAIM, 0);
#endif
}

/*
 * Find a candidate zone for reclaim and process it.
 */
static int rtier_do_reclaim(struct rtier_reclaim *zrc)
{
	struct rtier_metadata *zmd = zrc->metadata;
	struct dm_zone *dzone;
	struct dm_zone *rzone;
	unsigned long start;
	int ret;
#ifdef CONFIG_RTIER_TRACE
	bool have_trace_req = false;
	bool trace_buffered = false;
	struct rtier_reclaim_trace_id tid = { 0 };
#endif

	/* Allocation may have kicked us with no free cache slots. Reuse
	 * already-retired space rather than waiting for the periodic flush
	 * (or doing a needless copy while an empty buffer is retired). */
	if (!atomic_read(&zmd->unmap_nr_cache) &&
	    READ_ONCE(zmd->nr_retired_cache)) {
		ret = rtier_flush_metadata(zmd);
		return ret ? ret : -EBUSY;
	}

	/* Get a data zone */
	dzone = rtier_get_zone_for_reclaim(zmd, zrc->dev_idx);
	if (!dzone) {
		DMDEBUG("(%s/%u): No zone found to reclaim",
			rtier_metadata_label(zmd), zrc->dev_idx);
		return -EBUSY;
	}
	rzone = dzone;

#ifdef CONFIG_RTIER_TRACE
	{
		unsigned int trace_weight = rtier_weight(dzone);

		tid.request_id = rtier_trace_new_request(zmd);
		tid.chunk = dzone->chunk;
		tid.zone_id = dzone->id;
		(void)rtier_trace_session_get(zmd, &tid.session_id,
					     &tid.generation);
		have_trace_req = true;
		rtier_trace_reclaim_bound(zmd, tid.request_id,
					  tid.session_id, tid.generation,
					  tid.chunk, tid.zone_id,
					  RTIER_PROMOTE_UNMAPPED,
					  (u64)trace_weight << RTIER_BLOCK_SHIFT,
					  trace_weight, 0, DMRT_RA_CANDIDATE,
					  DMRT_ORIGIN_RECLAIM,
					  DMRT_REASON_RECLAIM, 0);
	}
#endif

	start = jiffies;
	if (rtier_is_cache(dzone)) {
		if (!rtier_weight(dzone)) {
			/* Empty zone */
			rtier_reclaim_empty(zrc, dzone
#ifdef CONFIG_RTIER_TRACE
					    , &tid
#endif
					    );
			ret = 0;
		} else {
			/*
			 * Reclaim the cache zone by moving its
			 * valid data blocks to a free sequential zone.
			 */
			ret = rtier_reclaim_rnd_data(zrc, dzone
#ifdef CONFIG_RTIER_TRACE
						     , &tid
#endif
						     );
		}
	} else if (!rtier_weight(dzone) && !dzone->bzone) {
		/*
		 * Empty unbuffered sequential zone (typically a chunk a
		 * bio-side discard fully invalidated): nothing to merge
		 * and no buffer zone to merge into - release it without
		 * a copy. Previously unreachable (the seq candidate scan
		 * required a buffer zone), so discard-emptied SMR
		 * capacity stayed stranded on the map list.
		 */
		rtier_reclaim_empty(zrc, dzone
#ifdef CONFIG_RTIER_TRACE
				    , &tid
#endif
				    );
		ret = 0;
	} else {
		struct dm_zone *bzone = dzone->bzone;
		sector_t chunk_block = 0;
#ifdef CONFIG_RTIER_TRACE
		u32 trace_bzone_id = bzone->id;
		unsigned int trace_weight = rtier_weight(dzone);
		u64 trace_bytes = (u64)trace_weight << RTIER_BLOCK_SHIFT;

		/* The buffered/rescue branches have their own success/error
		 * results below; CANDIDATE alone would leave an in-flight-
		 * looking request in a complete trace. */
		trace_buffered = true;
		rtier_trace_reclaim_bound(zmd, tid.request_id,
					  tid.session_id, tid.generation,
					  tid.chunk, tid.zone_id,
					  trace_bzone_id, trace_bytes,
					  trace_weight, 0, DMRT_RA_START,
					  DMRT_ORIGIN_RECLAIM,
					  DMRT_REASON_RECLAIM, 0);
#endif

		ret = rtier_first_valid_block(zmd, bzone, &chunk_block);
		if (ret < 0)
			goto out;

		if (rtier_is_readonly(dzone) || rtier_is_offline(dzone)) {
			/*
			 * Rescue direction: a wp-less (read-only/offline) SMR
			 * zone must never be written to. Copy its data OUT
			 * into the writable cache buffer and free the
			 * degraded zone - rtier_free_zone()/rtier_reset_zone()
			 * quarantine it off the allocation lists. Never
			 * rtier_reclaim_buf() here: its direction test relies
			 * on dzone->wp_block, clamped to 0 for a wp-less zone,
			 * and it would write back into the degraded zone.
			 */
			ret = rtier_reclaim_seq_data(&zrc->copy_ctx, dzone,
						     NULL);
		} else if (ret == 0 || chunk_block >= dzone->wp_block) {
			/*
			 * The buffer zone is empty or its valid blocks are
			 * after the data zone write pointer.
			 */
			ret = rtier_reclaim_buf(zrc, dzone);
			rzone = bzone;
		} else {
			/*
			 * Reclaim the data zone by merging it into the
			 * buffer zone so that the buffer zone itself can
			 * be later reclaimed.
			 */
			ret = rtier_reclaim_seq_data(&zrc->copy_ctx, dzone, NULL);
		}
#ifdef CONFIG_RTIER_TRACE
		if (!ret)
			rtier_trace_reclaim_bound(zmd, tid.request_id,
						  tid.session_id,
						  tid.generation, tid.chunk,
						  tid.zone_id, trace_bzone_id,
						  trace_bytes, trace_weight, 0,
						  DMRT_RA_RETIRE,
						  DMRT_ORIGIN_RECLAIM,
						  DMRT_REASON_RECLAIM, 0);
#endif
	}
out:
	if (ret) {
#ifdef CONFIG_RTIER_TRACE
		if (trace_buffered)
			rtier_trace_reclaim_bound(zmd, tid.request_id,
						  tid.session_id,
						  tid.generation, tid.chunk,
						  tid.zone_id, RTIER_PROMOTE_UNMAPPED,
						  0, 0, 0, DMRT_RA_ERROR,
						  DMRT_ORIGIN_RECLAIM,
						  DMRT_REASON_RECLAIM,
						  (s8)(ret < -128 ? -128 :
						       ret > 127 ? 127 : ret));
#endif
		if (ret == -EINTR)
			DMDEBUG("(%s/%u): reclaim zone %u interrupted",
				rtier_metadata_label(zmd), zrc->dev_idx,
				rzone->id);
		else
			DMDEBUG("(%s/%u): Failed to reclaim zone %u, err %d",
				rtier_metadata_label(zmd), zrc->dev_idx,
				rzone->id, ret);
		rtier_unlock_zone_reclaim(dzone);
		return ret;
	}

	ret = rtier_flush_metadata(zrc->metadata);
	if (ret) {
#ifdef CONFIG_RTIER_TRACE
		if (have_trace_req)
			rtier_trace_reclaim_bound(zmd, tid.request_id,
						  tid.session_id,
						  tid.generation,
						  tid.chunk, tid.zone_id,
						  RTIER_PROMOTE_UNMAPPED, 0,
						  0, 0, DMRT_RA_ERROR,
						  DMRT_ORIGIN_RECLAIM,
						  DMRT_REASON_RECLAIM,
						  (s8)(ret < -128 ? -128 :
						       ret > 127 ? 127 : ret));
#endif
		DMDEBUG("(%s/%u): Metadata flush for zone %u failed, err %d",
			rtier_metadata_label(zmd), zrc->dev_idx, rzone->id, ret);
		return ret;
	}

	DMDEBUG("(%s/%u): Reclaimed zone %u in %u ms",
		rtier_metadata_label(zmd), zrc->dev_idx,
		rzone->id, jiffies_to_msecs(jiffies - start));
	return 0;
}

/*
 * Percentage of free zones for the reclaim decision. The "<= 1 unmap
 * means 0%" clamp is part of the accounting: a single free zone is not
 * a meaningful reserve, so it is reported as 0 and forces reclaim.
 * Shared with rtier_tier_status() so that the tier status segment
 * reports exactly the value the decision is based on.
 */
static unsigned int rtier_reclaim_pct(unsigned int nr_unmap,
				      unsigned int nr_zones)
{
	if (nr_unmap <= 1)
		return 0;

	/* 64-bit product: nr_unmap * 100 wraps above ~42.9M zones (unsigned
	 * int), which a crafted zone size can reach (see the zone count
	 * bound in rtier_fixup_devices()). */
	return (unsigned int)((unsigned long long)nr_unmap * 100 / nr_zones);
}

/*
 * Tiering observability for rtier_status(). The free percentage is the
 * cache accounting used by the reclaim decision itself (zmd level, no
 * per-device ambiguity) and the gate decision comes from the shared
 * dm-rtier-reclaim-hwm.h arithmetic, so the reported value is exactly
 * what rtier_should_reclaim() evaluates. Computed on every read with no
 * stored state: like rtier_weight_sum_status(), a snapshot may race with
 * concurrent zone churn and report an instant approximation, which is
 * fine for an observation. Returns false (and the caller must skip the
 * segment) when the layout has no cache zones: the gate only ever
 * applies to the cache accounting and reporting "gated" there would be
 * misleading.
 */
bool rtier_tier_status(struct rtier_metadata *zmd, unsigned int *hwm,
		       unsigned int *free_pct, bool *gated)
{
	unsigned int nr_cache = rtier_nr_cache_zones(zmd);
	unsigned int pct;

	if (!nr_cache)
		return false;

	pct = rtier_reclaim_pct(rtier_nr_unmap_cache_zones(zmd), nr_cache);

	*hwm = rtier_reclaim_hwm_norm(rtier_reclaim_cache_free_hwm(zmd));
	*free_pct = pct;
	*gated = rtier_reclaim_gated(rtier_reclaim_cache_free_hwm(zmd), pct);

	return true;
}

/*
 * Test if reclaim is necessary.
 *
 * The idle/busy and LOW/HIGH thresholds are gone - the
 * copy ioprio (IDLE) already yields to foreground I/O, so the decision
 * is purely the tiering gate: reclaim when the unified migration
 * direction is EVICT (free below the reclaim floor, or the gate-off
 * hwm==0 legacy sentinel). The FORCE bit is the swap's one-shot evict
 * side and bypasses the gate for a single pass.
 */
static bool rtier_should_reclaim(struct rtier_reclaim *zrc)
{
	/* Never reclaim while suspended */
	if (test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
		return false;

	/*
	 * The first device in a multi-device setup only contains cache
	 * zones, so never start reclaim there.
	 */
	if (zrc->dev_idx == 0)
		return false;

	/* Forced one-shot demotion (swap evict side): bypass the gate. */
	if (test_bit(RTIER_RECLAIM_FORCE, &zrc->flags))
		return true;

	return rtier_migrate_decide(zrc->metadata) == RTIER_MIGRATE_EVICT;
}

/*
 * Reclaim work function.
 */
static void rtier_reclaim_work(struct work_struct *work)
{
	struct rtier_reclaim *zrc = container_of(work, struct rtier_reclaim, work.work);
	struct rtier_metadata *zmd = zrc->metadata;
	int ret;

	if (rtier_dev_is_dying(zmd))
		return;

	/*
	 * All requeues from inside the worker use queue_delayed_work(),
	 * never mod_delayed_work(): rtier_schedule_reclaim() (bio/alloc
	 * path) or rtier_reclaim_force_one() can arm this same work with
	 * delay 0 while it is running, and mod_delayed_work(heartbeat)
	 * would overwrite that urgent request. queue_delayed_work leaves
	 * an already pending instance untouched; the external urgent
	 * caller itself still uses mod_delayed_work(0) to override a
	 * pending heartbeat.
	 */
	if (!rtier_should_reclaim(zrc)) {
		/*
		 * Do not reschedule while suspended: the suspend flag
		 * suppresses the requeue so the work cannot self-restart
		 * in the middle of a suspend.
		 */
		if (!test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
			queue_delayed_work(zrc->wq, &zrc->work,
					   rtier_reclaim_heartbeat(zmd) * HZ);
		return;
	}

	/*
	 * Consume the one-shot FORCE bit up front (2.5): a FORCE set during
	 * this pass by a concurrent rtier_reclaim_force_one() must survive
	 * to the next queued pass, not be cleared by this one's tail.
	 */
	clear_bit(RTIER_RECLAIM_FORCE, &zrc->flags);

	/*
	 * QoS: the copy ioprio carries the yield semantics
	 * (IDLE for background, RT for emergency), so the throttle no
	 * longer shape-shifts with idle/busy - it is a fixed absolute
	 * bandwidth cap (the copy_throttle per-target parameter)
	 * plus the emergency full-speed override.
	 */
	if (rtier_migrate_emergency_now(zmd)) {
		zrc->copy_ctx.qos_class = RTIER_QOS_EMERGENCY;
		zrc->copy_ctx.throttle = 100;
	} else {
		zrc->copy_ctx.qos_class = RTIER_QOS_RECLAIM;
		zrc->copy_ctx.throttle = rtier_copy_throttle(zmd);
	}

	DMDEBUG("(%s/%u): Reclaim (throttle %u, class %u)",
		rtier_metadata_label(zmd), zrc->dev_idx,
		zrc->copy_ctx.throttle, zrc->copy_ctx.qos_class);

	ret = rtier_do_reclaim(zrc);
	if (ret && ret != -EINTR) {
		if (!rtier_check_dev(zmd))
			return;
	}

	/*
	 * A successful pass clears the failure streak even when the gate
	 * closes or a suspend arrives before the tail: those conditions
	 * make rtier_should_reclaim() false and hit the early return
	 * below. -EBUSY is not success and must not clear the streak.
	 */
	if (ret == 0)
		zrc->err_streak = 0;

	/*
	 * Requeue decision. -EBUSY (no candidate zone at all: nothing
	 * mapped or nothing lockable) and "reclaim no longer needed"
	 * (the tiering gate closing after a successful migration) both
	 * fall back to the heartbeat requeue: requeueing at delay 0 would
	 * hot-spin a kworker forever in the -EBUSY case, while not
	 * requeueing at all would let the work die silently - once the
	 * gate reopens, the next evaluation only happens if this
	 * heartbeat is pending (no BIO follows a completed workload).
	 * New demand still schedules an immediate run from the BIO path
	 * (rtier_alloc_zone()) or a reclaim message. Deliberate deviation
	 * from upstream, which requeues unconditionally at delay 0; the
	 * hot spin there masks both problems. Every requeue must honour
	 * the suspend flag.
	 *
	 * Real errors (a failed demotion whose zone stays allocated:
	 * -EIO/-ENOMEM from a bitmap mblock read or alloc, copy/validate
	 * errors, -ENOSPC when no sequential target is free) are retried
	 * at delay 0 a bounded number of times and then fall back to the
	 * heartbeat until a pass succeeds. The bound matters: a persistent
	 * error on a device that is not dying (a bad metadata read, a full
	 * layout) would otherwise delay-0 hot-spin the reclaim kworker with
	 * a fresh mblock I/O per pass. A pass interrupted by a waiter's
	 * TERMINATE (-EINTR) made no progress (reclaim passes progress ==
	 * NULL), so it gets a short delay instead of delay 0 and also
	 * counts toward the same bound; a success resets the streak.
	 */
	if (ret == -EBUSY || !rtier_should_reclaim(zrc)) {
		if (!test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
			queue_delayed_work(zrc->wq, &zrc->work,
					   rtier_reclaim_heartbeat(zmd) * HZ);
		return;
	}

	if (ret != 0 &&
	    ++zrc->err_streak >= RTIER_RECLAIM_ERR_STREAK_MAX) {
		if (!test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
			queue_delayed_work(zrc->wq, &zrc->work,
					   rtier_reclaim_heartbeat(zmd) * HZ);
		return;
	}

	if (!test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
		queue_delayed_work(zrc->wq, &zrc->work,
				   ret == -EINTR ? RTIER_RECLAIM_EINTR_DELAY : 0);
}

/*
 * Initialize reclaim.
 */
int rtier_ctr_reclaim(struct rtier_metadata *zmd, struct rtier_dev *dev)
{
	struct rtier_reclaim *zrc;
	int idx = dev->dev_idx;
	int ret;

	zrc = kzalloc_obj(struct rtier_reclaim);
	if (!zrc)
		return -ENOMEM;

	zrc->metadata = zmd;
	zrc->dev_idx = idx;

	/* Reclaim copy engine: own dm_io client + bounce buffer + token
	 * bucket (see struct rtier_copy_ctx). */
	zrc->copy_ctx.io_client = dm_io_client_create();
	if (IS_ERR(zrc->copy_ctx.io_client)) {
		ret = PTR_ERR(zrc->copy_ctx.io_client);
		zrc->copy_ctx.io_client = NULL;
		goto err;
	}
	zrc->copy_ctx.buf = vmalloc(RTIER_COPY_BUF_BLOCKS << RTIER_BLOCK_SHIFT);
	if (!zrc->copy_ctx.buf) {
		ret = -ENOMEM;
		goto err;
	}
	zrc->copy_ctx.buf_blocks = RTIER_COPY_BUF_BLOCKS;
	zrc->copy_ctx.qos_class = RTIER_QOS_RECLAIM;
	zrc->copy_ctx.throttle = rtier_copy_throttle(zmd);

	/* Reclaim work */
	INIT_DELAYED_WORK(&zrc->work, rtier_reclaim_work);
	zrc->wq = alloc_ordered_workqueue("rtier_rwq_%s_%d", WQ_MEM_RECLAIM,
					  rtier_metadata_label(zmd), idx);
	if (!zrc->wq) {
		ret = -ENOMEM;
		goto err;
	}

	/* Owned by the migrate manager. */
	dev->metadata->migrate.reclaim[idx] = zrc;
	queue_delayed_work(zrc->wq, &zrc->work, 0);

	return 0;
err:
	if (zrc->copy_ctx.buf)
		vfree(zrc->copy_ctx.buf);
	if (zrc->copy_ctx.io_client)
		dm_io_client_destroy(zrc->copy_ctx.io_client);
	kfree(zrc);

	return ret;
}

/*
 * Per-device reclaim setter: clears the migrate-owned
 * pointer after the free so a stray consumer hits the NULL guard.
 */
void rtier_dev_reclaim_set(struct rtier_dev *dev, struct rtier_reclaim *zrc)
{
	if (dev->metadata)
		dev->metadata->migrate.reclaim[dev->dev_idx] = zrc;
}

/*
 * Terminate reclaim.
 */
void rtier_dtr_reclaim(struct rtier_reclaim *zrc)
{
	cancel_delayed_work_sync(&zrc->work);
	destroy_workqueue(zrc->wq);
	vfree(zrc->copy_ctx.buf);
	zrc->copy_ctx.buf = NULL;
	dm_io_client_destroy(zrc->copy_ctx.io_client);
	zrc->copy_ctx.io_client = NULL;
	kfree(zrc);
}

/*
 * Suspend reclaim.
 */
void rtier_suspend_reclaim(struct rtier_reclaim *zrc)
{
	/*
	 * Set the suspend flag first, then cancel: a running instance is
	 * allowed to finish (it completes its in-flight free/flush), but
	 * every requeue source now sees the flag and stays quiet, so the
	 * workqueue is truly quiesced once cancel returns.
	 */
	set_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags);
	cancel_delayed_work_sync(&zrc->work);
}

/*
 * Resume reclaim.
 */
void rtier_resume_reclaim(struct rtier_reclaim *zrc)
{
	clear_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags);
	queue_delayed_work(zrc->wq, &zrc->work,
			   rtier_reclaim_heartbeat(zrc->metadata) * HZ);
}

/*
 * Per-device reclaim accessor (reclaim instances are now owned by
 * the migrate manager). NULL-safe for the teardown window.
 */
struct rtier_reclaim *rtier_dev_reclaim(struct rtier_dev *dev)
{
	if (!dev->metadata)
		return NULL;
	return dev->metadata->migrate.reclaim[dev->dev_idx];
}

/*
 * Start reclaim if necessary.
 *
 * NULL (reclaim not yet initialized or already torn down) is a no-op:
 * the alloc path schedules reclaim unconditionally and the promotion
 * engine initializes before the reclaims (see the target constructor),
 * so a window in which this is reachable with a NULL pointer must not
 * dereference it.
 */
void rtier_schedule_reclaim(struct rtier_reclaim *zrc)
{
	if (!zrc)
		return;

	/*
	 * Entry check for the suspended case: this is called from the BIO
	 * path (rtier_alloc_zone()), which must not restart the work
	 * during a suspend.
	 */
	if (test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
		return;

	if (rtier_should_reclaim(zrc))
		mod_delayed_work(zrc->wq, &zrc->work, 0);
}

/*
 * Force one demotion pass (the swap's evict side). Sets
 * the one-shot FORCE bit on the demotion reclaim (dev 1) and schedules
 * its work immediately: rtier_should_reclaim() skips the gate for that
 * single pass, and the work clears the bit when the pass completes. Best effort: no evictable victim means
 * the pass reclaims nothing (the promote side still runs, net +1 -
 * harmless, the cache was already empty).
 */
void rtier_reclaim_force_one(struct rtier_metadata *zmd)
{
	struct rtier_reclaim *zrc = zmd->migrate.reclaim[1];

	if (!zrc)
		return;

	/*
	 * Never re-arm a quiesced reclaim: rtier_suspend_reclaim() has
	 * already cancelled the work and cleared nothing else, so queueing
	 * it here would run one more pass during the suspend window and -
	 * because the FORCE bit is consumed only after the SUSPEND early
	 * return in rtier_reclaim_work() - leave a forced demotion armed for
	 * after resume. The evict request is a best-effort hint; the promote
	 * scan re-evaluates it after resume.
	 */
	if (test_bit(RTIER_RECLAIM_SUSPEND, &zrc->flags))
		return;

	set_bit(RTIER_RECLAIM_FORCE, &zrc->flags);
	mod_delayed_work(zrc->wq, &zrc->work, 0);
}

void rtier_reclaim_params_ctr(struct rtier_metadata *zmd)
{
	rtier_reclaim_cache_free_hwm_set(zmd, reclaim_cache_free_hwm);
	rtier_reclaim_heartbeat_set(zmd, reclaim_heartbeat);
	rtier_migrate_emergency_free_hwm_set(zmd, migrate_emergency_free_hwm);
	rtier_copy_throttle_set(zmd, copy_throttle);
}
