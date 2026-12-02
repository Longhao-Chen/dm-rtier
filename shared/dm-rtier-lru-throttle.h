/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * LRU rotation throttle for the bio hot path. Shared between the kernel
 * module (dm-rtier-zone.c, GPL-2.0-only) and the userspace unit tests
 * (tests/unit, GPL-3.0-or-later), hence the dual licence: the kernel
 * cannot include GPL-3.0-only code and the tools cannot include
 * GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_LRU_THROTTLE_H
#define DM_RTIER_LRU_THROTTLE_H

/*
 * Decide whether the zone's LRU rotation must be skipped this time.
 * last_lru and now are jiffies values in the truncated unsigned long
 * domain; throttle_hz is the window in ticks (HZ = one second), 0
 * disables the throttle entirely (the historical per-bio rotation).
 *
 * The domain is compared with the wrap-safe unsigned long arithmetic
 * (time_after semantics): now - last_lru is correct across a 32-bit
 * wrap as long as the window is much smaller than the wrap period
 * (a one-second window is). A bogus last_lru in the future (zone
 * freshly allocated with last_lru == 0 while jiffies has wrapped, or
 * a scheduler artifact) is treated as expired - the rotation then
 * happens once, which re-arms the window on a sane time base.
 *
 * Benign race note: last_lru is written under map_lock but read
 * lock-free here; a torn read only moves one rotation a window early
 * or late, it cannot corrupt anything.
 */
static inline int rtier_lru_throttled(unsigned long last_lru,
				      unsigned long now,
				      unsigned int throttle_hz)
{
	if (!throttle_hz)
		return 0;

	if (last_lru && now - last_lru < throttle_hz)
		return 1;

	return 0;
}

#endif /* DM_RTIER_LRU_THROTTLE_H */
