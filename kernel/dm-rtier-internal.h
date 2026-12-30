/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 *
 * Internal declarations shared by the metadata layer files
 * (dm-rtier-metadata.c, dm-rtier-mblock.c, dm-rtier-flush.c,
 * dm-rtier-ckpt.c, dm-rtier-discard.c, dm-rtier-load.c,
 * dm-rtier-bitmap.c, dm-rtier-zone.c). Not a public API: external
 * consumers use dm-rtier.h.
 */

#ifndef DM_RTIER_INTERNAL_H
#define DM_RTIER_INTERNAL_H

#include "dm-rtier.h"
#include "dm-rtier-tier-ghost.h"
#include "dm-rtier-tier-heat.h"
#include "dm-rtier-tier-shadow.h"

#include <linux/module.h>
#include <linux/crc32.h>
#include <linux/sched/mm.h>

/*
 * Metadata version.
 */
#define RTIER_META_VER	1

/*
 * On-disk super block magic. 'RTIR', deliberately different from the
 * dm-zoned magic ('DZBD') so that dm-rtier and dm-zoned refuse to mount
 * each other's metadata. Must be kept in sync with DMR_MAGIC in the
 * dmradm tool (tools/src/dmr.h).
 */
#define RTIER_MAGIC	((((unsigned int)('R')) << 24) | \
			 (((unsigned int)('T')) << 16) | \
			 (((unsigned int)('I')) <<  8) | \
			 ((unsigned int)('R')))

/*
 * Recovery checkpoint super block magic. 'RTCK', stored in the tertiary
 * metadata area of the secondary (zoned) device. Deliberately different
 * from RTIER_MAGIC so a checkpoint is never mistaken for a metadata super
 * block. Must be kept in sync with DMR_CKPT_MAGIC in tools/src/dmr.h.
 */
#define RTIER_CKPT_MAGIC	((((unsigned int)('R')) << 24) | \
				 (((unsigned int)('T')) << 16) | \
				 (((unsigned int)('C')) <<  8) | \
				 ((unsigned int)('K')))

/*
 * Recovery checkpoint format version.
 */
#define RTIER_CKPT_VER	1

/*
 * Super block feature flags. RTIER_FEAT_CKPT indicates that a recovery
 * checkpoint is mirrored in the tertiary metadata area of the secondary
 * (zoned) device.
 */
#define RTIER_FEAT_CKPT	(1 << 0)

/*
 * On disk super block.
 * This uses only 512 B but uses on disk a full 4KB block. This block is
 * followed on disk by the mapping table of chunks to zones and the bitmap
 * blocks indicating zone block validity.
 * The overall resulting metadata format is:
 *    (1) Super block (1 block)
 *    (2) Chunk mapping table (nr_map_blocks)
 *    (3) Bitmap blocks (nr_bitmap_blocks)
 * All metadata blocks are stored in conventional zones, starting from
 * the first conventional zone found on disk.
 */
struct rtier_super {
	/* Magic number */
	__le32		magic;			/*   4 */

	/* Metadata version number */
	__le32		version;		/*   8 */

	/* Generation number */
	__le64		gen;			/*  16 */

	/* This block number */
	__le64		sb_block;		/*  24 */

	/* The number of metadata blocks, including this super block */
	__le32		nr_meta_blocks;		/*  28 */

	/* The number of sequential zones reserved for reclaim */
	__le32		nr_reserved_seq;	/*  32 */

	/* The number of entries in the mapping table */
	__le32		nr_chunks;		/*  36 */

	/* The number of blocks used for the chunk mapping table */
	__le32		nr_map_blocks;		/*  40 */

	/* The number of blocks used for the block bitmaps */
	__le32		nr_bitmap_blocks;	/*  44 */

	/* Checksum */
	__le32		crc;			/*  48 */

	/* DM-Rtier label */
	u8		rtier_label[32];		/*  80 */

	/* DM-Rtier UUID */
	u8		rtier_uuid[16];		/*  96 */

	/* Device UUID */
	u8		dev_uuid[16];		/* 112 */

	/* Feature flags (see RTIER_FEAT_*). 0 in legacy formats. */
	__le32		features;		/* 116 */

	/* Format-time capacity headroom, in zones (0 = none). */
	__le32		headroom_zones;		/* 120 */

	/*
	 * Number of 4KB blocks of the shadow table (nr_chunks __le32
	 * entries, appended after the chunk mapping table). 0 in
	 * legacy formats. The block count formula is shared with the
	 * tool (dm-rtier-tier-shadow.h). The trailing offset comments
	 * are cumulative byte offsets of the packed struct.
	 */
	__le32		nr_shadow_blocks;	/* 124 */

