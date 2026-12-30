/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#ifndef DM_RTIER_H
#define DM_RTIER_H

#include <linux/types.h>
#include <linux/blkdev.h>
#include <linux/device-mapper.h>
#include <linux/dm-io.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/rwsem.h>
#include <linux/rbtree.h>
#include <linux/radix-tree.h>
#include <linux/shrinker.h>
#include <linux/vmalloc.h>

/*
 * SMR traffic QoS layering: traffic-class -> ioprio mapping
 * and the token-bucket rate-limit decision. Pure C shared with the
 * userspace unit tests; the copy paths and the tests execute this exact
 * code. Included early (before struct rtier_copy_ctx) so the enum is
 * visible to the copy-context definition.
 */
#include "dm-rtier-qos.h"

/*
 * Heat-map observability constants: the per-chunk heat
 * histogram/top-K snapshot structs live in struct rtier_promote_status
 * below, so the shared heat header is pulled in early. It is pure C (it
 * also brings in dm-rtier-tier-ghost.h) and has include guards, so the
 * later re-inclusion from dm-rtier-internal.h is a no-op.
 */
#include "dm-rtier-tier-heat.h"

/*
 * dm-rtier creates block devices with 4KB blocks, always.
 */
#define RTIER_BLOCK_SHIFT		12
#define RTIER_BLOCK_SIZE		(1 << RTIER_BLOCK_SHIFT)
#define RTIER_BLOCK_MASK		(RTIER_BLOCK_SIZE - 1)

#define RTIER_BLOCK_SHIFT_BITS	(RTIER_BLOCK_SHIFT + 3)
#define RTIER_BLOCK_SIZE_BITS	(1 << RTIER_BLOCK_SHIFT_BITS)
#define RTIER_BLOCK_MASK_BITS	(RTIER_BLOCK_SIZE_BITS - 1)

#define RTIER_BLOCK_SECTORS_SHIFT	(RTIER_BLOCK_SHIFT - SECTOR_SHIFT)
#define RTIER_BLOCK_SECTORS	(RTIER_BLOCK_SIZE >> SECTOR_SHIFT)
#define RTIER_BLOCK_SECTORS_MASK	(RTIER_BLOCK_SECTORS - 1)

/*
 * Upper bound on the number of zones derived from an on-disk zone size.
 * The zone size of a non-zoned secondary device comes from the metadata
 * (or the ctr), so a corrupt-but-CRC-valid super block could otherwise
 * ask for an unbounded zone descriptor array (rtier_init_zones()).
 * 1M zones is 64 TiB at the 64 MiB default. The dmradm tool enforces the
 * same bound (DMR_MAX_ZONES in tools/src/dmr.h) at format/recover time.
 * Lives in the public header because dm-rtier-target.c (which applies the
 * bound) does not include dm-rtier-internal.h.
 */
#define RTIER_MAX_ZONES			(1U << 20)

/*
 * 4KB block <-> 512B sector conversion.
 */
#define rtier_blk2sect(b)		((sector_t)(b) << RTIER_BLOCK_SECTORS_SHIFT)
#define rtier_sect2blk(s)		((sector_t)(s) >> RTIER_BLOCK_SECTORS_SHIFT)

#define rtier_bio_block(bio)	rtier_sect2blk((bio)->bi_iter.bi_sector)
#define rtier_bio_blocks(bio)	rtier_sect2blk(bio_sectors(bio))

struct rtier_metadata;
struct dentry;
struct rtier_reclaim;

/*
 * Copy-engine shared constant: the bounce buffer size in
 * 4K blocks (512 KiB, the same sub-job size dm-kcopyd used). The
 * absolute bandwidth cap is now a per-target parameter (copy_throttle,
 * default 90, see rtier_copy_throttle()).
 */
#define RTIER_COPY_BUF_BLOCKS		128

/*
 * Copy engine context shared by reclaim and promotion. Each engine
 * embeds its own context with its own dm_io client, its own copy
 * buffer and its own error status: the completion protocol is
 * single-flight per context, which is guaranteed by each context being
 * driven from its own ordered workqueue. Passing one engine's context
 * to the other would mark data valid while it is still in flight.
 *
 * The direct dm_io() client replaces kcopyd so the copy I/O can
 * carry an explicit ioprio (kcopyd hardcodes IOPRIO_DEFAULT):
 * qos_class selects the ioprio for
 * both the read and the write leg of each copy. buf/buf_blocks is the
 * vmalloc'd bounce buffer (fixed size, reused single-flight); the
 * throttle fields reproduce kcopyd's io_job_start()/io_job_finish()
 * rate-limit accounting in-process so the absolute bandwidth cap
 * survives the kcopyd removal. The flags field holds only the
 * RTIER_RECLAIM_KCOPY bit; the reclaim suspend bit stays on the
 * reclaim state flags.
 */
struct rtier_copy_ctx {
	struct dm_io_client	*io_client;
	void			*buf;		/* vmalloc'd bounce buffer */
	sector_t		buf_blocks;	/* buf size in 4K blocks */
	enum rtier_qos_class	qos_class;	/* ioprio class for this engine */
	unsigned long		flags;
	int			err;
	/* Token-bucket throttle (kcopyd io_job_start/finish accounting). */
	unsigned int		throttle;	/* percent, >= 100 = unlimited */
	unsigned int		num_io_jobs;
	unsigned int		io_period;
	unsigned int		total_period;
	unsigned int		last_jiffies;
};

