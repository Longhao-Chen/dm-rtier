/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Reclaim cache-free high-water mark gate (tiering). Shared between the
 * kernel module (dm-rtier-reclaim.c, GPL-2.0-only) and the userspace
 * unit tests (tests/unit, GPL-3.0-or-later), hence the dual licence: the
 * kernel cannot include GPL-3.0-only code and the tools cannot include
 * GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_RECLAIM_HWM_H
#define DM_RTIER_RECLAIM_HWM_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

/*
 * Normalize the high-water mark: values above 100 clamp to 100 (the
 * caller must not reject them; ">100" is documented as equivalent to
 * 100). The value 0 disables the gate and passes through untouched.
 */
static inline unsigned int rtier_reclaim_hwm_norm(unsigned int hwm)
{
	if (hwm > 100)
		return 100;

	return hwm;
}

/*
 * Gate decision: with hwm == 0 the gate is disabled (always false, the
 * legacy "reclaim whenever idle" behaviour); otherwise reclaim is
 * blocked while the cache free percentage is at or above the mark.
 * This is the single source of truth for both decision points in the
 * kernel (the reclaim work entry and the BIO-path scheduling) and for
 * the tier status getter, so the two can never disagree.
 */
static inline bool rtier_reclaim_gated(unsigned int hwm,
				       unsigned int p_unmap)
{
	hwm = rtier_reclaim_hwm_norm(hwm);

	return hwm && p_unmap >= hwm;
}

/*
 * Normalize the reclaim work heartbeat: the requeue period
 * in seconds for the reclaim worker when it has nothing to do. Clamped
 * to [1, 3600]: 0 would requeue at delay 0 and hot-spin the kworker
 * (the historical "unconditional delay-0 requeue" bug this project
 * fixed), and anything above an hour is a misconfiguration with no
 * operational meaning.
 */
static inline unsigned int rtier_reclaim_heartbeat_norm(unsigned int secs)
{
	if (secs < 1)
		return 1;
	if (secs > 3600)
		return 3600;

	return secs;
}

#endif /* DM_RTIER_RECLAIM_HWM_H */
