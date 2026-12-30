// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 *
 * Tiering promotion engine (SMR -> SSD): the heat map (per-chunk
 * read/write heat with periodic aging, batch-promoting the hottest
 * SMR-resident chunks) and the ghost table (metadata-only entries of
 * recently demoted chunks, promoting a chunk right after its first
 * read). The promotion work is a single-flight ordered worker with an
 * embedded request queue: the ghost table itself is the ghost-path
 * queue (a promoting entry is a queued request) and the heat_cands
 * array is the batch-path queue, so submitting a request never
 * allocates memory.
 *
 * Locking: the single new lock promote->lock covers the ghost table,
 * the heat_cands array and every counter. Lock order is
 * map_lock -> promote->lock (nested only in paths already holding
 * map_lock: the bio-path shadow write invalidation, the demotion push,
 * and the dispatch under map_lock); the worker and the scan take
 * promote->lock alone and never hold it across a kcopyd copy, a
 * flush_lock, an allocation or a wait. The heat array itself is
 * lock-free (READ_ONCE /
 * WRITE_ONCE, benign races: a concurrent increment may be lost) -
 * never add a heat_lock: holding a spinlock across the whole array
 * would stall every bio that holds map_lock and needs this lock.
 */
#include "dm-rtier-internal.h"
#ifdef CONFIG_RTIER_TRACE
#include "dm-rtier-trace-state.h"
#endif
#include "dm-rtier-trace.h"

#include <linux/module.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>

#define	DM_MSG_PREFIX		"rtier promote"

/*
 * Tiering promotion switches and tuning (all 0644 so tests can drive
 * them at runtime with set_module_param). tier_enable is the master
 * switch: 0 disables every new path (the legacy behaviour, byte for
 * byte); the two mechanism switches are a second-level AND. Default 1:
 * promotion (ghost + heat) and shadow are enabled out of the box, and
 * setting 0 is the opt-out back to legacy behaviour.
 */
static unsigned int tier_enable = 1;
module_param(tier_enable, uint, 0644);
MODULE_PARM_DESC(tier_enable,
		 "Enable SMR -> SSD promotion (0 = all promotion paths disabled)");

unsigned int rtier_tier_enable(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_enable);
}

void rtier_tier_enable_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_enable, v);
}


static unsigned int tier_promote_ghost = 1;
module_param(tier_promote_ghost, uint, 0644);
MODULE_PARM_DESC(tier_promote_ghost,
		 "Enable ghost immediate promotion (needs tier_enable=1)");

unsigned int rtier_tier_promote_ghost(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_promote_ghost);
}

void rtier_tier_promote_ghost_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_promote_ghost, v);
}


static unsigned int tier_promote_heat = 1;
module_param(tier_promote_heat, uint, 0644);
MODULE_PARM_DESC(tier_promote_heat,
		 "Enable heat-map batch promotion (needs tier_enable=1)");

unsigned int rtier_tier_promote_heat(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_promote_heat);
}

void rtier_tier_promote_heat_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_promote_heat, v);
}


static unsigned int tier_heat_age_period = 400;
module_param(tier_heat_age_period, uint, 0644);
MODULE_PARM_DESC(tier_heat_age_period,
		 "Heat aging / promotion scan period in seconds (clamped to 1..86400)");

unsigned int rtier_tier_heat_age_period(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_heat_age_period);
}

void rtier_tier_heat_age_period_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_heat_age_period,
		   rtier_tier_age_period_norm(v));
}


/* Unified migration batch: the per-scan enqueue cap
 * shared by the fast reclaim and the slow promote/swap time scales.
 * Replaces tier_promote_batch. Clamped to 1..16. */
static unsigned int migrate_batch = 8;
module_param(migrate_batch, uint, 0644);
MODULE_PARM_DESC(migrate_batch,
		 "Maximum migrations enqueued per scan (clamped to 1..16)");

unsigned int rtier_migrate_batch(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.migrate_batch);
}

void rtier_migrate_batch_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.migrate_batch, rtier_tier_batch_norm(v));
}

/*
 * Swap heat margin: the in-band swap only runs when the hottest SMR
 * candidate is hotter than the SSD victim by MORE than this margin
 * (hot - victim > margin). 0 (default) reproduces the plain
 * "hot > victim" veto; RTIER_HEAT_MAX effectively disables the swap.
 * Clamped to [0, RTIER_HEAT_MAX] (heat is u16).
 */
static unsigned int swap_heat_margin = 0;
module_param(swap_heat_margin, uint, 0644);
MODULE_PARM_DESC(swap_heat_margin,
		 "Swap minimum heat difference over the victim (0..65535, 0 = hot > victim only)");

unsigned int rtier_swap_heat_margin(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.swap_heat_margin);
}

void rtier_swap_heat_margin_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.swap_heat_margin,
		   rtier_migrate_swap_margin_norm(v));
}


/*
 * Debug-only cooldown override (seconds; 0 = 2x the scan period). Lets
 * the cooldown test drive a short scan period (fast scans) with a long
 * cooldown window, so the "just-demoted chunk is skipped" scenario is
 * deterministically constructible (the reclaim demotion needs an 11 s
 * idle settle that exceeds the default 2x-period window). Test-only;
 * production must leave it at 0. Use set_module_param and restore 0.
 */
static unsigned int migrate_debug_cooldown_secs = 0;
module_param(migrate_debug_cooldown_secs, uint, 0644);
MODULE_PARM_DESC(migrate_debug_cooldown_secs,
		 "Debug only: override the migration cooldown window in seconds (0 = 2x scan period)");

/*
 * Debug-only ghost cooldown override (seconds; 0 = the compile-time
 * RTIER_GHOST_COOLDOWN_SECS). The ghost cooldown is the anti-duplicate
 * window set on a ghost entry whenever a promotion attempt is abandoned
 * (gate reject, active/-EINTR retry exhaustion, copy error, ...): reads
 * inside the window do not resubmit. Tests pin it to 1 s so the
 * "post-cooldown re-trigger" scenario does not wait the full 10 s.
 * Test-only; production must leave it at 0. Use set_module_param and
 * restore 0.
 */
static unsigned int migrate_debug_ghost_cooldown_secs = 0;
module_param(migrate_debug_ghost_cooldown_secs, uint, 0644);
MODULE_PARM_DESC(migrate_debug_ghost_cooldown_secs,
		 "Debug only: override the ghost cooldown window in seconds (0 = compile-time default)");

static unsigned int tier_promote_free_hwm = 30;
module_param(tier_promote_free_hwm, uint, 0644);
MODULE_PARM_DESC(tier_promote_free_hwm,
		 "Promote only while the cache free percentage is at or above this mark (>100 clamps to 100)");

/*
 * Promote free mark, exported for the unified direction entry (the
 * reclaim gate reads the same value the promote gate does - TODO:
 * 合并迁移管理器 phase 1).
 */
unsigned int rtier_tier_promote_free_hwm(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_promote_free_hwm);
}

void rtier_tier_promote_free_hwm_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_promote_free_hwm, rtier_promote_hwm_norm(v));
}


/*
 * Unified net migration direction: the single entry both
 * the fast event-driven reclaim and the slow periodic promote / swap
 * time scales consult. Reads the live thresholds and the cache free
 * percentage; the pure arithmetic is in dm-rtier-migrate-dir.h.
 */
enum rtier_migrate_dir rtier_migrate_decide(struct rtier_metadata *zmd)
{
	unsigned int nr_cache = rtier_nr_cache_zones(zmd);

	return rtier_migrate_direction(
		rtier_migrate_free_pct(rtier_nr_unmap_cache_zones(zmd),
				       nr_cache),
		rtier_reclaim_cache_free_hwm(zmd),
		rtier_tier_promote_free_hwm(zmd),
		!rtier_reclaim_cache_free_hwm(zmd));
}

/*
 * Record a chunk migration for the per-chunk cooldown.
 * NULL-safe: a degraded promote ctr leaves the arrays NULL and the
 * reclaim demotion path still runs.
 */
void rtier_migrate_record(struct rtier_metadata *zmd, unsigned int chunk,
			  u8 dir)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	if (!promote->migrate_last)
		return;

	WRITE_ONCE(promote->migrate_last[chunk], jiffies);
	WRITE_ONCE(promote->migrate_dir[chunk], dir);
}

/*
 * Per-chunk reverse-migration cooldown: true while the
 * chunk's last migration is within the cooldown window in the given
 * direction (a chunk migrated OUT within the window must not be
 * promoted back IN, and vice versa). time_before handles the jiffies
 * wraparound.
 */
static bool rtier_migrate_in_cooldown(struct rtier_promote *promote,
				      unsigned int chunk, u8 dir,
				      unsigned long now,
				      unsigned long cooldown)
{
	unsigned long last = READ_ONCE(promote->migrate_last[chunk]);

	if (READ_ONCE(promote->migrate_dir[chunk]) != dir)
		return false;

	return last && time_before(now, last + cooldown);
}

static unsigned int tier_promote_heat_min = 16;
module_param(tier_promote_heat_min, uint, 0644);
MODULE_PARM_DESC(tier_promote_heat_min,
		 "Minimum pre-aging heat for a batch promotion candidate "
		 "(0..65535; larger values disable batch promotion)");

unsigned int rtier_tier_promote_heat_min(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_promote_heat_min);
}

void rtier_tier_promote_heat_min_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_promote_heat_min, v);
}


/*
 * SMR shadow zones. tier_shadow is the second-level shadow switch
 * (needs tier_enable=1 to take effect; turning it off at runtime
 * drains the held shadows asynchronously). tier_shadow_pressure is
 * the unmap-sequential low-water percentage below which the oldest
 * shadows are reaped FIFO to give the write path its SMR space back
 * (0 disables the reaper; >100 clamps to 100). See
 * dm-rtier-tier-shadow.h for the shared arithmetic.
 */
static unsigned int tier_shadow = 1;
module_param(tier_shadow, uint, 0644);
MODULE_PARM_DESC(tier_shadow,
		 "Keep a redundant SMR copy of promoted chunks for zero-writeback eviction (needs tier_enable=1)");

unsigned int rtier_tier_shadow(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_shadow);
}

void rtier_tier_shadow_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_shadow, v);
}


static unsigned int tier_shadow_pressure = 10;
module_param(tier_shadow_pressure, uint, 0644);
MODULE_PARM_DESC(tier_shadow_pressure,
		 "Reap the oldest shadows while the unmap sequential percentage is below this mark (0 disables, >100 clamps to 100)");

unsigned int rtier_tier_shadow_pressure(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.tier_shadow_pressure);
}

void rtier_tier_shadow_pressure_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.tier_shadow_pressure,
		   rtier_shadow_pressure_norm(v));
}


/*
 * Promotion gate at the use points. Returns the cache free percentage
 * when non-NULL. Closed when: the layout has no cache zone (nothing to
 * promote onto), the reclaim gate is off (reclaim_cache_free_hwm == 0:
 * reclaim reclaims everything, promotion would ping-pong with it),
 * the free percentage is below tier_promote_free_hwm, or the
 * hysteresis headroom (free - reclaim_hwm) is zero. All arithmetic
 * comes from the shared headers.
 */
static bool rtier_promote_gate_open(struct rtier_metadata *zmd,
				    unsigned int *free_pct_out)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int hwm, free_pct;
	bool gated;

	if (promote->degraded)
		return false;

	if (!rtier_tier_status(zmd, &hwm, &free_pct, &gated))
		return false;

	if (free_pct_out)
		*free_pct_out = free_pct;

	/*
	 * Unified direction: the gate-off sentinel
	 * (hwm == 0) and "free below the promote mark" are both
	 * "not PROMOTE" here; the headroom check below still guards
	 * the degenerate promote-mark-below-reclaim-floor overlap.
	 */
	if (rtier_migrate_decide(zmd) != RTIER_MIGRATE_PROMOTE)
		return false;

	return rtier_promote_headroom(free_pct, rtier_reclaim_cache_free_hwm(zmd),
				      rtier_nr_cache_zones(zmd)) > 0;
}

/*
 * Effective switch states (kernel side of the two-level AND, after the
 * ctr degrade decision).
 */
static bool rtier_promote_ghost_eff(struct rtier_promote *promote)
{
	struct rtier_metadata *zmd = rtier_migrate_metadata(promote);

	return !promote->degraded &&
		rtier_tier_ghost_eff(rtier_tier_enable(zmd),
				     rtier_tier_promote_ghost(zmd));
}

static bool rtier_promote_heat_eff(struct rtier_promote *promote)
{
	struct rtier_metadata *zmd = rtier_migrate_metadata(promote);

	return !promote->degraded &&
		rtier_tier_heat_eff(rtier_tier_enable(zmd),
				    rtier_tier_promote_heat(zmd));
}

/*
 * Read the current chunk mapping without activating the zone. Must be
 * called with the map lock held.
 */
static struct dm_zone *rtier_promote_chunk_dzone(struct rtier_metadata *zmd,
						 unsigned int chunk)
{
	struct rtier_mblock *dmap_mblk =
		zmd->map_mblk[chunk >> RTIER_MAP_ENTRIES_SHIFT];
	struct rtier_map *dmap = dmap_mblk->data;
	unsigned int dzone_id;

	dzone_id = le32_to_cpu(dmap[chunk & RTIER_MAP_ENTRIES_MASK].dzone_id);
	if (dzone_id == RTIER_MAP_UNMAPPED)
		return NULL;

	return rtier_get(zmd, dzone_id);
}

/*
 * Scan-candidate SMR-residency check (the swap/batch promote candidate
 * side). The heat candidate pool mixes SMR- and cache-resident chunks
 * (both heat, but a cache-resident chunk is already on
 * the right layer - its heat only serves the victim/veto side, never
 * as something to promote from the SMR). The swap branch picks exactly
 * one hottest candidate, so an unfiltered cache-resident hot chunk
 * would starve the SMR candidates: every swap enqueue then hits
 * RTIER_SWAP_ENQ_CACHE and the valuable SMR candidates never get
 * picked. This is a lockless best-effort read of the map (the map
 * mblocks are resident, only their contents change under map_lock; the
 * READ_ONCE of the __le32 cannot tear): the authoritative
 * re-verification happens under map_lock in
 * rtier_promote_enqueue_cand(), so a stale answer can only reject a
 * candidate, never enqueue the wrong chunk.
 */
static bool rtier_promote_cand_is_smr(struct rtier_metadata *zmd,
				      unsigned int chunk)
{
	struct rtier_mblock *dmap_mblk =
		zmd->map_mblk[chunk >> RTIER_MAP_ENTRIES_SHIFT];
	struct rtier_map *dmap = dmap_mblk->data;
	struct dm_zone *dzone;
	unsigned int dzone_id;

	dzone_id = le32_to_cpu(
		READ_ONCE(dmap[chunk & RTIER_MAP_ENTRIES_MASK].dzone_id));
	if (dzone_id == RTIER_MAP_UNMAPPED)
		return false;
	dzone = rtier_get(zmd, dzone_id);
	if (!dzone || dzone->chunk != chunk)
		return false;

	return !rtier_is_cache(dzone);
}

/*
 * Give up a request: restore the queue element to its non-queued
 * defined state (a ghost entry stays in the table, non-promoting, so
 * a later read can re-trigger it; a candidate slot is freed) and free
 * its resident target zone if any - the target is a real allocation,
 * leaking it would shrink the cache for good. promote->lock is never
 * held across the free (rtier_free_zone() needs map_lock).
 *
 * Every abandoned ghost attempt enters the ghost cooldown: a closed
 * gate, a held reclaim lock, a persistent copy error and the other
 * give-up exits all leave the entry immediately re-triggerable from
 * every read otherwise. The read path's ghost-hit-cooldown skip plus
 * the atomic cooldown_ts/clear-promoting update (promote->lock) keep
 * a hot chunk from turning each read into a fresh request_id storm.
 * The cooldown window is set in the same critical section as the
 * entry reset; an unlocked write after rtier_ghost_entry_init() would
 * leave a "recovered but no cooldown" window that the next read can
 * hit.
 */
#ifdef CONFIG_RTIER_TRACE
static u8 rtier_promote_req_origin(const struct rtier_promote_req *req,
				   bool is_ghost);
#endif

static unsigned long rtier_promote_ghost_cooldown_until(unsigned long now)
{
	unsigned int secs = migrate_debug_ghost_cooldown_secs ?
		migrate_debug_ghost_cooldown_secs : RTIER_GHOST_COOLDOWN_SECS;

	return now + (unsigned long)secs * HZ;
}

static void rtier_promote_free_target_id(struct rtier_metadata *zmd,
					 unsigned int target_id)
{
	struct dm_zone *zone;

	if (target_id == RTIER_PROMOTE_UNMAPPED)
		return;

	rtier_lock_map(zmd);
	zone = rtier_get(zmd, target_id);
	if (zone)
		rtier_free_zone(zmd, zone);
	rtier_unlock_map(zmd);
}

static void rtier_promote_give_up(struct rtier_metadata *zmd,
				  struct rtier_promote_req *req, bool is_ghost,
				  bool refresh_ts, u8 reason, bool cooldown)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned long now = jiffies;
	unsigned int target_id;

	(void)reason;
#ifdef CONFIG_RTIER_TRACE
	rtier_trace_promote_bound(zmd, req->request_id,
					  req->trace_session_id, req->trace_generation,
					  req->chunk,
			    RTIER_PROMOTE_UNMAPPED, req->target, 0,
			    READ_ONCE(promote->heat[req->chunk]), 0,
			    req->retry_active + req->retry_eintr,
			    DMRT_PA_GIVE_UP,
			    rtier_promote_req_origin(req, is_ghost),
			    reason, 0);
#endif
	spin_lock(&promote->lock);
	target_id = req->target;
	if (is_ghost) {
		struct rtier_ghost_entry *e = (struct rtier_ghost_entry *)req;

		rtier_ghost_entry_init(e, e->req.chunk,
				       refresh_ts ? now : e->ts);
		if (cooldown) {
			e->cooldown_ts =
				rtier_promote_ghost_cooldown_until(now);
			promote->cooldowns++;
		}
	} else {
		req->chunk = RTIER_PROMOTE_UNMAPPED;
		req->retry_active = 0;
		req->retry_eintr = 0;
		req->copy_block = 0;
		req->next_ts = 0;
		req->target = RTIER_PROMOTE_UNMAPPED;
		req->copy_wp = 0;
		req->copy_weight = 0;
	}
	spin_unlock(&promote->lock);

	rtier_promote_free_target_id(zmd, target_id);
}

/*
 * Remove a completed request: the goal is reached (count_moved) or
 * already achieved by someone else (the chunk left the SMR). Ghost
 * entries are tombstoned (lazy deletion, by pointer - the exact slot
 * the linear pick returned, never re-probed); candidate slots are
 * freed.
 */
static void rtier_promote_finish(struct rtier_metadata *zmd,
				 struct rtier_promote_req *req, bool is_ghost,
				 bool count_moved)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	spin_lock(&promote->lock);
	if (is_ghost) {
		struct rtier_ghost_entry *e = (struct rtier_ghost_entry *)req;

		/*
		 * Clear by pointer, not by chunk probe: req is the exact
		 * slot rtier_ghost_next_due picked (linear scan), and the
		 * open-addressing probe can miss an entry whose window
		 * earlier slot was tombstoned. The slot is tombstoned
		 * (never emptied) so any later entry in the same window
		 * keeps its probe chain intact.
		 */
		e->req.chunk = RTIER_PROMOTE_TOMBSTONE;
		e->flags = 0;
	} else {
		req->chunk = RTIER_PROMOTE_UNMAPPED;
	}
	/*
	 * The target zone is no longer owned by this request: on the
	 * success path it became the live mapping (rtier_map_zone), on
	 * the goal-achieved path it was already released. Clearing it
	 * here keeps a residual entry from ever re-freeing a mapped
	 * zone.
	 */
	req->target = RTIER_PROMOTE_UNMAPPED;
	if (count_moved)
		promote->moved++;
	spin_unlock(&promote->lock);
}

/*
 * Process exactly one request (the single-flight protocol; the ordered
 * workqueue guarantees no concurrent run). Returns true when one
 * request was handled.
 */
static bool rtier_promote_process_one(struct rtier_metadata *zmd,
				      unsigned long now);
static void rtier_promote_do_request(struct rtier_metadata *zmd,
				     struct rtier_promote_req *req,
				     bool is_ghost, unsigned long now);

/*
 * Round-end self re-arm: while the queue is non-empty the timer must
 * be armed to the earliest deadline - the backoff path only updates
 * next_ts (single arming authority) and its HZ/10 timer can be
 * overwritten by a concurrent 0-delay submit, without this rule a
 * backoff request would stay promoting forever and hold its resident
 * target zone. The min() scan and the arming sit in one promote->lock
 * critical section; a submit racing in between can only stretch the
 * delay by one backoff period (HZ/10), never lose the request. The
 * arm-delay arithmetic (including the stale-due collapse to 0) lives
 * in the shared header.
 */