/*
 * Tiering promotion observability snapshot for rtier_status()
 * (appended after the tier segment). The counters are cumulative
 * per-target values read under the promote lock; eff_ghost/eff_heat
 * are the kernel-computed effective switch states (the two-level AND
 * of tier_enable with each mechanism switch, after the ctr degrade
 * decision), gate_open reflects the promotion gate decision at use
 * points (cache-free high-water mark, headroom, reclaim-gate
 * cross-check, degenerate layout), and degraded reports a ctr-time
 * initialization failure (promotion disabled while the target runs).
 * The caller emits the segment when emitted is true: the master
 * switch is on or any promote state is non-initial (degraded,
 * non-empty request queue or any nonzero counter), so a disabled-
 * after-use target and a degraded target stay visible.
 *
 * queued/resident are the live occupancy of the two request queues
 * (promoting ghost entries + occupied heat_cands slots, and the
 * resident target zones held by them): the direct observation of the
 * "residency is bounded by the queue" invariant. suspended reports
 * the SUSPEND bit so a suspended target cannot read as "on and idle".
 * The queue/counter tail after degraded is an append-only extension:
 * older parsers stop at degraded and simply ignore it.
 */
struct rtier_promote_status {
	bool			emitted;
	unsigned long long	scans;
	unsigned long long	moved;
	unsigned long long	ghost;
	unsigned long long	submits;
	unsigned long long	retries;
	unsigned long long	aborts;
	unsigned long long	cooldowns;
	unsigned long long	gated;
	unsigned long long	alloc_fail;
	unsigned long long	heat_sum;
	/* Heat snapshot (64-bucket histogram + top-K), copied from
	 * promote->lock in one critical section so heat-hist/heat-top/
	 * heat_sum all come from the same aging pass. */
	unsigned int		heat_hist[RTIER_HEAT_HIST_BUCKETS];
	unsigned int		heat_top_nr;
	struct rtier_heat_topk	heat_top[RTIER_HEAT_TOP_MAX];
	bool			eff_ghost;
	bool			eff_heat;
	bool			gate_open;
	bool			degraded;
	unsigned long long	queued;
	unsigned long long	resident;
	unsigned long long	gave_up;
	unsigned long long	promote_err;
	unsigned long long	ghost_drops;
	unsigned long long	drained;
	unsigned long long	gated_scan;
	/* Observability gaps: batch enqueue failure and ghost
	 * hit-on-promoting/cooldown skips (append-only tail). */
	unsigned long long	batch_enq_fail;
	unsigned long long	ghost_hit_promoting;
	unsigned long long	ghost_hit_cooldown;
	bool			suspended;
};

/*
 * Unified migration observability: the append-only
 * "migrate" segment at the tail of the status string. It is the single
 * view over the fast reclaim + slow promote/swap time scales.
 */
struct rtier_migrate_status {
	bool			emitted;
	unsigned long long	promoted;
	unsigned long long	swapped;
	unsigned long long	cooldown_skip;
	unsigned long long	no_candidate;
	unsigned long long	vetoed;
	unsigned long long	swap_attempts;    /* swap selected a hot
						   * non-cooldown candidate */
	unsigned long long	swap_enq_fail;    /* swap enqueue failures
						   * (total) */
	unsigned long long	swap_enq_fail_cache;
	unsigned long long	swap_enq_fail_reclaim;
	unsigned long long	swap_enq_fail_queued;
	unsigned long long	swap_enq_fail_full;
	unsigned long long	swap_enq_fail_other;
	unsigned long long	ssd_read_sectors;  /* copy-engine SSD data reads
						     * (512-byte sectors) */
	unsigned long long	ssd_write_sectors; /* copy-engine SSD data
						     * writes */
	bool			emergency;
};

/*
 * Shadow observability snapshot for rtier_status() (appended after
 * the promote segment). The obs counters are the unconditional
 * hit-rate source: cache-side read/write/discard hits accumulated
 * regardless of tier_enable (benign race), always reported by the
 * caller. The shadow segment fields are the currently held shadow
 * level (rebuilt at mount), the cumulative zero-writeback evictions,
 * the cumulative cache-write invalidations, the cumulative pressure
 * reaps and the kernel-computed effective switch state (the AND of
 * the master and shadow switches after the ctr degrade decision and
 * the degenerate-layout check - sysfs cannot derive it). The caller
 * emits the shadow segment when emitted is true: the master switch
 * is on or any shadow state is non-initial.
 */
struct rtier_shadow_status {
	unsigned long long	obs_reads;
	unsigned long long	obs_writes;
	unsigned long long	obs_discards;
	unsigned long long	smr_reads;	/* SMR-resident read hits */
	unsigned long long	smr_writes;	/* SMR-resident write hits */
	unsigned long long	held;
	unsigned long long	evictions;
	unsigned long long	invals;
	unsigned long long	reaped;
	unsigned long long	poisoned;
	bool			eff;
	bool			emitted;
};

/*
 * Per-target parameter snapshot for the "param" status segment: the 18
 * effective behaviour/tuning values the target actually uses (ctr
 * defaults overridden by table key=value and any runtime "param"
 * message). The three debug hooks stay global and are
 * NOT part of this segment. The segment is emitted at the very tail of
 * the status string (after "migrate"), append-only so older parsers
 * stop before it.
 */