	/*
	 * Number of 4KB blocks per zone (the format's zone size), 0 in
	 * legacy formats. The primary/secondary super block position is a
	 * function of the zone size, so this field cannot be used to
	 * locate them: when the secondary device is zoned, the zone size
	 * is taken from the hardware (bdev_zone_sectors()) and this field
	 * is only cross-checked; when it is not zoned there is no hardware
	 * zone size at all and this field (or, failing that, the ctr
	 * parameter) is the only source - see rtier_fixup_devices().
	 * A zoned device must keep tolerating 0 here (a device formatted
	 * before this field existed has 0 in the old reserved area), the
	 * kernel backfills it from the hardware and the first metadata
	 * flush persists it.
	 */
	__le32		zone_nr_blocks;		/* 128 */

	/* Padding to full 512B sector */
	u8		reserved[384];		/* 512 */
} __attribute__((packed));

/*
 * Chunk mapping entry: entries are indexed by chunk number
 * and give the zone ID (dzone_id) mapping the chunk on disk.
 * This zone may be sequential or cache. If it is a sequential
 * zone, a second zone (bzone_id) used as a write buffer may
 * also be specified. This second zone will always be a cache
 * zone.
 */
struct rtier_map {
	__le32			dzone_id;
	__le32			bzone_id;
};

/*
 * On-disk recovery checkpoint super block. Like the metadata super block,
 * this uses only 512 B but occupies a full 4KB block. Stored in the
 * tertiary metadata area of the secondary device, immediately after the
 * tertiary super block. Two slots are kept (ping-pong) for atomic
 * update. Each slot (v2 layout) holds this super block, a verbatim copy
 * of the chunk mapping table (nr_map_blocks blocks), a verbatim copy of
 * the shadow table (nr_shadow_blocks blocks) and the per-block CRC
 * array (in its own blocks, one u32 per mirrored block) - the CRC
 * array moved out of this 4KB block in v2, which removes the old
 * 896-map-block cap.
 *
 * The checkpoint must be self-contained: a recovery tool, given this
 * block plus the live secondary device, must be able to reconstruct a
 * valid primary/secondary super block set on a replacement primary
 * device. To that end it carries the metadata layout fields that would
 * otherwise only exist in the (lost) primary super block. There is
 * always exactly one secondary device, so no per-device table is needed.
 */
struct rtier_ckpt_super {
	/* Magic number */
	__le32		magic;			/*   4 */

	/* Checkpoint format version */
	__le32		version;		/*   8 */

	/* Generation number */
	__le64		gen;			/*  16 */

	/* Checksum over this full 4KB block (see §3.5) */
	__le32		crc;			/*  20 */

	/* Number of chunk mapping table entries */
	__le32		nr_chunks;		/*  24 */

	/* Number of 4KB blocks in the mapping table copy */
	__le32		nr_map_blocks;		/*  28 */

	/* Number of 4KB blocks used for the block bitmaps.
	 * Informational only: recomputed on recovery from the new
	 * geometry (depends on total zone count), never copied. */
	__le32		nr_bitmap_blocks;	/*  32 */

	/* Number of sequential zones reserved for reclaim */
	__le32		nr_reserved_seq;	/*  36 */

	/* Number of metadata blocks (1 + nr_map_blocks + nr_bitmap_blocks).
	 * Informational only: recomputed on recovery, never copied. */
	__le32		nr_meta_blocks;		/*  40 */

	/* Number of zones on the primary (regular) device, i.e.
	 * DIV_ROUND_UP(dev[0].capacity, zone_nr_sectors), NOT the count of
	 * usable cache zones and NOT a zone-id boundary: with the secondary
	 * (zoned) device placed first, the zone-id boundary is nr_zoned_zones. */
	__le32		nr_cache_zones;		/*  44 */

	/* Number of 4KB blocks per zone */
	__le32		zone_nr_blocks;		/*  48 */

	/* Number of zones on the secondary (zoned) device. This is the global
	 * zone-id boundary between the secondary and primary devices (the
	 * secondary device comes first), and also detects a replaced or
	 * truncated secondary device. */
	__le32		nr_zoned_zones;		/*  52 */

	/* DM-Rtier UUID (target identity, must be preserved) */
	u8		rtier_uuid[16];		/*  68 */

	/* DM-Rtier label (device name, must be preserved) */
	u8		label[32];		/* 100 */

	/*
	 * Number of 4KB blocks of the shadow table mirror that follows
	 * the mapping table copy in this checkpoint slot (v2 layout).
	 */
	__le32		nr_shadow_blocks;	/* 104 */

