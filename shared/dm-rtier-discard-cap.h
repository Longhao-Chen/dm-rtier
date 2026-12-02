/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Physical discard batch cap (dual cap). Shared between the kernel module
 * (dm-rtier-metadata.c, GPL-2.0-only) and the userspace unit tests
 * (tests/unit, GPL-3.0-or-later), hence the dual licence: the kernel
 * cannot include GPL-3.0-only code and the tools cannot include
 * GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_DISCARD_CAP_H
#define DM_RTIER_DISCARD_CAP_H

#define RTIER_DISCARD_BATCH_COUNT	64
#define RTIER_DISCARD_BATCH_SECTORS	(4ULL << 21)	/* 4 GiB */

/*
 * One discard batch is at most batch_count zones and at most
 * RTIER_DISCARD_BATCH_SECTORS sectors, whichever is smaller. A zeroed
 * batch_count degrades to one zone per batch. Zones larger than the byte
 * cap (bytes_by_zones truncates to 0) also degrade to one, as does a
 * zero zone size (unreachable in the kernel, but this is a shared
 * contract callable from unit tests - a plain division would SIGFPE).
 */
static inline unsigned int rtier_discard_cap_calc(
					unsigned int batch_count,
					unsigned long long zone_nr_sectors)
{
	unsigned long long zones_by_bytes;
	unsigned long long cap;

	if (!zone_nr_sectors)
		return 1;
	zones_by_bytes = RTIER_DISCARD_BATCH_SECTORS / zone_nr_sectors;
	cap = batch_count < zones_by_bytes ? batch_count : zones_by_bytes;
	if (cap < 1)
		cap = 1;
	return (unsigned int)cap;
}

#endif /* DM_RTIER_DISCARD_CAP_H */