struct rtier_params_status {
	unsigned int		tier_enable;
	unsigned int		tier_promote_ghost;
	unsigned int		tier_promote_heat;
	unsigned int		tier_shadow;
	unsigned int		tier_shadow_pressure;
	unsigned int		tier_promote_free_hwm;
	unsigned int		tier_promote_heat_min;
	unsigned int		migrate_batch;
	unsigned int		tier_heat_age_period;
	unsigned int		reclaim_cache_free_hwm;
	unsigned int		reclaim_heartbeat;
	unsigned int		migrate_emergency_free_hwm;
	unsigned int		discard_batch_count;
	unsigned int		ckpt_disable;	/* 0/1 */
	unsigned int		ckpt_interval_ms;
	unsigned int		lru_throttle_hz;
	unsigned int		flush_period;	/* seconds, clamped [1,3600] */
	unsigned int		copy_throttle;	/* percent, clamped [1,100] */
	unsigned int		swap_heat_margin;
};

/*
 * One traffic class's live QoS state: the ioprio class
 * the copy engine currently selects, the absolute throttle cap and the
 * number of in-flight copy I/O jobs. Read without locks (benign race,
 * like every other runtime getter); num_io_jobs is the in-process
 * token-bucket occupancy.
 */
struct rtier_qos_entry {
	unsigned int		qos_class;	/* enum rtier_qos_class */
	unsigned int		throttle;	/* percent, >= 100 = unlimited */
	unsigned int		num_io_jobs;
};

struct rtier_qos_status {
	struct rtier_qos_entry	reclaim[2];	/* per-device */
	struct rtier_qos_entry	promote;
};

/*
 * Physical discard batching limits (dual cap). The constants and the
 * pure cap arithmetic live in dm-rtier-discard-cap.h, shared with the
 * userspace unit tests. The count side (the discard_batch_count module
 * parameter, default RTIER_DISCARD_BATCH_COUNT) bounds the number of
 * pending zones alloc must skip and the "all zones pending"
 * probability; the byte side (RTIER_DISCARD_BATCH_SECTORS) bounds the
 * duration of one batch of discard I/O, decoupled from the zone size.
 * Both caps coexist: one batch is at most count zones and at most
 * byte sectors; rtier_discard_cap() takes the minimum.
 */
#include "dm-rtier-discard-cap.h"

/*
 * Tiering gate arithmetic (reclaim cache-free high-water mark). Pure C
 * shared with the userspace unit tests; the kernel decision points, the
 * tier status getter and the tests all execute this exact code.
 */
#include "dm-rtier-reclaim-hwm.h"

/*
 * SMR shadow zone pure arithmetic (shared with the userspace unit
 * tests): effective switch state, pressure reaping trigger, mount
 * normalization acceptance predicate, shadow table indexing.
 */
#include "dm-rtier-tier-shadow.h"

/*
 * Path B per-chunk reader/writer primitives (read without chunk work).
 * Pure C shared with the userspace unit tests; the read/write path
 * (step 3) and the tests execute this exact code.
 */
#include "dm-rtier-pathb.h"

/*
 * Unified migration direction (TODO: 合并迁移管理器). Pure C shared with
 * the userspace unit tests; the fast reclaim and slow promote/swap time
 * scales both consult it.
 */
#include "dm-rtier-migrate-dir.h"

/*
 * Zoned block device information.
 */
struct rtier_dev {
	struct block_device	*bdev;
	struct rtier_metadata	*metadata;

	uuid_t			uuid;

	sector_t		capacity;

	unsigned int		dev_idx;

	unsigned int		nr_zones;
	unsigned int		zone_offset;

	unsigned int		flags;

	/*
	 * Discard capability bits (bit indices, RTIER_BDEV_NO_DISCARD_BIT).
	 * Kept separate from ->flags: that field is a plain unsigned int
	 * subject to concurrent RMW (|= RTIER_CHECK_BDEV, RTIER_BDEV_DYING),
	 * so |= here would lose updates. set_bit()/test_bit() are used.
	 */
	unsigned long		discard_flags;

	sector_t		zone_nr_sectors;

	unsigned int		nr_seq;
	atomic_t		unmap_nr_seq;
	struct list_head	unmap_seq_list;
	struct list_head	map_seq_list;
};

#define rtier_bio_chunk(zmd, bio)	((bio)->bi_iter.bi_sector >> \
				 rtier_zone_nr_sectors_shift(zmd))
#define rtier_chunk_block(zmd, b)	((b) & (rtier_zone_nr_blocks(zmd) - 1))

/* Device flags. */
#define RTIER_BDEV_DYING		(1 << 0)
#define RTIER_CHECK_BDEV		(2 << 0)
#define RTIER_BDEV_REGULAR	(4 << 0)

/* Bit indices into rtier_dev.discard_flags. */
#define RTIER_BDEV_NO_DISCARD_BIT	0

/*
 * Zone descriptor.
 */
struct dm_zone {
	/* For listing the zone depending on its state */
	struct list_head	link;

	/*
	 * Link for the physical discard machinery: free zones go on the
	 * metadata discard staging list first and are moved to the discard
	 * queue once their unmap is durable on disk. link is already in use
	 * on the retirement list or (once durable) on the unmap list.
	 */
	struct list_head	discard_link;

	/* Device containing this zone */
	struct rtier_dev		*dev;

	/* Zone type and state */
	unsigned long		flags;

	/* Zone activation reference count */
	atomic_t		refcount;

	/* Zone id */
	unsigned int		id;

	/* Zone write pointer block (relative to the zone start block) */
	unsigned int		wp_block;

	/* Zone weight (number of valid blocks in the zone) */
	unsigned int		weight;

	/* The chunk that the zone maps */
	unsigned int		chunk;

	/*
	 * Shadow reset retry counter: consecutive reclaim-lock failures
	 * while the zone is queued on shadow_reset. A permanently pinned
	 * zone (bitmap invalidation -EIO) is quarantined off the queue
	 * after a bounded number of retries so it cannot starve the
	 * pipeline behind it. Zeroed on a successful reset.
	 */
	unsigned int		shadow_lock_fails;