	/* Padding. Placed before timestamp so the __le64 below stays 8-byte
	 * aligned (offset 504), matching rtier_super's alignment style. */
	u8		reserved[400];		/* 504 */

	/* Wall clock time of the checkpoint (seconds since epoch) */
	__le64		timestamp;		/* 512 */
} __attribute__((packed));

/*
 * The on-disk structures are shared with the dmradm tool (tools/src/dmr.h),
 * so pin their layout here. The userspace copy of these offsets lives in
 * tests/unit/test_units.c.
 */
static_assert(sizeof(struct rtier_super) == 512,
	      "rtier_super must be 512 bytes");
static_assert(offsetof(struct rtier_super, features) == 112,
	      "rtier_super features offset");
static_assert(offsetof(struct rtier_super, zone_nr_blocks) == 124,
	      "rtier_super zone_nr_blocks offset");
static_assert(offsetof(struct rtier_super, headroom_zones) == 116,
	      "rtier_super headroom_zones offset");
static_assert(offsetof(struct rtier_super, nr_shadow_blocks) == 120,
	      "rtier_super nr_shadow_blocks offset");
static_assert(sizeof(struct rtier_ckpt_super) == 512,
	      "rtier_ckpt_super must be 512 bytes");
static_assert(offsetof(struct rtier_ckpt_super, nr_shadow_blocks) == 100,
	      "rtier_ckpt_super nr_shadow_blocks offset");
static_assert(offsetof(struct rtier_ckpt_super, timestamp) == 504,
	      "rtier_ckpt_super timestamp offset");

/*
 * Chunk mapping table metadata: 512 8-bytes entries per 4KB block.
 */
#define RTIER_MAP_ENTRIES		(RTIER_BLOCK_SIZE / sizeof(struct rtier_map))
#define RTIER_MAP_ENTRIES_SHIFT	(ilog2(RTIER_MAP_ENTRIES))
#define RTIER_MAP_ENTRIES_MASK	(RTIER_MAP_ENTRIES - 1)
#define RTIER_MAP_UNMAPPED	UINT_MAX

/*
 * Meta data block descriptor (for cached metadata blocks).
 */
struct rtier_mblock {
	struct list_head	link;		/* dirty list only */
	sector_t		no;
	refcount_t		ref;
	unsigned long		state;
	unsigned long		last_used;	/* ns timestamp, eviction order */
	struct page		*page;
	void			*data;
	struct rcu_head		rcu;		/* deferred free on eviction */
};

/*
 * Metadata block state flags.
 */
enum {
	RTIER_META_DIRTY,
	RTIER_META_READING,
	RTIER_META_WRITING,
	RTIER_META_ERROR,
};

/*
 * Super block information (one per metadata set).
 */
struct rtier_sb {
	sector_t		block;
	struct rtier_dev		*dev;
	struct rtier_mblock	*mblk;
	struct rtier_super	*sb;
	struct dm_zone		*zone;
};

/*
 * Tiering promotion state. The ghost table is the promotion request
 * queue at the same time (a promoting entry is a queued request) and
 * the heat_cands array is the batch-path queue; both are embedded, so
 * submitting a request never allocates memory. The single-flight
 * worker holds no "current request" pointers: all per-request resume
 * state lives in the queue element itself.
 */
