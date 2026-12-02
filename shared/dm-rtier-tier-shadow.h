/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * SMR shadow zones: pure arithmetic shared by the kernel promotion
 * engine (dm-rtier-promote.c), the mount-time normalization and the
 * userspace unit tests. Shadow zones keep a redundant copy of a
 * promoted (SSD-resident) chunk on the SMR so that a demotion evicts
 * with zero write-back. The shadow table is nr_chunks __le32 zone ids
 * appended after the chunk map blocks (RTIER_MAP_UNMAPPED = no
 * shadow). Do not reimplement any of this inline: the kernel and the
 * tests must execute the same code.
 *
 * Plain C only: no kernel types or macros, both sides include this
 * file directly (dm-rtier-discard-cap.h pattern, dual licence).
 * Change anything here and rebuild both worlds.
 */
#ifndef DM_RTIER_TIER_SHADOW_H
#define DM_RTIER_TIER_SHADOW_H

/* The metadata block size is 4KB on both sides, always. */
#define RTIER_SHADOW_BLOCK_SIZE	4096

/* Shadow entry sentinel: no shadow. Must equal RTIER_MAP_UNMAPPED so
 * the 0xFF-initialized table cannot be read as "zone 0 shadows". */
#define RTIER_SHADOW_UNMAPPED	UINT_MAX

/* Entries per shadow table block (one __le32 per chunk). */
#define RTIER_SHADOW_ENTRIES	(RTIER_SHADOW_BLOCK_SIZE / 4)
#define RTIER_SHADOW_ENTRIES_SHIFT	10
#define RTIER_SHADOW_ENTRIES_MASK	(RTIER_SHADOW_ENTRIES - 1)

/*
 * Shadow reset retry bound: consecutive reclaim-lock failures of a
 * queued reset zone before it is quarantined (removed from the queue,
 * kept pinned, counted in the poisoned status counter). A healthy pin
 * lasts microseconds, so 8 retries at HZ/10 covers ~800ms of pinning -
 * a pin that survives that is the -EIO "never unpin" case and must
 * not be allowed to starve the zones behind it.
 */
#define RTIER_SHADOW_LOCK_FAIL_MAX	8

/*
 * Number of 4KB blocks the shadow table occupies. Same source formula
 * on both sides (kernel rtier_check_sb() and the tool's
 * dmr_check_sb()/dmr_locate_metadata()): nr_chunks * 4 / 4096, rounded
 * up.
 */
static inline unsigned int rtier_shadow_nr_blocks(unsigned int nr_chunks)
{
	return (nr_chunks + RTIER_SHADOW_ENTRIES - 1) /
		RTIER_SHADOW_ENTRIES;
}

/* Shadow table block index (from 0) and entry index of one chunk. The
 * block lives in the map mblk area after the chunk map blocks, so the
 * kernel indexes map_mblk[nr_map_blocks + blk]. */
static inline unsigned int rtier_shadow_block_index(unsigned int chunk)
{
	return chunk >> RTIER_SHADOW_ENTRIES_SHIFT;
}

static inline unsigned int rtier_shadow_entry_index(unsigned int chunk)
{
	return chunk & RTIER_SHADOW_ENTRIES_MASK;
}

/*
 * Effective switch state: the master tiering switch AND the shadow
 * switch, after the ctr degrade decision, and only when the layout
 * actually has cache zones (no promotion without a cache, no shadow
 * without promotion).
 */
static inline bool rtier_shadow_eff(bool tier_enabled, bool shadow_switch,
				    bool degraded, bool has_cache)
{
	return tier_enabled && shadow_switch && !degraded && has_cache;
}

/*
 * Pressure reclamation trigger: reap the oldest shadows while the
 * unmap sequential percentage is below tier_shadow_pressure. 0 turns
 * the reaper off; values above 100 clamp to 100. The comparison is
 * strict (<): at exactly the pressure mark nothing is reaped.
 */
static inline unsigned int rtier_shadow_pressure_norm(unsigned int pressure)
{
	return pressure > 100 ? 100 : pressure;
}

static inline bool rtier_shadow_pressure_reap(unsigned int nr_unmap_seq,
					      unsigned int nr_seq,
					      unsigned int pressure)
{
	unsigned int p = rtier_shadow_pressure_norm(pressure);

	if (!p)
		return false;
	if (!nr_seq)
		return false;

	/* Guard against the unmap count exceeding the total (it cannot
	 * in the live accounting, but the shared function must not wrap
	 * the multiplication into a false "below the mark" verdict). */
	if (nr_unmap_seq > nr_seq)
		nr_unmap_seq = nr_seq;

	return nr_unmap_seq * 100 / nr_seq < p;
}

/*
 * Mount-time normalization acceptance predicate. A shadow table entry
 * is a valid shadow iff all of:
 * (1) the chunk's data zone exists and is cache-resident
 *     (the authoritative copy is on the SSD);
 * (2) the shadow zone exists, is sequential, is healthy (neither
 *     read-only nor offline) and has weight > 0 (its data and its
 *     on-disk bitmap are intact). A downgraded zone is rejected: the
 *     loader leaves it on no free/reserved list, so accepting it would
 *     underflow unmap_nr_seq, and consuming it later as an eviction
 *     target would strand the chunk on a dead zone;
 * (3) the shadow zone's chunk anchor is the chunk itself or the
 *     unmapped sentinel (any other anchor means the zone was
 *     reallocated and its data is gone).
 * Any other combination is torn state and the entry must be rejected
 * (the zone becomes an orphan and is reset).
 */
static inline bool rtier_shadow_norm_valid(bool dzone_cache,
					   bool szone_seq,
					   bool szone_healthy,
					   unsigned int szone_weight,
					   unsigned int szone_chunk,
					   unsigned int chunk,
					   unsigned int unmapped)
{
	return dzone_cache && szone_seq && szone_healthy &&
		szone_weight > 0 &&
		(szone_chunk == chunk || szone_chunk == unmapped);
}

/*
 * Shadow array access (the array is per-chunk u32 zone ids, sentinel
 * RTIER_SHADOW_UNMAPPED). Pure helpers so the unit tests exercise the
 * exact lookup/take/clear semantics the kernel uses; the caller
 * provides the synchronization.
 */
static inline unsigned int rtier_shadow_get(const unsigned int *shadow,
					    unsigned int chunk)
{
	return shadow[chunk];
}

static inline void rtier_shadow_put(unsigned int *shadow,
				    unsigned int chunk,
				    unsigned int zone_id)
{
	shadow[chunk] = zone_id;
}

#endif /* DM_RTIER_TIER_SHADOW_H */
