/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Heat map aging, promotion scheduling and parameter normalization
 * arithmetic (tiering). Shared between the kernel module
 * (dm-rtier-promote.c / dm-rtier-reclaim.c, GPL-2.0-only) and the
 * userspace unit tests (tests/unit, GPL-3.0-or-later), hence the dual
 * licence: the kernel cannot include GPL-3.0-only code and the tools
 * cannot include GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_TIER_HEAT_H
#define DM_RTIER_TIER_HEAT_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

#include "dm-rtier-tier-ghost.h"

/*
 * Heat-map scan candidates: the aging pass keeps the top
 * RTIER_TIER_SCAN_MAXCAND hottest chunks in this fixed staging array
 * (min-element replacement). This is a scan-time scratch capacity, NOT
 * the promotion request queue: the request queue is the
 * heat_cands[RTIER_TIER_PROMOTE_QUEUE_MAX] array the verified
 * candidates are written into. The two constants must never be merged.
 */
#define RTIER_TIER_SCAN_MAXCAND		32
#define RTIER_TIER_PROMOTE_QUEUE_MAX	16

/*
 * Per-chunk heat is u16 (0..RTIER_HEAT_MAX). The observability snapshot
 * heat-hist uses RTIER_HEAT_HIST_BUCKETS power-law buckets over that
 * range (m=0.3):
 *
 *   n_k = (1 + (65536^0.3 - 1) * k / 63)^(1/0.3),  k = 0..63
 *
 * Bucket 0 holds heat 0; bucket k (1..63) is
 * [ceil(n_(k-1)), ceil(n_k)-1] clamped to 65535. The integer lower
 * bounds are the table inside rtier_heat_hist_bucket(). heat_top keeps
 * the RTIER_HEAT_TOP_MAX hottest chunks (min-element replacement,
 * threshold >0 to observe the global cold/hot distribution rather than
 * only promotion candidates). The kernel accumulates both in the aging
 * scan's lock-free pass; the userspace parses the fixed token counts
 * from the status string.
 */
#define RTIER_HEAT_MAX			65535U
#define RTIER_HEAT_HIST_BUCKETS		64
#define RTIER_HEAT_TOP_MAX		16

/*
 * Bucket upper search: heat == 0 -> bucket 0; otherwise the bucket is
 * the index of the first lower bound strictly greater than heat, which
 * is exactly the power-law interval above.
 */