struct rtier_promote {
	spinlock_t		lock;	/* ghost table + cands + counters */
	struct delayed_work	work;	/* promotion worker (single handle) */
	struct delayed_work	scan_work; /* heat aging / candidate scan */
	struct workqueue_struct *wq;	/* ordered, own instance */
	struct rtier_copy_ctx	copy_ctx; /* own kcopyd client, see dm-rtier.h */
	u16			*heat;	/* per-chunk heat, 2 * nr_chunks bytes */
	/* Per-chunk migration cooldown: the last migration
	 * jiffies (0 = never) and its direction (RTIER_MIGRATE_DIR_*), one
	 * entry per chunk. kvcalloc'd in ctr / kvfree'd in dtr; lock-free
	 * READ_ONCE/WRITE_ONCE like the heat array (a lost update only
	 * relaxes the cooldown once, never corrupts). */
	unsigned long		*migrate_last;
	u8			*migrate_dir;
	unsigned long long	heat_sum; /* last aging-pass snapshot */
	/* Bounded per-chunk heat snapshot, accumulated in the
	 * aging scan's lock-free pass and written under promote->lock with
	 * heat_sum (status reads the snapshot, never scans heat[]). */
	unsigned int		heat_hist[RTIER_HEAT_HIST_BUCKETS];
	struct rtier_heat_topk	heat_top[RTIER_HEAT_TOP_MAX];
	unsigned int		heat_top_nr;
	struct rtier_ghost_entry ghost[RTIER_GHOST_TABLE_SIZE];
	struct rtier_promote_req heat_cands[RTIER_TIER_PROMOTE_QUEUE_MAX];
	unsigned long		flags;	/* bit: RTIER_PROMOTE_SUSPEND_BIT */
	/* Cumulative counters (read/written under lock). */
	unsigned long long	scans;
	unsigned long long	moved;
	unsigned long long	submits;
	unsigned long long	retries;
	unsigned long long	aborts;
	unsigned long long	cooldowns;
	unsigned long long	cooldown_skip; /* swap skips a recently
						* reverse-migrated chunk */
	unsigned long long	swapped; /* swap promoted+demoted one pair */
	unsigned long long	no_candidate; /* swap found no hot candidate */
	unsigned long long	vetoed; /* swap skipped: candidate not hotter
					 * than the victim */
	/* Swap observability: the swap branch's enqueue
	 * failure was previously silent, so swapped/vetoed/no-candidate
	 * all 0 could mean "healthy idle" or "enqueue always failed".
	 * swap_attempts = a non-cooldown hot candidate was selected;
	 * swap_enq_fail = the total of the five enqueue-failure reasons
	 * below (swap_worth passed but rtier_promote_enqueue_cand()
	 * failed). */
	unsigned long long	swap_attempts;
	unsigned long long	swap_enq_fail;
	unsigned long long	swap_enq_fail_cache;   /* cache-resident */
	unsigned long long	swap_enq_fail_reclaim; /* in reclaim */
	unsigned long long	swap_enq_fail_queued;  /* ghost/heat queued */
	unsigned long long	swap_enq_fail_full;    /* heat queue full */
	unsigned long long	swap_enq_fail_other;   /* unmapped/remapped/empty */
	unsigned long long	gated;
	unsigned long long	alloc_fail;
	/* Expected give-up paths (already moved / active retries
	 * exhausted / reclaim holds the zone / buffer-shape), so the
	 * operator can tell "throttled by read pressure" from "fighting
	 * reclaim" from "wrong direction" apart. */
	unsigned long long	gave_up;
	unsigned long long	promote_err; /* generic copy errors */
	unsigned long long	ghost_drops; /* insert probe-window drops */
	unsigned long long	drained; /* requests dropped by the drain */
	unsigned long long	gated_scan; /* scan-side gate refusals */
	/* Observability gaps: the batch promote enqueue failure
	 * was silent (same class as the swap enqueue failure), and ghost
	 * reads hitting a promoting/cooldown entry were silent. */
	unsigned long long	batch_enq_fail;    /* batch enqueue failures */
	unsigned long long	ghost_hit_promoting; /* ghost hit on a
						      * promoting entry */
	unsigned long long	ghost_hit_cooldown;  /* ghost hit on a
						      * cooldown entry */
	bool			degraded; /* ctr init failed: all paths off */

	/* Last in-band swap decision snapshot (debugfs
	 * "swap" node). Written under promote->lock at each swap branch
	 * evaluation; candidate 0 = no decision yet. */
	unsigned int		swap_last_candidate;
	unsigned int		swap_last_hot_heat;
	unsigned int		swap_last_victim_heat;
	unsigned int		swap_last_outcome; /* enum rtier_swap_outcome */

