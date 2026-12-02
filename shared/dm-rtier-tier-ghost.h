/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Ghost promotion table (tiering). Shared between the kernel module
 * (dm-rtier-promote.c, GPL-2.0-only) and the userspace unit tests
 * (tests/unit, GPL-3.0-or-later), hence the dual licence: the kernel
 * cannot include GPL-3.0-only code and the tools cannot include
 * GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. All table operations are lock-free pure functions; the
 * kernel caller serializes them with its own lock (promote->lock).
 * Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_TIER_GHOST_H
#define DM_RTIER_TIER_GHOST_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

/*
 * Table geometry: 512 slots, open addressing with linear probing.
 * Queries, inserts and eviction are all bounded to an 8-slot probe
 * window: a miss outside the window counts as "not present", an
 * eviction only considers entries inside the window.
 */
#define RTIER_GHOST_TABLE_SIZE		512
#define RTIER_GHOST_PROBE_LIMIT		8

/* flags bit 0: the entry is a queued promotion request (in flight). */
#define RTIER_GHOST_PROMOTING		(1u << 0)

/*
 * Empty-slot sentinel for the chunk field and for the resident-target
 * field. Chunk 0 is a legal chunk id, so a zeroed table would read as
 * "chunk 0 present, ts 0": the table is initialised with 0xFF bytes
 * (every field = RTIER_PROMOTE_UNMAPPED) and a free slot is recognised
 * by chunk == RTIER_PROMOTE_UNMAPPED. The value must equal
 * RTIER_MAP_UNMAPPED (UINT_MAX) of the chunk mapping table; a zone id
 * can never take it.
 */
#define RTIER_PROMOTE_UNMAPPED		0xffffffffu
/*
 * Tombstone sentinel for a removed slot (lazy deletion). The open
 * addressing probe must keep scanning past a tombstone (unlike an empty
 * slot, which terminates the probe), so a later entry in the same
 * window stays reachable after an earlier one is removed. Inserts reuse
 * the earliest tombstone before a fresh empty slot. A chunk/zone id can
 * never take either value (UINT_MAX or UINT_MAX-1), and the 0xFF table
 * init only ever produces UNMAPPED, never a tombstone.
 */
#define RTIER_PROMOTE_TOMBSTONE		0xfffffffeu

/* Time constants, in seconds (the kernel multiplies by HZ). */
#define RTIER_GHOST_TTL_MIN_SECS	60
#define RTIER_GHOST_COOLDOWN_SECS	10

/*
 * Bounded retry quotas, per retry kind (independent counters, each
 * kind consumes only its own quota - the two backoff kinds alternate
 * in practice and a shared counter would burn one quota with the
 * other kind's retries). 100 active retries at HZ/10 ~= 10 s of
 * delay polling (reads are us..ms, the refcount drops within a few
 * rounds normally); 3 -EINTR retries: -EINTR means real read traffic
 * is pressing the source zone, endless retries would fight the reads.
 * The -EINTR quota interacts with the resume protocol: the copy
 * resumes from the per-request progress, so 3 retries still make
 * monotonic progress, and the exhaustion cooldown (RTIER_GHOST_
 * COOLDOWN_SECS) bounds the re-trigger rate.
 */
#define RTIER_GHOST_ACTIVE_RETRIES	100
#define RTIER_GHOST_EINTR_RETRIES	3

/*
 * Wrap-safe jiffies-domain comparisons. Equivalent to the kernel's
 * time_after()/time_before() family; shared because every promote
 * decision must use the same arithmetic as the unit tests.
 */
static inline bool rtier_tier_time_after_eq(unsigned long a,
					    unsigned long b)
{
	return (long)(a) - (long)(b) >= 0;
}

static inline bool rtier_tier_time_before(unsigned long a, unsigned long b)
{
	return (long)(b) - (long)(a) > 0;
}

static inline bool rtier_tier_time_before_eq(unsigned long a,
					     unsigned long b)
{
	return (long)(b) - (long)(a) >= 0;
}

/*
 * The per-request field view shared by both queue element kinds: ghost
 * entries (below, with ts/cooldown_ts/flags appended) and the heat-map
 * candidate array (dm-rtier-tier-heat.h). The promotion protocol steps
 * (backoff, resume, retry bookkeeping) operate on this prefix for both.
 *
 * next_ts is the per-request backoff deadline (jiffies, 0 = due);
 * copy_block/copy_wp/copy_weight are the -EINTR resume state: progress
 * (0 = start over), and the source dzone wp_block/weight snapshots
 * guarding the resume (meaningless while copy_block == 0); target is
 * the resident destination zone id (RTIER_PROMOTE_UNMAPPED = none).
 * retry_active (cap 100) and retry_eintr (cap 3) are independent
 * counters: each backoff kind consumes only its own quota.
 */