	/*
	 * For a sequential data zone, pointer to the cache zone
	 * used as a buffer for processing unaligned writes.
	 * For a buffer zone, this points back to the data zone.
	 */
	struct dm_zone		*bzone;

	/*
	 * Last LRU rotation time (jiffies, truncated domain): the
	 * lru_throttle_hz window throttles the per-bio map-list
	 * rotation. Written under map_lock
	 * from the bio path, read lock-free by the same path - a
	 * benign race that only makes one rotation a window early
	 * or late.
	 */
	unsigned long		last_lru;
};

/*
 * Zone flags.
 */
enum {
	/* Zone write type */
	RTIER_CACHE,
	RTIER_RND,
	RTIER_SEQ,

	/*
	 * Software sequential zone: an SMR conventional zone (other than
	 * zone 0, which stays RTIER_RND for the tertiary super block and
	 * checkpoint) that the module keeps in the sequential pool. It is
	 * random-writable: no hardware write pointer, no ZONE_RESET and no
	 * software wp either (wp_block stays 0). Mutually exclusive with
	 * RTIER_SEQ.
	 */
	RTIER_SEQ_SOFT,

	/* Zone critical condition */
	RTIER_OFFLINE,
	RTIER_READ_ONLY,

	/* How the zone is being used */
	RTIER_META,
	RTIER_DATA,
	RTIER_BUF,
	RTIER_RESERVED,

	/* Zone internal state */
	RTIER_RECLAIM,
	RTIER_SEQ_WRITE_ERR,
	RTIER_RECLAIM_TERMINATE,

	/*
	 * Physical discard state: PENDING means the zone is on the metadata
	 * discard queue (discard issued or about to be), STAGED means it is
	 * on the discard staging list waiting for its unmap to hit disk.
	 * The two bits are mutually exclusive; alloc skips PENDING zones
	 * and removes STAGED ones from staging before reallocating.
	 */
	RTIER_DISCARD_PENDING,
	RTIER_DISCARD_STAGED,
};

/*
 * Zone data accessors.
 */
#define rtier_is_cache(z)		test_bit(RTIER_CACHE, &(z)->flags)
#define rtier_is_rnd(z)		test_bit(RTIER_RND, &(z)->flags)
#define rtier_is_seq(z)		test_bit(RTIER_SEQ, &(z)->flags)
#define rtier_is_seq_soft(z)	test_bit(RTIER_SEQ_SOFT, &(z)->flags)
/* Any sequential zone: hardware (RTIER_SEQ) or software (RTIER_SEQ_SOFT). */
#define rtier_is_any_seq(z)		(rtier_is_seq(z) || rtier_is_seq_soft(z))
#define rtier_is_empty(z)		((z)->wp_block == 0)
#define rtier_is_offline(z)	test_bit(RTIER_OFFLINE, &(z)->flags)
#define rtier_is_readonly(z)	test_bit(RTIER_READ_ONLY, &(z)->flags)
#define rtier_in_reclaim(z)	test_bit(RTIER_RECLAIM, &(z)->flags)
#define rtier_is_reserved(z)	test_bit(RTIER_RESERVED, &(z)->flags)
#define rtier_seq_write_err(z)	test_bit(RTIER_SEQ_WRITE_ERR, &(z)->flags)
#define rtier_reclaim_should_terminate(z) \
				test_bit(RTIER_RECLAIM_TERMINATE, &(z)->flags)

#define rtier_is_meta(z)		test_bit(RTIER_META, &(z)->flags)
#define rtier_is_buf(z)		test_bit(RTIER_BUF, &(z)->flags)
#define rtier_is_data(z)		test_bit(RTIER_DATA, &(z)->flags)

#define rtier_weight(z)		((z)->weight)

/*
 * Message functions.
 */