	/*
	 * SMR shadow zones (zero-writeback eviction). The shadow array
	 * (per-chunk source seq zone id, RTIER_SHADOW_UNMAPPED = none)
	 * is covered by promote->lock together with the counters below.
	 * shadow_list holds valid shadows (the zone is on no map/free
	 * list, zone->chunk stays as the normalization anchor);
	 * shadow_reset holds zones whose entry and bitmap invalidation
	 * are (or will be) durable and which await the asynchronous
	 * physical reset.
	 *
	 * The two zone lists are NOT protected by a single lock:
	 * enqueues and list changes from the bio path and the
	 * drain/reaper take promote->lock; the reset worker's
	 * list_del_init (and the poison-quarantine list_del) run under
	 * map_lock with promote->lock nested for the quarantine path.
	 * This is safe only because (1) drain/reaper/reset share one
	 * ordered workqueue, (2) the bio invalidation path and the
	 * reclaim demotion abort path (rtier_promote_redundant_reset)
	 * hold map_lock which the worker also holds, and (3) the
	 * promote->lock nesting in the worker's rotate/quarantine
	 * path excludes the drain/reaper splices.
	 *
	 * The ENQUEUE side never relies on (2) alone: the worker peeks
	 * the queue head with promote->lock and no map_lock, so every
	 * producer of shadow_reset must take promote->lock for its list
	 * operation (rtier_promote_reset_defer and
	 * rtier_promote_redundant_reset included). map_lock alone would
	 * publish the node under no release/acquire pairing with that
	 * peek - a formal data race (KCSAN), even though today the
	 * worker's own list_del_init re-acquires map_lock and therefore
	 * observes complete link fields. Any new consumer must respect
	 * these premises AND take promote->lock for every list
	 * operation, or take map_lock for a peek of its own.
	 *
	 * The observation counters are the unconditional "shadow hit
	 * rate" source: cache-side read/write/discard hits, counted
	 * regardless of tier_enable (benign race,
	 * READ_ONCE/WRITE_ONCE).
	 */
	unsigned int		*shadow; /* per-chunk shadow zone id */
	struct list_head	shadow_list;
	struct list_head	shadow_reset;
	/* delayed_work (not a plain work): the pinned-zone retry re-arms
	 * with an HZ/10 delay without busy-polling the queue. */
	struct delayed_work	shadow_reset_work;
	unsigned long long	held; /* shadows currently held */
	unsigned long long	evictions; /* zero-writeback evictions */
	unsigned long long	invals; /* shadows killed by a cache write */
	unsigned long long	reaped; /* shadows reaped by pressure */
	unsigned long long	poisoned; /* reset zones quarantined: pinned
					   * beyond the retry bound (bitmap
					   * invalidation -EIO etc.), left
					   * off the queue and never freed
					   * until the target teardown */
	unsigned long long	obs_reads; /* cache-side read hits */
	unsigned long long	obs_writes; /* cache-side write hits */
	unsigned long long	obs_discards; /* cache-side discards */
	/* The hit-rate miss side (SMR-resident hits) and the
	 * copy-engine SSD data I/O volume, in 512-byte sectors. All four
	 * are benign-race diagnostics written via WRITE_ONCE (bio path /
	 * single-flight copy worker), read via READ_ONCE - never under
	 * promote->lock. ssd_read_sectors = demotion/merge source read;
	 * ssd_write_sectors = promotion target write. */
	unsigned long long	smr_reads; /* SMR-resident read hits */
	unsigned long long	smr_writes; /* SMR-resident write hits */
	unsigned long long	ssd_read_sectors; /* copy-engine SSD reads */
	unsigned long long	ssd_write_sectors; /* copy-engine SSD writes */
};

/* promote->flags bit indices. */
#define RTIER_PROMOTE_SUSPEND_BIT	0

/* Per-chunk migration direction (migrate_dir[]). */
#define RTIER_MIGRATE_DIR_NONE		0
#define RTIER_MIGRATE_DIR_IN		1	/* promoted SMR -> SSD */
#define RTIER_MIGRATE_DIR_OUT		2	/* demoted SSD -> SMR */

/*
 * Unified migration manager (TODO: 合并迁移管理器). A single
 * per-metadata container that owns the promotion state, the per-dev
 * reclaim instances and the unified decision entry; it arbitrates both
 * time scales - the fast event-driven reclaim (SSD -> SMR) and the slow
 * periodic promote / swap (SMR -> SSD). The reclaim instances stay
 * per-dev (reclaim[dev_idx]) - their full consolidation into a single
 * instance is a later refinement, but they are now owned here.
 */
struct rtier_migrate {
	struct rtier_promote	promote;
	struct rtier_reclaim	*reclaim[2];	/* per-dev reclaim instances */
};

/*
 * Per-target tunables. Each rtier
 * target holds its own copy; the module parameters are only the defaults
 * a new target's ctr copies in, after which the per-target values are
 * live (runtime sysfs changes no longer reach an existing target). The
 * three debug hooks (tier_debug_copy_slice / tier_debug_bdev_dying /
 * migrate_debug_cooldown_secs) stay global on purpose. All reads/writes
 * go through the rtier_<name>() / rtier_<name>_set() accessors in the
 * owning metadata-layer files (READ_ONCE / WRITE_ONCE).
 */
struct rtier_params {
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
	bool			ckpt_disable;
	unsigned int		ckpt_interval_ms;
	unsigned int		lru_throttle_hz;
	unsigned int		flush_period;	/* seconds, [1,3600] */
	unsigned int		copy_throttle;	/* percent, [1,100] */
	unsigned int		swap_heat_margin; /* swap 最小热差, [0,65535], 0 = 现状 */
};

/*
 * In-memory metadata.
 */
#define RTIER_WRITE_SHARDS	16

struct rtier_write_counter {
	atomic_t pending;
} ____cacheline_aligned_in_smp;

struct rtier_metadata {
	struct rtier_dev		*dev;
	unsigned int		nr_devs;