static void rtier_promote_rearm(struct rtier_metadata *zmd, unsigned long now)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned long min_ts = 0;
	bool any;

	spin_lock(&promote->lock);
	if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags)) {
		spin_unlock(&promote->lock);
		return;
	}
	any = rtier_promote_queue_min_next_ts(promote->heat_cands,
					     RTIER_TIER_PROMOTE_QUEUE_MAX,
					     promote->ghost, &min_ts);
	if (!any) {
		spin_unlock(&promote->lock);
		return;
	}
	mod_delayed_work(promote->wq, &promote->work,
			 rtier_promote_rearm_delay(min_ts, now));
	spin_unlock(&promote->lock);
}

/*
 * Suspend-gated requeue for the scan and shadow-reset self re-arm points.
 * Every self re-arm must honour the suspend flag (matching the round-end
 * rtier_promote_rearm() gate): otherwise a self re-arm racing
 * rtier_promote_suspend()'s cancel + flush would restart a quiesced
 * engine. The gate is a benign-race test_bit like the entry checks.
 */
static void rtier_promote_requeue(struct rtier_metadata *zmd,
				  struct delayed_work *work,
				  unsigned long delay)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	/*
	 * Check and arm under promote->lock, which the suspend/dtr path now
	 * takes to set the bit: the two are then ordered, so the suspender
	 * either sees the armed timer and cancels it, or blocks the arm. A
	 * bare test_bit could pass just before the suspend's cancel and arm
	 * the timer after it, leaving a delayed work alive past
	 * flush_workqueue() (which does not wait for timer entries) and into
	 * destroy_workqueue().
	 */
	spin_lock(&promote->lock);
	if (!test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags))
		mod_delayed_work(promote->wq, work, delay);
	spin_unlock(&promote->lock);
}

/*
 * Drain the request queue when the master switch is turned off at
 * runtime: tier_enable is a triage switch ("stop promoting now"), the
 * queued requests neither complete nor abandon - every resident target
 * zone must go back to the cache or its capacity would shrink until
 * dtr. Shape: take one target id under promote->lock, free it under
 * map_lock, repeat (no big id arrays on the stack, no rtier_free_zone
 * under promote->lock); then clear the promoting bits and the
 * candidate slots. The ghost entries themselves stay: reads re-trigger
 * them after re-enabling. Suspend wins over the drain.
 *
 * Trace exception: requests cleared here are intentionally dropped
 * without a per-request GIVE_UP terminal record (the drained counter
 * records the loss); see docs/tracepoint.md 6.2. The promote trace is
 * not allowed to emit under promote->lock, and the drain can span the
 * whole fixed-size queue, so per-request terminal records would need a
 * separate unlocked pass.
 */
static void rtier_promote_drain(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int i, tid;
	struct dm_zone *zone;

	while (1) {
		bool found = false;

		spin_lock(&promote->lock);
		if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags)) {
			spin_unlock(&promote->lock);
			return;
		}
		for (i = 0; i < RTIER_TIER_PROMOTE_QUEUE_MAX; i++) {
			struct rtier_promote_req *req = &promote->heat_cands[i];

			if (req->chunk != RTIER_PROMOTE_UNMAPPED &&
			    req->target != RTIER_PROMOTE_UNMAPPED) {
				tid = req->target;
				req->target = RTIER_PROMOTE_UNMAPPED;
				found = true;
				break;
			}
		}
		if (!found) {
			for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
				struct rtier_ghost_entry *e = &promote->ghost[i];

				/* Chunk sentinel first: the 0xFF
				 * empty table reads as promoting on every slot,
				 * and a tombstone is not a valid entry. */
				if (e->req.chunk == RTIER_PROMOTE_UNMAPPED ||
				    e->req.chunk == RTIER_PROMOTE_TOMBSTONE)
					continue;
				if ((e->flags & RTIER_GHOST_PROMOTING) &&
				    e->req.target != RTIER_PROMOTE_UNMAPPED) {
					tid = e->req.target;
					e->req.target = RTIER_PROMOTE_UNMAPPED;
					found = true;
					break;
				}
			}
		}
		spin_unlock(&promote->lock);
		if (!found)
			break;
		rtier_lock_map(zmd);
		zone = rtier_get(zmd, tid);
		if (zone)
			rtier_free_zone(zmd, zone);
		rtier_unlock_map(zmd);
	}

	spin_lock(&promote->lock);
	for (i = 0; i < RTIER_TIER_PROMOTE_QUEUE_MAX; i++)
		if (promote->heat_cands[i].chunk != RTIER_PROMOTE_UNMAPPED) {
			promote->heat_cands[i].chunk = RTIER_PROMOTE_UNMAPPED;
			/* One dropped request per occupied slot: the
			 * drain action is counted so a runtime switch-off
			 * leaves a trace (it frees resident targets and
			 * loses requests - silent otherwise). */
			promote->drained++;
		}
	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
		struct rtier_ghost_entry *e = &promote->ghost[i];

		/* The empty-slot sentinel check MUST come first: the
		 * 0xFF-initialized empty table reads as "promoting" on
		 * every slot. */
		if (e->req.chunk == RTIER_PROMOTE_UNMAPPED)
			continue;
		if (!(e->flags & RTIER_GHOST_PROMOTING))
			continue;
		e->flags = 0;
		e->req.retry_active = 0;
		e->req.retry_eintr = 0;
		e->req.copy_block = 0;
		e->req.next_ts = 0;
		e->req.target = RTIER_PROMOTE_UNMAPPED;
		e->req.copy_wp = 0;
		e->req.copy_weight = 0;
		promote->drained++;
	}
	spin_unlock(&promote->lock);
}

static bool rtier_shadow_eff_local(struct rtier_metadata *zmd);

/* Shadow section forward declarations (the workers above call these). */
static void rtier_shadow_drain(struct rtier_metadata *zmd);
static void rtier_shadow_set_disk(struct rtier_metadata *zmd,
				  unsigned int chunk, unsigned int zone_id);
static int rtier_shadow_removal_invalidate(struct rtier_metadata *zmd,
					   struct dm_zone *szone,
					   struct rtier_bitmap_pins *pins);
static void rtier_shadow_reset_kick(struct rtier_metadata *zmd);

/*
 * Promotion worker: one request per round, picked by a uniform due
 * check (heat_cands first, then the ghost table; only next_ts <= now,
 * so a backing-off queue head never starves a due request behind it).
 * With no due request the round only re-arms to the earliest
 * deadline.
 */
static void rtier_promote_work(struct work_struct *work)
{
	struct rtier_promote *promote =
		container_of(work, struct rtier_promote, work.work);
	struct rtier_metadata *zmd =
		rtier_migrate_metadata(promote);
	unsigned long now = jiffies;

	/*
	 * dying/degraded/suspend are lifecycle boundaries: queued
	 * requests get no per-request terminal record here (see
	 * docs/tracepoint.md 6.2 for the scoped promote trace contract).
	 */
	if (rtier_dev_is_dying(zmd))
		return;
	if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags))
		return;
	if (promote->degraded)
		return;
	if (!rtier_tier_enable(zmd)) {
		/*
		 * Abandon path: drain the request queue and the held
		 * shadows (the shadow drain is the switch-off drain
		 * §3.2: entry clear + synchronous bitmap invalidation,
		 * asynchronous reset) and rest. Ghost entries stay:
		 * reads re-trigger them after re-enabling.
		 */
		rtier_promote_drain(zmd);
		rtier_shadow_drain(zmd);
		return;
	}
	if (!rtier_shadow_eff_local(zmd))
		rtier_shadow_drain(zmd);

	rtier_promote_process_one(zmd, now);
	rtier_promote_rearm(zmd, now);
}

/*
 * Heat aging scan: one lock-free pass over the heat array (halving,
 * accumulating the sum snapshot, collecting the top-K candidates when
 * the heat mechanism is on), candidate verification (map_lock per
 * candidate, held for O(candidate) mapping lookups only), ghost entry
 * expiry and re-arm at the normalized period. The master-switch-off
 * entry short-circuits everything (no aging, no sweep, no collection,
 * no scans++) and only keeps the heartbeat re-arm, so the scan resumes
 * within one period of the switch being turned back on.
 */

/*
 * Side-effect-free peek of the heat of the cache zone the reclaim would
 * evict next. Mirrors rtier_get_rnd_zone_for_reclaim()'s
 * priority - the first non-buffer data zone in LRU order, else the first
 * buffer's dzone - but MUST NOT call rtier_lock_zone_reclaim() (it has
 * the side effect of setting the reclaim bit). The approximation (no
 * lockability check, and the real evict runs later in the reclaim worker
 * under a rotated LRU) biases the veto toward under-veto; a benign
 * heuristic, not a correctness gate.
 *
 * Takes and releases map_lock by itself; the caller must not hold it and
 * must not nest promote->lock with it (map_lock -> promote->lock only).
 */
static unsigned int rtier_promote_peek_victim_heat(struct rtier_metadata *zmd,
						   struct rtier_promote *promote)
{
	struct dm_zone *zone, *cold_z = NULL;
	struct dm_zone *victim = NULL;
	unsigned int heat = 0;

	rtier_lock_map(zmd);
	list_for_each_entry(zone, &zmd->map_cache_list, link) {
		if (rtier_is_buf(zone)) {
			if (!cold_z)
				cold_z = zone->bzone;
		} else {
			victim = zone;
			break;
		}
	}
	if (!victim)
		victim = cold_z;

	if (victim && victim->chunk != RTIER_MAP_UNMAPPED)
		heat = READ_ONCE(promote->heat[victim->chunk]);
	rtier_unlock_map(zmd);

	return heat;
}

/*
 * Enqueue one candidate chunk into the promote queue. Called without any
 * lock held; takes map_lock + promote->lock internally (the same
 * verification as the scan's per-candidate body). Returns true when the
 * chunk was enqueued (a fresh SMR-resident, weight-carrying, not-under-
 * reclaim chunk that is neither promoting nor already queued).
 *
 * fail, when non-NULL, receives why the enqueue was refused (the swap
 * branch's enqueue failure was previously
 * silent). It is set to RTIER_SWAP_ENQ_OK on success.
 */
enum rtier_swap_enq_fail {
	RTIER_SWAP_ENQ_OK = 0,
	RTIER_SWAP_ENQ_CACHE,	/* chunk is cache-resident (layer aligned) */
	RTIER_SWAP_ENQ_RECLAIM,	/* SMR zone is being reclaimed */
	RTIER_SWAP_ENQ_QUEUED,	/* ghost promoting or already in heat_cands */
	RTIER_SWAP_ENQ_FULL,	/* heat_cands queue full */
	RTIER_SWAP_ENQ_OTHER,	/* unmapped / re-mapped / empty SMR zone */
};

/* Last in-band swap decision outcome (debugfs "swap" node). */
enum rtier_swap_outcome {
	RTIER_SWAP_OUT_NONE = 0,	/* no decision yet */
	RTIER_SWAP_OUT_SWAPPED,		/* swapped (enqueued + forced evict) */
	RTIER_SWAP_OUT_VETOED,		/* candidate not strictly hotter */
	RTIER_SWAP_OUT_ENQ_FAIL,	/* swap_worth passed, enqueue failed */
	RTIER_SWAP_OUT_NO_CAND,		/* no non-cooldown candidate */
};

#ifdef CONFIG_RTIER_TRACE
static u8 rtier_swap_enq_reason(unsigned int fail)
{
	switch (fail) {
	case RTIER_SWAP_ENQ_CACHE:
		return DMRT_REASON_CACHE;
	case RTIER_SWAP_ENQ_RECLAIM:
		return DMRT_REASON_RECLAIM;
	case RTIER_SWAP_ENQ_QUEUED:
		return DMRT_REASON_QUEUED;
	case RTIER_SWAP_ENQ_FULL:
		return DMRT_REASON_FULL;
	default:
		return DMRT_REASON_OTHER;
	}
}
#endif

#ifdef CONFIG_RTIER_TRACE
static u8 rtier_promote_req_origin(const struct rtier_promote_req *req,
				    bool is_ghost)
{
	if (is_ghost)
		return DMRT_ORIGIN_GHOST;
	return req->force ? DMRT_ORIGIN_SWAP : DMRT_ORIGIN_HEAT;
}
#endif

static bool rtier_promote_enqueue_cand(struct rtier_metadata *zmd,
				       struct rtier_promote *promote,
				       unsigned int chunk, bool force,
				       unsigned int *fail,
				       u64 trace_session_id,
				       u64 trace_generation)
{
	struct dm_zone *dzone;
	unsigned int s;
	bool ok = false;
#ifdef CONFIG_RTIER_TRACE
	u64 req_id = 0;
#endif

	if (fail)
		*fail = RTIER_SWAP_ENQ_OTHER;

	rtier_lock_map(zmd);
	dzone = rtier_promote_chunk_dzone(zmd, chunk);
	if (!dzone || dzone->chunk != chunk) {
		/* unmapped / re-mapped: OTHER */
	} else if (rtier_is_cache(dzone)) {
		if (fail)
			*fail = RTIER_SWAP_ENQ_CACHE;
	} else if (!rtier_weight(dzone)) {
		/* empty SMR zone: OTHER */
	} else if (rtier_in_reclaim(dzone)) {
		if (fail)
			*fail = RTIER_SWAP_ENQ_RECLAIM;
	} else {
		spin_lock(&promote->lock);
		s = rtier_ghost_lookup(promote->ghost, chunk);
		if ((s == RTIER_GHOST_TABLE_SIZE ||
		     !(promote->ghost[s].flags & RTIER_GHOST_PROMOTING)) &&
		    rtier_heat_cand_find(promote->heat_cands,
					 RTIER_TIER_PROMOTE_QUEUE_MAX,
					 chunk) ==
		    RTIER_TIER_PROMOTE_QUEUE_MAX) {
			s = rtier_heat_cand_add(promote->heat_cands,
						RTIER_TIER_PROMOTE_QUEUE_MAX,
						chunk);
			if (s != RTIER_TIER_PROMOTE_QUEUE_MAX) {
				promote->heat_cands[s].force = force ? 1 : 0;
#ifdef CONFIG_RTIER_TRACE
				promote->heat_cands[s].request_id =
					rtier_trace_new_request(zmd);
				req_id = promote->heat_cands[s].request_id;
				promote->heat_cands[s].trace_session_id =
					trace_session_id;
				promote->heat_cands[s].trace_generation =
					trace_generation;
#endif
				ok = true;
				if (fail)
					*fail = RTIER_SWAP_ENQ_OK;
			} else if (fail) {
				*fail = RTIER_SWAP_ENQ_FULL;
			}
		} else if (fail) {
			*fail = RTIER_SWAP_ENQ_QUEUED;
		}
		spin_unlock(&promote->lock);
	}
	rtier_unlock_map(zmd);
#ifdef CONFIG_RTIER_TRACE
	{
		unsigned int f = fail ? *fail : RTIER_SWAP_ENQ_OTHER;
		u8 origin = force ? DMRT_ORIGIN_SWAP : DMRT_ORIGIN_HEAT;

		if (ok)
			rtier_trace_promote_bound(zmd, req_id,
					  trace_session_id, trace_generation,
					  chunk, RTIER_PROMOTE_UNMAPPED,
					  RTIER_PROMOTE_UNMAPPED, 0,
					  READ_ONCE(promote->heat[chunk]), 0,
					  0, DMRT_PA_ENQUEUE, origin,
					  force ? DMRT_REASON_SWAP :
						  DMRT_REASON_HEAT, 0);
		else
			rtier_trace_promote_bound(zmd, 0, trace_session_id,
					  trace_generation, chunk,
					  RTIER_PROMOTE_UNMAPPED,
					  RTIER_PROMOTE_UNMAPPED, 0,
					  READ_ONCE(promote->heat[chunk]), 0, 0,
					  DMRT_PA_ENQUEUE_FAIL, origin,
					  rtier_swap_enq_reason(f), 0);
	}
#endif
	return ok;
}

#ifdef CONFIG_RTIER_TRACE
/*
 * Scan-side decision events are bound to the session sampled when the scan
 * started. A stop/off during the scan drops the decision instead of
 * attributing it to whatever session is current at emit time.
 */
static void rtier_promote_scan_trace(struct rtier_metadata *zmd,
				     u64 session_id, u64 generation,
				     unsigned int chunk,
				     unsigned int src_zone,
				     unsigned int dst_zone,
				     u64 bytes, unsigned int heat,
				     s32 score, u16 retry,
				     u8 action, u8 origin, u8 reason,
				     s32 status)
{
	rtier_trace_promote_bound(zmd, 0, session_id, generation,
				  chunk, src_zone, dst_zone, bytes, heat,
				  score, retry, action, origin, reason,
				  status);
}
#endif

static void rtier_promote_scan(struct work_struct *work)
{
	struct rtier_promote *promote =
		container_of(work, struct rtier_promote, scan_work.work);
	struct rtier_metadata *zmd =
		rtier_migrate_metadata(promote);
	unsigned long period =
		(unsigned long)rtier_tier_age_period_norm(rtier_tier_heat_age_period(zmd)) * HZ;
	unsigned long cooldown = migrate_debug_cooldown_secs ?
		(unsigned long)migrate_debug_cooldown_secs * HZ :
		2 * period; /* 2x period (debug override) */
	unsigned long now = jiffies;
	unsigned long ttl;
	unsigned long long sum = 0;
	struct rtier_heat_topk cands[RTIER_TIER_SCAN_MAXCAND];
	unsigned int hist[RTIER_HEAT_HIST_BUCKETS];
	struct rtier_heat_topk top[RTIER_HEAT_TOP_MAX];
	unsigned int nr_cands = 0, nr_top = 0;
	unsigned int nr_chunks, i;
	u64 trace_sid = 0, trace_gen = 0;
#ifdef CONFIG_RTIER_TRACE
	unsigned int skip_heat_chunk = RTIER_PROMOTE_UNMAPPED;
	unsigned int skip_heat = 0;
#endif

	if (rtier_dev_is_dying(zmd))
		return;
	if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags))
		return;
	if (promote->degraded)
		return;
	if (!rtier_tier_enable(zmd)) {
		/*
		 * The scan keeps the heartbeat re-arm even with the
		 * master switch off, and it is the guaranteed drain
		 * point for the shadow drain: the worker may not be
		 * scheduled at all after the switch flip (no queued
		 * request), so the switch-off shadow drain runs here
		 * too (idempotent - the worker drains on its next
		 * entry as well).
		 */
		rtier_shadow_drain(zmd);
		rtier_promote_requeue(zmd, &promote->scan_work, period);
		return;
	}
	if (!rtier_shadow_eff_local(zmd))
		rtier_shadow_drain(zmd);

#ifdef CONFIG_RTIER_TRACE
	/* Bind every scan decision to one session snapshot. */
	(void)rtier_trace_session_get(zmd, &trace_sid, &trace_gen);
#endif

	memset(cands, 0xff, sizeof(cands));
	memset(hist, 0, sizeof(hist));
	memset(top, 0xff, sizeof(top));

	nr_chunks = rtier_nr_chunks(zmd);
	for (i = 0; i < nr_chunks; i++) {
		unsigned int heat = READ_ONCE(promote->heat[i]);
		unsigned int pre_heat = heat;

		/*
		 * Heat observability snapshot: histogram of the
		 * PRE-AGE heat + top-K hottest chunks, threshold >0 so the
		 * global cold/hot distribution is observed, not just the
		 * promotion candidates (>= heat_min). The snapshot is taken
		 * BEFORE the aging halving below, so heat-top reports the
		 * saturated RTIER_HEAT_MAX (not the halved value) and
		 * heat-hist uses 64 power-law buckets over 0..65535
		 * (m=0.3); heat-sum is the pre-age access-heat total.
		 * Candidate thresholding uses the pre-age heat below;
		 * the candidate queue/ranking still stores the aged
		 * value, so swap keeps comparing aged heats.
		 */
		sum += heat;
		hist[rtier_heat_hist_bucket(heat)]++;
		if (heat > 0)
			rtier_heat_topk_add(top, RTIER_HEAT_TOP_MAX, i, heat);

		/* Age only while the heat mechanism is on: the array must
		 * survive a switch-off , so ageing during a
		 * disabled period would decay it to ~0 and leave no
		 * candidate when re-enabled. */
		if (rtier_promote_heat_eff(promote))
			heat = rtier_heat_age(heat);
		WRITE_ONCE(promote->heat[i], heat);
		if (rtier_promote_heat_eff(promote) &&
		    rtier_heat_above_min(pre_heat,
					 rtier_tier_promote_heat_min(zmd)) &&
		    rtier_heat_topk_add_full(cands, RTIER_TIER_SCAN_MAXCAND,
					     i, heat, pre_heat))
			nr_cands++;
#ifdef CONFIG_RTIER_TRACE
		if (rtier_promote_heat_eff(promote) && pre_heat > 0 &&
		    !rtier_heat_above_min(pre_heat,
					  rtier_tier_promote_heat_min(zmd)) &&
		    (skip_heat_chunk == RTIER_PROMOTE_UNMAPPED ||
		     pre_heat > skip_heat)) {
			skip_heat_chunk = i;
			skip_heat = pre_heat;
		}
#endif
	}