struct rtier_promote_req {
#ifdef CONFIG_RTIER_TRACE
	unsigned long long	request_id;	/* stable trace/migration id */
	unsigned long long	trace_session_id;
	unsigned long long	trace_generation;
#endif
	unsigned int		chunk;
	unsigned int		retry_active;
	unsigned int		retry_eintr;
	unsigned int		copy_block;
	unsigned long		next_ts;
	unsigned int		target;
	unsigned int		copy_wp;
	unsigned int		copy_weight;
	/*
	 * Swap-forced request: bypass the Step-0 gate
	 * re-evaluation in rtier_promote_do_request() for one promote -
	 * the in-band swap's promote side, where the gate is closed by
	 * definition (headroom 0) but the paired demote keeps the move
	 * net-zero. Set only by the scan's swap branch; never on ghost
	 * requests.
	 */
	unsigned int		force;
};

struct rtier_ghost_entry {
	struct rtier_promote_req	req;
	unsigned long		ts;		/* insertion time (jiffies) */
	unsigned long		cooldown_ts;	/* cooldown deadline (jiffies, 0 = none) */
	unsigned int		flags;		/* RTIER_GHOST_PROMOTING */
};

/*
 * Open-addressing probe: returns the table slot holding chunk (found)
 * or the first empty slot in the probe window (not found), or
 * RTIER_GHOST_TABLE_SIZE when the window contains neither. Tombstone
 * slots (removed entries) are skipped so a later entry in the window
 * stays reachable after an earlier one is removed. The window never
 * crosses the table end (the table size is a power of two, the mask
 * wraps around).
 */
static inline unsigned int rtier_ghost_probe(const struct rtier_ghost_entry *t,
					     unsigned int chunk)
{
	unsigned int i, slot = chunk & (RTIER_GHOST_TABLE_SIZE - 1);

	for (i = 0; i < RTIER_GHOST_PROBE_LIMIT; i++) {
		unsigned int s = (slot + i) & (RTIER_GHOST_TABLE_SIZE - 1);

		if (t[s].req.chunk == chunk)
			return s;	/* found */
		if (t[s].req.chunk == RTIER_PROMOTE_TOMBSTONE)
			continue;	/* removed slot: keep probing */
		if (t[s].req.chunk == RTIER_PROMOTE_UNMAPPED)
			return s;	/* empty: not found / insert point */
	}

	return RTIER_GHOST_TABLE_SIZE;
}

/* Lookup: slot index, or RTIER_GHOST_TABLE_SIZE when absent. */
static inline unsigned int rtier_ghost_lookup(const struct rtier_ghost_entry *t,
					      unsigned int chunk)
{
	unsigned int s = rtier_ghost_probe(t, chunk);

	if (s == RTIER_GHOST_TABLE_SIZE || t[s].req.chunk == RTIER_PROMOTE_UNMAPPED)
		return RTIER_GHOST_TABLE_SIZE;

	return s;
}

/*
 * Ghost entry TTL, in seconds: max(60, 2 x aging period). The 60 s
 * floor decouples entry expiry from a shortened aging period (tests
 * shrink it to 1 s; the entries must outlive the cooldown protocol
 * window).
 */
static inline unsigned int rtier_ghost_ttl_secs(unsigned int period_secs)
{
	unsigned int ttl = 2 * period_secs;

	return ttl < RTIER_GHOST_TTL_MIN_SECS ? RTIER_GHOST_TTL_MIN_SECS : ttl;
}

/*
 * Entry expiry: ts + ttl_jiffies in the past. ttl_jiffies comes from
 * rtier_ghost_ttl_secs() * HZ on the kernel side; the unit tests pass
 * explicit jiffies-domain values.
 */
static inline bool rtier_ghost_expired(const struct rtier_ghost_entry *e,
				       unsigned long now,
				       unsigned long ttl_jiffies)
{
	return rtier_tier_time_before_eq(e->ts + ttl_jiffies, now);
}

/*
 * Cooldown state: rtier_tier_time_before(now, cooldown_ts) means the
 * entry is inside its cooldown window (hits must skip it).
 */
static inline bool rtier_ghost_in_cooldown(const struct rtier_ghost_entry *e,
					   unsigned long now)
{
	return e->cooldown_ts && rtier_tier_time_before(now, e->cooldown_ts);
}

/*
 * Initialise a fresh entry with every field in its defined state. The
 * empty table is memset to 0xFF (cooldown_ts == RTIER_PROMOTE_UNMAPPED,
 * retry counters == RTIER_PROMOTE_UNMAPPED), which is NOT the defined
 * state of an occupied slot (0 = no cooldown / fresh request / copy
 * from the start), so the full field init is mandatory - a missed field
 * leaves a new entry with a ~4.29e9 s cooldown or exhausted retries.
 */