	char			devname[BDEVNAME_SIZE];
	char			label[BDEVNAME_SIZE];
	uuid_t			uuid;

	sector_t		zone_bitmap_size;
	unsigned int		zone_nr_bitmap_blocks;
	unsigned int		zone_bits_per_mblk;

	sector_t		zone_nr_blocks;
	sector_t		zone_nr_blocks_shift;

	sector_t		zone_nr_sectors;
	sector_t		zone_nr_sectors_shift;

	unsigned int		nr_bitmap_blocks;
	unsigned int		nr_map_blocks;
	/* Shadow table blocks (nr_chunks __le32 zone ids), stored on
	 * disk right after the chunk mapping table. The map mblk array
	 * holds nr_map_blocks + nr_shadow_blocks blocks: the tail is the
	 * shadow table. */
	unsigned int		nr_shadow_blocks;

	unsigned int		nr_zones;
	unsigned int		nr_useable_zones;
	unsigned int		nr_meta_blocks;
	unsigned int		nr_meta_zones;
	unsigned int		nr_data_zones;
	/*
	 * Set by rtier_check_sb() when a CRC-valid super block violates the
	 * geometry contract (as opposed to being corrupt). The set-recovery
	 * fallback in rtier_load_sb() exists for corruption only, so this
	 * makes the contract violation surface as a clean -EINVAL instead of
	 * being replaced by whatever the fallback happens to fail with.
	 */
	bool			sb_geom_violation;

	/* Emulated zones on the regular (SSD) device. Not a zone-id boundary:
	 * the boundary is dev[1].nr_zones (see rtier_fixup_devices()). */
	unsigned int		nr_cache_zones;
	unsigned int		nr_reserved_seq;
	unsigned int		nr_chunks;

	/*
	 * Path B (read without chunk work): per-chunk reader/writer
	 * atomic counters, nr_chunks each. kvcalloc'd in ctr (a failure
	 * fails the ctr cleanly - they are the read path's core state,
	 * no fallback), kvfree'd in dtr. See dm-rtier-pathb.h for the
	 * primitives that operate on them.
	 */
	atomic_t		*chunk_readers;
	atomic_t		*chunk_writers;

	/* Zone information array */
	struct xarray		zones;

	struct rtier_sb		sb[2];
	unsigned int		mblk_primary;
	unsigned int		sb_version;
	u64			sb_gen;
	/* Feature flags (RTIER_FEAT_*), authoritative copy in tertiary SB. */
	unsigned int		features;
	/* Format-time capacity headroom, in zones (0 = none). */
	unsigned int		headroom_zones;
	unsigned int		min_nr_mblks;
	unsigned int		max_nr_mblks;
	atomic_t		nr_mblks;
	struct rw_semaphore	mblk_sem;
	struct mutex		mblk_flush_lock;
	spinlock_t		mblk_lock;
	struct xarray		mblk_xa;
	struct list_head	mblk_dirty_list;
	struct shrinker		*mblk_shrinker;
	bool			flush_failed; /* uncertain metadata commit */

	/* Submission holds mblk_sem read; the flush writer excludes new
	 * submissions while draining writes whose metadata can change. */
	struct rtier_write_counter ssd_writes[RTIER_WRITE_SHARDS];
	atomic_t		capacity_writes;
	wait_queue_head_t	data_write_wq;
	bool			capacity_dirty;

	/* Zone allocation management */
	struct mutex		map_lock;
	struct rtier_mblock	**map_mblk;

	/* Recovery checkpoint mirroring. */
	bool			ckpt_enabled;
	unsigned int		ckpt_nr_map_blocks;
	unsigned int		ckpt_nr_shadow_blocks;
	unsigned int		ckpt_slot;
	u64			ckpt_gen;
	/*
	 * Map change sequence. Bumped on every mapping table update and
	 * recorded when a checkpoint write completes, so that "the map changed
	 * since the last checkpoint" cannot be lost by a failed write or by a
	 * change racing with a write in progress.
	 */
	u64			ckpt_map_seq;
	u64			ckpt_committed_seq;
	u64			ckpt_done_seq;
	unsigned long		ckpt_last_write;
	struct mutex		ckpt_lock;
	struct workqueue_struct *ckpt_wq;
	struct work_struct	ckpt_work;
	struct page		**ckpt_map_pages; /* map + shadow mirror */
	unsigned int		ckpt_nr_crc_blocks;
	struct page		**ckpt_crc_pages; /* per-block CRC array */
	struct page		*ckpt_sb_page;

	unsigned int		nr_cache;
	atomic_t		unmap_nr_cache;
	struct list_head	unmap_cache_list;
	struct list_head	map_cache_list;
	/* Detached zones still referenced by a possible on-disk mapping. */
	struct list_head	retired_zones;
	unsigned int		nr_retired_cache; /* under map_lock */