#ifdef CONFIG_RTIER_TRACE
	for (i = 0; i < RTIER_TIER_SCAN_MAXCAND; i++) {
		if (cands[i].chunk == RTIER_PROMOTE_UNMAPPED)
			continue;
		rtier_promote_scan_trace(zmd, trace_sid, trace_gen,
					 cands[i].chunk,
					 RTIER_PROMOTE_UNMAPPED,
					 RTIER_PROMOTE_UNMAPPED, 0,
					 cands[i].pre_heat, 0, 0,
					 DMRT_PA_SCAN_CANDIDATE,
					 DMRT_ORIGIN_HEAT,
					 DMRT_REASON_HEAT, 0);
	}
	if (skip_heat_chunk != RTIER_PROMOTE_UNMAPPED)
		rtier_promote_scan_trace(zmd, trace_sid, trace_gen,
					 skip_heat_chunk,
					 RTIER_PROMOTE_UNMAPPED,
					 RTIER_PROMOTE_UNMAPPED, 0,
					 skip_heat, 0, 0,
					 DMRT_PA_SCAN_SKIP_HEAT_MIN,
					 DMRT_ORIGIN_HEAT,
					 DMRT_REASON_HEAT_MIN, 0);
#endif

	for (i = 0; i < RTIER_HEAT_TOP_MAX; i++)
		if (top[i].chunk != RTIER_PROMOTE_UNMAPPED)
			nr_top++;

	spin_lock(&promote->lock);
	promote->heat_sum = sum;
	memcpy(promote->heat_hist, hist, sizeof(hist));
	memcpy(promote->heat_top, top, sizeof(top));
	promote->heat_top_nr = nr_top;
	promote->scans++;
	spin_unlock(&promote->lock);

	/*
	 * Candidate verification and enqueue. Skipped entirely while
	 * suspended (no new requests injected during a suspend). The
	 * enqueue cap is min(batch, headroom, free slots); headroom 0
	 * (or any other gate refusal) counts one gated.
	 */
	if (nr_cands && !test_bit(RTIER_PROMOTE_SUSPEND_BIT,
				  &promote->flags)) {
		unsigned int free_pct = 0, budget, enqueued = 0;
		unsigned int enq_fail = RTIER_SWAP_ENQ_OK;

		bool gate_open = rtier_promote_gate_open(zmd, &free_pct);

		if (!gate_open) {
#ifdef CONFIG_RTIER_TRACE
			for (i = 0; i < RTIER_TIER_SCAN_MAXCAND; i++) {
				if (cands[i].chunk == RTIER_PROMOTE_UNMAPPED)
					continue;
				rtier_promote_scan_trace(zmd, trace_sid, trace_gen, cands[i].chunk,
					RTIER_PROMOTE_UNMAPPED, 0, 0,
					cands[i].pre_heat, 0, 0,
					DMRT_PA_GATE_REJECT,
					DMRT_ORIGIN_HEAT, DMRT_REASON_GATE, 0);
				break;
			}
#endif
		}
		if (gate_open) {
			/* Net promote (direction == PROMOTE): the enqueue
			 * cap is min(batch, headroom). */
			budget = min_t(unsigned int,
				       rtier_tier_batch_norm(rtier_migrate_batch(zmd)),
				       rtier_promote_headroom(
						free_pct,
						rtier_reclaim_cache_free_hwm(zmd),
						rtier_nr_cache_zones(zmd)));

			/* Reverse traversal for a stable, reproducible
			 * order; the array is not heat-sorted (see
			 * rtier_heat_topk_add). */
			for (i = RTIER_TIER_SCAN_MAXCAND;
			     i > 0 && enqueued < budget; i--) {
				if (cands[i - 1].chunk == RTIER_PROMOTE_UNMAPPED)
					continue;
				/* Batch promote also consumes the
				 * OUT cooldown, so a freshly demoted chunk
				 * (whose heat is still high after cache
				 * heating) is not immediately re-promoted. */
				if (rtier_migrate_in_cooldown(promote,
						cands[i - 1].chunk,
						RTIER_MIGRATE_DIR_OUT, now,
						cooldown)) {
					spin_lock(&promote->lock);
					promote->cooldown_skip++;
					spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
					rtier_promote_scan_trace(zmd, trace_sid, trace_gen,
						cands[i - 1].chunk,
						RTIER_PROMOTE_UNMAPPED, 0, 0,
						cands[i - 1].pre_heat, 0, 0,
						DMRT_PA_SCAN_SKIP_COOLDOWN,
						DMRT_ORIGIN_HEAT,
						DMRT_REASON_COOLDOWN, 0);
#endif
					continue;
				}
				/* A cache-resident chunk is already on the
				 * right layer, never a promotion candidate -
				 * skipping it here keeps the batch from
				 * burning enqueue attempts on it (the
				 * enqueue would reject it as CACHE). */
				if (!rtier_promote_cand_is_smr(
						zmd, cands[i - 1].chunk)) {
#ifdef CONFIG_RTIER_TRACE
					rtier_promote_scan_trace(zmd, trace_sid, trace_gen,
						cands[i - 1].chunk,
						RTIER_PROMOTE_UNMAPPED, 0, 0,
						cands[i - 1].pre_heat, 0, 0,
						DMRT_PA_SCAN_SKIP_NOT_SMR,
						DMRT_ORIGIN_HEAT,
						DMRT_REASON_NOT_SMR, 0);
#endif
					continue;
				}
				if (rtier_promote_enqueue_cand(zmd, promote,
							       cands[i - 1].chunk,
							       false, &enq_fail,
							       trace_sid, trace_gen))
					enqueued++;
				else {
					/* Batch enqueue failure
					 * was silent (same class as the swap
					 * enqueue failure). */
					spin_lock(&promote->lock);
					promote->batch_enq_fail++;
					spin_unlock(&promote->lock);
				}
			}
		} else if (rtier_migrate_decide(zmd) == RTIER_MIGRATE_NONE) {
			/*
			 * In-band swap: promote the single
			 * hottest candidate and evict one coldest victim
			 * (net zero, the hot set flows). The evict side is
			 * a one-shot forced reclaim pass.
			 */
			struct rtier_heat_topk *hot = NULL;
			unsigned int max_heat = 0;
			unsigned int victim_heat = 0;
			unsigned int enq_fail = RTIER_SWAP_ENQ_OK;
			unsigned int outcome = RTIER_SWAP_OUT_NO_CAND;

			for (i = 0; i < RTIER_TIER_SCAN_MAXCAND; i++) {
				unsigned int c = cands[i].chunk;

				if (c == RTIER_PROMOTE_UNMAPPED)
					continue;
				/* Cooldown: a chunk demoted
				 * within the window must not be promoted
				 * back (reverse migration). */
				if (rtier_migrate_in_cooldown(promote, c,
						RTIER_MIGRATE_DIR_OUT, now,
						cooldown)) {
					spin_lock(&promote->lock);
					promote->cooldown_skip++;
					spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
					rtier_promote_scan_trace(zmd, trace_sid, trace_gen, c,
						RTIER_PROMOTE_UNMAPPED, 0, 0,
						cands[i].pre_heat, 0, 0,
						DMRT_PA_SCAN_SKIP_COOLDOWN,
						DMRT_ORIGIN_SWAP,
						DMRT_REASON_COOLDOWN, 0);
#endif
					continue;
				}
				/*
				 * The swap candidate is a chunk to lift
				 * from the SMR: a cache-resident hot chunk
				 * is already on the right layer (its heat
				 * serves the victim side) and would only
				 * starve the SMR candidates as the single
				 * "hottest" pick - every enqueue then
				 * rejected as RTIER_SWAP_ENQ_CACHE.
				 */
				if (!rtier_promote_cand_is_smr(zmd, c)) {
#ifdef CONFIG_RTIER_TRACE
					rtier_promote_scan_trace(zmd, trace_sid, trace_gen, c,
						RTIER_PROMOTE_UNMAPPED, 0, 0,
						cands[i].pre_heat, 0, 0,
						DMRT_PA_SCAN_SKIP_NOT_SMR,
						DMRT_ORIGIN_SWAP,
						DMRT_REASON_NOT_SMR, 0);
#endif
					continue;
				}
				if (!hot || cands[i].heat > max_heat) {
					hot = &cands[i];
					max_heat = cands[i].heat;
				}
			}
			/*
			 * Only swap when the hottest SMR
			 * candidate is strictly hotter than the cache zone
			 * it would displace (peeked side-effect-free). A tie
			 * or a colder candidate means the layers are
			 * aligned and the swap would only churn.
			 */
			if (hot) {
				spin_lock(&promote->lock);
				promote->swap_attempts++;
				spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
				rtier_promote_scan_trace(zmd, trace_sid, trace_gen, hot->chunk,
					RTIER_PROMOTE_UNMAPPED, 0, 0,
					hot->heat, 0, 0, DMRT_PA_SWAP_ATTEMPT,
					DMRT_ORIGIN_SWAP, DMRT_REASON_SWAP, 0);
#endif
				victim_heat = rtier_promote_peek_victim_heat(zmd,
								       promote);
			}

			if (hot &&
			    rtier_migrate_swap_worth(hot->heat, victim_heat,
						     rtier_swap_heat_margin(zmd))) {
				if (rtier_promote_enqueue_cand(zmd, promote,
							       hot->chunk,
							       true,
							       &enq_fail,
							       trace_sid, trace_gen)) {
					enqueued++;
					outcome = RTIER_SWAP_OUT_SWAPPED;
					spin_lock(&promote->lock);
					promote->swapped++;
					spin_unlock(&promote->lock);
					rtier_reclaim_force_one(zmd);
				} else {
					/* Enqueue failure is no
					 * longer silent - count the total and
					 * the reason. */
					outcome = RTIER_SWAP_OUT_ENQ_FAIL;
					spin_lock(&promote->lock);
					promote->swap_enq_fail++;
					switch (enq_fail) {
					case RTIER_SWAP_ENQ_CACHE:
						promote->swap_enq_fail_cache++;
						break;
					case RTIER_SWAP_ENQ_RECLAIM:
						promote->swap_enq_fail_reclaim++;
						break;
					case RTIER_SWAP_ENQ_QUEUED:
						promote->swap_enq_fail_queued++;
						break;
					case RTIER_SWAP_ENQ_FULL:
						promote->swap_enq_fail_full++;
						break;
					default:
						promote->swap_enq_fail_other++;
						break;
					}
					spin_unlock(&promote->lock);
				}
			} else if (hot) {
				outcome = RTIER_SWAP_OUT_VETOED;
#ifdef CONFIG_RTIER_TRACE
				rtier_promote_scan_trace(zmd, trace_sid, trace_gen, hot->chunk,
					RTIER_PROMOTE_UNMAPPED, 0, 0,
					hot->heat, 0, 0, DMRT_PA_SWAP_VETO,
					DMRT_ORIGIN_SWAP, DMRT_REASON_VETO, 0);
#endif
				spin_lock(&promote->lock);
				promote->vetoed++;
				spin_unlock(&promote->lock);
			} else {
				outcome = RTIER_SWAP_OUT_NO_CAND;
				spin_lock(&promote->lock);
				promote->no_candidate++;
				spin_unlock(&promote->lock);
			}

			/* Last-decision snapshot (debugfs "swap" node). */
			spin_lock(&promote->lock);
			promote->swap_last_candidate = hot ? hot->chunk : 0;
			promote->swap_last_hot_heat = hot ? hot->heat : 0;
			promote->swap_last_victim_heat = victim_heat;
			promote->swap_last_outcome = outcome;
			spin_unlock(&promote->lock);
		} else {
			/* EVICT / degraded: hand off to the fast reclaim
			 * path (the scan must not demote on its own). */
			spin_lock(&promote->lock);
			promote->gated_scan++;
			spin_unlock(&promote->lock);
		}

		if (enqueued &&
		    !test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags))
			mod_delayed_work(promote->wq, &promote->work, 0);
	}

	/* Ghost expiry: drop expired non-promoting entries only - a
	 * promoting entry is an in-flight request that may hold a
	 * resident target zone and resume state. */
	ttl = (unsigned long)rtier_ghost_ttl_secs(
			rtier_tier_age_period_norm(rtier_tier_heat_age_period(zmd))) * HZ;

	/*
	 * Obsolete-ghost sweep: an entry whose chunk is no longer SMR-
	 * resident (promoted to the cache, or unmapped) can never be
	 * re-submitted by an SMR read. If an earlier round parked it via
	 * a non-terminal exit (gate give-up, cooldown), it would sit
	 * non-promoting until the TTL expiry and silently lose the
	 * redundant-request accounting. Resolve it the same way the
	 * worker's "goal achieved" path does: count a give-up and
	 * tombstone the entry. Runs on the scan cadence (not the TTL
	 * floor), so a just-promoted chunk's ghost is removed promptly.
	 * Promoting entries are in flight (the single-flight worker
	 * resolves them through its own redundant check) and are
	 * skipped. map_lock is taken per candidate and released before
	 * promote->lock, keeping the map_lock -> promote->lock order.
	 */
	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
		struct rtier_ghost_entry *e = &promote->ghost[i];
		struct dm_zone *dzone;
		unsigned int chunk;
		bool obsolete = false;

		spin_lock(&promote->lock);
		if (e->req.chunk == RTIER_PROMOTE_UNMAPPED ||
		    e->req.chunk == RTIER_PROMOTE_TOMBSTONE ||
		    (e->flags & RTIER_GHOST_PROMOTING)) {
			spin_unlock(&promote->lock);
			continue;
		}
		chunk = e->req.chunk;
		spin_unlock(&promote->lock);

		rtier_lock_map(zmd);
		dzone = rtier_promote_chunk_dzone(zmd, chunk);
		if (!dzone || dzone->chunk != chunk || rtier_is_cache(dzone))
			obsolete = true;
		rtier_unlock_map(zmd);

		if (!obsolete)
			continue;

		spin_lock(&promote->lock);
		if (e->req.chunk == chunk &&
		    e->req.chunk != RTIER_PROMOTE_UNMAPPED &&
		    e->req.chunk != RTIER_PROMOTE_TOMBSTONE &&
		    !(e->flags & RTIER_GHOST_PROMOTING)) {
			promote->gave_up++;
			e->req.chunk = RTIER_PROMOTE_TOMBSTONE;
		}
		spin_unlock(&promote->lock);
	}

	spin_lock(&promote->lock);
	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
		struct rtier_ghost_entry *e = &promote->ghost[i];

		if (e->req.chunk == RTIER_PROMOTE_UNMAPPED ||
		    e->req.chunk == RTIER_PROMOTE_TOMBSTONE)
			continue;
		if (e->flags & RTIER_GHOST_PROMOTING)
			continue;
		if (rtier_ghost_expired(e, now, ttl))
			e->req.chunk = RTIER_PROMOTE_TOMBSTONE;
	}
	spin_unlock(&promote->lock);

	/*
	 * Shadow pressure reaper: while the unmap sequential percentage
	 * is below tier_shadow_pressure, reap the oldest shadows
	 * (FIFO, at most 8 per scan) so the write path gets its SMR
	 * space back. The authoritative copy stays on the SSD, so a
	 * reaped shadow only loses performance, never correctness -
	 * the next eviction takes the regular copy path. Each reap is
	 * a removal: entry cleared + bitmap invalidated synchronously
	 * (hard rule), then the asynchronous reset.
	 */
	if (rtier_shadow_eff_local(zmd) &&
	    !test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags) &&
	    rtier_shadow_pressure_reap(rtier_nr_unmap_seq_zones(zmd, 1),
				       rtier_nr_seq_zones(zmd, 1),
				       rtier_tier_shadow_pressure(zmd))) {
		unsigned int reaped = 0;

		/*
		 * Same flush-lock discipline as rtier_shadow_drain():
		 * the shadow table write must not tear a concurrent
		 * checkpoint snapshot and the entry clear + bitmap
		 * invalidation keep their same-batch guarantee (P1) in
		 * a context that holds no mblk_sem.
		 */
		rtier_lock_flush(zmd);

		while (reaped < 8) {
			struct dm_zone *szone;
			unsigned int chunk;

			spin_lock(&promote->lock);
			szone = list_first_entry_or_null(
					&promote->shadow_list,
					struct dm_zone, link);
			if (!szone) {
				spin_unlock(&promote->lock);
				break;
			}
			chunk = szone->chunk;
			if (WARN_ON_ONCE(chunk == RTIER_MAP_UNMAPPED ||
					 chunk >= rtier_nr_chunks(zmd))) {
				/*
				 * Corrupted state (invariant: every
				 * shadow_list zone carries a chunk
				 * anchor): quarantine the zone rather
				 * than write through a wild index or
				 * spin on it forever.
				 */
				list_del_init(&szone->link);
				promote->held--;
				spin_unlock(&promote->lock);
				continue;
			}
			rtier_shadow_put(promote->shadow, chunk,
					 RTIER_SHADOW_UNMAPPED);
			rtier_shadow_set_disk(zmd, chunk,
					      RTIER_SHADOW_UNMAPPED);
			rtier_activate_zone(szone); /* pin, same CS */
			list_move_tail(&szone->link,
				       &promote->shadow_reset);
			promote->reaped++;
			promote->held--;
			spin_unlock(&promote->lock);

			rtier_shadow_removal_invalidate(zmd, szone, NULL);
			reaped++;
		}

		rtier_unlock_flush(zmd);

		if (reaped)
			rtier_shadow_reset_kick(zmd);
	}

	rtier_promote_requeue(zmd, &promote->scan_work, period);
}

static bool rtier_promote_process_one(struct rtier_metadata *zmd,
				      unsigned long now)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	struct rtier_promote_req *req = NULL;
	bool is_ghost = false;
	unsigned int s;

	/* Pick: first due request, heat_cands before the ghost table.
	 * The due check is the shared-header pick (a request whose
	 * backoff deadline has not passed is skipped, never picked -
	 * otherwise the worker would burn its retry quota at CPU speed
	 * and starve the due requests behind it). */
	spin_lock(&promote->lock);
	s = rtier_heat_cand_next_due(promote->heat_cands,
				     RTIER_TIER_PROMOTE_QUEUE_MAX, now);
	if (s != RTIER_TIER_PROMOTE_QUEUE_MAX) {
		req = &promote->heat_cands[s];
		is_ghost = false;
	} else {
		s = rtier_ghost_next_due(promote->ghost, now);
		if (s != RTIER_GHOST_TABLE_SIZE) {
			req = &promote->ghost[s].req;
			is_ghost = true;
		}
	}
	if (!req) {
		spin_unlock(&promote->lock);
		return false;
	}

	spin_unlock(&promote->lock);

	rtier_promote_do_request(zmd, req, is_ghost, now);

	return true;
}

/* ------------------------------------------------------------------ */
/* SMR shadow zones                                                   */
/* ------------------------------------------------------------------ */

/*
 * Effective shadow state at the use points (shared-header arithmetic
 * in dm-rtier-tier-shadow.h). tier_enable is the master switch, the
 * shadow switch is the second level, the ctr degrade decision and the
 * degenerate layout (no cache zones) disable the whole mechanism.
 */
static bool rtier_shadow_eff_local(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	return rtier_shadow_eff(rtier_tier_enable(zmd), rtier_tier_shadow(zmd),
				promote->degraded,
				rtier_nr_cache_zones(zmd) > 0);
}

/*
 * On-disk shadow table access. The table lives in the map mblk area
 * right after the chunk map blocks (block nr_map_blocks + chunk/1024,
 * entry chunk % 1024, one __le32 zone id per chunk). Every write
 * happens under promote->lock together with the in-memory array and
 * the list changes, so the array and the disk table only ever differ
 * by the metadata flush lag - the mount normalization closes that
 * gap.
 */
static struct rtier_mblock *rtier_shadow_mblk(struct rtier_metadata *zmd,
					      unsigned int chunk)
{
	return zmd->map_mblk[zmd->nr_map_blocks +
			     rtier_shadow_block_index(chunk)];
}

static unsigned int rtier_shadow_get_disk(struct rtier_metadata *zmd,
					  unsigned int chunk)
{
	struct rtier_mblock *mblk = rtier_shadow_mblk(zmd, chunk);
	__le32 *tbl = mblk->data;

	return le32_to_cpu(tbl[rtier_shadow_entry_index(chunk)]);
}

