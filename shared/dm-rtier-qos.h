/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * SMR traffic QoS layering: the traffic-class -> ioprio
 * mapping and the token-bucket rate-limit decision. Shared between the
 * kernel module (dm-rtier-reclaim.c / dm-rtier-promote.c, GPL-2.0-only)
 * and the userspace unit tests (tests/unit, GPL-3.0-or-later), hence
 * the dual licence: the kernel cannot include GPL-3.0-only code and the
 * tools cannot include GPL-2.0-only code.
 *
 * The ioprio mapping is the single source of truth for "who yields to
 * whom": background copy (reclaim + promote) runs at IOPRIO_CLASS_IDLE
 * so the block layer serves foreground reads first; emergency reclaim
 * runs at IOPRIO_CLASS_RT so a cache about to run out preempts. The
 * throttle decision is the pure arithmetic of dm-kcopyd's io_job_start()
 * rate limiter, extracted so both the kernel-side token bucket and the
 * unit tests exercise the identical code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. <linux/ioprio.h> resolves to the uapi header in userspace
 * and the full kernel header in the module. Change anything here and
 * rebuild both worlds.
 */
#ifndef DM_RTIER_QOS_H
#define DM_RTIER_QOS_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

#include <linux/ioprio.h>

/*
 * The four traffic classes flowing to the HM-SMR. The user class is
 * never set by the module (the clone preserves the application's own
 * ioprio); it exists only so the mapping is total and the "don't touch
 * user I/O" rule has an explicit name.
 */
enum rtier_qos_class {
	RTIER_QOS_USER = 0,	/* foreground read/write: app-set, untouched */
	RTIER_QOS_RECLAIM,	/* background demotion (SSD -> SMR) */
	RTIER_QOS_PROMOTE,	/* background promotion (SMR -> SSD) */
	RTIER_QOS_EMERGENCY,	/* cache low: reclaim at RT priority */
};

/*
 * Map a traffic class to its ioprio value. RT/BE/IDLE classes and
 * IOPRIO_PRIO_VALUE() come from uapi/linux/ioprio.h (available in both
 * worlds); the level is 0 for the idle/RT classes (the level is ignored
 * for IDLE, and RT level 0 is the highest RT level).
 */
static inline unsigned short rtier_qos_ioprio(enum rtier_qos_class c)
{
	switch (c) {
	case RTIER_QOS_RECLAIM:
	case RTIER_QOS_PROMOTE:
		return IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0);
	case RTIER_QOS_EMERGENCY:
		return IOPRIO_PRIO_VALUE(IOPRIO_CLASS_RT, 0);
	case RTIER_QOS_USER:
	default:
		return IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, IOPRIO_NORM);
	}
}

/*
 * Token-bucket rate-limit decision, the pure arithmetic of dm-kcopyd's
 * io_job_start(): the I/O time fraction (io_period / total_period) must
 * not exceed throttle percent. throttle >= 100 disables the limit (the
 * kcopyd "skip_limit" fast path). Expressed as
 * "io_period * 100 > throttle * total_period" in 64-bit to avoid the
 * unsigned 32-bit overflow of "io_period - throttle * total_period /
 * 100"; the two forms are exactly equivalent for all non-negative
 * integer inputs (see the unit test).
 */
static inline bool rtier_throttle_limited(unsigned int throttle,
					  unsigned int io_period,
					  unsigned int total_period)
{
	if (throttle >= 100)
		return false;

	return (unsigned long long)io_period * 100 >
	       (unsigned long long)throttle * total_period;
}

#endif /* DM_RTIER_QOS_H */