#define rtier_dev_info(dev, format, args...)	\
	DMINFO("(%pg): " format, (dev)->bdev, ## args)

#define rtier_dev_err(dev, format, args...)	\
	DMERR("(%pg): " format, (dev)->bdev, ## args)

#define rtier_dev_warn(dev, format, args...)	\
	DMWARN("(%pg): " format, (dev)->bdev, ## args)

#define rtier_dev_debug(dev, format, args...)	\
	DMDEBUG("(%pg): " format, (dev)->bdev, ## args)

/*
 * Functions defined in the metadata layer files (dm-rtier-metadata.c,
 * dm-rtier-zone.c, dm-rtier-bitmap.c, dm-rtier-discard.c, dm-rtier-ckpt.c,
 * dm-rtier-flush.c).
 */
int rtier_ctr_metadata(struct rtier_dev *dev, int num_dev,
		     struct rtier_metadata **zmd, const char *devname);
void rtier_dtr_metadata(struct rtier_metadata *zmd);

void rtier_lock_map(struct rtier_metadata *zmd);
void rtier_unlock_map(struct rtier_metadata *zmd);
void rtier_lock_metadata(struct rtier_metadata *zmd);
bool rtier_try_lock_metadata(struct rtier_metadata *zmd);
void rtier_unlock_metadata(struct rtier_metadata *zmd);
void rtier_lock_flush(struct rtier_metadata *zmd);
void rtier_unlock_flush(struct rtier_metadata *zmd);
int rtier_flush_metadata(struct rtier_metadata *zmd);
int rtier_data_write_start(struct dm_zone *zone);
void rtier_data_write_end(struct rtier_metadata *zmd, int slot,
			  blk_status_t status);
int rtier_ckpt_sync(struct rtier_metadata *zmd);
void rtier_ckpt_cancel(struct rtier_metadata *zmd);
void rtier_ckpt_status(struct rtier_metadata *zmd, bool *enabled,
		       unsigned long long *gen, unsigned long long *age_ms);
bool rtier_ckpt_disable(struct rtier_metadata *zmd);
void rtier_ckpt_disable_set(struct rtier_metadata *zmd, bool v);
unsigned int rtier_ckpt_interval_ms(struct rtier_metadata *zmd);
void rtier_ckpt_interval_ms_set(struct rtier_metadata *zmd, unsigned int v);
const char *rtier_metadata_label(struct rtier_metadata *zmd);
struct dentry *rtier_debugfs_root(void);

/*
 * Runtime observability for rtier_status() (debug extension, appended
 * after the discard fields): metadata block cache accounting, the sum
 * of all zone weights and the per-device reclaim state.
 */
void rtier_mblk_status(struct rtier_metadata *zmd, unsigned int *nr_cached,
		       unsigned int *nr_dirty, unsigned int *min,
		       unsigned int *max);
void rtier_weight_sum_status(struct rtier_metadata *zmd,
			     unsigned long long *sum);
void rtier_reclaim_status(struct rtier_reclaim *zrc, bool *suspended,
			  bool *kcopy, int *kc_err);
void rtier_qos_status(struct rtier_metadata *zmd,
		      struct rtier_qos_status *st);
/*
 * Tiering observability for rtier_status(): the normalized high-water
 * mark, the cache free percentage (same accounting as the reclaim
 * decision, including its "<= 1 unmap means 0%" clamp) and whether the
 * gate currently blocks reclaim. Computed on every read, no state is
 * stored. Returns false when the layout has no cache zones at all
 * (degenerate geometry): the gate never applies there and reporting a
 * gated value would be misleading, so the caller skips the tier
 * segment.
 */
bool rtier_tier_status(struct rtier_metadata *zmd, unsigned int *hwm,
		       unsigned int *free_pct, bool *gated);
/*
 * Per-class cache byte accounting for the tier status segment: the
 * valid bytes of the cache data zones (SSD-resident data), the valid
 * bytes of the cache buffer zones and the free cache bytes. Like
 * rtier_weight_sum_status() the walk is RCU-protected and lock-free,
 * so the values are instant approximations (fine for an observation).
 * Weights are metadata blocks (RTIER_BLOCK_SIZE bytes each).
 */
void rtier_tier_weight_status(struct rtier_metadata *zmd,
			      unsigned long long *cache_data_bytes,
			      unsigned long long *cache_buf_bytes,
			      unsigned long long *cache_free_bytes);

sector_t rtier_start_sect(struct rtier_metadata *zmd, struct dm_zone *zone);
sector_t rtier_start_block(struct rtier_metadata *zmd, struct dm_zone *zone);
unsigned int rtier_nr_chunks(struct rtier_metadata *zmd);

/*
 * Path B per-chunk reader/writer counter arrays (read without chunk
 * work). The arrays live in the metadata (nr_chunks each); the bio hot
 * path in the target accesses them through these getters because the
 * target only sees the opaque struct rtier_metadata. See
 * dm-rtier-pathb.h for the primitives.
 */
atomic_t *rtier_chunk_readers(struct rtier_metadata *zmd);
atomic_t *rtier_chunk_writers(struct rtier_metadata *zmd);

bool rtier_check_dev(struct rtier_metadata *zmd);
bool rtier_dev_is_dying(struct rtier_metadata *zmd);

#define RTIER_ALLOC_CACHE		0x02
#define RTIER_ALLOC_SEQ		0x04
#define RTIER_ALLOC_RECLAIM	0x10

struct dm_zone *rtier_alloc_zone(struct rtier_metadata *zmd,
			       unsigned int dev_idx, unsigned long flags);
void rtier_free_zone(struct rtier_metadata *zmd, struct dm_zone *zone);
void rtier_retire_zone(struct rtier_metadata *zmd, struct dm_zone *zone);
void rtier_release_retired_zones(struct rtier_metadata *zmd);

/*
 * Physical discard of free SSD (regular device) space. The metadata owns
 * the discard workqueue; the target drives it through these hooks.
 */
void rtier_discard_suspend(struct rtier_metadata *zmd);
void rtier_discard_flush(struct rtier_metadata *zmd);
void rtier_discard_resume(struct rtier_metadata *zmd);
unsigned int rtier_discard_nr_staged(struct rtier_metadata *zmd);
unsigned int rtier_discard_batch_count(struct rtier_metadata *zmd);
void rtier_discard_batch_count_set(struct rtier_metadata *zmd, unsigned int v);
/*
 * Discard accounting for rtier_status(): pending (queued or in flight),
 * staged (freed but not yet flushed), pending_max (high-water mark of
 * pending since load, diagnostic, read lock-free) and whether a
 * message-triggered full-disk scan is active.
 */
void rtier_discard_status(struct rtier_metadata *zmd, unsigned int *pending,
			  unsigned int *staged, unsigned int *pending_max,
			  bool *scan_active);
int rtier_discard_message(struct rtier_metadata *zmd);

void rtier_map_zone(struct rtier_metadata *zmd, struct dm_zone *zone,
		  unsigned int chunk);
void rtier_unmap_zone(struct rtier_metadata *zmd, struct dm_zone *zone);
unsigned int rtier_nr_zones(struct rtier_metadata *zmd);
unsigned int rtier_nr_cache_zones(struct rtier_metadata *zmd);
unsigned int rtier_nr_unmap_cache_zones(struct rtier_metadata *zmd);
unsigned int rtier_nr_seq_zones(struct rtier_metadata *zmd, int idx);
unsigned int rtier_nr_unmap_seq_zones(struct rtier_metadata *zmd, int idx);
unsigned int rtier_zone_nr_blocks(struct rtier_metadata *zmd);

/*
 * Geometry self-attestation for the status output: where the effective
 * zone size came from, and whether the secondary device is zoned. The
 * super block position is a function of the zone size, so a wrong ctr
 * parameter surfaces as an unrelated read failure - these are the only
 * window onto the geometry the target actually uses. Declared here
 * because target.c must not include dm-rtier-internal.h.
 */
enum rtier_zone_size_src {
	RTIER_ZONE_SZ_HW = 0,	/* bdev_zone_sectors() (zoned device) */
	RTIER_ZONE_SZ_SB,	/* secondary device's local block 0 SB */
	RTIER_ZONE_SZ_CTR,	/* ctr zone_size_mb= parameter */
	RTIER_ZONE_SZ_DEFAULT,	/* module default (neither SB nor parameter) */
};

/*
 * Probe a device's local block 0 for a valid dm-rtier super block and
 * report the zone size it carries plus whether this is the tertiary copy
 * (sb_block == 0). Both the primary and the tertiary super block live at
 * local block 0 of their own device, so the read needs no geometry: it
 * seeds the zone size of a non-zoned secondary device, which has no
 * hardware zone size to fall back on.
 */
int rtier_probe_secondary_sb(struct rtier_dev *dev,
			     unsigned int *nr_blocks, bool *is_tertiary);
unsigned int rtier_zone_nr_sectors(struct rtier_metadata *zmd);
unsigned int rtier_zone_nr_sectors_shift(struct rtier_metadata *zmd);

/*
 * Activate a zone (increment its reference count).
 */
static inline void rtier_activate_zone(struct dm_zone *zone)
{
	atomic_inc(&zone->refcount);
}

int rtier_lock_zone_reclaim(struct dm_zone *zone);
void rtier_unlock_zone_reclaim(struct dm_zone *zone);
struct dm_zone *rtier_get_zone_for_reclaim(struct rtier_metadata *zmd,
					 unsigned int dev_idx);

/*
 * Bitmap metadata-block pins for the inline bio fast path
 *: a stack-allocated array of held bitmap
 * mblk references. The fast path pins every bitmap mblk of the range
 * [chunk_block, zone_nr_blocks) it will touch (the range law: the
 * block-validity scan reads to the zone end, not the bio end) before
 * processing a bio inline; holding the references makes the later
 * rtier_get_mblock() calls pure cache hits, which is what keeps the
 * inline path free of any submit-then-wait I/O. The capacity bound
 * keeps the stack use at 512 bytes (64 pointers).
 */
#define RTIER_INLINE_PINS_MAX	64

struct rtier_mblock;

struct rtier_bitmap_pins {
	struct rtier_mblock	*mblk[RTIER_INLINE_PINS_MAX];
	unsigned int		nr;
};

/*
 * Pin the bitmap mblks of @zone covering [chunk_block,
 * zone_nr_blocks). Every block must already be in the metadata
 * cache (a miss, a READING block or an ERROR block fails the whole
 * acquire and releases the pins taken so far): the fast path only
 * holds references, it never initiates a metadata read. Returns true
 * with the references held on success; the caller must release them
 * with rtier_bitmap_pins_release() after use.
 */
bool rtier_bitmap_pins_acquire(struct rtier_metadata *zmd,
			       struct dm_zone *zone, sector_t chunk_block,
			       struct rtier_bitmap_pins *pins);
void rtier_bitmap_pins_release(struct rtier_metadata *zmd,
			       struct rtier_bitmap_pins *pins);

/*
 * Look up a metadata block in the cache WITHOUT reading it from disk
 * and WITHOUT taking mblk_lock: the xarray lookup is RCU-safe and the
 * reference is taken with refcount_inc_not_zero() (a cached block holds
 * refcount >= 1 - the cache's own reference - so the increment succeeds
 * for any block still in the cache and fails only for a block whose
 * entry is already erased and being torn down). Returns NULL on a cache
 * miss or a block with a zero refcount. Used by the inline fast-path
 * preflight (rtier_bitmap_pins_acquire) and by the metadata block get
 * path.
 */
struct rtier_mblock *rtier_get_mblock_fast(struct rtier_metadata *zmd,
					   sector_t mblk_no);

/*
 * Get the zone mapping a chunk. preflight is only ever true for the
 * inline fast path: the mapping lookup then never performs any I/O it
 * would have to wait for and returns ERR_PTR(-EAGAIN) instead of
 * blocking when the zone needs the sequential write error repair
 * (P1, which does blkdev_report_zones - a submit+wait - inside) or
 * when the zone would need a reset on this path (P6). pins carries
 * the shadow bitmap pins for the write fast path (P2, D2 stage) and
 * is NULL otherwise. For a mapped cache zone a write invalidates the
 * chunk's shadow here (rtier_promote_shadow_write_invalidate()); the
 * heat / hit-rate / ghost observation is deliberately NOT done here
 * and is the caller's responsibility exactly once per bio
 * (rtier_promote_bio_observe()). Worker and all other callers pass
 * preflight false and pins NULL and see exactly the historical
 * behaviour.
 */
struct dm_zone *rtier_get_chunk_mapping(struct rtier_metadata *zmd,
				      unsigned int chunk, enum req_op op,
				      bool preflight,
				      struct rtier_bitmap_pins *pins);
void rtier_put_chunk_mapping(struct rtier_metadata *zmd, struct dm_zone *zone);
struct dm_zone *rtier_get_chunk_buffer(struct rtier_metadata *zmd,
				     struct dm_zone *dzone);

/*
 * The pins parameter of these bitmap accessors is the inline fast
 * path's preflight pin pool: a pinned block
 * is served WITHOUT the metadata block lock and must not be released
 * by the caller (the pins pool owns the reference). All non-inline
 * callers pass pins == NULL and see the historical behaviour.
 */
int rtier_validate_blocks(struct rtier_metadata *zmd, struct dm_zone *zone,
			sector_t chunk_block, unsigned int nr_blocks,
			struct rtier_bitmap_pins *pins);
int rtier_invalidate_blocks(struct rtier_metadata *zmd, struct dm_zone *zone,
			  sector_t chunk_block, unsigned int nr_blocks,
			  struct rtier_bitmap_pins *pins);
int rtier_invalidate_reclaim_source(struct rtier_metadata *zmd,
				    struct dm_zone *zone, bool fail_second);
int rtier_discard_blocks_all(struct rtier_metadata *zmd, struct dm_zone *data,
			     struct dm_zone *buffer, struct dm_zone *shadow,
			     sector_t block, unsigned int nr_blocks);
int rtier_block_valid(struct rtier_metadata *zmd, struct dm_zone *zone,
		    sector_t chunk_block, struct rtier_bitmap_pins *pins);
int rtier_first_valid_block(struct rtier_metadata *zmd, struct dm_zone *zone,
			  sector_t *chunk_block);
int rtier_copy_valid_blocks(struct rtier_metadata *zmd, struct dm_zone *from_zone,
			  struct dm_zone *to_zone);
int rtier_move_valid_blocks(struct rtier_metadata *zmd, struct dm_zone *from_zone,
			    struct dm_zone *to_zone, sector_t start);

/*
 * Functions defined in dm-rtier-reclaim.c
 */
int rtier_ctr_reclaim(struct rtier_metadata *zmd, struct rtier_dev *dev);
void rtier_dtr_reclaim(struct rtier_reclaim *zrc);
void rtier_suspend_reclaim(struct rtier_reclaim *zrc);
void rtier_resume_reclaim(struct rtier_reclaim *zrc);
void rtier_schedule_reclaim(struct rtier_reclaim *zrc);
void rtier_reclaim_force_one(struct rtier_metadata *zmd);
struct rtier_reclaim *rtier_dev_reclaim(struct rtier_dev *dev);
void rtier_dev_reclaim_set(struct rtier_dev *dev, struct rtier_reclaim *zrc);
/*
 * Shared copy engine (ctx form, see struct rtier_copy_ctx): reclaim
 * calls these with its embedded context and progress == NULL; the
 * promotion engine (dm-rtier-promote.c) calls them with its own
 * embedded context and a per-request progress pointer.
 */
int rtier_reclaim_copy(struct rtier_copy_ctx *ctx, struct dm_zone *src,
		       struct dm_zone *dst, sector_t *progress);
int rtier_reclaim_seq_data(struct rtier_copy_ctx *ctx, struct dm_zone *dzone,
			   sector_t *progress);
/*
 * Cache-free gate mark, exported as a single source for the promotion
 * engine (the gate arithmetic is private to the reclaim file).
 */
unsigned int rtier_reclaim_cache_free_hwm(struct rtier_metadata *zmd);
void rtier_reclaim_cache_free_hwm_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_reclaim_heartbeat(struct rtier_metadata *zmd);
void rtier_reclaim_heartbeat_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_migrate_emergency_free_hwm(struct rtier_metadata *zmd);
void rtier_migrate_emergency_free_hwm_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_lru_throttle_hz(struct rtier_metadata *zmd);
void rtier_lru_throttle_hz_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_flush_period(struct rtier_metadata *zmd);
void rtier_flush_period_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_copy_throttle(struct rtier_metadata *zmd);
void rtier_copy_throttle_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_swap_heat_margin(struct rtier_metadata *zmd);
void rtier_swap_heat_margin_set(struct rtier_metadata *zmd, unsigned int v);
bool rtier_migrate_emergency_now(struct rtier_metadata *zmd);
/*
 * Per-target params initialization: each domain copies its module
 * parameter (global default) into the target's per-target copy. Called
 * by rtier_ctr() before any work can consult the values.
 */
void rtier_promote_params_ctr(struct rtier_metadata *zmd);
void rtier_reclaim_params_ctr(struct rtier_metadata *zmd);
void rtier_discard_params_ctr(struct rtier_metadata *zmd);
void rtier_ckpt_params_ctr(struct rtier_metadata *zmd);
void rtier_zone_params_ctr(struct rtier_metadata *zmd);
void rtier_flush_params_ctr(struct rtier_metadata *zmd);
int rtier_param_set(struct rtier_metadata *zmd, const char *name,
		    const char *value);

/*
 * Tiering promotion (SMR -> SSD) wiring and observability, defined in
 * dm-rtier-promote.c. The target layer calls only these entry points.
 */
void rtier_promote_ctr(struct rtier_metadata *zmd);
void rtier_promote_dtr(struct rtier_metadata *zmd, bool reset_durable);
void rtier_promote_suspend(struct rtier_metadata *zmd);
void rtier_promote_resume(struct rtier_metadata *zmd);
void rtier_promote_status(struct rtier_metadata *zmd,
			  struct rtier_promote_status *st);
void rtier_migrate_status(struct rtier_metadata *zmd,
			  struct rtier_migrate_status *st);
int rtier_heat_debugfs_init(void);
void rtier_heat_debugfs_exit(void);
struct dentry *rtier_heat_debugfs_create(struct rtier_metadata *zmd,
					 const char *name);
void rtier_heat_debugfs_remove(struct dentry *d);
void rtier_params_status(struct rtier_metadata *zmd,
			 struct rtier_params_status *st);
/*
 * Unified migration direction (TODO: 合并迁移管理器 phase 1): the
 * single entry both the fast event-driven reclaim and the slow periodic
 * promote / swap time scales consult. Reads the live thresholds and the
 * cache free percentage; the pure arithmetic is in
 * dm-rtier-migrate-dir.h.
 */
unsigned int rtier_tier_promote_free_hwm(struct rtier_metadata *zmd);
void rtier_tier_promote_free_hwm_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_enable(struct rtier_metadata *zmd);
void rtier_tier_enable_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_promote_ghost(struct rtier_metadata *zmd);
void rtier_tier_promote_ghost_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_promote_heat(struct rtier_metadata *zmd);
void rtier_tier_promote_heat_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_heat_age_period(struct rtier_metadata *zmd);
void rtier_tier_heat_age_period_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_migrate_batch(struct rtier_metadata *zmd);
void rtier_migrate_batch_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_promote_heat_min(struct rtier_metadata *zmd);
void rtier_tier_promote_heat_min_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_shadow(struct rtier_metadata *zmd);
void rtier_tier_shadow_set(struct rtier_metadata *zmd, unsigned int v);
unsigned int rtier_tier_shadow_pressure(struct rtier_metadata *zmd);
void rtier_tier_shadow_pressure_set(struct rtier_metadata *zmd, unsigned int v);
enum rtier_migrate_dir rtier_migrate_decide(struct rtier_metadata *zmd);
void rtier_migrate_record(struct rtier_metadata *zmd, unsigned int chunk,
			  u8 dir);
/*
 * Shadow lookup and bitmap sync for a cache-resident chunk discard,
 * called from the target discard path
 * (rtier_handle_discard()) with the metadata read lock held, BEFORE
 * the cache bitmap invalidation. Pins the chunk's shadow (or
 * returns NULL when there is none); the caller counts the discard
 * once in the unconditional hit-rate observation with
 * rtier_promote_discard_observed() after this function returned
 * without -EAGAIN. The caller must then hold the flush lock across
 * the cache bitmap invalidation and the
 * rtier_promote_cache_discard_end() call so that both bitmaps land
 * in the same flush batch.
 *
 * The preflight flag is only true for the inline bio fast path
 *: the shadow bitmap block is then
 * pinned into the caller's pins (P4 pinning before the activation)
 * and a cold shadow bitmap returns ERR_PTR(-EAGAIN) instead of
 * blocking - the fast-path caller hands the bio to the worker. The
 * worker passes preflight false and sees the historical behaviour.
 */
struct dm_zone *rtier_promote_cache_discard(struct rtier_metadata *zmd,
					    unsigned int chunk,
					    bool preflight,
					    struct rtier_bitmap_pins *pins);
int rtier_promote_cache_discard_end(struct rtier_metadata *zmd,
				    struct dm_zone *szone,
				    sector_t chunk_block,
				    unsigned int nr_blocks,
				    struct rtier_bitmap_pins *pins);
void rtier_shadow_status(struct rtier_metadata *zmd,
			 struct rtier_shadow_status *st);

/*
 * Shadow write invalidation for a mapped cache zone, called from the
 * chunk mapping path (rtier_get_chunk_mapping()) for op WRITE only,
 * with the map lock held. With preflight true (inline fast path) the
 * shadow bitmap is pinned into pins (P2: inside the promote->lock
 * critical section, after the lookup and before any table
 * consumption); a pin failure returns -EAGAIN without touching any
 * shadow state and the caller hands the bio to the worker.
 */
int rtier_promote_shadow_write_invalidate(struct rtier_metadata *zmd,
					  struct dm_zone *dzone,
					  unsigned int chunk, bool preflight,
					  struct rtier_bitmap_pins *pins);

/*
 * Access-pattern observation for one bio (shadow/cache hit counters,
 * SMR hit counters, heat, ghost submission). Called exactly once per
 * bio that completed a chunk mapping: the worker right after
 * rtier_get_chunk_mapping() returned a zone, the inline fast path
 * after rtier_handle_*() returned without -EAGAIN and before
 * rtier_put_chunk_mapping(). The zone must be active/mapped. No map
 * lock is required.
 */
void rtier_promote_bio_observe(struct rtier_metadata *zmd,
			       struct dm_zone *dzone, unsigned int chunk,
			       enum req_op op);

/*
 * Count a cache-resident discard in the unconditional hit-rate
 * observation. Called by rtier_handle_discard() exactly once per
 * non-deferred discard (a P4 preflight defer returns before the call;
 * the worker replay calls it instead).
 */
void rtier_promote_discard_observed(struct rtier_metadata *zmd);

/*
 * Functions defined in dm-rtier-target.c
 */
bool rtier_bdev_is_dying(struct rtier_dev *rtier_dev);
bool rtier_check_bdev(struct rtier_dev *rtier_dev);

/*
 * Deactivate a zone. This decrement the zone reference counter
 * indicating that all BIOs to the zone have completed when the count is 0.
 */
static inline void rtier_deactivate_zone(struct dm_zone *zone)
{
	atomic_dec(&zone->refcount);
}

/*
 * Test if a zone is active, that is, has a refcount > 0.
 */
static inline bool rtier_is_active(struct dm_zone *zone)
{
	return atomic_read(&zone->refcount);
}

#endif /* DM_RTIER_H */