static void rtier_shadow_set_disk(struct rtier_metadata *zmd,
				  unsigned int chunk, unsigned int zone_id)
{
	struct rtier_mblock *mblk = rtier_shadow_mblk(zmd, chunk);
	__le32 *tbl = mblk->data;

	tbl[rtier_shadow_entry_index(chunk)] = cpu_to_le32(zone_id);
	rtier_dirty_mblock(zmd, mblk);
	/*
	 * The checkpoint mirror must follow pure shadow table changes:
	 * the map sequence is only bumped by rtier_set_chunk_mapping()
	 * and a write invalidation / reap / drain updates the shadow
	 * table without any map change, which would leave a stale entry
	 * (a shadow that was removed hours ago) in the mirror until the
	 * next unrelated map update. A later SSD failure would then
	 * rescue the chunk from a stale shadow - "recovered" data that
	 * predates the write that invalidated it. This function is the
	 * single funnel for every shadow table write on disk, so the
	 * bump here covers them all.
	 *
	 * The bump is racy by construction: this call site spans
	 * different lock domains (flush lock + promote->lock on the
	 * worker paths, no lock at all during the ctr normalization)
	 * than the map-side bump (map_lock). Same tolerance as there:
	 * the only consumer is the inequality "map_seq != done_seq", a
	 * lost increment can only delay a mirror write, never forge a
	 * "nothing pending" state. Do not add arithmetic consumers.
	 */
	zmd->ckpt_map_seq++;
}

/*
 * Shadow consumption for the zero-writeback eviction. Called with the
 * flush lock and the map lock held (reclaim demotion path, before the
 * sequential zone allocation - the flush lock keeps the shadow table
 * write from tearing a concurrent checkpoint snapshot). The entry
 * removal (array + disk mblk) and the list removal are one
 * promote->lock critical section; the zone keeps its chunk anchor
 * until the caller's rtier_map_zone() re-sets it, and its bitmap is
 * left valid - it is the authoritative copy now.
 */
struct dm_zone *rtier_promote_shadow_take(struct rtier_metadata *zmd,
					  unsigned int chunk)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int shadow_id;
	struct dm_zone *szone;

	/*
	 * Guard before any lock or array access: a degraded ctr
	 * (every initialization failure path frees the array, sets
	 * shadow = NULL and degraded = true, but deliberately does
	 * not fail the target load) still runs reclaim, and every
	 * cache-source demotion reaches this hook unconditionally.
	 * NULL here means "no shadow": the caller falls through to
	 * the regular copy eviction. Must come before the spin_lock -
	 * during the degrade the lock itself may never have been
	 * initialized.
	 */
	if (!promote->shadow)
		return NULL;

	spin_lock(&promote->lock);
	shadow_id = rtier_shadow_get(promote->shadow, chunk);
	if (shadow_id == RTIER_SHADOW_UNMAPPED) {
		spin_unlock(&promote->lock);
		return NULL;
	}
	rtier_shadow_put(promote->shadow, chunk, RTIER_SHADOW_UNMAPPED);
	rtier_shadow_set_disk(zmd, chunk, RTIER_SHADOW_UNMAPPED);
	szone = rtier_get(zmd, shadow_id);
	if (szone) {
		list_del_init(&szone->link);
		promote->held--;
	} else {
		WARN_ON_ONCE(1);
	}
	promote->evictions++;
	spin_unlock(&promote->lock);

	return szone;
}

/*
 * The asynchronous reset consumer. HARD RULE: the entry removal and
 * the bitmap invalidation of every queued zone were dirtied before it
 * was enqueued, and the physical reset must never run before they
 * are durable - a reset-before-durability crash would leave "reset
 * zone + stale valid entry/bitmap" on disk and the mount
 * normalization would accept the fake shadow, so a later eviction
 * would read garbage (silent data loss). The reset itself stays a
 * pure asynchronous physical action.
 *
 * Per-zone sequence (aligned with the reclaim success path): under
 * map_lock, lock the zone for reclaim - a pin from a concurrent
 * write-invalidation or discard sync makes it fail and the zone
 * stays queued for an HZ/10 retry - then perform the tail of
 * rtier_unmap_zone() WITHOUT touching the map entries (the zone's
 * chunk anchor is the anchor of an already-cleared shadow, not a
 * live mapping: calling rtier_unmap_zone() would clear the chunk's
 * map entry that points at the SSD authoritative copy, and for an
 * UNMAPPED anchor it would skip the list_del_init so the free
 * below would double-link the still-queued node), unlock the reclaim
 * bit and free (sequential zone reset + back to the unmap list).
 */
static void rtier_shadow_reset_work(struct work_struct *work)
{
	struct rtier_promote *promote =
		container_of(work, struct rtier_promote,
			     shadow_reset_work.work);
	struct rtier_metadata *zmd =
		rtier_migrate_metadata(promote);
	struct dm_zone *zone;
	unsigned int n;

	if (rtier_dev_is_dying(zmd))
		return;
	if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags))
		return;

	/*
	 * Batch of at most 8 zones per wakeup. The durability gate is
	 * per zone, immediately before its reset: a zone can be
	 * enqueued while this batch runs (a write invalidation racing
	 * the worker), and a single batch-entry flush would not cover
	 * its removal - resetting it anyway is the "fake shadow"
	 * window. Flushing right before each pop covers everything
	 * dirtied up to that point, including the zone just popped
	 * (its entry removal and bitmap invalidation predate its
	 * enqueue). The flush fast path (nothing dirty) is one device
	 * flush.
	 */
	for (n = 0; n < 8; n++) {
		spin_lock(&promote->lock);
		if (test_bit(RTIER_PROMOTE_SUSPEND_BIT,
			     &promote->flags)) {
			spin_unlock(&promote->lock);
			return;
		}
		zone = list_first_entry_or_null(&promote->shadow_reset,
						struct dm_zone, link);
		spin_unlock(&promote->lock);
		if (!zone)
			return;

		/*
		 * The durability gate is per zone, immediately before
		 * its reset, and the flush must have landed: a zone
		 * can be enqueued while this batch runs (a write
		 * invalidation racing the worker), so only a flush
		 * after the pop covers its removal - resetting without
		 * it is the "fake shadow" window. On failure the
		 * removal is not durable: leave the zone queued and
		 * retry later (the dying check above and
		 * rtier_flush_metadata()'s own error handling bound
		 * the retries).
		 */
		if (rtier_flush_metadata(zmd)) {
			rtier_promote_requeue(zmd,
					      &promote->shadow_reset_work,
					      HZ / 10);
			return;
		}

		rtier_lock_map(zmd);
		if (!rtier_lock_zone_reclaim(zone)) {
			/*
			 * Pinned by a write-invalidation or discard
			 * sync in flight: rotate the zone to the tail
			 * and retry shortly (pure background, never
			 * blocks the bio path) - leaving it at the head
			 * would starve every zone behind it. The
			 * rotation is bounded per zone: a pin that
			 * never clears (bitmap invalidation -EIO left
			 * the zone pinned) is quarantined off the queue
			 * after RTIER_SHADOW_LOCK_FAIL_MAX tries and
			 * counted in the poisoned counter; the zone
			 * stays pinned forever, so the reset worker's
			 * reclaim lock keeps refusing it and it never
			 * returns to the free lists with a stale bitmap.
			 * The list manipulation is under promote->lock
			 * (nested in map_lock, the allowed order) so a
			 * concurrent drain/reaper list splice is
			 * excluded.
			 */
			spin_lock(&promote->lock);
			if (zone->shadow_lock_fails <
			    RTIER_SHADOW_LOCK_FAIL_MAX) {
				zone->shadow_lock_fails++;
				list_move_tail(&zone->link,
					       &promote->shadow_reset);
			} else {
				list_del_init(&zone->link);
				promote->poisoned++;
				DMERR_LIMIT("(%s): shadow zone %u pinned "
					    "beyond the retry bound - "
					    "quarantined",
					    rtier_metadata_label(zmd),
					    zone->id);
			}
			spin_unlock(&promote->lock);
			rtier_unlock_map(zmd);
			rtier_promote_requeue(zmd,
					      &promote->shadow_reset_work,
					      HZ / 10);
			return;
		}
		zone->chunk = RTIER_MAP_UNMAPPED;
		zone->shadow_lock_fails = 0;
		list_del_init(&zone->link);
		rtier_unlock_zone_reclaim(zone);
		rtier_free_zone(zmd, zone);
		rtier_unlock_map(zmd);
	}

	/*
	 * Self re-arm when the batch limit left zones behind (single
	 * arming authority, the same discipline as the promote worker):
	 * the drain and the mount normalization enqueue unbounded
	 * batches while the worker is already running, so their kicks
	 * were no-ops and the remainder would sit on the queue forever.
	 * The check is advisory - an enqueue racing it has already
	 * kicked the worker itself, so a lost race re-arms harmlessly.
	 * The re-arm delay is HZ/10, not 0: every batch runs one
	 * device flush per zone, and a delay-0 train across a huge
	 * drain (1000 shadows = 1000 back-to-back mblk_sem write-lock
	 * acquisitions) would keep the bio path (down_read) stalled
	 * for the whole drain. A batch-tail snapshot alternative (one
	 * flush per batch when the tail did not move) is possible but
	 * not implemented - the per-zone flush is the durability gate
	 * for mid-batch enqueue races.
	 */
	if (!list_empty(&promote->shadow_reset))
		rtier_promote_requeue(zmd, &promote->shadow_reset_work,
				      HZ / 10);
}

/*
 * Common removal tail: the caller already cleared the entry (array +
 * disk) and moved the zone onto shadow_reset under promote->lock, and
 * pinned the zone in the same critical section (lookup -> pin
 * atomicity, see the discard sync). The bitmap invalidation is the
 * synchronous part of the removal: it dirties the bitmap mblocks
 * before the zone is enqueued for the reset, and the reset worker's
 * flush-first gate makes them durable before the physical reset.
 *
 * On invalidation failure (metadata read error: the backing device
 * is dying) the zone is left PINNED on the reset queue and the error
 * is logged rate-limited. The pin makes the worker's reclaim lock
 * refuse the zone forever, so it is never reset with a stale bitmap
 * and never returned to the free lists - the invariant "the bitmap
 * of a free zone is all-zero" survives. On a dying device nothing
 * else can be done; the target teardown reclaims the zone anyway.
 */
static int rtier_shadow_removal_invalidate(struct rtier_metadata *zmd,
					   struct dm_zone *szone,
					   struct rtier_bitmap_pins *pins)
{
	int ret;

	ret = rtier_invalidate_blocks(zmd, szone, 0,
				      rtier_zone_nr_blocks(zmd), pins);
	if (ret) {
		DMERR_LIMIT("(%s): shadow zone %u bitmap invalidation "
			    "failed, err %d - zone left pinned",
			    rtier_metadata_label(zmd), szone->id, ret);
		return ret;
	}

	rtier_deactivate_zone(szone);
	return 0;
}

/*
 * Inline reset for the degraded ctr path (no workqueue). Must be
 * called with map_lock held (rtier_free_zone() list discipline). On
 * invalidation failure the zone is left OFF all lists (the caller
 * already unlinked and decremented it): never reset with a stale
 * bitmap, never returned to the free lists - the same "never free"
 * decision as the queued path (the reset worker's reclaim-lock
 * refusal has no queue here to refuse on). The target teardown
 * reclaims the zone with the rest of the metadata.
 */
static void rtier_shadow_sync_reset(struct rtier_metadata *zmd,
				    struct dm_zone *zone)
{
	int ret;

	ret = rtier_invalidate_blocks(zmd, zone, 0,
				      rtier_zone_nr_blocks(zmd), NULL);
	if (ret) {
		DMERR_LIMIT("(%s): shadow zone %u bitmap invalidation "
			    "failed, err %d - zone not reset",
			    rtier_metadata_label(zmd), zone->id, ret);
		return;
	}
	rtier_free_zone(zmd, zone);
}

/* Kick the reset worker (all enqueue sources funnel here). */
static void rtier_shadow_reset_kick(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	queue_work(promote->wq, &promote->shadow_reset_work.work);
}

/*
 * Park a zone freed by a migration commit for the flush-first reset
 * worker (the promote-commit ordering rule).
 *
 * The promotion commit switches a chunk from its SMR source zone onto
 * an SSD target inside one flush batch (map switch + source bitmap
 * clear, both dirtied while the flush lock is held). Freeing the
 * source zone inline would physically ZONE_RESET it before that batch
 * is durable: a crash in between boots the stale on-disk mapping
 * (chunk -> old SMR zone, bitmap valid) against a zeroed zone and
 * silently destroys acked data. This helper instead parks the zone on
 * the shadow_reset queue, whose worker calls rtier_flush_metadata()
 * before every pop and only then frees (and physically resets) the
 * zone - the identical flush-before-reset gate the shadow resets use
 * (rtier_shadow_reset_work). A crash before the flush rolls back to
 * the intact old mapping; a crash after it leaves a consistent new
 * mapping whose old copy is gone for good. The only residual is the
 * strand class both this worker and its callers share: a crash (or,
 * on the graceful path, an unload in the commit-to-pop window) leaves
 * a durable-unmapped zone with wp > 0 and an empty bitmap. The dtr
 * drain (rtier_promote_dtr) closes the graceful window, and the
 * mount-time reset defense (rtier_shadow_normalize) resets whatever
 * still stranded at the next load - a free-list zone with wp > 0
 * otherwise survives to its first reuse, which fails loudly
 * (rtier_reclaim_align_wp() -EIO) and self-heals through the
 * failure-path free, never silently.
 *
 * Caller holds map_lock and must have: unmapped the zone (chunk
 * anchor cleared, off every map/free list), invalidated its bitmap in
 * the current flush batch, and released its reclaim lock. The zone is
 * not active and no other actor references it, so the promote->lock
 * nesting (map_lock -> promote->lock) used by the other shadow_reset
 * enqueues applies unchanged. Without a reset worker, retire the zone
 * on the metadata commit's release queue instead.
 */
void rtier_promote_reset_defer(struct rtier_metadata *zmd,
			       struct dm_zone *zone)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	if (WARN_ON_ONCE(!promote->wq))
		return;

	WARN_ON(zone->chunk != RTIER_MAP_UNMAPPED);
	WARN_ON(!list_empty(&zone->link));
	WARN_ON(rtier_is_active(zone));

	spin_lock(&promote->lock);
	list_add_tail(&zone->link, &promote->shadow_reset);
	spin_unlock(&promote->lock);

	rtier_shadow_reset_kick(zmd);
}

/*
 * Aborted-commit disposal for a redundant sequential zone (see
 * internal.h). The zone was prepared by a migration commit that never
 * happened: its bitmap must be invalidated before it can ever be reset or
 * returned to the free lists. Pin-first mirrors the mount orphan sweep:
 * activate first so an invalidation failure leaves the reset worker's
 * reclaim attempt refused forever (never reset with a stale bitmap);
 * removal_invalidate deactivates on success. Degraded targets have no
 * worker, so invalidate and free inline only when the invalidation
 * succeeded.
 *
 * The enqueue takes promote->lock on top of the caller's map_lock: the
 * reset worker peeks the queue head under promote->lock alone (its own
 * list_del_init runs under map_lock), so a producer publishing with
 * map_lock only would race that peek - the same shape as
 * rtier_promote_reset_defer(). The caller's nesting is flush -> map
 * (see rtier_reclaim_rnd_data), so adding promote->lock here stays
 * inside the documented map -> promote order.
 */
void rtier_promote_redundant_reset(struct rtier_metadata *zmd,
				   struct dm_zone *zone)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	if (!promote->wq) {
		rtier_shadow_sync_reset(zmd, zone);
		return;
	}
	rtier_activate_zone(zone);
	spin_lock(&promote->lock);
	list_add_tail(&zone->link, &promote->shadow_reset);
	spin_unlock(&promote->lock);
	rtier_shadow_removal_invalidate(zmd, zone, NULL);
	rtier_shadow_reset_kick(zmd);
}

/*
 * Drain all held shadows (switch-off path). Same removal shape as the
 * pressure reaper, without the FIFO bound: the whole shadow list is
 * harvested. Evictions committed in the meantime may still consume a
 * shadow (its data is complete) - the drain only removes what is
 * left. Does not touch ghost entries or the tier_enable drain.
 *
 * The flush lock is taken per batch of at most 8 zones and released
 * between batches: an unbounded hold would stall the whole bio path
 * (the flush worker waits on the flush lock while holding the mblk_sem
 * write lock, and every chunk mapping takes the mblk_sem read lock).
 */
static void rtier_shadow_drain(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int drained = 0;

	for (;;) {
		unsigned int batch = 0;
		bool empty = false;

		/*
		 * The removal loop runs under the flush lock: the shadow
		 * table write (rtier_shadow_set_disk below) would otherwise
		 * race the checkpoint snapshot, which copies the shadow table
		 * under the flush lock - a torn 4KB copy could plant a garbage
		 * entry in the mirror (a zone that was never a shadow) and
		 * either abort the recovery on a collision or rescue a chunk
		 * that must not be rescued. The same lock also gives the entry
		 * clear and the bitmap invalidation their same-batch guarantee
		 * (P1) without relying on the bio path's mblk_sem read lock,
		 * which the worker context does not hold.
		 */
		rtier_lock_flush(zmd);

		while (batch < 8) {
			struct dm_zone *szone;
			unsigned int chunk;

			spin_lock(&promote->lock);
			if (test_bit(RTIER_PROMOTE_SUSPEND_BIT,
				     &promote->flags)) {
				spin_unlock(&promote->lock);
				rtier_unlock_flush(zmd);
				goto kick;
			}
			szone = list_first_entry_or_null(&promote->shadow_list,
							 struct dm_zone, link);
			if (!szone) {
				spin_unlock(&promote->lock);
				empty = true;
				break;
			}
			chunk = szone->chunk;
			if (WARN_ON_ONCE(chunk == RTIER_MAP_UNMAPPED ||
					 chunk >= rtier_nr_chunks(zmd))) {
				/*
				 * Corrupted state (invariant: every
				 * shadow_list zone carries a chunk
				 * anchor): quarantine the zone rather
				 * than write through a wild index or
				 * spin on it forever.
				 */
				list_del_init(&szone->link);
				promote->held--;
				spin_unlock(&promote->lock);
				continue;
			}
			rtier_shadow_put(promote->shadow, chunk,
					 RTIER_SHADOW_UNMAPPED);
			rtier_shadow_set_disk(zmd, chunk, RTIER_SHADOW_UNMAPPED);
			rtier_activate_zone(szone); /* pin, same CS (P2) */
			list_move_tail(&szone->link, &promote->shadow_reset);
			promote->reaped++;
			promote->held--;
			spin_unlock(&promote->lock);

			rtier_shadow_removal_invalidate(zmd, szone, NULL);
			drained++;
			batch++;
		}

		rtier_unlock_flush(zmd);

		if (empty)
			break;
	}

kick:
	if (drained)
		rtier_shadow_reset_kick(zmd);
}

/*
 * Mount-time normalization (§3.3): validate every shadow table entry
 * against the four conditions (shared-header predicate) and either
 * accept the shadow (data preserved, zone moves to shadow_list) or
 * reject it (entry cleared, the zone becomes an orphan to reset).
 * Called from rtier_promote_ctr() after the map and the shadow table
 * mblks are loaded and the workqueue exists. The chunk pass runs
 * first, then the orphan sweep over the unmapped/reserved sequential
 * zones - accepted shadows have already left those lists, so they are
 * never mistaken for orphans.
 *
 * With @sync_reset (the degrade path, no workqueue) the reject/orphan
 * resets run inline under map_lock; otherwise the zone is pinned,
 * its bitmap invalidated and the reset queued for the worker.
 */