	atomic_t		nr_reserved_seq_zones;
	struct list_head	reserved_seq_zones_list;

	wait_queue_head_t	free_wq;

	/*
	 * Physical discard of free SSD (regular device) space. Zones freed
	 * by rtier_free_zone() are staged on discard_staging_list first;
	 * rtier_flush_metadata() splices them to discard_list once their
	 * unmap is durable, and the discard worker issues the actual TRIM.
	 */
	struct list_head	discard_list;
	struct list_head	discard_staging_list;
	spinlock_t		discard_lock;
	struct workqueue_struct *discard_wq;
	struct work_struct	discard_work;
	/* Bit indices into this field: RTIER_DISCARD_STOP_BIT. */
	unsigned long		discard_state;
	atomic_t		nr_discard_pending;
	atomic_t		nr_discard_staged;
	/*
	 * High-water mark of nr_discard_pending since ctr: the peak number
	 * of zones that alloc had to skip at once. Written only under
	 * discard_lock (both increments take it), read by rtier_status
	 * without any lock as a diagnostic - a stale read only makes the
	 * reported value lag one batch.
	 */
	unsigned int		discard_pending_max;
	/*
	 * Full-disk scan state (message-triggered). The cursor walks the
	 * unmap cache list; NULL means "start from the list head". The
	 * scan ends with scan_active cleared and the cursor reset to NULL.
	 */
	struct dm_zone		*discard_scan_cursor;
	bool			discard_scan_active;
	unsigned int		discard_scan_budget;

	/*
	 * Unified migration manager (TODO: 合并迁移管理器). The single
	 * per-metadata container owning the promotion state, the per-dev
	 * reclaim instances and the unified decision entry. The embedded
	 * promote struct carries the ghost table (memory-only metadata of
	 * recently demoted chunks, doubling as the promotion request
	 * queue) and the heat-map candidate queue; the heat array is
	 * allocated by rtier_promote_ctr(). All promote fields are private
	 * to dm-rtier-promote.c except the bio-path hooks declared below.
	 */
	struct rtier_migrate	migrate;
	struct rtier_params	params;

#ifdef CONFIG_RTIER_TRACE
	/* P0 trace state (dm-rtier-trace-state.c); NULL when absent. */
	struct rtier_trace_state *trace;
#endif
};

/*
 * Recover the metadata from a nested promote pointer. The promote struct
 * is embedded in the migrate manager, which is in turn embedded in the
 * metadata (TODO: 合并迁移管理器 phase 1).
 */
static inline struct rtier_metadata *
rtier_migrate_metadata(struct rtier_promote *promote)
{
	struct rtier_migrate *migrate =
		container_of(promote, struct rtier_migrate, promote);

	return container_of(migrate, struct rtier_metadata, migrate);
}

/*
 * discard_state bit indices.
 */
#define RTIER_DISCARD_STOP_BIT	0

