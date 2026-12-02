/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Path B per-chunk reader/writer primitives (the "read without chunk
 * work" protocol). Shared between the kernel module (GPL-2.0-only) and
 * the userspace unit tests (tests/unit, GPL-3.0-or-later), hence the
 * dual licence: the kernel cannot include GPL-3.0-only code and the
 * tools cannot include GPL-2.0-only code.
 *
 * Plain C only on the userspace side. The kernel side uses its real
 * atomic_t and the enum req_op constants; the userspace side gets a
 * minimal GCC-__atomic-backed atomic_t shim and the same op values as
 * plain constants (the values are the stable kernel ABI enum req_op
 * numbering, see include/linux/blk_types.h - do not renumber).
 *
 * Correctness contract (docs/pathb-protocol.md):
 *   - rtier_chunk_read_acquire() is the double-check sequence
 *     "read W -> R++ -> re-read W", which closes the "writer arrived
 *     between the W check and the R increment" race;
 *   - rtier_chunk_op_is_writer() is the SINGLE writer-role predicate
 *     (WRITE / DISCARD / WRITE_ZEROES); the write entry increment and
 *     the worker decrement must both use it (three-state consistency).
 */
#ifndef DM_RTIER_PATHB_H
#define DM_RTIER_PATHB_H

#ifdef __KERNEL__
#include <linux/atomic.h>
#include <linux/blk_types.h>	/* enum req_op: REQ_OP_WRITE/DISCARD/WRITE_ZEROES */
#else
#include <stdbool.h>

/* Minimal atomic_t shim: same struct layout as the kernel's atomic_t
 * (a single int counter) so the unit test exercises the exact same
 * double-check sequence with real atomic operations. */
typedef struct {
	int counter;
} atomic_t;

static inline int atomic_read(const atomic_t *v)
{
	return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);
}

static inline void atomic_inc(atomic_t *v)
{
	__atomic_fetch_add(&v->counter, 1, __ATOMIC_RELAXED);
}

static inline int atomic_inc_return(atomic_t *v)
{
	return __atomic_add_fetch(&v->counter, 1, __ATOMIC_ACQ_REL);
}

static inline void atomic_dec(atomic_t *v)
{
	__atomic_fetch_sub(&v->counter, 1, __ATOMIC_RELAXED);
}

static inline int atomic_dec_and_test(atomic_t *v)
{
	return __atomic_sub_fetch(&v->counter, 1, __ATOMIC_RELAXED) == 0;
}

/* enum req_op numbering (stable kernel ABI; must match
 * include/linux/blk_types.h). */
#define REQ_OP_READ		0
#define REQ_OP_WRITE		1
#define REQ_OP_DISCARD		3
#define REQ_OP_WRITE_ZEROES	9
#endif

/*
 * Read acquire: fail while a writer is pending/flying; otherwise take
 * a reader reference and re-verify the writer count to close the
 * "writer arrived between the check and the increment" race.
 *
 * The increment is acq_rel (atomic_inc_return) so the R++ store is
 * ordered before the W re-check: this closes the store-buffering race
 * on weakly-ordered architectures (ARM64/POWER/RISC-V). On x86 the LOCK
 * prefix already provides the ordering, so this is a no-op there.
 */
static inline bool rtier_chunk_read_acquire(atomic_t *r, atomic_t *w)
{
	if (atomic_read(w) > 0)
		return false;
	(void)atomic_inc_return(r);
	if (atomic_read(w) > 0) {
		atomic_dec(r);
		return false;
	}
	return true;
}

/*
 * Read release: returns true when this was the last reader (the count
 * reached zero) - the sole wake-up point for a queued writer.
 */
static inline bool rtier_chunk_read_release(atomic_t *r)
{
	return atomic_dec_and_test(r);
}

/*
 * Writer-role predicate. The write entry increment and the worker
 * decrement MUST both use this predicate (three-state consistency):
 * a DISCARD or WRITE_ZEROES that misses the decrement would leave the
 * writer count pinned and stall reads on that chunk forever.
 */
static inline bool rtier_chunk_op_is_writer(unsigned int op)
{
	return op == REQ_OP_WRITE || op == REQ_OP_DISCARD ||
	       op == REQ_OP_WRITE_ZEROES;
}

#endif /* DM_RTIER_PATHB_H */