static void rtier_shadow_normalize(struct rtier_metadata *zmd, bool sync_reset)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int nr_chunks = rtier_nr_chunks(zmd);
	unsigned int chunk;

	/*
	 * Chunk pass. The shadow array is 0xFF-initialized; entries are
	 * only stored for accepted shadows, everything else reads as
	 * "no shadow".
	 */
	for (chunk = 0; chunk < nr_chunks; chunk++) {
		struct dm_zone *dzone, *szone;
		unsigned int sid;
		bool valid;

		sid = rtier_shadow_get_disk(zmd, chunk);
		if (sid == RTIER_SHADOW_UNMAPPED)
			continue;

		dzone = rtier_promote_chunk_dzone(zmd, chunk);
		szone = (sid < zmd->nr_zones) ? rtier_get(zmd, sid) : NULL;

		/*
		 * rtier_load_mapping() only computes the weight of
		 * MAPPED zones; the shadow zone is unmapped, so its
		 * weight must be loaded here (condition (2) depends on
		 * it - without this every entry would be rejected as
		 * weightless).
		 */
		if (szone)
			(void)rtier_get_zone_weight(zmd, szone);

		valid = rtier_shadow_norm_valid(
				dzone && rtier_is_cache(dzone),
				szone && rtier_is_any_seq(szone),
				szone && !rtier_is_readonly(szone) &&
				!rtier_is_offline(szone) &&
				!rtier_is_meta(szone),
				szone ? rtier_weight(szone) : 0,
				szone ? szone->chunk : RTIER_MAP_UNMAPPED,
				chunk, RTIER_MAP_UNMAPPED);

		if (valid && promote->shadow) {
			/* Accept: the shadow's data is intact, keep it
			 * (held++, zone off its free/reserved list onto
			 * shadow_list, anchor re-set). */
			bool on_list;

			rtier_shadow_put(promote->shadow, chunk, sid);
			/*
			 * Only decrement a counter the zone is actually
			 * accounted in. A healthy unmapped sequential zone
			 * is always on one of the two free lists, but the
			 * guard keeps a future regression from underflowing
			 * unmap_nr_seq (u32) on a zone the loader skipped.
			 */
			on_list = !list_empty(&szone->link);
			list_del_init(&szone->link);
			if (rtier_is_reserved(szone))
				atomic_dec(&zmd->nr_reserved_seq_zones);
			else if (on_list)
				atomic_dec(&szone->dev->unmap_nr_seq);
			szone->chunk = chunk;
			list_add_tail(&szone->link, &promote->shadow_list);
			promote->held++;
			continue;
		}

		/* Reject: clear the stale entry. */
		rtier_shadow_set_disk(zmd, chunk, RTIER_SHADOW_UNMAPPED);

		if (!szone || !rtier_is_any_seq(szone) || !rtier_weight(szone))
			continue;

		/*
		 * Defense in depth: a zone that is mapped to a chunk
		 * other than the entry's is live data - never reset it
		 * (reallocation requires a reset first, and the
		 * flush-first discipline makes the entry removal
		 * durable before any reset, so this state is
		 * unreachable in practice).
		 *
		 * The torn state where the anchor IS the entry's chunk
		 * (shadow[chunk]==sid and map[chunk].dzone==sid both
		 * durable: the entry landed, the map rolled back to the
		 * shadow zone) falls through to the orphan reset below,
		 * which would destroy live data. It is excluded today
		 * not by any check here but by the metadata flush batch
		 * atomicity:
		 * rtier_flush_metadata() writes the dirty blocks to the
		 * log set first and only flips the log super block
		 * generation after they are all durable, then repeats
		 * for the primary set - a torn batch either takes
		 * effect whole or rolls back whole. The promotion
		 * commit dirties the map switch and the shadow entry in
		 * the same flush batch (flush lock held), and the
		 * eviction's shadow take clears the entry before the
		 * remap (reclaim), so every crash splits the two writes
		 * in the safe direction only. If the flush mechanism is
		 * ever optimized to a single metadata set, this branch
		 * becomes live: the normalization's correctness depends
		 * on that batch atomicity, re-prove the four crash
		 * paths before changing it.
		 */
		if (szone->chunk != RTIER_MAP_UNMAPPED &&
		    szone->chunk != chunk)
			continue;

		/* Orphan: redundant copy, queue it for the reset. */
		if (sync_reset) {
			rtier_lock_map(zmd);
			if (rtier_is_reserved(szone)) {
				list_del_init(&szone->link);
				atomic_dec(&zmd->nr_reserved_seq_zones);
			} else {
				list_del_init(&szone->link);
				atomic_dec(&szone->dev->unmap_nr_seq);
			}
			rtier_shadow_sync_reset(zmd, szone);
			rtier_unlock_map(zmd);
		} else {
			rtier_lock_map(zmd);
			rtier_activate_zone(szone);
			/*
			 * Counter discipline (aligned with the accept path
			 * and the orphan sweep): the zone leaves its
			 * unmap/reserved list, so that list's counter
			 * must be decremented NOW - the reset worker's
			 * rtier_free_zone() increments it again when
			 * the zone re-enters the list, and a missed dec
			 * here would leave one phantom zone in the
			 * accounting for every rejected orphan
			 * (status free counts and the pressure reaper
			 * trigger would drift; allocation walks the
			 * real lists, so no data risk). A zone with a
			 * chunk anchor (the defense-in-depth "mapped
			 * to the entry's chunk" torn state) sits on a
			 * map list, which has no counter: plain del.
			 */
			if (rtier_is_reserved(szone)) {
				list_del_init(&szone->link);
				atomic_dec(&zmd->nr_reserved_seq_zones);
			} else if (szone->chunk == RTIER_MAP_UNMAPPED) {
				list_del_init(&szone->link);
				atomic_dec(&szone->dev->unmap_nr_seq);
			} else {
				list_del_init(&szone->link);
			}
			list_add_tail(&szone->link, &promote->shadow_reset);
			rtier_unlock_map(zmd);
			rtier_shadow_removal_invalidate(zmd, szone, NULL);
			/*
			 * No kick here: the reset worker's first act is
			 * rtier_flush_metadata() (mblk_sem write + flush
			 * lock + checkpoint scheduling), and this pass is
			 * still writing the shadow table and the bitmaps
			 * without those locks (the ctr lifecycle alone
			 * excludes concurrency). Kicking mid-pass would
			 * let the flush splice the dirty list while this
			 * pass keeps dirtying it - the single kick at the
			 * end of the orphan sweep covers every zone
			 * queued above.
			 */
		}
	}

	/*
	 * Orphan residue sweep: unmapped sequential zones with a valid
	 * bitmap that no shadow entry referenced (torn removals and
	 * pre-shadow leftovers). Both the unmap list and the reserved
	 * list: the reserved selection in rtier_load_mapping() may
	 * have picked one of them.
	 *
	 * The same sweep is the mount-time reset defense for the
	 * "stranded empty" class: an unmapped hard-sequential zone with
	 * wp > 0 and an empty bitmap (weight == 0). Such a zone is
	 * unmapped and bitmap-empty by construction, so its live write
	 * pointer is pure residue - produced by a crash between the
	 * flush-first reset worker's flush and its pop, or by the
	 * graceful-unload window the reset-worker drain closes (both
	 * leave the durable map already switched, the reset never run).
	 * Loaded on to the free/reserved lists with wp > 0 (zone.c
	 * rtier_load_mapping() does not reset), its first reuse as a
	 * demote target would fail loudly (rtier_reclaim_align_wp():
	 * wp_block > block -> -EIO) and only self-heal through the
	 * failure-path free. Reset it here instead, restoring the
	 * "free hard-seq zone => wp == 0" invariant before anything can
	 * consume it. The resets are deferred until after the sweep
	 * iterations: rtier_free_zone() re-lists the zone at the tail
	 * of the very list being walked, and freeing mid-iteration
	 * would re-visit it (and, on a persistent reset error, loop
	 * forever). The zones are staged on a private list and freed
	 * after the walks complete.
	 */
	{
		struct dm_zone *zone, *next;
		LIST_HEAD(reset_empty);
		unsigned int n_empty = 0;

		rtier_lock_map(zmd);
		list_for_each_entry_safe(zone, next,
					 &zmd->dev[1].unmap_seq_list, link) {
			/* Unmapped zone: load the on-disk weight first
			 * (see the chunk pass above). */
			(void)rtier_get_zone_weight(zmd, zone);
			if (!rtier_weight(zone)) {
				/* Stranded empty zone (weight == 0): the
				 * bitmap is clean, so no invalidation is
				 * needed - a plain reset restores the
				 * wp == 0 invariant. The soft-sequential
				 * zones never have a hardware wp (their
				 * wp_block is always 0), so the
				 * rtier_is_seq() test is exact. */
				if (rtier_is_seq(zone) && zone->wp_block) {
					list_del_init(&zone->link);
					atomic_dec(&zone->dev->unmap_nr_seq);
					list_add_tail(&zone->link,
						      &reset_empty);
					n_empty++;
				}
				continue;
			}
			list_del_init(&zone->link);
			atomic_dec(&zone->dev->unmap_nr_seq);
			if (sync_reset) {
				rtier_shadow_sync_reset(zmd, zone);
			} else {
				/* Pin before the invalidation: on -EIO
				 * the zone stays pinned and queued, the
				 * reset worker's reclaim lock refuses
				 * it forever (never reset with a
				 * stale bitmap, never freed) and the
				 * bounded-retry quarantine takes it
				 * off the queue. */
				rtier_activate_zone(zone);
				list_add_tail(&zone->link,
					      &promote->shadow_reset);
				rtier_shadow_removal_invalidate(zmd, zone, NULL);
			}
		}
		list_for_each_entry_safe(zone, next,
					 &zmd->reserved_seq_zones_list,
					 link) {
			(void)rtier_get_zone_weight(zmd, zone);
			if (!rtier_weight(zone)) {
				/* Same stranded-empty handling as the
				 * unmap sweep above (reserved list
				 * accounting variant). */
				if (rtier_is_seq(zone) && zone->wp_block) {
					list_del_init(&zone->link);
					atomic_dec(&zmd->nr_reserved_seq_zones);
					list_add_tail(&zone->link,
						      &reset_empty);
					n_empty++;
				}
				continue;
			}
			list_del_init(&zone->link);
			atomic_dec(&zmd->nr_reserved_seq_zones);
			if (sync_reset) {
				rtier_shadow_sync_reset(zmd, zone);
			} else {
				/* Same pin-first discipline as the
				 * unmap sweep above. */
				rtier_activate_zone(zone);
				list_add_tail(&zone->link,
					      &promote->shadow_reset);
				rtier_shadow_removal_invalidate(zmd, zone, NULL);
			}
		}
		rtier_unlock_map(zmd);
		if (!sync_reset)
			rtier_shadow_reset_kick(zmd);

		/* Reset the staged stranded-empty zones. Each free_zone()
		 * resets the hardware write pointer (a zone with wp > 0
		 * is not "empty" by rtier_is_empty()), then re-lists it.
		 * At ctr time nothing can consume a re-listed zone before
		 * the target is live, so holding map_lock across the loop
		 * is safe. */
		if (n_empty) {
			DMINFO("(%s): reset %u stranded empty zone(s) "
			       "(wp > 0, no bitmap - left by an unclean "
			       "shutdown or a reset window)",
			       rtier_metadata_label(zmd), n_empty);
			rtier_lock_map(zmd);
			while (n_empty) {
				zone = list_first_entry_or_null(
						&reset_empty,
						struct dm_zone, link);
				if (!zone)
					break;
				list_del_init(&zone->link);
				rtier_free_zone(zmd, zone);
				n_empty--;
			}
			rtier_unlock_map(zmd);
		}
	}
}

/*
 * Shadow write invalidation for a cache-resident chunk, called from the
 * chunk mapping path with the map lock held (the mapping is final here,
 * so the chunk cannot move while the shadow table is touched).
 *
 * The invalidation and the dirtying of the shadow bitmap must land in
 * the same flush batch as the cache bitmap modification that follows
 * (P1): the caller holds the mblk_sem read lock across both. The shadow
 * table and the pinned shadow zone are handled under promote->lock
 * (P2: lookup -> pin atomicity; a pin failure returns -EAGAIN before
 * any shadow state is touched).
 *
 * Observation is deliberately NOT done here. A cache write may be
 * handed back to the worker after this call (fast-path shape/pin
 * defer), and the worker's replay would then count the same request
 * twice. The callers observe exactly once after the mapping is final
 * (see rtier_promote_bio_observe()).
 *
 * Cost note: the invalidation is a whole-zone bitmap clear executed
 * inline in the chunk mapping path with map_lock held, so one 4K write
 * to a shadowed chunk serializes all chunk mappings until its (few)
 * bitmap mblocks are read. Deliberate: the same-batch durability rule
 * (P1) forbids deferring the clear, and a partial invalidate would
 * leave the shadow bitmap diverged from the authoritative copy.
 */
int rtier_promote_shadow_write_invalidate(struct rtier_metadata *zmd,
					  struct dm_zone *dzone,
					  unsigned int chunk, bool preflight,
					  struct rtier_bitmap_pins *pins)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int shadow_id;
	struct dm_zone *szone = NULL;

	if (!rtier_is_cache(dzone))
		return 0;

	/*
	 * The shadow must stay coherent for as long as a take can consume
	 * it: rtier_promote_shadow_take() is deliberately NOT gated by the
	 * switch state (the drain window must still consume existing
	 * shadows), so this invalidation may not be gated either. With the
	 * old rtier_shadow_eff_local() gate, turning tier_shadow /
	 * tier_enable to 0 left a window (the drain is lazy: up to one scan
	 * period, 400s by default) in which a write diverged the cache copy
	 * from the shadow; the next reclaim demotion then took the stale
	 * shadow (zero-writeback eviction) and the write was lost. The
	 * SUSPEND bit is not a reason to skip either: a demotion running
	 * before the reclaim quiesce can still take the entry. The NULL
	 * guard is mandatory now - the old gate covered it through the
	 * degraded case.
	 */
	if (!promote->shadow)
		return 0;

	spin_lock(&promote->lock);
	shadow_id = rtier_shadow_get(promote->shadow, chunk);
	if (shadow_id != RTIER_SHADOW_UNMAPPED) {
		szone = rtier_get(zmd, shadow_id);
		/*
		 * P2: pin the shadow bitmap inside the promote->lock
		 * critical section, AFTER the lookup and BEFORE any table
		 * consumption. A pin failure must return before any shadow
		 * state changes (the table entry stays, no invals, no
		 * held--): pinning after the consumption would let a failed
		 * pin leave the entry cleared with the bitmap still valid -
		 * the reset would bring back a zone with valid bits into the
		 * free pool. The pin ordering also excludes the "shadow
		 * removed and re-created" ID race (reap and commit run on
		 * the worker side).
		 */
		if (preflight &&
		    !rtier_bitmap_pins_acquire(zmd, szone, 0, pins)) {
			spin_unlock(&promote->lock);
			return -EAGAIN;
		}
		rtier_shadow_put(promote->shadow, chunk,
				 RTIER_SHADOW_UNMAPPED);
		rtier_shadow_set_disk(zmd, chunk, RTIER_SHADOW_UNMAPPED);
		if (szone) {
			rtier_activate_zone(szone);
			list_move_tail(&szone->link, &promote->shadow_reset);
			promote->held--;
		} else {
			WARN_ON_ONCE(1);
		}
		promote->invals++;
	}
	spin_unlock(&promote->lock);

	if (szone) {
		rtier_shadow_removal_invalidate(zmd, szone, pins);
		rtier_shadow_reset_kick(zmd);
	}

	return 0;
}

/*
 * Per-bio access-pattern observation: the shadow hit-rate counters
 * (cache side), the SMR hit counters (miss side), heat, and the ghost
 * single-read promotion trigger.
 *
 * Called EXACTLY ONCE per bio that completed a chunk mapping: the
 * worker calls it right after rtier_get_chunk_mapping() returned a
 * zone; the inline fast path calls it after rtier_handle_*() returned
 * without -EAGAIN and before rtier_put_chunk_mapping(). It must not be
 * called from the mapping path or from a defer path - a bio handed
 * back to the worker would otherwise be observed twice (the defer
 * replay bug this split fixes).
 *
 * No map lock is required: the counters and the heat array are
 * WRITE_ONCE (benign race), the ghost table has promote->lock, and the
 * promote worker re-verifies the mapping under map_lock before acting
 * on a request (a stale observation is benign, same as the lockless
 * read path always did). The caller must hold an active reference on
 * dzone (a mapped zone) so it cannot be reclaimed while observed.
 *
 * Cache-resident chunks only feed the shadow hit-rate observation:
 * reads/writes are counted regardless of tier_enable or the degrade
 * state (benign race) so that the "how often would a shadow have
 * helped" data exists even on a target that never enabled tiering.
 * Discards are counted by rtier_promote_discard_observed() from the
 * target discard path. The interpretation is
 * (writes + discards) / (reads + writes + discards) = shadow loss
 * rate over a settle window.
 *
 * SMR-resident chunks keep the heat/ghost paths: reads and writes
 * both heat - a write to an already-mapped SMR chunk does not create
 * a cache mapping (it goes to a buffer zone or straight to the write
 * pointer), and a repeatedly partially written SMR chunk is exactly
 * the high-cost pattern a promotion fixes. The heat bump is lock-free
 * (benign race). Discard and write-zeroes are not access-pattern
 * signals and never heat. Ghost: a read hit on a non-promoting,
 * non-cooling entry marks it promoting (the table entry is the queue
 * element: zero allocation) and submits the worker.
 */
void rtier_promote_bio_observe(struct rtier_metadata *zmd,
			       struct dm_zone *dzone, unsigned int chunk,
			       enum req_op op)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int s;

	/* Only reads and writes are access-pattern signals. */
	if (op != REQ_OP_READ && op != REQ_OP_WRITE)
		return;

	if (rtier_is_cache(dzone)) {
		/*
		 * Cache-resident accesses heat too, so the heat map becomes
		 * a global (SSD + SMR) access-frequency scale. That is what
		 * lets the in-band swap veto compare "hottest SMR" against
		 * "coldest SSD". Same gate and lock-free bump as the SMR
		 * branch below.
		 */
		if (rtier_promote_heat_eff(promote))
			WRITE_ONCE(promote->heat[chunk],
				   rtier_heat_bump(READ_ONCE(promote->heat[chunk])));

		/* Shadow hit-rate observation: unconditional. */
		if (op == REQ_OP_READ)
			WRITE_ONCE(promote->obs_reads,
				   READ_ONCE(promote->obs_reads) + 1);
		else
			WRITE_ONCE(promote->obs_writes,
				   READ_ONCE(promote->obs_writes) + 1);
		return;
	}

	/*
	 * SMR-resident hit (the miss side of the cache hit rate): count it
	 * unconditionally, before the degraded/tier-enable early return,
	 * so the hit-rate denominator is independent of the tiering switch
	 * state. Benign-race WRITE_ONCE, like obs_*.
	 */
	if (op == REQ_OP_READ)
		WRITE_ONCE(promote->smr_reads,
			   READ_ONCE(promote->smr_reads) + 1);
	else
		WRITE_ONCE(promote->smr_writes,
			   READ_ONCE(promote->smr_writes) + 1);

	if (promote->degraded || !rtier_tier_enable(zmd))
		return;

	if (rtier_promote_heat_eff(promote)) {
		unsigned int heat = READ_ONCE(promote->heat[chunk]);

		WRITE_ONCE(promote->heat[chunk], rtier_heat_bump(heat));
	}

	if (op != REQ_OP_READ)
		return;
	if (!rtier_promote_ghost_eff(promote))
		return;

	/*
	 * Check the suspend bit under promote->lock so it is ordered with
	 * rtier_promote_quiesce()'s set: a check outside the lock could pass
	 * just before the quiesce sets the bit, and the arm below (delay 0)
	 * would then enqueue the worker after the quiesce's flush.
	 */
	spin_lock(&promote->lock);
	if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags)) {
		spin_unlock(&promote->lock);
		return;
	}
	s = rtier_ghost_lookup(promote->ghost, chunk);
	if (s != RTIER_GHOST_TABLE_SIZE) {
		struct rtier_ghost_entry *e = &promote->ghost[s];
#ifdef CONFIG_RTIER_TRACE
		u64 req_id = e->req.request_id;
		u64 req_sid = e->req.trace_session_id;
		u64 req_gen = e->req.trace_generation;
#endif

		if (e->flags & RTIER_GHOST_PROMOTING) {
			/* already queued: no double submit */
			promote->ghost_hit_promoting++;
			spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
			/* Emit outside promote->lock: the trace state lock is
			 * a different lock class and must not nest inside the
			 * promotion hot-path lock. */
			rtier_trace_promote_bound(zmd, req_id, req_sid, req_gen,
					    chunk, 0, 0, 0,
					    READ_ONCE(promote->heat[chunk]), 0,
					    0, DMRT_PA_GHOST_SKIP_PROMOTING,
					    DMRT_ORIGIN_GHOST,
					    DMRT_REASON_QUEUED, 0);
#endif
			return;
		}
		if (rtier_ghost_in_cooldown(e, jiffies)) {
			/* cooldown: skip, no submit */
			promote->ghost_hit_cooldown++;
			spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
			rtier_trace_promote_bound(zmd, req_id, req_sid, req_gen,
					    chunk, 0, 0, 0,
					    READ_ONCE(promote->heat[chunk]), 0,
					    0, DMRT_PA_GHOST_SKIP_COOLDOWN,
					    DMRT_ORIGIN_GHOST,
					    DMRT_REASON_COOLDOWN, 0);
#endif
			return;
		}
		/* Clear an expired cooldown lazily and re-trigger. */
		if (e->cooldown_ts)
			e->cooldown_ts = 0;
		e->flags |= RTIER_GHOST_PROMOTING;
		e->req.retry_active = 0;
		e->req.retry_eintr = 0;
		e->req.copy_block = 0;
		e->req.next_ts = 0;
		e->req.target = RTIER_PROMOTE_UNMAPPED;
		e->req.copy_wp = 0;
		e->req.copy_weight = 0;
		e->req.force = 0;
#ifdef CONFIG_RTIER_TRACE
		e->req.request_id = rtier_trace_new_request(zmd);
		req_id = e->req.request_id;
		(void)rtier_trace_session_get(zmd, &req_sid, &req_gen);
		e->req.trace_session_id = req_sid;
		e->req.trace_generation = req_gen;
#endif
		promote->submits++;
		spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_promote_bound(zmd, req_id, req_sid, req_gen,
					  chunk, 0, 0, 0,
					  READ_ONCE(promote->heat[chunk]), 0,
					  0, DMRT_PA_GHOST_SUBMIT,
					  DMRT_ORIGIN_GHOST,
					  DMRT_REASON_GHOST, 0);
#endif
		mod_delayed_work(promote->wq, &promote->work, 0);
		return;
	}
	spin_unlock(&promote->lock);
}