static inline unsigned int rtier_heat_hist_bucket(unsigned int heat)
{
	static const unsigned int bounds[RTIER_HEAT_HIST_BUCKETS] = {
	1, 4, 8, 16, 28, 45, 69, 101,
	141, 192, 254, 329, 419, 524, 647, 788,
	950, 1134, 1341, 1574, 1833, 2121, 2439, 2789,
	3173, 3593, 4050, 4546, 5083, 5663, 6288, 6960,
	7680, 8451, 9274, 10153, 11087, 12081, 13135, 14252,
	15434, 16682, 18000, 19389, 20851, 22389, 24004, 25700,
	27477, 29339, 31287, 33324, 35452, 37674, 39991, 42406,
	44922, 47540, 50263, 53093, 56034, 59086, 62253, 65536
	};
	unsigned int lo = 0, hi = RTIER_HEAT_HIST_BUCKETS - 1;

	if (!heat)
		return 0;
	while (lo < hi) {
		unsigned int mid = (lo + hi) / 2;

		if (heat < bounds[mid])
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

/*
 * One top-K staging slot. In the scan candidate queue heat is the aged
 * value used for ranking/swap, while pre_heat is the pre-age value used
 * by trace events. In the observability top[] snapshot both fields hold
 * the pre-age value (pre_heat == heat).
 */
struct rtier_heat_topk {
	unsigned int		chunk;
	unsigned int		heat;
	unsigned int		pre_heat;
};

/*
 * Saturated heat increment: u16 heat saturates at RTIER_HEAT_MAX, never
 * wraps.
 */
static inline unsigned int rtier_heat_bump(unsigned int heat)
{
	return heat >= RTIER_HEAT_MAX ? RTIER_HEAT_MAX : heat + 1;
}

/*
 * Aging: one pass halves the heat.
 */
static inline unsigned int rtier_heat_age(unsigned int heat)
{
	return heat >> 1;
}

/*
 * Candidate heat threshold decision.
 */
static inline bool rtier_heat_above_min(unsigned int heat, unsigned int min)
{
	return heat >= min;
}

/*
 * Top-K staging collection with min-element replacement. An empty slot
 * carries chunk == RTIER_PROMOTE_UNMAPPED. Returns false when the
 * candidate was dropped (K == 0 or below the current minimum and the
 * array is full). The array is NOT heat-sorted: slots fill in scan
 * order and later candidates replace the current minimum in place, so a
 * caller's reverse traversal is a stable, reproducible order, not a
 * strict hottest-first order.
 *
 * heat is the value compared for admission/replacement (and later used
 * for swap); pre_heat is carried only for trace events and is never
 * compared here.
 */
static inline bool rtier_heat_topk_add_full(struct rtier_heat_topk *cands,
					    unsigned int max,
					    unsigned int chunk,
					    unsigned int heat,
					    unsigned int pre_heat)
{
	unsigned int i, min_i = RTIER_PROMOTE_UNMAPPED;
	unsigned int min_heat = 0;

	if (!max)
		return false;

	for (i = 0; i < max; i++) {
		if (cands[i].chunk == RTIER_PROMOTE_UNMAPPED) {
			cands[i].chunk = chunk;
			cands[i].heat = heat;
			cands[i].pre_heat = pre_heat;
			return true;
		}
		if (min_i == RTIER_PROMOTE_UNMAPPED || cands[i].heat < min_heat) {
			min_i = i;
			min_heat = cands[i].heat;
		}
	}

	if (heat <= min_heat)
		return false;

	cands[min_i].chunk = chunk;
	cands[min_i].heat = heat;
	cands[min_i].pre_heat = pre_heat;

	return true;
}

/* Observability wrapper: heat and pre_heat are both the pre-age value. */
static inline bool rtier_heat_topk_add(struct rtier_heat_topk *cands,
				       unsigned int max,
				       unsigned int chunk, unsigned int heat)
{
	return rtier_heat_topk_add_full(cands, max, chunk, heat, heat);
}

/*
 * Switch short-circuit (two-level AND): the mechanism switch only takes
 * effect when the master tiering switch is on. Shared so that the
 * kernel decision points (bio-path hit, ghost push, scan candidate
 * collection) and the unit tests run the same logic.
 */
static inline bool rtier_tier_ghost_eff(unsigned int enable,
					unsigned int ghost)
{
	return enable && ghost;
}

static inline bool rtier_tier_heat_eff(unsigned int enable, unsigned int heat)
{
	return enable && heat;
}

/*
 * Promotion gate normalization: values above 100 clamp to 100.
 */
static inline unsigned int rtier_promote_hwm_norm(unsigned int hwm)
{
	return hwm > 100 ? 100 : hwm;
}

/*
 * Promotion gate decision: promotion runs while the cache free
 * percentage is at or above the (normalized) mark.
 */
static inline bool rtier_promote_free_ok(unsigned int hwm,
					 unsigned int free_pct)
{
	return free_pct >= rtier_promote_hwm_norm(hwm);
}

/*
 * Aging period normalization: clamp(v, 1, 86400). 0 would make the scan
 * work re-arm at delay 0 (kworker hot spin); a huge u32 value
 * overflows the v * HZ delay multiplication into a tiny delay. Both
 * bounds are hard requirements, and the delay must then be computed in
 * unsigned long ((unsigned long)v * HZ).
 */
static inline unsigned int rtier_tier_age_period_norm(unsigned int v)
{
	if (v < 1)
		return 1;
	if (v > 86400)
		return 86400;

	return v;
}

/*
 * Batch normalization: clamp(v, 1, RTIER_TIER_PROMOTE_QUEUE_MAX). The
 * batch is the per-scan enqueue cap; values above the request queue
 * capacity would write past the heat_cands array.
 */
static inline unsigned int rtier_tier_batch_norm(unsigned int v)
{
	if (v < 1)
		return 1;
	if (v > RTIER_TIER_PROMOTE_QUEUE_MAX)
		return RTIER_TIER_PROMOTE_QUEUE_MAX;

	return v;
}

/*
 * Headroom for one promotion batch: floor((free_pct - reclaim_hwm) x
 * nr_cache / 100). free_pct <= reclaim_hwm yields 0 (the unsigned
 * subtraction must never wrap: with the promote mark below the reclaim
 * mark the hysteresis band overlaps and promotion is simply switched
 * off, no ping-pong can happen). The caller separately disables
 * promotion entirely when reclaim_hwm == 0.
 */
static inline unsigned int rtier_promote_headroom(unsigned int free_pct,
						  unsigned int reclaim_hwm,
						  unsigned int nr_cache)
{
	if (free_pct <= reclaim_hwm)
		return 0;

	return (free_pct - reclaim_hwm) * nr_cache / 100;
}

/*
 * Debug copy-slice isolation: the slice only takes effect when the
 * shared copy loop was given a progress pointer, i.e. for the
 * promotion path. The reclaim call sites always pass NULL and are
 * structurally immune to the slice.
 */
static inline bool rtier_tier_slice_active(unsigned int slice, bool progress)
{
	return slice && progress;
}

/*
 * Round-end self re-arm delay. Unsigned subtraction would wrap on a
 * stale due request (next_ts == 0: 0 - now = ~2^64) and arm the timer
 * almost to infinity, so a due deadline collapses to 0 (immediate
 * re-run; each round consumes one request, a failure pushes its
 * deadline forward, so this converges and does not hot spin).
 */
static inline unsigned long rtier_promote_rearm_delay(
					unsigned long min_next_ts,
					unsigned long now)
{
	if (rtier_tier_time_before_eq(min_next_ts, now))
		return 0;

	return min_next_ts - now;
}

/*
 * Heat-map candidate queue element manipulation (the queue lives in
 * the kernel's struct rtier_promote; the unit tests exercise the same
 * code on a local array).
 */

/* Find the slot of a queued candidate, or max when absent. */
static inline unsigned int rtier_heat_cand_find(
				const struct rtier_promote_req *cands,
				unsigned int max, unsigned int chunk)
{
	unsigned int i;

	for (i = 0; i < max; i++)
		if (cands[i].chunk == chunk)
			return i;

	return max;
}

/*
 * Enqueue a candidate into the first free slot with every per-request
 * field in its defined state (the empty array is zeroed, but a reused
 * slot carries stale retry/resume state). Returns the slot, or max
 * when the queue is full: the candidate is dropped, never overwriting
 * an in-queue request (that would leak its resident target zone).
 */
static inline unsigned int rtier_heat_cand_add(struct rtier_promote_req *cands,
					       unsigned int max,
					       unsigned int chunk)
{
	unsigned int i;

	for (i = 0; i < max; i++) {
		if (cands[i].chunk != RTIER_PROMOTE_UNMAPPED)
			continue;
#ifdef CONFIG_RTIER_TRACE
		cands[i].request_id = 0;
		cands[i].trace_session_id = 0;
		cands[i].trace_generation = 0;
#endif
		cands[i].chunk = chunk;
		cands[i].retry_active = 0;
		cands[i].retry_eintr = 0;
		cands[i].copy_block = 0;
		cands[i].next_ts = 0;
		cands[i].target = RTIER_PROMOTE_UNMAPPED;
		cands[i].copy_wp = 0;
		cands[i].copy_weight = 0;
		cands[i].force = 0;
		return i;
	}

	return max;
}

/*
 * Request queue pick: the first due request (next_ts <= now), the
 * candidate queue first, then the ghost table. A backing-off queue
 * head is skipped, never picked - the worker consumes due requests
 * behind it and the head is re-awoken by the round-end re-arm. The
 * empty-slot check (chunk sentinel) MUST come before the promoting
 * check: the empty ghost table is 0xFF-initialized, so a bare
 * "flags & PROMOTING" is true on every empty slot.
 */
static inline unsigned int rtier_heat_cand_next_due(
				const struct rtier_promote_req *cands,
				unsigned int max, unsigned long now)
{
	unsigned int i;

	for (i = 0; i < max; i++)
		if (cands[i].chunk != RTIER_PROMOTE_UNMAPPED &&
		    rtier_tier_time_after_eq(now, cands[i].next_ts))
			return i;

	return max;
}

static inline unsigned int rtier_ghost_next_due(
				const struct rtier_ghost_entry *t,
				unsigned long now)
{
	unsigned int i;

	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++)
		if (t[i].req.chunk != RTIER_PROMOTE_UNMAPPED &&
		    (t[i].flags & RTIER_GHOST_PROMOTING) &&
		    rtier_tier_time_after_eq(now, t[i].req.next_ts))
			return i;

	return RTIER_GHOST_TABLE_SIZE;
}

/*
 * Wrap-safe minimum of the queued next_ts deadlines (both queues).
 * Returns false when the queue is truly empty - the caller then does
 * not re-arm.
 */
static inline bool rtier_promote_queue_min_next_ts(
				const struct rtier_promote_req *cands,
				unsigned int max,
				const struct rtier_ghost_entry *ghost_t,
				unsigned long *min_ts)
{
	unsigned int i;
	bool any = false;

	for (i = 0; i < max; i++) {
		if (cands[i].chunk == RTIER_PROMOTE_UNMAPPED)
			continue;
		if (!any || rtier_tier_time_before(cands[i].next_ts, *min_ts))
			*min_ts = cands[i].next_ts;
		any = true;
	}
	for (i = 0; i < RTIER_GHOST_TABLE_SIZE; i++) {
		if (ghost_t[i].req.chunk == RTIER_PROMOTE_UNMAPPED ||
		    !(ghost_t[i].flags & RTIER_GHOST_PROMOTING))
			continue;
		if (!any ||
		    rtier_tier_time_before(ghost_t[i].req.next_ts, *min_ts))
			*min_ts = ghost_t[i].req.next_ts;
		any = true;
	}

	return any;
}

#endif /* DM_RTIER_TIER_HEAT_H */
