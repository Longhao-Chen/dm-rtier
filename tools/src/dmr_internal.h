// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2016, Western Digital.  All rights reserved.
 * Copyright (c) 2020 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Damien Le Moal (damien.lemoal@wdc.com)
 *
 * Internal declarations shared by dmr_check.c and dmr_repair.c.
 * Not a public API: external consumers use dmr.h.
 */
#ifndef __DMR_INTERNAL_H__
#define __DMR_INTERNAL_H__

#include "dmr.h"

#include <stdio.h>

/*
 * Message macros.
 */
#define dmr_plural(val)		((val> 1) ? "s": "")
#define dmr_msg(dev,ind,format,args...)				\
	printf("%*s" format, ind, "", ## args)
#define dmr_err(dev,ind,format,args...)				\
	printf("%*s" format, ind, "", ## args)

#define dmr_verr(dev,ind,format,args...)			\
	do {							\
		if ((dev)->flags & DMR_VERBOSE)			\
			printf("%*s" format, ind, "", ## args);	\
	} while (0)

/*
 * Functions defined in dmr_check.c, shared with dmr_repair.c.
 */
int dmr_check_superblocks(struct dmr_dev *dev, struct dmr_meta_set *mset);
int dmr_check_tertiary_superblocks(struct dmr_dev *dev);
struct dmr_meta_set *dmr_validate_meta_set(struct dmr_dev *dev,
					   struct dmr_meta_set *mset);
int dmr_check_meta(struct dmr_dev *dev, struct dmr_meta_set *mset);
int dmr_check_latch_layout(struct dmr_dev *dev, struct dmr_meta_set *mset);
int dmr_check_ckpt(struct dmr_dev *dev, __u8 *ssd_map, __u8 *ssd_shadow);
int dmr_read_zone_bitmap(struct dmr_dev *dev, struct dmr_meta_set *mset,
			 unsigned int zone_id, __u8 **buf);
int dmr_compare_meta(struct dmr_dev *dev,
		     struct dmr_meta_set *check_mset,
		     struct dmr_meta_set *mset);

/*
 * Functions defined in dmr_dev.c, shared with dmr_dump.c.
 */
__u64 dmr_zone_capacity(struct blk_zone *blkz);

/*
 * Functions defined in dmr_devmapper.c, shared with dmr_status.c.
 * Internal on purpose: exports go through dmr_internal.h,
 * not the dmr.h public surface.
 */
int dmr_check_dm_target(struct dmr_dev *dev, char *dm_dev);

/*
 * Functions defined in dmr_recover.c, shared with dmr_dump.c.
 */
/* Outcome of loading the recovery checkpoint. Kept distinct so that the three
 * failure modes required by the design can be reported separately. */
enum dmr_ckpt_state {
	DMR_CKPT_OK = 0,
	DMR_CKPT_NEVER_ENABLED,	/* tertiary SB valid, but no CKPT feature */
	DMR_CKPT_NO_TERTIARY,	/* tertiary SB unreadable or corrupt */
	DMR_CKPT_DAMAGED,	/* no valid checkpoint slot */
	DMR_CKPT_ERROR,		/* I/O or out of memory */
};

struct dmr_recover_ckpt {
	bool		tertiary_valid;
	__u32		features;
	unsigned int	nr_map_blocks;
	unsigned int	nr_shadow_blocks;
	struct dm_rtier_ckpt_super ckpt;
	__u8		*map_buf;
	__u8		*shadow_buf;
};

enum dmr_ckpt_state dmr_recover_load_ckpt(struct dmr_dev *dev,
					  struct dmr_recover_ckpt *rc,
					  bool allow_missing);
int dmr_recover_read_tertiary(struct dmr_dev *dev,
			      struct dm_rtier_super *tsb, bool *valid);
/*
 * Minimum replacement-cache capacity (in zones) for a checkpoint. Returns 0
 * and stores the value in *out on success, -1 when the zone size is unknown
 * (a checkpoint that does not record it): the arithmetic below divides by
 * dev->zone_nr_blocks, so an unknown geometry must be an error the caller
 * reports, never a fabricated count (a zero zone size must be refused at the
 * entry of every helper that divides by it).
 */
int dmr_recover_min_ssd_zones(struct dmr_dev *dev,
			      struct dm_rtier_ckpt_super *ckpt,
			      unsigned int *out);

/*
 * Zone role classification for --dump. A zone is classified by what the
 * on-disk metadata says about it: read-only/offline conditions, runt
 * length, the tertiary zone position, the metadata set extent and the
 * chunk mapping table. The reclaim reserve is deliberately NOT part of
 * the classification: which sequential zones the kernel reserves is a
 * pure in-memory fact (chosen at mount time from the unmap list) with no
 * on-disk marker, so claiming a zone is reserved would be a guess. §6
 * notes the count instead.
 */
enum dmr_dump_role {
	DMR_DUMP_ROLE_UNKNOWN,
	DMR_DUMP_ROLE_META_SET0,
	DMR_DUMP_ROLE_META_SET1,
	DMR_DUMP_ROLE_TERTIARY_CKPT,
	DMR_DUMP_ROLE_CACHE,
	DMR_DUMP_ROLE_BUFFER,
	DMR_DUMP_ROLE_DATA,
	DMR_DUMP_ROLE_READONLY,
	DMR_DUMP_ROLE_OFFLINE,
	DMR_DUMP_ROLE_RUNT,
	DMR_DUMP_ROLE_FREE,
	/*
	 * An unmapped sequential zone with a non-zero on-disk bitmap:
	 * a shadow residue (or an orphan of a torn transition). The
	 * kernel resets it automatically at mount.
	 */
	DMR_DUMP_ROLE_SHADOW_RESIDUE,
};

/*
 * Inputs for dmr_dump_zone_role(), collected by dmr_dump.c. Pure data:
 * the classifier itself performs no I/O and keeps no state so that it
 * can be exercised by the unit tests.
 */
struct dmr_dump_geo {
	bool		valid;
	__u64		sb_block;	/* first block of metadata set 0 */
	unsigned int	nr_meta_zones;	/* zones per metadata set */
};

struct dmr_dump_map_view {
	bool		valid;
	unsigned int	nr_chunks;
	const __u32	*dzone_id;	/* host endian */
	const __u32	*bzone_id;	/* host endian */
};

/*
 * Functions defined in dmr_dumpfmt.c (pure, no I/O, unit-testable).
 */
const char *dmr_dump_role_name(enum dmr_dump_role role);
enum dmr_dump_role dmr_dump_zone_role(struct dmr_dev *dev,
				      struct blk_zone *zone,
				      const struct dmr_dump_geo *geo,
				      const struct dmr_dump_map_view *map);
int dmr_dump_json_escape(const char *src, char *dst, size_t size);
const char *dmr_fmt_bytes(unsigned long long bytes, char *buf, size_t size);

/*
 * Parsed --status "tier" debug segment.
 */
struct dmr_status_tier {
	bool		seen;
	unsigned int	hwm, free_pct;
	bool		gated;
	/* Optional append-only extension (newer kernels). */
	bool		weights_seen;
	unsigned long long cache_weight, bzone_weight, cache_free;
};

/*
 * Pure parser for the --status "tier" debug segment, also defined in
 * dmr_dumpfmt.c so the unit tests exercise the exact code the live
 * parser runs. Consumes
 * "hwm N free N gated yes|no [cache-weight N bzone-weight N cache-free N]"
 * from the given strtok tokenizer state (save must point just past the
 * "tier" token): returns 0 on success, 1 when the tokens run out before
 * a complete segment (caller treats the segment as absent) and -1 on a
 * malformed segment. The extension is optional (older kernels do not
 * emit it); when absent the base fields still parse and weights_seen
 * stays false. The next unconsumed token is handed back through *tok
 * (NULL at end of string) so the caller can continue with the next
 * segment.
 */
int dmr_status_parse_tier(char **save, char **tok,
			  struct dmr_status_tier *t);

/*
 * Parsed --status "promote" debug segment (the kernel appends it after
 * the tier segment). The eff-* fields are the kernel-computed
 * effective switch states, not sysfs echoes.
 */
#define DMR_HEAT_HIST_BUCKETS 64
#define DMR_HEAT_HIST_ROWS (DMR_HEAT_HIST_BUCKETS / 8)

/* Display-only row range of the power-law heat histogram (8 rows). */
void dmr_heat_hist_row_range(unsigned int row, unsigned int *lo,
			     unsigned int *hi);

struct dmr_status_promote {
	bool		seen;
	unsigned long long scans, moved, ghost, submits, retries, aborts,
			   cooldowns, gated, alloc_fail, heat_sum;
	bool		eff_ghost, eff_heat, gate_open, degraded;
	/* Optional append-only extension (newer kernels). */
	bool		ext_seen;
	unsigned long long queued, resident, gave_up, promote_err,
			   ghost_drops, drained, gated_scan;
	bool		suspended;
	/* Observability-gap extension (append-only tail):
	 * batch enqueue failure + ghost hit-on-promoting/cooldown skips. */
	bool		enq_ext_seen;
	unsigned long long batch_enq_fail, ghost_hit_promoting,
			   ghost_hit_cooldown;
	/* Heat snapshot extension (append-only tail). */
	bool		heat_ext_seen;
	unsigned int	heat_hist[DMR_HEAT_HIST_BUCKETS];
	unsigned int	heat_top_nr;
	struct {
		unsigned int	chunk;
		unsigned int	heat;
	} heat_top[16];
};

/*
 * Pure parser for the "promote" segment, same contract as
 * dmr_status_parse_tier(). Consumes
 * "scans N moved N ghost N submits N retries N aborts N cooldowns N
 *  gated N alloc_fail N heat-sum N eff-ghost on|off eff-heat on|off
 *  eff-gate open|closed degraded yes|no
 *  [queued N resident N gave-up N promote-err N ghost-drops N
 *   drained N gated-scan N suspended yes|no]"
 * from the given tokenizer state (just past the "promote" token). The
 * tail extension is optional (older kernels do not emit it); when
 * absent ext_seen stays false. The next unconsumed token is handed
 * back through *tok so the caller can continue with the next segment.
 */
int dmr_status_parse_promote(char **save, char **tok,
			     struct dmr_status_promote *p);

/*
 * Parsed --status "shadow-obs" debug segment: the unconditional cache
 * hit-rate observation, emitted by every kernel with the shadow
 * observation (always present, like weight-sum).
 */
struct dmr_status_shadow_obs {
	bool		seen;
	unsigned long long reads, writes, discards;
	unsigned long long smr_reads, smr_writes;	/* SMR hit-miss side */
	bool		misses_seen; /* old kernels did not report misses */
};

/*
 * Pure parser for the "shadow-obs" segment, same contract as
 * dmr_status_parse_tier(). Consumes "reads N writes N discards N"
 * from the given tokenizer state (just past the "shadow-obs" token):
 * returns 0 on success, 1 when the tokens run out (segment absent)
 * and -1 on a malformed segment.
 */
int dmr_status_parse_shadow_obs(char **save, char **tok,
				struct dmr_status_shadow_obs *s);

/*
 * Parsed --status "shadow" debug segment (appended after shadow-obs):
 * the held shadow level, the cumulative eviction/invalidation/reap
 * counters, the kernel-computed effective switch state and the
 * optional poisoned count (reset zones quarantined beyond the retry
 * bound - the append-only tail of the segment, absent on older
 * kernels).
 */
struct dmr_status_shadow {
	bool		seen;
	unsigned long long held, evictions, invals, reaped;
	bool		eff;
	bool		has_poisoned;
	unsigned long long poisoned;
};

/*
 * Pure parser for the "shadow" segment (followed only by the
 * optional "bio-path" segment). Consumes
 * "held N evictions N invals N reaped N eff on|off" from the given
 * tokenizer state (just past the "shadow" token): returns 0 on
 * success, 1 when the tokens run out (segment absent) and -1 on a
 * malformed segment. The next unconsumed token is handed back
 * through *tok (the "bio-path" segment or NULL) so the caller can
 * continue.
 */
int dmr_status_parse_shadow(char **save, char **tok,
			    struct dmr_status_shadow *s);

/*
 * Parsed --status "bio-path" debug segment (appended after the
 * shadow segments, the append-only tail of the debug extension):
 * the inline fast-path accounting. fast = BIOs completed inline,
 * slow = BIOs the worker processed without an inline attempt,
 * defer/defer_write = read/write inline attempts handed to the
 * worker (the defer/fast ratio is the preflight miss rate),
 * inline_us = cumulative inline processing time.
 */
struct dmr_status_biopath {
	bool		seen;
	unsigned long long fast, slow, defer, defer_write, inline_us;
};

/*
 * Pure parser for the "bio-path" segment, same contract as
 * dmr_status_parse_tier(). Consumes
 * "fast N slow N defer N defer-write N inline_us N" from the given
 * tokenizer state (just past the "bio-path" token): returns 0 on
 * success, 1 when the tokens run out (segment absent) and -1 on a
 * malformed segment. The next unconsumed token is handed back
 * through *tok so the caller can continue.
 */
int dmr_status_parse_biopath(char **save, char **tok,
			     struct dmr_status_biopath *b);

/*
 * Parsed --status "cw-work" debug segment (appended after "bio-path",
 * the append-only tail of the debug extension): the chunk-work
 * lifecycle accounting. create = a new chunk work published, reuse =
 * a bio found an existing chunk work, collide = a fresh chunk work
 * lost the xa_cmpxchg race and was freed unpublished, destroy = a
 * chunk work torn down (refcount to zero). create vs reuse is the
 * per-bio churn signal.
 */
struct dmr_status_cwwork {
	bool		seen;
	unsigned long long create, reuse, collide, destroy;
};

/*
 * Pure parser for the "cw-work" segment, same contract as
 * dmr_status_parse_biopath(). Consumes
 * "create N reuse N collide N destroy N" from the given tokenizer
 * state (just past the "cw-work" token): returns 0 on success, 1 when
 * the tokens run out (segment absent) and -1 on a malformed segment.
 * The next unconsumed token is handed back through *tok.
 */
int dmr_status_parse_cwwork(char **save, char **tok,
			    struct dmr_status_cwwork *c);

/*
 * Parsed --status "pathb" debug segment (appended after "cw-work",
 * the append-only tail of the debug extension): the per-chunk
 * reader/writer high-water marks. readers_peak = peak concurrent
 * inline readers on any one chunk, writers_peak = peak pending
 * writers. readers_peak == 0 means read sharing never took effect;
 * writers_peak > 1 means writer contention.
 */
struct dmr_status_pathb {
	bool		seen;
	unsigned long long readers_peak, writers_peak;
};

/*
 * Pure parser for the "pathb" segment, same contract as
 * dmr_status_parse_cwwork(). Consumes
 * "readers-hi N writers-hi N" from the given tokenizer state (just
 * past the "pathb" token): returns 0 on success, 1 when the tokens run
 * out (segment absent) and -1 on a malformed segment. The next
 * unconsumed token is handed back through *tok.
 */
int dmr_status_parse_pathb(char **save, char **tok,
			   struct dmr_status_pathb *p);

/*
 * Parsed --status "migrate" debug segment (appended after "pathb",
 * the append-only tail of the debug extension): the unified migration
 * view over the fast reclaim + slow promote/swap time scales.
 */
struct dmr_status_migrate {
	bool		seen;
	unsigned long long promoted, swapped, cooldown_skip, no_candidate;
	unsigned long long vetoed;
	unsigned long long swap_attempts, swap_enq_fail;	/* swap 可观测 */
	unsigned long long swap_enq_fail_cache, swap_enq_fail_reclaim;
	unsigned long long swap_enq_fail_queued, swap_enq_fail_full;
	unsigned long long swap_enq_fail_other;
	unsigned long long ssd_read_sectors, ssd_write_sectors; /* SSD I/O */
	bool		emergency;
};

/*
 * Per-target parameter snapshot parsed from the "param" status segment:
 * the 18 effective behaviour/tuning values the
 * target actually uses. The three global debug hooks are NOT part of
 * this segment (they keep reading sysfs).
 */
struct dmr_status_params {
	bool		seen;
	unsigned int	tier_enable;
	unsigned int	tier_promote_ghost;
	unsigned int	tier_promote_heat;
	unsigned int	tier_shadow;
	unsigned int	tier_shadow_pressure;
	unsigned int	tier_promote_free_hwm;
	unsigned int	tier_promote_heat_min;
	unsigned int	migrate_batch;
	unsigned int	tier_heat_age_period;
	unsigned int	reclaim_cache_free_hwm;
	unsigned int	reclaim_heartbeat;
	unsigned int	migrate_emergency_free_hwm;
	unsigned int	discard_batch_count;
	unsigned int	ckpt_disable;
	unsigned int	ckpt_interval_ms;
	unsigned int	lru_throttle_hz;
	unsigned int	flush_period;	/* seconds */
	unsigned int	copy_throttle;	/* percent */
	unsigned int	swap_heat_margin;
};

/*
 * Pure parser for the "param" segment, same contract as
 * dmr_status_parse_migrate(): consumes
 * "tier_enable N tier_promote_ghost N... lru_throttle_hz N" from the
 * given tokenizer state (just past the "param" token). Returns 0 on
 * success, 1 when the tokens run out (segment absent) and -1 on a
 * malformed segment. The next unconsumed token is handed back through
 * *tok.
 */
int dmr_status_parse_params(char **save, char **tok,
			    struct dmr_status_params *p);

/*
 * Live QoS snapshot: one entry per copy engine, mirroring
 * the kernel's struct rtier_qos_entry.
 */
struct dmr_status_qos_entry {
	unsigned int	qos_class;
	unsigned int	throttle;
	unsigned int	num_io_jobs;
};

struct dmr_status_qos {
	bool			seen;
	struct dmr_status_qos_entry reclaim[2];
	struct dmr_status_qos_entry promote;
};

/*
 * Geometry self-attestation segment: the zone size the kernel actually
 * uses and where it came from. This is the only window onto the effective
 * geometry, because the super block position is derived from the zone size
 * (a wrong ctr parameter surfaces as an unrelated read failure, which is
 * indistinguishable from a blank or foreign device).
 */
struct dmr_status_geometry {
	bool			seen;
	unsigned int		zone_nr_blocks;
	unsigned int		zone_mb;
	char			src[16];		/* zoned-hw|sb|ctr-param|default */
	char			secondary[16];		/* zoned|regular */
};

/*
 * Pure parser for the "qos" segment, same contract as
 * dmr_status_parse_params(): consumes
 * "reclaim0 class N throttle N jobs N reclaim1 class N throttle N jobs N
 *  promote class N throttle N jobs N" from the given tokenizer state
 * (just past the "qos" token). Returns 0 on success, 1 when the tokens
 * run out (segment absent) and -1 on a malformed segment. The next
 * unconsumed token is handed back through *tok.
 */
int dmr_status_parse_qos(char **save, char **tok,
			 struct dmr_status_qos *q);

/*
 * Pure parser for the "geometry" segment (appended after "qos" at the very
 * tail of the status string), same contract as dmr_status_parse_qos():
 * consumes "zone-blocks N zone-mb N src <name> secondary <name>". Returns 0
 * on success, 1 when the tokens run out (segment absent, i.e. an older
 * kernel) and -1 on a malformed segment.
 */
int dmr_status_parse_geometry(char **save, char **tok,
			      struct dmr_status_geometry *g);

/*
 * Pure parser for the "migrate" segment, same contract as
 * dmr_status_parse_pathb(). Consumes
 * "promoted N swapped N cooldown-skip N no-candidate N emergency <yes|no>"
 * from the given tokenizer state (just past the "migrate" token):
 * returns 0 on success, 1 when the tokens run out (segment absent) and
 * -1 on a malformed segment. The next unconsumed token is handed back
 * through *tok.
 */
int dmr_status_parse_migrate(char **save, char **tok,
			     struct dmr_status_migrate *m);

#endif /* __DMR_INTERNAL_H__ */