/*
 * Ghost entry for a demoted chunk, called from the reclaim demotion
 * success path with the map lock held, after the mapping switched to
 * the sequential zone. The caller passes only cache-source demotions
 * (rtier_reclaim_rnd_data() is only ever reached for a cache dzone;
 * the rnd data class is dead, so there is no other
 * demotion source). Disabled switches short-circuit: pushing
 * would only waste table slots.
 */
void rtier_promote_push(struct rtier_metadata *zmd, unsigned int chunk)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int s;

	if (promote->degraded || !rtier_tier_enable(zmd))
		return;
	if (!rtier_promote_ghost_eff(promote))
		return;

	spin_lock(&promote->lock);
	s = rtier_ghost_insert(promote->ghost, chunk, jiffies);
	if (s == RTIER_GHOST_TABLE_SIZE)
		/* Probe window all promoting: the entry was dropped.
		 * Counted so that ghost table saturation (demotion
		 * storms) is visible instead of a silent black hole. */
		promote->ghost_drops++;
	spin_unlock(&promote->lock);
}

/*
 * Cache-side shadow lookup and shadow bitmap partial sync hook, called
 * from the target discard path (rtier_handle_discard()) BEFORE the
 * cache bitmap invalidation. The caller counts the discard in the
 * unconditional shadow hit-rate observation with
 * rtier_promote_discard_observed() after this function returned
 * without -EAGAIN (a P4 pin failure defers the bio; the worker replay
 * counts instead, so the inline attempt must not). A discard
 * does NOT kill the shadow itself - a mixed workload would lose every
 * shadow instantly - it mirrors the deleted blocks into the shadow
 * bitmap so that a later zero-writeback eviction cannot resurrect
 * them (the highest-value correctness point of the design).
 *
 * The lookup and the pin are atomic (same promote->lock critical
 * section, P2): a concurrent pressure reap or drain clears the entry
 * first and the reset worker refuses the pinned zone, so a late
 * activate can never invalidate a zone that was already reset and
 * reallocated to another chunk. Returns the pinned shadow zone, or
 * NULL when the chunk has no shadow (or the mechanism is off). The
 * caller then holds the flush lock across the cache bitmap
 * invalidation and the shadow bitmap invalidation, so both land in
 * the same flush batch (P1), and finishes with
 * rtier_promote_cache_discard_end().
 */
struct dm_zone *rtier_promote_cache_discard(struct rtier_metadata *zmd,
					    unsigned int chunk,
					    bool preflight,
					    struct rtier_bitmap_pins *pins)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int shadow_id;
	struct dm_zone *szone = NULL;

	/*
	 * Same coherence rule as the write invalidation in
	 * rtier_promote_shadow_write_invalidate(): the take is not gated
	 * by the switch state, so the discard mirror may not be either -
	 * otherwise a discard landing in the switch-off drain window would
	 * be resurrected by the next zero-writeback eviction. The NULL
	 * guard is mandatory (degraded ctr: the old gate covered it).
	 */
	if (!promote->shadow)
		return NULL;

	spin_lock(&promote->lock);
	shadow_id = rtier_shadow_get(promote->shadow, chunk);
	if (shadow_id != RTIER_SHADOW_UNMAPPED) {
		szone = rtier_get(zmd, shadow_id);
		if (szone) {
			/*
			 * P4: pin the shadow
			 * bitmap BEFORE the activation, so a cold
			 * shadow bitmap hands the bio to the worker
			 * with no shadow state touched. The pin runs
			 * inside the promote->lock critical section
			 * (lookup -> pin atomicity, same discipline
			 * as P2); the full zone range covers the
			 * partial range the caller will invalidate.
			 */
			if (preflight &&
			    !rtier_bitmap_pins_acquire(zmd, szone, 0,
						       pins)) {
				spin_unlock(&promote->lock);
				return ERR_PTR(-EAGAIN);
			}
			rtier_activate_zone(szone);
		}
	}
	spin_unlock(&promote->lock);

	return szone;
}

/*
 * Count a cache-resident discard in the unconditional shadow hit-rate
 * observation. Called from rtier_handle_discard() exactly once per
 * non-deferred discard, after rtier_promote_cache_discard() returned
 * without -EAGAIN (or when the deferred worker replay reaches the same
 * point). A P4 preflight defer returns before this call, so the inline
 * attempt does not count and the bio is counted exactly once.
 * Benign-race WRITE_ONCE, like the other observation counters.
 */
void rtier_promote_discard_observed(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	WRITE_ONCE(promote->obs_discards,
		   READ_ONCE(promote->obs_discards) + 1);
}

/*
 * Finish the discard sync: invalidate the discarded range in the
 * shadow bitmap (the authoritative copy's bitmap was invalidated by
 * the caller inside the same flush-lock section) and release the pin.
 *
 * Returns the invalidation error: the authoritative bitmap was
 * already cleared by the caller, so a shadow-side -EIO must NOT be
 * swallowed - reporting success would let a later eviction read the
 * shadow bitmap and resurrect the deleted blocks (the P1 batch is
 * torn). The caller propagates the error to the bio; a retried
 * discard re-attempts the sync. The pin is released here either way
 * (the discard aborts on error).
 */
int rtier_promote_cache_discard_end(struct rtier_metadata *zmd,
				    struct dm_zone *szone,
				    sector_t chunk_block,
				    unsigned int nr_blocks,
				    struct rtier_bitmap_pins *pins)
{
	int ret;

	ret = rtier_invalidate_blocks(zmd, szone, chunk_block, nr_blocks,
				      pins);
	if (ret)
		DMERR_LIMIT("(%s): shadow zone %u discard bitmap sync "
			    "failed, err %d",
			    rtier_metadata_label(zmd), szone->id, ret);
	rtier_deactivate_zone(szone);

	return ret;
}

/*
 * Promotion of one request (single flight). Protocol:
 *
 * 0. Gate re-evaluation: the check and the execution are apart (the
 *    decision was taken at submit/scan time, reclaim may have consumed
 *    the cache meanwhile). Refused -> give up, the entry stays (reads
 *    can re-trigger).
 * 1. map_lock: re-verify the mapping. Off the SMR already -> goal
 *    achieved, drop the request. Otherwise lock the zone for reclaim:
 *    - active: bounded retry (retry_active, cap 100) with an HZ/10
 *      backoff deadline; exhausted -> give up, reads re-trigger;
 *    - reclaim-locked: give up, never fight reclaim for the zone.
 * 5. Dispatch: a buffer zone whose valid blocks are before the data
 *    zone write pointer takes the seq_data path (the exported reclaim
 *    merge sequence); an empty / beyond-wp buffer (the reclaim_buf
 *    shape) means the wrong direction - give up. No buffer: allocate
 *    a cache zone WITHOUT the reclaim flag (the reclaim fallback
 *    would relocate SMR -> SMR); allocation failure abandons, no
 *    waiting.
 *    The copy runs through the shared ctx-based loop with a local
 *    sector_t progress (the element field is u32) and the resume
 *    guard snapshots: before every first or resumed copy the source
 *    wp_block/weight are snapshotted; on a resumed copy a changed
 *    snapshot restarts from block 0 (the zone had no reclaim lock in
 *    the backoff gap, a direct write may have appended blocks - the
 *    commit would otherwise validate blocks that were never copied).
 *    Success commits copy -> bitmap transfer -> remap, and defers
 *    the source zone's free/reset to the flush-first reset worker
 *    (rtier_promote_reset_defer): the physical reset must never run
 *    before the commit batch is durable, the same crash-consistency
 *    rule reclaim honours with its per-zone flush in rtier_do_reclaim().
 * 6. -EINTR (TERMINATE interrupt or the debug copy slice): resume
 *    with retry_eintr (cap 3, independent of retry_active) and the
 *    resident target (allocated once, never freed on retries - the
 *    white writes disappear); exhausted -> cooldown (ghost entries:
 *    cooldown_ts + clear promoting atomically under the lock, so a
 *    read can never see "recovered but no cooldown") and free the
 *    target. Other errors: abandon, never retry (the error is not
 *    timing-related).
 *    Every exit path after a successful zone lock unlocks the zone
 *    reclaim bit, except the seq_data success (its commit sequence
 *    unlocks internally - the export contract).
 */
static void rtier_promote_do_request(struct rtier_metadata *zmd,
				     struct rtier_promote_req *req,
				     bool is_ghost, unsigned long now)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int chunk = req->chunk;
	unsigned int target_id;
	struct dm_zone *dzone, *target = NULL;
	struct dm_zone *bzone;
	bool seq_data = false;
	sector_t progress = 0;
	int ret = 0;
#ifdef CONFIG_RTIER_TRACE
	u64 trace_src_bytes = 0;
#endif

	/*
	 * The promote copy throttle now follows the per-target
	 * copy_throttle parameter at runtime (previously frozen at ctr).
	 * The worker is single-flight, so this plain store races no copy;
	 * rtier_copy_throttle() is a READ_ONCE of the param and
	 * rtier_copy_throttle_start() reads ctx->throttle with READ_ONCE.
	 */
	promote->copy_ctx.throttle = rtier_copy_throttle(zmd);

#ifdef CONFIG_RTIER_TRACE
	rtier_trace_promote_bound(zmd, req->request_id,
				  req->trace_session_id, req->trace_generation,
				  chunk, RTIER_PROMOTE_UNMAPPED,
			    req->target, 0, READ_ONCE(promote->heat[chunk]), 0,
			    req->retry_active + req->retry_eintr,
			    DMRT_PA_START,
			    rtier_promote_req_origin(req, is_ghost),
			    DMRT_REASON_HEAT, 0);
#endif

	/* Step 0: gate re-evaluation. A swap-forced request bypasses the
	 * gate (the in-band swap's promote side: headroom 0 by definition,
	 * the paired demote keeps the move net-zero). */
	if (!req->force && !rtier_promote_gate_open(zmd, NULL)) {
		spin_lock(&promote->lock);
		promote->gated++;
		spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_promote_bound(zmd, req->request_id,
				  req->trace_session_id, req->trace_generation,
				  chunk, RTIER_PROMOTE_UNMAPPED, req->target, 0,
				    READ_ONCE(promote->heat[chunk]), 0,
				    req->retry_active + req->retry_eintr,
				    DMRT_PA_GATE_REJECT,
				    rtier_promote_req_origin(req, is_ghost),
				    DMRT_REASON_GATE, 0);
#endif
		rtier_promote_give_up(zmd, req, is_ghost, true,
				      DMRT_REASON_GATE, true);
		return;
	}

	/* Step 1: mapping re-verification and zone lock. */
	rtier_lock_map(zmd);
	dzone = rtier_promote_chunk_dzone(zmd, chunk);
	if (!dzone || dzone->chunk != chunk || rtier_is_cache(dzone) ||
	    rtier_is_readonly(dzone) || rtier_is_offline(dzone)) {
		/*
		 * Goal achieved by someone else, or the source is a
		 * physically degraded (wp-less) SMR zone: a read-only/offline
		 * source must never be treated as a writable promotion
		 * source and reclaim's rescue direction owns it (copy its
		 * data out into a writable zone). The request was made
		 * redundant. Counted as a give-up so the operator can
		 * tell this (benign) path from the other ones. A
		 * resident target can still be held here (a -EINTR
		 * backoff round): the finish path only drops the entry,
		 * so release the target first - leaking it would shrink
		 * the cache for good, silently (no counter observes it).
		 * Free under the already-held map_lock, with the same
		 * promote->lock nesting order as the allocation path.
		 */
		spin_lock(&promote->lock);
		target_id = req->target;
		req->target = RTIER_PROMOTE_UNMAPPED;
		spin_unlock(&promote->lock);
		if (target_id != RTIER_PROMOTE_UNMAPPED) {
			target = rtier_get(zmd, target_id);
			if (target)
				rtier_free_zone(zmd, target);
		}
		rtier_unlock_map(zmd);
		spin_lock(&promote->lock);
		promote->gave_up++;
		spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_promote_bound(zmd, req->request_id,
					  req->trace_session_id,
					  req->trace_generation, chunk,
					  RTIER_PROMOTE_UNMAPPED, target_id, 0,
					  READ_ONCE(promote->heat[chunk]), 0,
					  req->retry_active + req->retry_eintr,
					  DMRT_PA_GIVE_UP,
					  rtier_promote_req_origin(req,
								   is_ghost),
					  DMRT_REASON_OTHER, 0);
#endif
		rtier_promote_finish(zmd, req, is_ghost, false);
		return;
	}
	if (!rtier_lock_zone_reclaim(dzone)) {
		rtier_unlock_map(zmd);
		if (rtier_is_active(dzone)) {
			/* Step 2: active zone, bounded retry. */
			/*
			 * Suspend is a trace session boundary: the request
			 * stays queued and is not terminal in this session
			 * (docs/tracepoint.md 6.2); do not invent a GIVE_UP.
			 */
			if (test_bit(RTIER_PROMOTE_SUSPEND_BIT,
				     &promote->flags))
				return;
			spin_lock(&promote->lock);
			if (req->retry_active >= RTIER_GHOST_ACTIVE_RETRIES) {
				/* Step 4: retries exhausted: the chunk
				 * is under sustained read pressure,
				 * promotion is delayed until it subsides
				 * (the entry stays, reads re-trigger).
				 * Counted so that "throttled by read
				 * pressure" is visible online. */
				promote->gave_up++;
				spin_unlock(&promote->lock);
				rtier_promote_give_up(zmd, req, is_ghost,
						      true, DMRT_REASON_ACTIVE,
						      true);
				return;
			}
			req->retry_active++;
			req->next_ts = now + HZ / 10;
			promote->retries++;
#ifdef CONFIG_RTIER_TRACE
			{
				u64 rid = req->request_id;
				u64 sid = req->trace_session_id;
				u64 gen = req->trace_generation;
				u16 retry = req->retry_active;

				spin_unlock(&promote->lock);
				rtier_trace_promote_bound(zmd, rid, sid, gen,
					chunk, RTIER_PROMOTE_UNMAPPED, 0, 0,
					READ_ONCE(promote->heat[chunk]), 0,
					retry, DMRT_PA_RETRY,
					rtier_promote_req_origin(req,
								 is_ghost),
					DMRT_REASON_ACTIVE, 0);
				return;
			}
#else
			spin_unlock(&promote->lock);
			return;
#endif
		}
		/* Step 3: reclaim holds the zone, do not fight it. */
		spin_lock(&promote->lock);
		promote->gave_up++;
		spin_unlock(&promote->lock);
		rtier_promote_give_up(zmd, req, is_ghost, true,
				      DMRT_REASON_RECLAIM, true);
		return;
	}

	/* Step 5: dispatch under map_lock. */
	bzone = dzone->bzone;
	if (bzone) {
		sector_t first = 0;
		struct dm_zone *resident;

		/*
		 * A resident target can never be used by the bzone
		 * paths (the seq_data merge takes the buffer, the
		 * buffer-shape give-up abandons): release it before the
		 * dispatch. Without this the seq_data success would
		 * leak it - the finish path only drops the entry, and
		 * the free paths (give_up / cooldown / drain) never run
		 * on this success branch. Under map_lock, promote->lock
		 * order matches the allocation path above.
		 */
		spin_lock(&promote->lock);
		target_id = req->target;
		req->target = RTIER_PROMOTE_UNMAPPED;
		spin_unlock(&promote->lock);
		if (target_id != RTIER_PROMOTE_UNMAPPED) {
			resident = rtier_get(zmd, target_id);
			if (resident)
				rtier_free_zone(zmd, resident);
		}

		/*
		 * Destination shape changed: the previous round copied into the
		 * resident cache target, this round merges into the chunk's
		 * buffer zone. Any saved progress belongs to the released
		 * target - the buffer zone never received [0, progress) and the
		 * seq_data commit marks the source bitmap from block 0 - so
		 * restart the copy.
		 */
		spin_lock(&promote->lock);
		req->copy_block = 0;
		spin_unlock(&promote->lock);

		ret = rtier_first_valid_block(zmd, bzone, &first);
		if (ret < 0 || ret == 0 || first >= dzone->wp_block) {
			/*
			 * Buffer-shape (valid blocks empty or after the
			 * write pointer): promoting would merge the
			 * buffer back into the SMR zone - the wrong
			 * direction. Give up this round (counted: this
			 * is the "wrong direction" give-up path).
			 * Unreachable for a software sequential source
			 * (it writes direct and never has a bzone).
			 */
			rtier_unlock_map(zmd);
			spin_lock(&promote->lock);
			promote->gave_up++;
			spin_unlock(&promote->lock);
			rtier_promote_give_up(zmd, req, is_ghost, true,
					      DMRT_REASON_OTHER, true);
			goto out_unlock;
		}
		/* seq_data shape: merge into the cache buffer zone. */
		seq_data = true;
		target = bzone;
	} else if (req->target == RTIER_PROMOTE_UNMAPPED) {
		/*
		 * Allocate a cache zone explicitly without the reclaim
		 * flag: the reclaim fallback semantics (cross-device
		 * retry, then the reserved sequential zones) would turn
		 * this promotion into an SMR -> SMR relocation. NULL
		 * abandons this round - never wait for cache zones the
		 * front writes are waiting for too.
		 */
		target = rtier_alloc_zone(zmd, 0, RTIER_ALLOC_CACHE);
		if (!target) {
			rtier_unlock_map(zmd);
			spin_lock(&promote->lock);
			promote->alloc_fail++;
			spin_unlock(&promote->lock);
			rtier_promote_give_up(zmd, req, is_ghost, true,
					      DMRT_REASON_OTHER, true);
			goto out_unlock;
		}
		spin_lock(&promote->lock);
		req->target = target->id;
		spin_unlock(&promote->lock);
	} else {
		target = rtier_get(zmd, req->target);
		if (!target) {
			spin_lock(&promote->lock);
			req->target = RTIER_PROMOTE_UNMAPPED;
			/* The resident target vanished: count the give-up
			 * (rtier_promote_give_up() does not - every caller
			 * does). */
			promote->gave_up++;
			spin_unlock(&promote->lock);
			rtier_unlock_map(zmd);
			rtier_promote_give_up(zmd, req, is_ghost, true,
					      DMRT_REASON_OTHER, true);
			goto out_unlock;
		}
	}
	rtier_unlock_map(zmd);

	/*
	 * Resume guard: snapshot (or re-check) the source wp/weight
	 * before the copy. Also snapshot the u32 progress into the
	 * sector_t the shared copy loop takes. For a software sequential
	 * source wp_block is always 0, so the wp comparison is inert and
	 * the weight comparison alone carries the guard.
	 */
	spin_lock(&promote->lock);
	progress = req->copy_block;
	/*
	 * A software sequential source writes direct: an in-place overwrite
	 * of an already-valid block sets no new bitmap bit (rtier_validate_
	 * blocks() adds only newly set bits) and never advances the software
	 * write pointer, so both guarded quantities stay put. Resuming would
	 * skip [0, progress) and the commit would transfer the whole source
	 * bitmap onto a copy that predates the overwrite - silent loss of
	 * the acked write once the source is reset. Disable resumption for
	 * those sources.
	 */
	if (progress == 0 || rtier_is_seq_soft(dzone) ||
	    dzone->wp_block != req->copy_wp ||
	    rtier_weight(dzone) != req->copy_weight) {
		req->copy_block = 0;
		req->copy_wp = dzone->wp_block;
		req->copy_weight = rtier_weight(dzone);
		progress = 0;
	}
	spin_unlock(&promote->lock);

#ifdef CONFIG_RTIER_TRACE
	/* Save the source data volume before any commit invalidates its
	 * bitmap: both MAP_PUBLISHED paths must report the copied bytes, not
	 * the post-invalidate zero weight. */
	trace_src_bytes = (u64)rtier_weight(dzone) << RTIER_BLOCK_SHIFT;
