/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Dual metadata set generation arithmetic. Shared between the kernel
 * module (dm-rtier-flush.c / dm-rtier-load.c, GPL-2.0-only) and the
 * userspace unit tests (tests/unit, GPL-3.0-or-later), hence the dual
 * licence: the kernel cannot include GPL-3.0-only code and the tools
 * cannot include GPL-2.0-only code.
 *
 * Plain C only: no kernel types or macros, both sides include this file
 * directly. Change anything here and rebuild both worlds.
 *
 * Crash-consistency protocol for the two metadata sets (primary + log):
 *
 * - Every flush writes the dirty blocks to the log set first, then commits
 *   it with the log super block, then rewrites the primary set in place
 *   and commits it too. The super block generation is the commit marker
 *   and the loader always uses the set with the strictly higher
 *   generation.
 *
 * - The generations are staggered (the C regime) so that the two sets
 *   never rest on equal generations: after a completed flush the primary
 *   set carries 2G+2 and the log set 2G+1 (primary = log + 1), and a
 *   crash at any point of a flush leaves the two sets exactly one
 *   generation apart. The set being written mid-crash is always the LOWER
 *   one (its super block is only bumped after its blocks are durable), so
 *   the higher-generation set is always a complete committed batch and
 *   the torn-log selection that an equal-generation tie would allow is
 *   structurally impossible.
 *
 * - Equal generations are only reachable on disks whose last flush was
 *   written by a legacy (pre-stagger) kernel, by a fresh format, or by an
 *   offline repair that copies one set over the other. The loader keeps a
 *   permanent tie branch for that state: the two sets must then be
 *   byte-identical (blocks 1..nr_meta_blocks-1) - any difference means one
 *   set was partially overwritten by a batch that was never committed,
 *   and loading either one could silently mix two batches. Identical sets
 *   load (either copy is the last committed batch); differing sets must
 *   refuse to load (fail closed, never guess).
 *
 * All arithmetic below is pure so tests/unit can exercise the exact
 * decision the loader and the flush path make.
 */
#ifndef DM_RTIER_META_GEN_H
#define DM_RTIER_META_GEN_H

#ifndef __KERNEL__
#include <stdbool.h>
#endif

/*
 * The generation the log set gets when it commits the current flush:
 * one above the primary set's current generation (the log temporarily
 * becomes the higher set - that is the commit point a crash can leave
 * behind).
 */
static inline unsigned long long
rtier_meta_log_gen(unsigned long long primary_gen)
{
	return primary_gen + 1;
}

/*
 * The generation the primary set gets when the flush completes its
 * in-place rewrite: two above its previous value, i.e. one above the
 * log set's just-committed generation. After the flush the invariant
 * is primary_gen == log_gen + 1, so the sets never tie.
 */
static inline unsigned long long
rtier_meta_primary_gen(unsigned long long primary_gen)
{
	return primary_gen + 2;
}

/*
 * Generation for a set recovered (copied) from its partner: one below
 * the source so the loader keeps preferring the intact source set and
 * the C-regime delta of exactly 1 is restored after the recovery.
 * A zero source generation (never-flushed format state) recovers to
 * zero: both sets equal, identical content - the tie branch loads them.
 */
static inline unsigned long long
rtier_meta_recover_gen(unsigned long long src_gen)
{
	return src_gen ? src_gen - 1 : 0;
}

/*
 * The loader's set choice given the two super block generations and
 * whether the two sets' mblock content (blocks 1..nr_meta_blocks-1) is
 * byte-identical. Returns the chosen set (0 or 1) or -1 when the pair
 * must be refused:
 *
 * - gen0 > gen1  -> 0 (the higher set: a complete committed batch)
 * - gen1 > gen0  -> 1
 * - equal        -> identical ? 0 : -1
 *
 * The tie branch is permanent: staggered-generation disks never reach it
 * in normal operation, but any legacy-written flush, fresh format or
 * offline repair can leave equal generations on disk, and a crash can
 * then have torn one of the two sets (equal super blocks, mixed block
 * content). With no per-block versioning the loader cannot tell which
 * set is torn, so a difference refuses the load instead of guessing.
 */
static inline int rtier_meta_choose(unsigned long long gen0,
				    unsigned long long gen1,
				    bool identical)
{
	if (gen0 > gen1)
		return 0;
	if (gen1 > gen0)
		return 1;
	return identical ? 0 : -1;
}

#endif /* DM_RTIER_META_GEN_H */