static inline void rtier_ghost_entry_init(struct rtier_ghost_entry *e,
					  unsigned int chunk,
					  unsigned long now)
{
#ifdef CONFIG_RTIER_TRACE
	e->req.request_id = 0;
	e->req.trace_session_id = 0;
	e->req.trace_generation = 0;
#endif
	e->req.chunk = chunk;
	e->req.retry_active = 0;
	e->req.retry_eintr = 0;
	e->req.copy_block = 0;
	e->req.next_ts = 0;
	e->req.target = RTIER_PROMOTE_UNMAPPED;
	e->req.copy_wp = 0;
	e->req.copy_weight = 0;
	e->req.force = 0;
	e->ts = now;
	e->cooldown_ts = 0;
	e->flags = 0;
}

/*
 * Insert (or refresh) an entry. Returns the slot, or
 * RTIER_GHOST_TABLE_SIZE when the entry was dropped (probe window full
 * of promoting entries). Semantics:
 *
 * - existing entry: refresh (ts and the per-request fields reset)
 *   unless it is promoting - a promoting entry is an in-flight request
 *   that may hold a resident target zone and resume state, overwriting
 *   it would leak the zone and lose progress, so the insert is a no-op
 *   (the request already covers "promote this chunk");
 * - free slot in the window: initialise it (a tombstone is reused
 *   before a fresh empty slot);
 * - window full: evict the OLDEST NON-PROMOTING entry (only it is
 *   safe to drop); when every entry in the window is promoting the new
 *   entry is dropped - best effort, the next demotion re-inserts it.
 */
static inline unsigned int rtier_ghost_insert(struct rtier_ghost_entry *t,
					      unsigned int chunk,
					      unsigned long now)
{
	unsigned int i, slot = chunk & (RTIER_GHOST_TABLE_SIZE - 1);
	unsigned int s = rtier_ghost_probe(t, chunk);
	unsigned int reuse = RTIER_GHOST_TABLE_SIZE;
	unsigned int oldest = RTIER_GHOST_TABLE_SIZE;
	unsigned long oldest_ts = 0;

	if (s != RTIER_GHOST_TABLE_SIZE && t[s].req.chunk == chunk) {
		if (t[s].flags & RTIER_GHOST_PROMOTING)
			return s;	/* no-op, entry is queued */
		rtier_ghost_entry_init(&t[s], chunk, now);
		return s;
	}

	/*
	 * No existing entry in the window: reuse the earliest tombstone,
	 * else the first empty slot, else evict the oldest non-promoting
	 * entry (window full of real entries).
	 */
	for (i = 0; i < RTIER_GHOST_PROBE_LIMIT; i++) {
		unsigned int c = (slot + i) & (RTIER_GHOST_TABLE_SIZE - 1);

		if (t[c].req.chunk == RTIER_PROMOTE_TOMBSTONE) {
			if (reuse == RTIER_GHOST_TABLE_SIZE)
				reuse = c;
			continue;
		}
		if (t[c].req.chunk == RTIER_PROMOTE_UNMAPPED) {
			if (reuse == RTIER_GHOST_TABLE_SIZE)
				reuse = c;
			break;
		}
		if (!(t[c].flags & RTIER_GHOST_PROMOTING) &&
		    (oldest == RTIER_GHOST_TABLE_SIZE ||
		     rtier_tier_time_before(t[c].ts, oldest_ts))) {
			oldest = c;
			oldest_ts = t[c].ts;
		}
	}

	if (reuse != RTIER_GHOST_TABLE_SIZE) {
		rtier_ghost_entry_init(&t[reuse], chunk, now);
		return reuse;
	}
	if (oldest == RTIER_GHOST_TABLE_SIZE)
		return RTIER_GHOST_TABLE_SIZE;	/* all promoting: drop */

	rtier_ghost_entry_init(&t[oldest], chunk, now);
	return oldest;
}

/*
 * Remove an entry: returns false when the chunk is not present. The
 * slot is marked with the tombstone sentinel (lazy deletion), never
 * emptied: an empty slot would terminate the probe and hide any later
 * entry in the same window.
 */
static inline bool rtier_ghost_remove(struct rtier_ghost_entry *t,
				      unsigned int chunk)
{
	unsigned int s = rtier_ghost_probe(t, chunk);

	if (s == RTIER_GHOST_TABLE_SIZE || t[s].req.chunk != chunk)
		return false;

	t[s].req.chunk = RTIER_PROMOTE_TOMBSTONE;
	t[s].flags = 0;

	return true;
}

#endif /* DM_RTIER_TIER_GHOST_H */