#define rtier_zmd_info(zmd, format, args...)	\
	DMINFO("(%s): " format, (zmd)->label, ## args)

#define rtier_zmd_err(zmd, format, args...)	\
	DMERR("(%s): " format, (zmd)->label, ## args)

#define rtier_zmd_warn(zmd, format, args...)	\
	DMWARN("(%s): " format, (zmd)->label, ## args)

#define rtier_zmd_debug(zmd, format, args...)	\
	DMDEBUG("(%s): " format, (zmd)->label, ## args)

/*
 * Functions defined in dm-rtier-metadata.c
 */
struct dm_zone *rtier_get(struct rtier_metadata *zmd, unsigned int zone_id);
struct dm_zone *rtier_insert(struct rtier_metadata *zmd,
			     unsigned int zone_id, struct rtier_dev *dev);

/*
 * Functions defined in dm-rtier-mblock.c
 */
struct rtier_mblock *rtier_alloc_mblock(struct rtier_metadata *zmd,
					sector_t mblk_no);
void rtier_free_mblock(struct rtier_metadata *zmd,
		       struct rtier_mblock *mblk);
void rtier_evict_mblock(struct rtier_metadata *zmd,
			struct rtier_mblock *mblk);
void rtier_mblock_free_rcu(struct rtier_mblock *mblk);
void rtier_release_mblock(struct rtier_metadata *zmd,
			  struct rtier_mblock *mblk);
struct rtier_mblock *rtier_get_mblock(struct rtier_metadata *zmd,
				      sector_t mblk_no);
void rtier_dirty_mblock(struct rtier_metadata *zmd,
			struct rtier_mblock *mblk);
int rtier_write_mblock(struct rtier_metadata *zmd,
		       struct rtier_mblock *mblk, unsigned int set);
unsigned long rtier_mblock_shrinker_count(struct shrinker *shrink,
					  struct shrink_control *sc);
unsigned long rtier_mblock_shrinker_scan(struct shrinker *shrink,
					 struct shrink_control *sc);

/*
 * Functions defined in dm-rtier-flush.c
 */
int rtier_rdwr_block(struct rtier_dev *dev, enum req_op op,
		     sector_t block, struct page *page);
int rtier_write_sb(struct rtier_metadata *zmd, unsigned int set,
		   u64 gen);

/*
 * Functions defined in dm-rtier-ckpt.c
 */
void rtier_ckpt_schedule(struct rtier_metadata *zmd);
void rtier_ckpt_init(struct rtier_metadata *zmd);
void rtier_ckpt_free(struct rtier_metadata *zmd);

/*
 * Functions defined in dm-rtier-discard.c
 */
void rtier_discard_splice_staging(struct rtier_metadata *zmd);
void rtier_discard_cursor_remove(struct rtier_metadata *zmd,
				 struct dm_zone *zone,
				 struct list_head *list);
void rtier_discard_work(struct work_struct *work);

/*
 * Functions defined in dm-rtier-load.c
 */
int rtier_load_sb(struct rtier_metadata *zmd);

/*
 * Functions defined in dm-rtier-bitmap.c
 */
int rtier_get_zone_weight(struct rtier_metadata *zmd, struct dm_zone *zone);

/*
 * Functions defined in dm-rtier-zone.c
 */
void rtier_drop_zones(struct rtier_metadata *zmd);
int rtier_init_zones(struct rtier_metadata *zmd);
int rtier_load_mapping(struct rtier_metadata *zmd);

/*
 * Functions defined in dm-rtier-promote.c (metadata layer internal:
 * the bio path and the reclaim demotion path call these directly).
 */
int rtier_promote_shadow_write_invalidate(struct rtier_metadata *zmd,
					  struct dm_zone *dzone,
					  unsigned int chunk, bool preflight,
					  struct rtier_bitmap_pins *pins);
void rtier_promote_bio_observe(struct rtier_metadata *zmd,
			       struct dm_zone *dzone, unsigned int chunk,
			       enum req_op op);
void rtier_promote_push(struct rtier_metadata *zmd, unsigned int chunk);
/*
 * Deferred free/reset of a hard sequential zone freed by a migration
 * commit (the promote direct commit and the seq_data merge). The
 * zone's bitmap clear and map removal are dirtied inside the commit's
 * flush batch, and its physical reset must not run before that batch
 * is durable (the promote-commit ordering rule): a crash between
 * the reset and the batch flush would leave the on-disk mapping
 * pointing at a physically zeroed zone - silent loss of acked data.
 * Parks the zone on the shadow_reset queue, whose worker flushes the
 * metadata first and only then frees (and physically resets) the zone:
 * the same flush-before-reset gate as shadow resets.
 *
 * Caller holds map_lock. The zone must be unmapped (chunk anchor
 * cleared, off every map/free list), not active, not reclaim-locked,
 * with its bitmap already invalidated. The caller must not call this
 * when the promotion engine is degraded (no reset worker) - fall back
 * to the inline free there.
 */
void rtier_promote_reset_defer(struct rtier_metadata *zmd,
			       struct dm_zone *zone);
/*
 * Discard a redundant sequential zone prepared by an aborted reclaim
 * commit (a copied seq target or a consumed shadow). Caller holds the
 * flush lock and map_lock; the zone is off every map/free/shadow list and
 * not active. This function takes promote->lock around the enqueue (the
 * reset worker peeks the queue head under promote->lock only), so the
 * caller's nesting must be an allowed one: flush -> map -> promote.
 * Pin-first: on bitmap-invalidation failure the zone stays
 * active/off-list and is never reset/freed with a stale bitmap (the mount
 * orphan sweep reclaims it on the next load). Degraded targets (no reset
 * worker) invalidate and free/reset inline only on success.
 */
void rtier_promote_redundant_reset(struct rtier_metadata *zmd,
				   struct dm_zone *zone);
/*
 * Shadow consumption hook for the reclaim demotion path: called with
 * the map lock held, before the sequential zone allocation. Returns
 * the shadow zone (entry cleared, zone removed from the shadow list)
 * or NULL when the chunk has no shadow.
 */
struct dm_zone *rtier_promote_shadow_take(struct rtier_metadata *zmd,
					  unsigned int chunk);

#endif /* DM_RTIER_INTERNAL_H */
