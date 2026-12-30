/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Unified migration direction (TODO: 合并迁移管理器). Pure C shared
 * between the kernel module (GPL-2.0-only) and the userspace unit tests
 * (GPL-3.0-or-later), hence the dual licence: the kernel cannot include
 * GPL-3.0-only code and the tools cannot include GPL-2.0-only code.
 *
 * The migration manager arbitrates two time scales - the fast
 * event-driven reclaim (SSD -> SMR) and the slow periodic promote /
 * swap (SMR -> SSD) - and this file is the single source of truth for
 * the NET direction both consult. Phase 1 introduces the shared
 * computation only; the two call sites still keep their own budgets,
 * locks and triggers.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_MIGRATE_DIR_H
#define DM_RTIER_MIGRATE_DIR_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

#include "dm-rtier-tier-heat.h"

/*
 * Net migration direction for one decision round.
 */
enum rtier_migrate_dir {
	/* In-band: free between the reclaim floor and the promote mark.
	 * No net direction; phase 2 turns this into the swap decision. */
	RTIER_MIGRATE_NONE = 0,
	/* Free below the reclaim floor: net demote (SSD -> SMR). */
	RTIER_MIGRATE_EVICT,
	/* Free at/above the promote mark: net promote (SMR -> SSD). */
	RTIER_MIGRATE_PROMOTE,
};

/*
 * Cache free percentage as the decision sees it. A single free zone
 * (nr_unmap <= 1) is not a meaningful reserve and is reported as 0 (the
 * same clamp as rtier_reclaim_pct(), so the tier status segment reports
 * exactly the value the decision is based on); 0 nr_cache (degraded
 * layout) yields 0.
 */
static inline unsigned int rtier_migrate_free_pct(unsigned int nr_unmap,
						  unsigned int nr_cache)
{
	if (!nr_cache || nr_unmap <= 1)
		return 0;

	/* 64-bit product: nr_unmap * 100 wraps above ~42.9M zones in a
	 * 32-bit multiply, which a crafted on-disk zone size can reach. */
	return (unsigned int)((unsigned long long)nr_unmap * 100 / nr_cache);
}

/*
 * Normalize a high-water mark: values above 100 clamp to 100 (the
 * caller must not reject them; ">100" is documented as equivalent to
 * 100). 0 passes through untouched (the gate-off sentinel).
 */
static inline unsigned int rtier_migrate_hwm_norm(unsigned int hwm)
{
	return hwm > 100 ? 100 : hwm;
}

/*
 * Net direction. reclaim_gate_off (reclaim_cache_free_hwm == 0) is the
 * legacy "reclaim whenever idle" sentinel that also disables promotion
 * entirely - its net direction is always evict, regardless of the marks.
 * Otherwise the two marks (each normalized: >100 = 100) split the range:
 * below the reclaim floor evict, at/above the promote mark promote, in
 * between neither.
 */
static inline enum rtier_migrate_dir
rtier_migrate_direction(unsigned int free_pct, unsigned int reclaim_hwm,
			unsigned int promote_hwm, bool reclaim_gate_off)
{
	reclaim_hwm = rtier_migrate_hwm_norm(reclaim_hwm);
	promote_hwm = rtier_migrate_hwm_norm(promote_hwm);

	if (reclaim_gate_off)
		return RTIER_MIGRATE_EVICT;
	if (free_pct < reclaim_hwm)
		return RTIER_MIGRATE_EVICT;
	if (free_pct >= promote_hwm)
		return RTIER_MIGRATE_PROMOTE;

	return RTIER_MIGRATE_NONE;
}

/*
 * Emergency mode: free below the emergency threshold
 * means the cache is about to run out - the slow path (promote + swap)
 * must stand down to give the SMR all its bandwidth to the fast reclaim,
 * and the reclaim goes full-throttle. emergency_hwm == 0 disables the
 * mode. The threshold is strictly below the reclaim floor, so the
 * direction is always EVICT while emergency is active.
 */
static inline bool rtier_migrate_emergency(unsigned int free_pct,
					   unsigned int emergency_hwm)
{
	return emergency_hwm && free_pct < emergency_hwm;
}

/*
 * Swap heat-margin normalization: clamp to [0, RTIER_HEAT_MAX] (heat is
 * u16), so a margin of RTIER_HEAT_MAX makes hot - victim > margin always
 * false - setting it effectively disables the swap (no separate switch
 * needed).
 */
static inline unsigned int rtier_migrate_swap_margin_norm(unsigned int v)
{
	return v > RTIER_HEAT_MAX ? RTIER_HEAT_MAX : v;
}

/*
 * Absolute-heat swap veto: an in-band swap (promote one hot
 * SMR chunk + demote one cold SSD chunk) is only worth doing when the
 * candidate is strictly hotter than the victim it would displace by
 * more than the swap heat margin (swap_heat_margin per-target
 * parameter). Otherwise the layers are already aligned (the SSD holds
 * the hotter chunks) and the swap would only churn. margin == 0
 * reproduces the original "hot > victim" veto; the margin comparison
 * is strict (a difference of exactly margin does not swap). Pure
 * arithmetic so the unit tests exercise the same decision as the
 * kernel. The difference is computed only after the hot > victim
 * short-circuit, so it cannot underflow.
 */
static inline bool rtier_migrate_swap_worth(unsigned int hot_heat,
					    unsigned int victim_heat,
					    unsigned int margin)
{
	return hot_heat > victim_heat &&
	       hot_heat - victim_heat > margin;
}

#endif /* DM_RTIER_MIGRATE_DIR_H */