#endif
	if (seq_data)
		ret = rtier_reclaim_seq_data(&promote->copy_ctx, dzone,
					     &progress);
	else
		ret = rtier_reclaim_copy(&promote->copy_ctx, dzone, target,
					 &progress);

	if (!seq_data && ret == 0) {
		/*
		 * Commit: copy -> (flush lock) -> bitmap transfer ->
		 * remap, with the source zone's free/reset deferred to
		 * the flush-first reset worker (rtier_promote_reset_defer):
		 * the physical reset of the freed SMR zone must not
		 * precede the durability of this batch, so no discard
		 * interaction either.
		 *
		 * Shadow creation (direct path, sequential source,
		 * mechanism on): instead of invalidating and freeing
		 * the source zone, keep it as the chunk's redundant SMR
		 * copy - the eviction later switches back to it with
		 * zero write-back. The creation order is unmap first,
		 * then restore the chunk anchor, then list_add (P5:
		 * rtier_unmap_zone() clears zone->chunk and does
		 * list_del_init, so adding the zone to shadow_list
		 * before the unmap would be undone, and the anchor must
		 * be re-set after the unmap cleared it). The shadow
		 * table mblk is dirtied in the same flush batch as the
		 * map switch (both inside the flush lock here).
		 */
		rtier_lock_flush(zmd);
		ret = rtier_copy_valid_blocks(zmd, dzone, target);
		if (!ret) {
			rtier_lock_map(zmd);
			rtier_unmap_zone(zmd, dzone);
			rtier_unlock_zone_reclaim(dzone);
			if (rtier_shadow_eff_local(zmd) &&
			    rtier_is_any_seq(dzone)) {
				spin_lock(&promote->lock);
				dzone->chunk = chunk;
				rtier_shadow_put(promote->shadow, chunk,
						 dzone->id);
				rtier_shadow_set_disk(zmd, chunk, dzone->id);
				list_add_tail(&dzone->link,
					      &promote->shadow_list);
				promote->held++;
				spin_unlock(&promote->lock);
			} else {
				/*
				 * Promote-commit ordering: never
				 * free/reset the source zone inline.
				 * The batch that remaps the chunk onto
				 * the SSD target (and clears the source
				 * bitmap) is not durable yet - a crash
				 * between the physical reset and the
				 * next metadata flush would leave the
				 * on-disk mapping pointing at a zeroed
				 * zone and silently destroy acked data.
				 * Park the zone on the flush-first
				 * reset queue instead (map_lock is held
				 * here, the context
				 * rtier_promote_reset_defer() expects).
				 *
				 * The bitmap clear itself can fail (the
				 * bitmap mblock read errors on a dying
				 * device): check the return like the
				 * shadow removal path does. On failure
				 * the reset/free must NOT proceed - the
				 * shadow discipline (never reset a zone
				 * whose bitmap clear did not land, never
				 * return it to the free lists with a
				 * stale bitmap) applies to the promote
				 * source too. The commit itself stays
				 * valid (the data was copied and
				 * validated onto the SSD target, the
				 * remap below switches the chunk over);
				 * the source zone is instead quarantined
				 * off every list - neither reset nor
				 * freed this session, reclaimed by the
				 * metadata teardown. Its on-disk residue
				 * (unmapped, bitmap weight > 0) is
				 * swept by the next mount, whose reset
				 * cannot hit live data.
				 */
				int iret = rtier_invalidate_blocks(zmd, dzone, 0,
						rtier_zone_nr_blocks(zmd),
						NULL);

				if (iret) {
					DMERR_LIMIT("(%s): source zone %u "
						    "bitmap invalidation "
						    "failed, err %d - zone "
						    "quarantined (never "
						    "reset/freed)",
						    rtier_metadata_label(zmd),
						    dzone->id, iret);
				} else {
					rtier_promote_reset_defer(zmd, dzone);
				}
			}
			rtier_map_zone(zmd, target, chunk);
#ifdef CONFIG_RTIER_TRACE
			rtier_trace_promote_bound(zmd, req->request_id,
					  req->trace_session_id,
					  req->trace_generation, chunk,
					  dzone->id, target->id,
					  trace_src_bytes,
					  READ_ONCE(promote->heat[chunk]), 0,
					    req->retry_active + req->retry_eintr,
					    DMRT_PA_MAP_PUBLISHED,
					    rtier_promote_req_origin(req,
								     is_ghost),
					    DMRT_REASON_HEAT, 0);
#endif
			rtier_unlock_map(zmd);
		}
		rtier_unlock_flush(zmd);
	}

	if (ret == 0) {
#ifdef CONFIG_RTIER_TRACE
		/* The direct path emits MAP_PUBLISHED in its commit block
		 * above; the seq_data merge path commits inside
		 * rtier_reclaim_seq_data() and must report the same terminal
		 * outcome here. */
		if (seq_data)
			rtier_trace_promote_bound(zmd, req->request_id,
					  req->trace_session_id,
					  req->trace_generation, chunk,
					  dzone->id, target->id,
					  trace_src_bytes,
					  READ_ONCE(promote->heat[chunk]), 0,
					  req->retry_active + req->retry_eintr,
					  DMRT_PA_MAP_PUBLISHED,
					  rtier_promote_req_origin(req,
								   is_ghost),
					  DMRT_REASON_HEAT, 0);
#endif
		/* Success: seq_data unlocked the zone in its commit
		 * sequence, the direct case unlocked it above. Record the
		 * migration for the per-chunk cooldown. */
		rtier_migrate_record(zmd, chunk, RTIER_MIGRATE_DIR_IN);
		rtier_promote_finish(zmd, req, is_ghost, true);
		return;
	}

	/* Failure paths: the zone is still reclaim-locked (the seq_data
	 * contract unlocks only on success). */
	if (ret == -EINTR) {
		spin_lock(&promote->lock);
		promote->aborts++;
		req->copy_block = progress;
		spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
		rtier_trace_promote_bound(zmd, req->request_id,
					  req->trace_session_id,
					  req->trace_generation, req->chunk,
					  req->target, 0, 0,
					  READ_ONCE(promote->heat[req->chunk]),
					  0, req->retry_active + req->retry_eintr,
					  DMRT_PA_ABORT,
					  rtier_promote_req_origin(req,
								   is_ghost),
					  DMRT_REASON_EINTR, -EINTR);
#endif
		if (test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags)) {
			/* Suspended: leave the request queued, resume
			 * picks it up (the round-end check prevents the
			 * re-arm). No terminal trace record in this
			 * session: suspend is a trace session boundary
			 * (docs/tracepoint.md 6.2). */
			rtier_lock_map(zmd);
			rtier_unlock_zone_reclaim(dzone);
			rtier_unlock_map(zmd);
			return;
		}
		spin_lock(&promote->lock);
		if (req->retry_eintr >= RTIER_GHOST_EINTR_RETRIES) {
			/* Exhausted: cooldown (ghost) / drop (cand). */
#ifdef CONFIG_RTIER_TRACE
			u64 rid = req->request_id;
			u64 sid = req->trace_session_id;
			u64 gen = req->trace_generation;
			u16 retry = req->retry_active + req->retry_eintr;
			u8 origin = rtier_promote_req_origin(req, is_ghost);
#endif
			promote->cooldowns++;
			target_id = req->target;
			if (is_ghost) {
				struct rtier_ghost_entry *e =
					(struct rtier_ghost_entry *)req;

				/*
				 * Use the current time, not the worker-entry
				 * `now`: the copy that just failed -EINTR may
				 * have taken longer than the cooldown window,
				 * which would make the deadline already expired
				 * and defeat the anti-duplicate cooldown.
				 */
				e->cooldown_ts =
					rtier_promote_ghost_cooldown_until(jiffies);
				e->flags = 0;
				e->req.retry_active = 0;
				e->req.retry_eintr = 0;
				e->req.copy_block = 0;
				e->req.next_ts = 0;
				e->req.target = RTIER_PROMOTE_UNMAPPED;
				e->req.copy_wp = 0;
				e->req.copy_weight = 0;
			} else {
				req->chunk = RTIER_PROMOTE_UNMAPPED;
				req->retry_active = 0;
				req->retry_eintr = 0;
				req->copy_block = 0;
				req->next_ts = 0;
				req->target = RTIER_PROMOTE_UNMAPPED;
				req->copy_wp = 0;
				req->copy_weight = 0;
			}
			spin_unlock(&promote->lock);
#ifdef CONFIG_RTIER_TRACE
			/* Every STARTed request needs a terminal record:
			 * the cooldown/drop path is not allowed to leave
			 * the trace with only the trailing ABORT (or
			 * RETRY) and no outcome. */
			rtier_trace_promote_bound(zmd, rid, sid, gen,
				chunk, RTIER_PROMOTE_UNMAPPED, target_id, 0,
				READ_ONCE(promote->heat[chunk]), 0, retry,
				DMRT_PA_GIVE_UP, origin,
				DMRT_REASON_EINTR, 0);
#endif
			/* Give the resident target back (map_lock). */
			rtier_promote_free_target_id(zmd, target_id);
			rtier_lock_map(zmd);
			rtier_unlock_zone_reclaim(dzone);
			rtier_unlock_map(zmd);
			return;
		}
		/* Resumable backoff: the target stays resident. */
		req->retry_eintr++;
		req->next_ts = now + HZ / 10;
		promote->retries++;
#ifdef CONFIG_RTIER_TRACE
		{
			u64 rid = req->request_id;
			u64 sid = req->trace_session_id;
			u64 gen = req->trace_generation;
			u16 retry = req->retry_eintr;

			spin_unlock(&promote->lock);
			rtier_trace_promote_bound(zmd, rid, sid, gen,
				chunk, RTIER_PROMOTE_UNMAPPED, 0, 0,
				READ_ONCE(promote->heat[chunk]), 0, retry,
				DMRT_PA_RETRY,
				rtier_promote_req_origin(req, is_ghost),
				DMRT_REASON_EINTR, 0);
		}
#else
		spin_unlock(&promote->lock);
#endif
		rtier_lock_map(zmd);
		rtier_unlock_zone_reclaim(dzone);
		rtier_unlock_map(zmd);
		return;
	}

	/* Generic error: abandon, never retry. Rate-limited kernel log
	 * (DMDEBUG is compiled out with CONFIG_DM_DEBUG off and the
	 * operator must be able to see that promotion keeps failing)
	 * plus the promote_err counter for the status segment. */
	spin_lock(&promote->lock);
	promote->promote_err++;
	spin_unlock(&promote->lock);
	DMERR_LIMIT("(%s): Chunk %u promotion failed, err %d",
		    rtier_metadata_label(zmd), chunk, ret);
	rtier_promote_give_up(zmd, req, is_ghost, true,
			      DMRT_REASON_OTHER, true);
	rtier_lock_map(zmd);
	rtier_unlock_zone_reclaim(dzone);
	rtier_unlock_map(zmd);
	return;

out_unlock:
	rtier_lock_map(zmd);
	rtier_unlock_zone_reclaim(dzone);
	rtier_unlock_map(zmd);
}

/*
 * Initialization. Any failure degrades to "promotion disabled" and
 * never fails the target load: promotion is off by default and the
 * legacy behaviour must not ride on its initialization. All paths
 * check the degrade bit first, so a partially-initialized promote can
 * release everything right here. The ghost table (embedded in the
 * promote struct, part of the metadata allocation) needs no extra
 * allocation.
 */
void rtier_promote_ctr(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned long period;

	/*
	 * Empty ghost slots are the 0xFF sentinel layout, and so are
	 * the empty candidate queue slots (a zeroed slot would read
	 * as "chunk 0 queued" - chunk 0 is a legal id). The sentinel
	 * invariant must hold for the whole lifetime of the struct
	 * (the degrade path returns before any allocation, and the
	 * status counters still walk both queues): initialize it
	 * before the first fallible step.
	 */
	memset(promote->ghost, 0xff, sizeof(promote->ghost));
	memset(promote->heat_cands, 0xff, sizeof(promote->heat_cands));

	spin_lock_init(&promote->lock);
	INIT_DELAYED_WORK(&promote->work, rtier_promote_work);
	INIT_DELAYED_WORK(&promote->scan_work, rtier_promote_scan);
	INIT_DELAYED_WORK(&promote->shadow_reset_work, rtier_shadow_reset_work);
	INIT_LIST_HEAD(&promote->shadow_list);
	INIT_LIST_HEAD(&promote->shadow_reset);

	/*
	 * Promote copy class is an engine constant for the whole lifetime
	 * of the struct: set it before the first fallible step so the
	 * degrade paths below (which return before the io_client/buf
	 * allocation) still report PROMOTE class in the qos status segment,
	 * not the kzalloc zero (USER class, throttle 0). The throttle is
	 * initialised from the per-target copy_throttle here and refreshed
	 * per request by rtier_promote_do_request().
	 */
	promote->copy_ctx.qos_class = RTIER_QOS_PROMOTE;
	promote->copy_ctx.throttle = rtier_copy_throttle(zmd);

	/*
	 * Shadow array: per-chunk source zone id, 0xFF = none (the
	 * sentinel discipline: a zeroed array would read as "zone 0
	 * shadows every chunk"). kvzalloc/kvfree like the heat array.
	 *
	 * Degrade-path interaction: every failure branch below runs
	 * rtier_shadow_normalize(sync=true) while the array is still
	 * alive (accept needs promote->shadow non-NULL) and frees it
	 * only afterwards. Shadows accepted on those paths stay on
	 * shadow_list with no consumer for the rest of this degraded
	 * session (worker/scan early-return on degraded and the dtr
	 * frees the metadata without walking the lists): a
	 * session-level SMR capacity shrink, not a leak - the on-disk
	 * entries are kept and the next mount re-accepts them. No
	 * UAF: the take hook has a NULL guard and the dtr
	 * early-returns before touching the lists.
	 */
	promote->shadow = kvcalloc(rtier_nr_chunks(zmd),
				   sizeof(unsigned int), GFP_KERNEL);
	if (!promote->shadow) {
		promote->degraded = true;
		rtier_shadow_normalize(zmd, true);
		return;
	}
	memset(promote->shadow, 0xff,
	       rtier_nr_chunks(zmd) * sizeof(unsigned int));

	promote->heat = kvcalloc(rtier_nr_chunks(zmd), sizeof(u16),
				 GFP_KERNEL);
	if (!promote->heat) {
		promote->degraded = true;
		rtier_shadow_normalize(zmd, true);
		kvfree(promote->shadow);
		promote->shadow = NULL;
		return;
	}

	/* Migration cooldown arrays. kvcalloc zeroes them:
	 * migrate_last 0 = never migrated, migrate_dir 0 = NONE. */
	promote->migrate_last = kvcalloc(rtier_nr_chunks(zmd),
					 sizeof(unsigned long), GFP_KERNEL);
	if (!promote->migrate_last)
		goto err_cooldown;
	promote->migrate_dir = kvcalloc(rtier_nr_chunks(zmd),
					sizeof(u8), GFP_KERNEL);
	if (!promote->migrate_dir)
		goto err_cooldown;

	/* Promote copy engine: own dm_io client + bounce buffer + token
	 * bucket (see struct rtier_copy_ctx). */
	promote->copy_ctx.io_client = dm_io_client_create();
	if (IS_ERR(promote->copy_ctx.io_client)) {
		promote->copy_ctx.io_client = NULL;
		goto err_cooldown;
	}
	promote->copy_ctx.buf =
		vmalloc(RTIER_COPY_BUF_BLOCKS << RTIER_BLOCK_SHIFT);
	if (!promote->copy_ctx.buf)
		goto err_cooldown;
	promote->copy_ctx.buf_blocks = RTIER_COPY_BUF_BLOCKS;

	promote->wq = alloc_ordered_workqueue("rtier_pwq_%s", WQ_MEM_RECLAIM,
					     rtier_metadata_label(zmd));
	if (!promote->wq)
		goto err_cooldown;

	/*
	 * Mount-time shadow normalization (§3.3): accepts the shadows
	 * whose four conditions hold and queues the rest (and any
	 * orphan residue) for the reset.
	 */
	rtier_shadow_normalize(zmd, false);

	period = (unsigned long)rtier_tier_age_period_norm(
			rtier_tier_heat_age_period(zmd)) * HZ;
	queue_delayed_work(promote->wq, &promote->scan_work, period);
	return;

err_cooldown:
	promote->degraded = true;
	rtier_shadow_normalize(zmd, true);
	kvfree(promote->migrate_dir);
	promote->migrate_dir = NULL;
	kvfree(promote->migrate_last);
	promote->migrate_last = NULL;
	kvfree(promote->heat);
	promote->heat = NULL;
	kvfree(promote->shadow);
	promote->shadow = NULL;
	if (promote->copy_ctx.buf) {
		vfree(promote->copy_ctx.buf);
		promote->copy_ctx.buf = NULL;
	}
	if (promote->copy_ctx.io_client) {
		dm_io_client_destroy(promote->copy_ctx.io_client);
		promote->copy_ctx.io_client = NULL;
	}
}

/*
 * Teardown. quiesce first, release later: set the suspend bit, cancel
 * the timer entries (both works are single handles), flush the in-
 * flight worker, only then destroy the client, the workqueue and the
 * heat array. The resident target zones are NOT freed here: the
 * metadata is about to be destroyed with them (the drain's free loop
 * is a runtime triage path only - do not copy it). Must run before
 * rtier_dtr_metadata().
 *
 * The reset queue is drained here, after the flush_workqueue: the
 * caller (rtier_dtr) must have run rtier_flush_metadata() before
 * invoking this, so every zone still parked on shadow_reset has its
 * unmap durable and the drain's free (physical reset) cannot precede
 * the durability of the batch that released it - the promote-commit
 * ordering rule. A graceful remove landing in the commit-to-pop
 * window would otherwise strand durable-unmapped zones with wp > 0 on
 * the next mount's free lists. Zones the in-flight worker had already
 * popped are reset by the worker itself (its per-zone flush + free
 * complete even after the suspend bit is set); this loop only sees the
 * un-popped tail. The ctr-error caller (no flush ran, nothing ever
 * committed) finds the queue empty except for mount-normalization
 * orphans, whose reset is safe without a flush (their data is
 * redundant and their disk state is already unmapped).
 */
/*
 * Quiesce the promotion timer entries. The suspend bit is set under
 * promote->lock so a concurrent arm (rtier_promote_rearm/requeue, which
 * take the same lock) is ordered against it, then every timer entry is
 * cancelled and the in-flight worker flushed. The second cancel round is
 * required: a worker that read the bit before it was set can arm its
 * timer between the first cancel and the flush, and flush_workqueue()
 * waits only for queued/running work, not for a pending delayed timer -
 * without the round the timer would survive into destroy_workqueue()
 * and fire against the freed workqueue. Does not clear the bit; the
 * caller re-arms via rtier_promote_resume().
 */
static void rtier_promote_quiesce(struct rtier_promote *promote)
{
	spin_lock(&promote->lock);
	set_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags);
	spin_unlock(&promote->lock);

	cancel_delayed_work_sync(&promote->work);
	cancel_delayed_work_sync(&promote->scan_work);
	cancel_delayed_work_sync(&promote->shadow_reset_work);
	if (promote->wq)
		flush_workqueue(promote->wq);

	cancel_delayed_work_sync(&promote->work);
	cancel_delayed_work_sync(&promote->scan_work);
	cancel_delayed_work_sync(&promote->shadow_reset_work);
}

void rtier_promote_dtr(struct rtier_metadata *zmd, bool reset_durable)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	struct dm_zone *zone;

	if (!promote->wq && !promote->copy_ctx.io_client && !promote->heat &&
	    !promote->shadow && !promote->migrate_last)
		return;

	rtier_promote_quiesce(promote);

	/*
	 * Requests still queued here are dropped without a per-request
	 * GIVE_UP record; dtr/target removal is a trace session boundary
	 * (docs/tracepoint.md 6.2). The trace teardown happens after this
	 * in the target destructor.
	 */

	/* Drain the reset queue (see the comment above). */
	while ((zone = list_first_entry_or_null(&promote->shadow_reset,
						struct dm_zone, link))) {
		spin_lock(&promote->lock);
		list_del_init(&zone->link);
		spin_unlock(&promote->lock);
		if (!reset_durable)
			continue;
		rtier_lock_map(zmd);
		/* A failed bitmap invalidation leaves a pin behind. */
		if (rtier_lock_zone_reclaim(zone)) {
			zone->chunk = RTIER_MAP_UNMAPPED;
			rtier_unlock_zone_reclaim(zone);
			rtier_free_zone(zmd, zone);
		}
		rtier_unlock_map(zmd);
	}

	dm_io_client_destroy(promote->copy_ctx.io_client);
	destroy_workqueue(promote->wq);
	kvfree(promote->heat);
	promote->heat = NULL;
	kvfree(promote->shadow);
	promote->shadow = NULL;
	kvfree(promote->migrate_dir);
	promote->migrate_dir = NULL;
	kvfree(promote->migrate_last);
	promote->migrate_last = NULL;
	vfree(promote->copy_ctx.buf);
	promote->copy_ctx.buf = NULL;
	promote->copy_ctx.io_client = NULL;
	promote->wq = NULL;
}

/*
 * Suspend: quiesce the engine (rtier_promote_quiesce()). The bit blocks
 * new submissions (bio path, scan enqueue) and self re-arms, the cancels
 * remove the pending timer entries (flush_workqueue only waits for
 * queued items, not timer entries), the flush waits for an in-flight
 * copy/remap, and the second cancel round catches an arm that raced the
 * first. The flush may wait out one whole-zone copy (TASK_UNINTERRUPTIBLE
 * wait_on_bit_io) - the same property reclaim has today.
 */
void rtier_promote_suspend(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	if (!promote->wq)
		return;

	rtier_promote_quiesce(promote);
}

/*
 * Resume: clear the suspend bit, re-arm the scan at the normal period
 * and kick the promotion worker immediately for the requests that
 * stayed queued through the suspend (they keep their position, ghost
 * entries and candidate slots alike).
 */
void rtier_promote_resume(struct rtier_metadata *zmd)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned long period;

	if (!promote->wq)
		return;

	clear_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags);
	period = (unsigned long)rtier_tier_age_period_norm(
			rtier_tier_heat_age_period(zmd)) * HZ;
	queue_delayed_work(promote->wq, &promote->scan_work, period);
	mod_delayed_work(promote->wq, &promote->work, 0);
	/* Zones left on the reset queue by the suspend resume their
	 * asynchronous drain. */
	if (!list_empty(&promote->shadow_reset))
		queue_work(promote->wq, &promote->shadow_reset_work.work);
}

/*
 * Observability snapshot for rtier_status(). Counters are read under
 * promote->lock; the ghost count and the queue-nonempty flag come
 * from one table/cand pass under the same lock. emitted tells the
 * caller whether to print the segment: the master switch is on, or
 * any state is non-initial (degraded, a non-empty queue or any
 * nonzero counter) - a target that was enabled and turned off again
 * (drain left counters behind) stays visible, a never-enabled target
 * does not emit.
 */
void rtier_promote_status(struct rtier_metadata *zmd,
			  struct rtier_promote_status *st)
{
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned long long ghost = 0, queued = 0, resident = 0;
	bool queue_nonempty = false;
	unsigned int i;

	memset(st, 0, sizeof(*st));

	spin_lock(&promote->lock);
	st->scans = promote->scans;
	st->moved = promote->moved;
	st->submits = promote->submits;
	st->retries = promote->retries;
	st->aborts = promote->aborts;
	st->cooldowns = promote->cooldowns;
	st->gated = promote->gated;
	st->alloc_fail = promote->alloc_fail;
	st->gave_up = promote->gave_up;
	st->promote_err = promote->promote_err;
	st->ghost_drops = promote->ghost_drops;
	st->drained = promote->drained;
	st->gated_scan = promote->gated_scan;
	st->batch_enq_fail = promote->batch_enq_fail;
	st->ghost_hit_promoting = promote->ghost_hit_promoting;
	st->ghost_hit_cooldown = promote->ghost_hit_cooldown;
	st->heat_sum = promote->heat_sum;
	memcpy(st->heat_hist, promote->heat_hist, sizeof(st->heat_hist));
	memcpy(st->heat_top, promote->heat_top, sizeof(st->heat_top));
	st->heat_top_nr = promote->heat_top_nr;
	st->degraded = promote->degraded;
	st->suspended =
		test_bit(RTIER_PROMOTE_SUSPEND_BIT, &promote->flags);
	for (i = 0; i < RTIER_TIER_PROMOTE_QUEUE_MAX; i++) {
		if (promote->heat_cands[i].chunk == RTIER_PROMOTE_UNMAPPED)
			continue;
		queue_nonempty = true;
		queued++;
		if (promote->heat_cands[i].target != RTIER_PROMOTE_UNMAPPED)
			resident++;
	}
	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
		struct rtier_ghost_entry *e = &promote->ghost[i];

		if (e->req.chunk == RTIER_PROMOTE_UNMAPPED ||
		    e->req.chunk == RTIER_PROMOTE_TOMBSTONE)
			continue;
		ghost++;
		if (e->flags & RTIER_GHOST_PROMOTING) {
			queue_nonempty = true;
			queued++;
			if (e->req.target != RTIER_PROMOTE_UNMAPPED)
				resident++;
		}
	}
	spin_unlock(&promote->lock);

	st->ghost = ghost;
	st->queued = queued;
	st->resident = resident;
	st->eff_ghost = rtier_promote_ghost_eff(promote);
	st->eff_heat = rtier_promote_heat_eff(promote);
	st->gate_open = rtier_promote_gate_open(zmd, NULL);

	st->emitted = rtier_tier_enable(zmd) || promote->degraded || queue_nonempty ||
		st->scans || st->moved || st->ghost || st->submits ||
		st->retries || st->aborts || st->cooldowns ||
		st->gated || st->alloc_fail || st->gave_up ||
		st->promote_err || st->ghost_drops || st->drained ||
		st->gated_scan || st->batch_enq_fail ||
		st->ghost_hit_promoting || st->ghost_hit_cooldown;
}

/*
 * Unified migration observability: the append-only
 * "migrate" segment. The promoted counter reuses the promote "moved"
 * counter; swapped / cooldown_skip / no_candidate are the swap-path
 * counters; emergency is the live emergency-mode state.
 */
void rtier_migrate_status(struct rtier_metadata *zmd,
			  struct rtier_migrate_status *st)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	memset(st, 0, sizeof(*st));

	spin_lock(&promote->lock);
	st->promoted = promote->moved;
	st->swapped = promote->swapped;
	st->cooldown_skip = promote->cooldown_skip;
	st->no_candidate = promote->no_candidate;
	st->vetoed = promote->vetoed;
	st->swap_attempts = promote->swap_attempts;
	st->swap_enq_fail = promote->swap_enq_fail;
	st->swap_enq_fail_cache = promote->swap_enq_fail_cache;
	st->swap_enq_fail_reclaim = promote->swap_enq_fail_reclaim;
	st->swap_enq_fail_queued = promote->swap_enq_fail_queued;
	st->swap_enq_fail_full = promote->swap_enq_fail_full;
	st->swap_enq_fail_other = promote->swap_enq_fail_other;
	spin_unlock(&promote->lock);

	/* Copy-engine SSD I/O volume: benign-race counters written by the
	 * single-flight copy workers, so READ_ONCE outside the lock (the
	 * lock above covers only the under-lock cumulative counters). */
	st->ssd_read_sectors = READ_ONCE(promote->ssd_read_sectors);
	st->ssd_write_sectors = READ_ONCE(promote->ssd_write_sectors);

	st->emergency = rtier_migrate_emergency_now(zmd);
	/* Emit whenever the tiering engine is on or any migration happened:
	 * the emergency state is a live signal worth reporting even on an
	 * otherwise-idle target. The ssd counters must be included: demotion
	 * (reclaim) is gated by reclaim_cache_free_hwm, not tier_enable, so
	 * a tier_enable=0 target can still move SSD data and must report
	 * it. */
	st->emitted = rtier_tier_enable(zmd) || st->promoted || st->swapped ||
		st->cooldown_skip || st->no_candidate || st->vetoed ||
		st->swap_attempts || st->swap_enq_fail ||
		st->ssd_read_sectors || st->ssd_write_sectors ||
		st->emergency;
}

/*
 * Per-target heat debugfs dump: the bounded status
 * snapshot cannot hold the full heat array (nr_chunks can be tens of
 * thousands), so dmradm --status --heat reads the complete per-chunk
 * heat from debugfs/dm-rtier/<dm-name>/heat. The read handler walks the
 * heat array lock-free (READ_ONCE, benign race, like the aging scan) and
 * derives each chunk's tier from the dmap lock-free; it never holds
 * map_lock/promote->lock.
 *
 * Lifetime (use-after-free prevention): the open handler takes a
 * debugfs_file_get() reference on the file's data (zmd); debugfs_remove()
 * in dtr blocks until every such reference is released via
 * debugfs_file_put(), so the caller must remove the file BEFORE freeing
 * the heat array in rtier_promote_dtr().
 */
static struct dentry *rtier_heat_debugfs_dir;

static int rtier_heat_show(struct seq_file *m, void *v)
{
	struct rtier_metadata *zmd = m->private;
	unsigned int nr_chunks = rtier_nr_chunks(zmd);
	unsigned int i;

	/* A degraded promote ctr (allocation failure) frees the heat array
	 * and sets it NULL while the target still loads successfully. The
	 * debugfs file is normally not created in that case (see
	 * rtier_heat_debugfs_create), but guard here anyway (defense in
	 * depth): read empty rather than dereference NULL. */
	if (!zmd->migrate.promote.heat)
		return 0;

	for (i = 0; i < nr_chunks; i++) {
		struct rtier_mblock *mblk =
			zmd->map_mblk[i >> RTIER_MAP_ENTRIES_SHIFT];
		struct rtier_map *dmap = mblk->data;
		unsigned int dzone_id = le32_to_cpu(
			READ_ONCE(dmap[i & RTIER_MAP_ENTRIES_MASK].dzone_id));
		unsigned int heat = READ_ONCE(zmd->migrate.promote.heat[i]);
		const char *tier = "unmapped";

		if (dzone_id != RTIER_MAP_UNMAPPED) {
			struct dm_zone *zone = rtier_get(zmd, dzone_id);

			if (zone)
				tier = rtier_is_cache(zone) ? "cache" : "seq";
		}
		seq_printf(m, "chunk %u heat %u tier %s\n", i, heat, tier);
	}

	return 0;
}

static int rtier_heat_open(struct inode *inode, struct file *file)
{
	struct rtier_metadata *zmd;
	int ret;

	/* Take the debugfs file reference first: if the file is being
	 * removed, debugfs_file_get() returns nonzero and we bail out
	 * before touching the data. The data (zmd) is the inode private
	 * pointer passed to debugfs_create_file().
	 *
	 * Kernel-version note: on 7.0.14-12-pve
	 * debugfs_file_get() returns int (0 = ok, nonzero = removing) and
	 * the private data is inode->i_private. On mainline it returns the
	 * void * data and inode->i_private is a struct debugfs_fsdata * -
	 * following mainline here would silently read the wrong pointer.
	 * Re-check this on any kernel rebase. */
	ret = debugfs_file_get(file_dentry(file));
	if (ret)
		return ret;

	zmd = inode->i_private;
	if (!zmd) {
		debugfs_file_put(file_dentry(file));
		return -ENODEV;
	}

	ret = single_open(file, rtier_heat_show, zmd);
	if (ret)
		debugfs_file_put(file_dentry(file));
	return ret;
}

static int rtier_heat_release(struct inode *inode, struct file *file)
{
	debugfs_file_put(file_dentry(file));
	return single_release(inode, file);
}

static const struct file_operations rtier_heat_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_heat_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= rtier_heat_release,
};

/*
 * Last in-band swap decision (observability): the swap
 * branch's outcome + the candidate/victim heat it was decided on, so the
 * operator can tell "swapped" from "vetoed" from "enqueue failed" from
 * "no candidate" and see how close a vetoed swap was.
 */
static int rtier_swap_show(struct seq_file *m, void *v)
{
	struct rtier_metadata *zmd = m->private;
	struct rtier_promote *promote = &zmd->migrate.promote;
	unsigned int candidate, hot, victim, outcome;
	const char *out_str;

	spin_lock(&promote->lock);
	candidate = promote->swap_last_candidate;
	hot = promote->swap_last_hot_heat;
	victim = promote->swap_last_victim_heat;
	outcome = promote->swap_last_outcome;
	spin_unlock(&promote->lock);

	switch (outcome) {
	case RTIER_SWAP_OUT_SWAPPED:
		out_str = "swapped";
		break;
	case RTIER_SWAP_OUT_VETOED:
		out_str = "vetoed";
		break;
	case RTIER_SWAP_OUT_ENQ_FAIL:
		out_str = "enq-fail";
		break;
	case RTIER_SWAP_OUT_NO_CAND:
		out_str = "no-candidate";
		break;
	default:
		out_str = "none";
		break;
	}

	seq_printf(m, "candidate %u hot-heat %u victim-heat %u outcome %s\n",
		   candidate, hot, victim, out_str);
	return 0;
}

static int rtier_swap_open(struct inode *inode, struct file *file)
{
	struct rtier_metadata *zmd;
	int ret;

	ret = debugfs_file_get(file_dentry(file));
	if (ret)
		return ret;

	zmd = inode->i_private;
	if (!zmd) {
		debugfs_file_put(file_dentry(file));
		return -ENODEV;
	}

	ret = single_open(file, rtier_swap_show, zmd);
	if (ret)
		debugfs_file_put(file_dentry(file));
	return ret;
}

static const struct file_operations rtier_swap_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_swap_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= rtier_heat_release,
};

int rtier_heat_debugfs_init(void)
{
	rtier_heat_debugfs_dir = debugfs_create_dir("dm-rtier", NULL);
	if (IS_ERR(rtier_heat_debugfs_dir))
		return PTR_ERR(rtier_heat_debugfs_dir);

	return 0;
}

void rtier_heat_debugfs_exit(void)
{
	debugfs_remove_recursive(rtier_heat_debugfs_dir);
	rtier_heat_debugfs_dir = NULL;
}

struct dentry *rtier_heat_debugfs_create(struct rtier_metadata *zmd,
					 const char *name)
{
	struct dentry *dir;

	if (IS_ERR_OR_NULL(rtier_heat_debugfs_dir))
		return NULL;

	/* A degraded promote ctr (allocation failure) leaves the heat
	 * array NULL while the target still loads: do not create the heat
	 * file, its reader would dereference NULL (rtier_heat_show guards
	 * too, defense in depth). */
	if (!zmd->migrate.promote.heat)
		return NULL;

	/* Per-target subdirectory so the file is
	 * debugfs/dm-rtier/<dm-name>/heat (matches the --heat reader). */
	dir = debugfs_create_dir(name, rtier_heat_debugfs_dir);
	if (IS_ERR_OR_NULL(dir))
		return dir;

	debugfs_create_file("heat", 0444, dir, zmd, &rtier_heat_fops);
	/* Last swap decision: candidate/hot/victim/outcome. */
	debugfs_create_file("swap", 0444, dir, zmd, &rtier_swap_fops);

	return dir;
}

void rtier_heat_debugfs_remove(struct dentry *d)
{
	if (!IS_ERR_OR_NULL(d))
		debugfs_remove_recursive(d);
}

struct dentry *rtier_debugfs_root(void)
{
	return rtier_heat_debugfs_dir;
}

/*
 * Per-target parameter snapshot for the "param" status segment.
 * Plain READ_ONCE reads of the target's own parameter
 * copies (the same benign-race convention as every other runtime
 * getter); no locks, always emitted by the caller. The three debug
 * hooks stay global and are deliberately absent here.
 */
void rtier_params_status(struct rtier_metadata *zmd,
			 struct rtier_params_status *st)
{
	memset(st, 0, sizeof(*st));

	st->tier_enable = rtier_tier_enable(zmd);
	st->tier_promote_ghost = rtier_tier_promote_ghost(zmd);
	st->tier_promote_heat = rtier_tier_promote_heat(zmd);
	st->tier_shadow = rtier_tier_shadow(zmd);
	st->tier_shadow_pressure = rtier_tier_shadow_pressure(zmd);
	st->tier_promote_free_hwm = rtier_tier_promote_free_hwm(zmd);
	st->tier_promote_heat_min = rtier_tier_promote_heat_min(zmd);
	st->migrate_batch = rtier_migrate_batch(zmd);
	st->tier_heat_age_period = rtier_tier_heat_age_period(zmd);
	st->reclaim_cache_free_hwm = rtier_reclaim_cache_free_hwm(zmd);
	st->reclaim_heartbeat = rtier_reclaim_heartbeat(zmd);
	st->migrate_emergency_free_hwm = rtier_migrate_emergency_free_hwm(zmd);
	st->discard_batch_count = rtier_discard_batch_count(zmd);
	st->ckpt_disable = rtier_ckpt_disable(zmd) ? 1 : 0;
	st->ckpt_interval_ms = rtier_ckpt_interval_ms(zmd);
	st->lru_throttle_hz = rtier_lru_throttle_hz(zmd);
	st->flush_period = rtier_flush_period(zmd);
	st->copy_throttle = rtier_copy_throttle(zmd);
	st->swap_heat_margin = rtier_swap_heat_margin(zmd);
}

/*
 * Shadow observability snapshot for rtier_status(). The observation
 * counters (cache-side read/write/discard hits) are always reported
 * by the caller: they are the unconditional hit-rate source and
 * accumulate without any switch. The shadow segment itself (held
 * level, the eviction/invalidation/reap counters and the effective
 * switch state) is emitted when the master switch is on or any shadow
 * state is non-initial, so a target that was enabled and drained
 * again stays visible and a never-enabled target does not emit.
 */
void rtier_shadow_status(struct rtier_metadata *zmd,
			 struct rtier_shadow_status *st)
{
	struct rtier_promote *promote = &zmd->migrate.promote;

	memset(st, 0, sizeof(*st));

	st->obs_reads = READ_ONCE(promote->obs_reads);
	st->obs_writes = READ_ONCE(promote->obs_writes);
	st->obs_discards = READ_ONCE(promote->obs_discards);
	st->smr_reads = READ_ONCE(promote->smr_reads);
	st->smr_writes = READ_ONCE(promote->smr_writes);

	spin_lock(&promote->lock);
	st->held = promote->held;
	st->evictions = promote->evictions;
	st->invals = promote->invals;
	st->reaped = promote->reaped;
	st->poisoned = promote->poisoned;
	spin_unlock(&promote->lock);

	st->eff = rtier_shadow_eff_local(zmd);

	st->emitted = rtier_tier_enable(zmd) || st->held || st->evictions ||
		st->invals || st->reaped || st->poisoned;
}

void rtier_promote_params_ctr(struct rtier_metadata *zmd)
{
	rtier_tier_enable_set(zmd, tier_enable);
	rtier_tier_promote_ghost_set(zmd, tier_promote_ghost);
	rtier_tier_promote_heat_set(zmd, tier_promote_heat);
	rtier_tier_shadow_set(zmd, tier_shadow);
	rtier_tier_shadow_pressure_set(zmd, tier_shadow_pressure);
	rtier_tier_promote_free_hwm_set(zmd, tier_promote_free_hwm);
	rtier_tier_promote_heat_min_set(zmd, tier_promote_heat_min);
	rtier_migrate_batch_set(zmd, migrate_batch);
	rtier_tier_heat_age_period_set(zmd, tier_heat_age_period);
	rtier_swap_heat_margin_set(zmd, swap_heat_margin);
}

/*
 * Per-target parameter dispatcher. Returns 0 on success, -EINVAL when
 * the value is not a valid unsigned integer and -ENODEV when the name
 * is not a known parameter (the two failure modes the ctr distinguishes
 * in its error message).
 */
int rtier_param_set(struct rtier_metadata *zmd, const char *name,
		    const char *value)
{
	unsigned int v;

	if (kstrtouint(value, 10, &v))
		return -EINVAL;

	if (!strcmp(name, "tier_enable"))
		rtier_tier_enable_set(zmd, v);
	else if (!strcmp(name, "tier_promote_ghost"))
		rtier_tier_promote_ghost_set(zmd, v);
	else if (!strcmp(name, "tier_promote_heat"))
		rtier_tier_promote_heat_set(zmd, v);
	else if (!strcmp(name, "tier_shadow"))
		rtier_tier_shadow_set(zmd, v);
	else if (!strcmp(name, "tier_shadow_pressure"))
		rtier_tier_shadow_pressure_set(zmd, v);
	else if (!strcmp(name, "tier_promote_free_hwm"))
		rtier_tier_promote_free_hwm_set(zmd, v);
	else if (!strcmp(name, "tier_promote_heat_min"))
		rtier_tier_promote_heat_min_set(zmd, v);
	else if (!strcmp(name, "migrate_batch"))
		rtier_migrate_batch_set(zmd, v);
	else if (!strcmp(name, "tier_heat_age_period"))
		rtier_tier_heat_age_period_set(zmd, v);
	else if (!strcmp(name, "reclaim_cache_free_hwm"))
		rtier_reclaim_cache_free_hwm_set(zmd, v);
	else if (!strcmp(name, "reclaim_heartbeat"))
		rtier_reclaim_heartbeat_set(zmd, v);
	else if (!strcmp(name, "migrate_emergency_free_hwm"))
		rtier_migrate_emergency_free_hwm_set(zmd, v);
	else if (!strcmp(name, "discard_batch_count"))
		rtier_discard_batch_count_set(zmd, v);
	else if (!strcmp(name, "ckpt_disable"))
		rtier_ckpt_disable_set(zmd, v != 0);
	else if (!strcmp(name, "ckpt_interval_ms"))
		rtier_ckpt_interval_ms_set(zmd, v);
	else if (!strcmp(name, "lru_throttle_hz"))
		rtier_lru_throttle_hz_set(zmd, v);
	else if (!strcmp(name, "flush_period"))
		rtier_flush_period_set(zmd, v);
	else if (!strcmp(name, "copy_throttle"))
		rtier_copy_throttle_set(zmd, v);
	else if (!strcmp(name, "swap_heat_margin"))
		rtier_swap_heat_margin_set(zmd, v);
	else
		return -ENODEV;

	return 0;
}
