// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * Set @nr_bits bits in @bitmap starting from @bit.
 * Return the number of bits changed from 0 to 1.
 */
static unsigned int rtier_set_bits(unsigned long *bitmap,
				 unsigned int bit, unsigned int nr_bits)
{
	unsigned long *addr;
	unsigned int end = bit + nr_bits;
	unsigned int n = 0;

	while (bit < end) {
		if (((bit & (BITS_PER_LONG - 1)) == 0) &&
		    ((end - bit) >= BITS_PER_LONG)) {
			/* Try to set the whole word at once */
			addr = bitmap + BIT_WORD(bit);
			if (*addr == 0) {
				*addr = ULONG_MAX;
				n += BITS_PER_LONG;
				bit += BITS_PER_LONG;
				continue;
			}
		}

		if (!test_and_set_bit(bit, bitmap))
			n++;
		bit++;
	}

	return n;
}

static sector_t rtier_bitmap_block(struct rtier_metadata *zmd,
				   struct dm_zone *zone, sector_t index)
{
	return 1 + (sector_t)zmd->nr_map_blocks + zmd->nr_shadow_blocks +
		(sector_t)zone->id * zmd->zone_nr_bitmap_blocks + index;
}

/*
 * The preflight pool appends each acquired zone range in bitmap order.
 * Find an entire matching slice before applying a mutation: a pinning
 * regression must not fall back to submit-and-wait from the inline path.
 */
static struct rtier_mblock **rtier_bitmap_pin_slice(struct rtier_bitmap_pins *pins,
						   sector_t first,
						   unsigned int nr)
{
	unsigned int i, j;

	if (nr > pins->nr)
		return NULL;
	for (i = 0; i <= pins->nr - nr; i++) {
		for (j = 0; j < nr; j++)
			if (pins->mblk[i + j]->no != first + j)
				break;
		if (j == nr)
			return &pins->mblk[i];
	}
	return NULL;
}

/*
 * Get the bitmap block storing the bit for chunk_block in zone.
 *
 * The pins parameter is the inline fast path's preflight pin pool
 *: a pinned block is returned WITHOUT
 * taking the metadata block lock (the pin already holds the
 * reference, so the block cannot be evicted) and *from_pins is set -
 * the caller must then NOT release it (the pins pool releases the
 * reference); a miss falls back to the normal locked lookup. All
 * non-inline callers pass pins == NULL and see the historical
 * behaviour.
 */
static struct rtier_mblock *rtier_get_bitmap(struct rtier_metadata *zmd,
					 struct dm_zone *zone,
					 sector_t chunk_block,
					 struct rtier_bitmap_pins *pins,
					 bool *from_pins)
{
	sector_t bitmap_block = rtier_bitmap_block(zmd, zone,
					chunk_block >> RTIER_BLOCK_SHIFT_BITS);

	*from_pins = false;
	if (pins) {
		unsigned int i;

		/*
		 * Linear scan of the pin pool (typically 1-8 entries):
		 * the pool is stack-private to the inline bio, so no
		 * lock is needed - just read mblk->no and compare.
		 */
		for (i = 0; i < pins->nr; i++) {
			if (pins->mblk[i]->no == bitmap_block) {
				*from_pins = true;
				return pins->mblk[i];
			}
		}
	}

	return rtier_get_mblock(zmd, bitmap_block);
}

/*
 * Bitmap metadata-block pins for the inline bio fast path.
 * See dm-rtier.h for the contract.
 */
bool rtier_bitmap_pins_acquire(struct rtier_metadata *zmd,
			       struct dm_zone *zone, sector_t chunk_block,
			       struct rtier_bitmap_pins *pins)
{
	sector_t bitmap_base = rtier_bitmap_block(zmd, zone, 0);
	sector_t first, last, no;
	unsigned int count;

	/*
	 * Range law: pin [chunk_block, zone_nr_blocks) - the
	 * rtier_block_valid() scan reads to the ZONE end on contiguous
	 * valid data, not the bio end. Pinning the bio range would let
	 * a cold bitmap block beyond the bio slip into the inline
	 * processing on zones with more than one bitmap block (zones
	 * larger than 128 MiB) and deadlock there.
	 */
	first = chunk_block >> RTIER_BLOCK_SHIFT_BITS;
	last = (zmd->zone_nr_blocks - 1) >> RTIER_BLOCK_SHIFT_BITS;
	count = last - first + 1;
	if (count > RTIER_INLINE_PINS_MAX - pins->nr)
		return false;

	for (no = first; no <= last; no++) {
		struct rtier_mblock *mblk =
			rtier_get_mblock_fast(zmd, bitmap_base + no);

		/*
		 * A miss, a block still being read or a failed block
		 * aborts the whole acquire: the inline path never
		 * initiates a metadata read and never waits. The
		 * failing block is routed through the pins release
		 * below so its reference is given back with the exact
		 * rtier_release_mblock() handling. The lookup and
		 * reference increment are lock-free (xarray + refcount),
		 * so no mblk_lock is taken on the hot path.
		 */
		if (!mblk ||
		    test_bit(RTIER_META_READING, &mblk->state) ||
		    test_bit(RTIER_META_ERROR, &mblk->state)) {
			if (mblk)
				pins->mblk[pins->nr++] = mblk;
			rtier_bitmap_pins_release(zmd, pins);
			return false;
		}
		pins->mblk[pins->nr] = mblk;
		pins->nr++;
	}

	return true;
}

void rtier_bitmap_pins_release(struct rtier_metadata *zmd,
			       struct rtier_bitmap_pins *pins)
{
	/*
	 * Lock-free batch release of caller references, mirroring
	 * rtier_release_mblock() exactly: leaving the count at 1 (cache
	 * reference only) does the bookkeeping (ERROR eviction, clean
	 * blocks record their last-used timestamp); reaching 0 (already
	 * evicted) frees the block.
	 */
	if (!pins->nr)
		return;

	while (pins->nr) {
		struct rtier_mblock *mblk = pins->mblk[--pins->nr];

		/* rcu_read_lock() spans the decrement and the "last
		 * caller" bookkeeping (mirroring rtier_release_mblock):
		 * after the decrement to refcount 1 the block is held only
		 * by the cache reference and a concurrent eviction may
		 * schedule its free; the read-side section entered BEFORE
		 * the decrement keeps the descriptor alive. */
		rcu_read_lock();
		if (!refcount_dec_and_test(&mblk->ref)) {
			if (refcount_read(&mblk->ref) == 1) {
				if (test_bit(RTIER_META_ERROR, &mblk->state) &&
				    !test_bit(RTIER_META_DIRTY,
					      &mblk->state)) {
					rtier_evict_mblock(zmd, mblk);
				} else if (!test_bit(RTIER_META_DIRTY,
						     &mblk->state)) {
					WRITE_ONCE(mblk->last_used,
						   ktime_get_ns());
				}
			}
			rcu_read_unlock();
			continue;
		}
		rcu_read_unlock();

		rtier_mblock_free_rcu(mblk);
	}
}

/* Keep short preparations on the stack; larger ones are bounded by geometry. */
struct rtier_bitmap_pages {
	struct rtier_mblock **page;
	struct rtier_mblock *local[4];
	unsigned int nr;
};

static void rtier_bitmap_unprepare(struct rtier_metadata *zmd,
				   struct rtier_bitmap_pages *pages)
{
	while (pages->nr)
		rtier_release_mblock(zmd, pages->page[--pages->nr]);
	if (pages->page != pages->local)
		kvfree(pages->page);
}

static int rtier_bitmap_prepare(struct rtier_metadata *zmd,
				struct dm_zone *zone, sector_t first,
				unsigned int nr, struct rtier_bitmap_pages *pages,
				bool fail_second)
{
	struct rtier_mblock *mblk;
	int ret;

	if (WARN_ON_ONCE(first >= zmd->zone_nr_bitmap_blocks ||
			 nr > zmd->zone_nr_bitmap_blocks - first))
		return -EIO;

	pages->nr = 0;
	pages->page = pages->local;
	if (nr > ARRAY_SIZE(pages->local)) {
		pages->page = kvmalloc_array(nr, sizeof(*pages->page), GFP_NOIO);
		if (!pages->page)
			return -ENOMEM;
	}

	first = rtier_bitmap_block(zmd, zone, first);
	while (pages->nr < nr) {
		mblk = fail_second && pages->nr == 1 ? ERR_PTR(-EIO) :
			rtier_get_mblock(zmd, first + pages->nr);
		if (IS_ERR(mblk)) {
			ret = PTR_ERR(mblk);
			rtier_bitmap_unprepare(zmd, pages);
			return ret;
		}
		pages->page[pages->nr++] = mblk;
	}
	return 0;
}

static void rtier_add_weight(struct rtier_metadata *zmd, struct dm_zone *zone,
			     unsigned int n)
{
	unsigned int zone_nr_blocks = zmd->zone_nr_blocks;

	if (likely(zone->weight <= zone_nr_blocks - n))
		zone->weight += n;
	else {
		rtier_zmd_warn(zmd, "Zone %u: weight %u should be <= %u",
			     zone->id, zone->weight, zone_nr_blocks - n);
		zone->weight = zone_nr_blocks;
	}
}

/* OR bitmap data and count newly set bits, keeping padding untouched. */
static unsigned int rtier_merge_bitmap(unsigned long *dst,
				       const unsigned long *src,
				       unsigned int nr_bits)
{
	unsigned int i, n = 0;

	for (i = 0; i < BITS_TO_LONGS(nr_bits); i++) {
		unsigned long old = dst[i];
		unsigned long add = src[i] & ~old;

		if (i == BITS_TO_LONGS(nr_bits) - 1)
			add &= BITMAP_LAST_WORD_MASK(nr_bits);
		if (add) {
			dst[i] = old | add;
			n += hweight_long(add);
		}
	}
	return n;
}

/*
 * Both zones are stable under the caller's reclaim exclusion and flush
 * lock. After acquiring all pages, no further metadata lookup may fail.
 * For a move, @start is the first block copied to the destination; no
 * valid source data may precede it because we clear the whole source.
 */
static int rtier_transfer_valid_blocks(struct rtier_metadata *zmd,
				       struct dm_zone *from_zone,
				       struct dm_zone *to_zone,
				       sector_t start, bool move)
{
	struct rtier_bitmap_pages from, to;
	unsigned int i, n = 0;
	int ret;

	if (WARN_ON_ONCE(from_zone == to_zone || start > zmd->zone_nr_blocks))
		return -EIO;

	ret = rtier_bitmap_prepare(zmd, from_zone, 0, zmd->zone_nr_bitmap_blocks,
				   &from, false);
	if (ret)
		return ret;
	ret = rtier_bitmap_prepare(zmd, to_zone, 0, zmd->zone_nr_bitmap_blocks,
				   &to, false);
	if (ret)
		goto out_from;

	for (i = 0; move && start; i++) {
		unsigned int bits = min_t(sector_t, start, RTIER_BLOCK_SIZE_BITS);

		if (!bitmap_empty(from.page[i]->data, bits)) {
			ret = -EIO;
			goto out_to;
		}
		start -= bits;
	}

	for (i = 0; i < from.nr; i++) {
		struct rtier_mblock *src = from.page[i];
		struct rtier_mblock *dst = to.page[i];
		unsigned int bits, added;

		if (!move) {
			memcpy(dst->data, src->data, RTIER_BLOCK_SIZE);
			rtier_dirty_mblock(zmd, dst);
			continue;
		}

		bits = zmd->zone_bits_per_mblk;
		added = rtier_merge_bitmap(dst->data, src->data, bits);
		if (added) {
			rtier_dirty_mblock(zmd, dst);
			n += added;
		}
		if (!bitmap_empty(src->data, bits)) {
			bitmap_clear(src->data, 0, bits);
			rtier_dirty_mblock(zmd, src);
		}
	}

	if (move) {
		rtier_add_weight(zmd, to_zone, n);
		from_zone->weight = 0;
	} else {
		to_zone->weight = from_zone->weight;
	}
out_to:
	rtier_bitmap_unprepare(zmd, &to);
out_from:
	rtier_bitmap_unprepare(zmd, &from);
	return ret;
}

int rtier_copy_valid_blocks(struct rtier_metadata *zmd, struct dm_zone *from_zone,
			    struct dm_zone *to_zone)
{
	return rtier_transfer_valid_blocks(zmd, from_zone, to_zone, 0, false);
}

int rtier_move_valid_blocks(struct rtier_metadata *zmd, struct dm_zone *from_zone,
			    struct dm_zone *to_zone, sector_t start)
{
	return rtier_transfer_valid_blocks(zmd, from_zone, to_zone, start, true);
}

/*
 * Clear nr_bits bits in bitmap starting from bit.
 * Return the number of bits cleared.
 */
static unsigned int rtier_clear_bits(unsigned long *bitmap, unsigned int bit,
				     unsigned int nr_bits)
{
	unsigned long *addr;
	unsigned int end = bit + nr_bits;
	unsigned int n = 0;

	while (bit < end) {
		if (((bit & (BITS_PER_LONG - 1)) == 0) &&
		    ((end - bit) >= BITS_PER_LONG)) {
			/* Try to clear whole word at once */
			addr = bitmap + BIT_WORD(bit);
			if (*addr == ULONG_MAX) {
				*addr = 0;
				n += BITS_PER_LONG;
				bit += BITS_PER_LONG;
				continue;
			}
		}

		if (test_and_clear_bit(bit, bitmap))
			n++;
		bit++;
	}

	return n;
}

static __always_inline void rtier_apply_bitmap(struct rtier_metadata *zmd,
					       struct dm_zone *zone,
					       struct rtier_mblock **page,
					       unsigned int bit,
					       unsigned int nr_blocks, bool set)
{
	unsigned int n = 0;

	while (nr_blocks) {
		struct rtier_mblock *mblk = *page++;
		unsigned int count, bits;

		bits = min(nr_blocks, zmd->zone_bits_per_mblk - bit);
		if (set)
			count = rtier_set_bits(mblk->data, bit, bits);
		else
			count = rtier_clear_bits(mblk->data, bit, bits);
		if (count) {
			rtier_dirty_mblock(zmd, mblk);
			n += count;
		}
		nr_blocks -= bits;
		bit = 0;
	}

	if (set)
		rtier_add_weight(zmd, zone, n);
	else if (zone->weight >= n)
		zone->weight -= n;
	else {
		rtier_zmd_warn(zmd, "Zone %u: weight %u should be >= %u",
			     zone->id, zone->weight, n);
		zone->weight = 0;
	}
}

/* Keep the preparation (and its stack storage) out of the bio fast path. */
static noinline int rtier_update_bitmap_slow(struct rtier_metadata *zmd,
					     struct dm_zone *zone, sector_t first,
					     unsigned int nr, unsigned int bit,
					     unsigned int nr_blocks, bool set,
					     bool fail_second)
{
	struct rtier_bitmap_pages pages;
	int ret;

	ret = rtier_bitmap_prepare(zmd, zone, first, nr, &pages, fail_second);
	if (ret)
		return ret;
	rtier_apply_bitmap(zmd, zone, pages.page, bit, nr_blocks, set);
	rtier_bitmap_unprepare(zmd, &pages);
	return 0;
}

/*
 * Validate/invalidate a range without leaving a partially updated bitmap
 * on failure. The caller retains its usual zone/metadata serialization.
 * A pinned or single-mblock update needs no preparation storage.
 */
static __always_inline int rtier_update_bitmap(struct rtier_metadata *zmd,
					       struct dm_zone *zone,
					       sector_t chunk_block,
					       unsigned int nr_blocks,
					       struct rtier_bitmap_pins *pins,
					       bool set)
{
	sector_t first = chunk_block >> RTIER_BLOCK_SHIFT_BITS;
	unsigned int bit = chunk_block & RTIER_BLOCK_MASK_BITS;
	struct rtier_mblock **page, *mblk;
	unsigned int nr = 1;

	if (!nr_blocks)
		return 0;
	if (WARN_ON_ONCE(chunk_block >= zmd->zone_nr_blocks ||
			 nr_blocks > zmd->zone_nr_blocks - chunk_block))
		return -EIO;

	if (nr_blocks > zmd->zone_bits_per_mblk - bit)
		nr = ((chunk_block + nr_blocks - 1) >> RTIER_BLOCK_SHIFT_BITS) -
			first + 1;

	if (pins) {
		page = rtier_bitmap_pin_slice(pins,
					      rtier_bitmap_block(zmd, zone, first), nr);
		if (WARN_ON_ONCE(!page))
			return -EIO;
		rtier_apply_bitmap(zmd, zone, page, bit, nr_blocks, set);
		return 0;
	}

	if (unlikely(nr > 1))
		return rtier_update_bitmap_slow(zmd, zone, first, nr, bit,
						nr_blocks, set, false);

	mblk = rtier_get_mblock(zmd, rtier_bitmap_block(zmd, zone, first));
	if (IS_ERR(mblk))
		return PTR_ERR(mblk);
	rtier_apply_bitmap(zmd, zone, &mblk, bit, nr_blocks, set);
	rtier_release_mblock(zmd, mblk);
	return 0;
}

int rtier_validate_blocks(struct rtier_metadata *zmd, struct dm_zone *zone,
			  sector_t chunk_block, unsigned int nr_blocks,
			  struct rtier_bitmap_pins *pins)
{
	rtier_zmd_debug(zmd, "=> VALIDATE zone %u, block %llu, %u blocks",
		      zone->id, (unsigned long long)chunk_block, nr_blocks);
	return rtier_update_bitmap(zmd, zone, chunk_block, nr_blocks, pins, true);
}

int rtier_invalidate_blocks(struct rtier_metadata *zmd, struct dm_zone *zone,
			    sector_t chunk_block, unsigned int nr_blocks,
			    struct rtier_bitmap_pins *pins)
{
	rtier_zmd_debug(zmd, "=> INVALIDATE zone %u, block %llu, %u blocks",
		      zone->id, (u64)chunk_block, nr_blocks);
	return rtier_update_bitmap(zmd, zone, chunk_block, nr_blocks, pins, false);
}

/* Demotion source clear; fault injection only alters the second page get. */
int rtier_invalidate_reclaim_source(struct rtier_metadata *zmd,
				    struct dm_zone *zone, bool fail_second)
{
	unsigned int nr = zmd->zone_nr_bitmap_blocks;

	if (nr == 1) {
		if (fail_second)
			return -EINVAL;
		return rtier_invalidate_blocks(zmd, zone, 0,
					       zmd->zone_nr_blocks, NULL);
	}
	return rtier_update_bitmap_slow(zmd, zone, 0, nr, 0,
					zmd->zone_nr_blocks, false, fail_second);
}

/* Slow discard touching more than one physical copy: page acquisition
 * for all the copies must succeed before any valid bits are removed. */
int rtier_discard_blocks_all(struct rtier_metadata *zmd, struct dm_zone *data,
			     struct dm_zone *buffer, struct dm_zone *shadow,
			     sector_t block, unsigned int nr_blocks)
{
	struct dm_zone *zones[] = {data, buffer, shadow};
	struct rtier_bitmap_pages pages[ARRAY_SIZE(zones)];
	sector_t first = block >> RTIER_BLOCK_SHIFT_BITS;
	unsigned int bit = block & RTIER_BLOCK_MASK_BITS;
	unsigned int nr, i;
	int ret;

	if (!nr_blocks)
		return 0;
	if (WARN_ON_ONCE(block >= zmd->zone_nr_blocks ||
			 nr_blocks > zmd->zone_nr_blocks - block))
		return -EIO;
	nr = ((block + nr_blocks - 1) >> RTIER_BLOCK_SHIFT_BITS) - first + 1;
	for (i = 0; i < ARRAY_SIZE(zones); i++) {
		if (!zones[i])
			continue;
		ret = rtier_bitmap_prepare(zmd, zones[i], first, nr, &pages[i], false);
		if (ret)
			goto out;
	}
	for (i = 0; i < ARRAY_SIZE(zones); i++)
		if (zones[i])
			rtier_apply_bitmap(zmd, zones[i], pages[i].page, bit,
					   nr_blocks, false);
	ret = 0;
out:
	while (i--) {
		if (zones[i])
			rtier_bitmap_unprepare(zmd, &pages[i]);
	}
	return ret;
}

/*
 * Return the number of blocks from chunk_block to the first block with a bit
 * value specified by set. Search at most nr_blocks blocks from chunk_block.
 * The bitmap block reference is held across the loop iterations, see
 * rtier_validate_blocks().
 */
static int rtier_to_next_set_block(struct rtier_metadata *zmd, struct dm_zone *zone,
				 sector_t chunk_block, unsigned int nr_blocks,
				 int set, struct rtier_bitmap_pins *pins)
{
	struct rtier_mblock *mblk = NULL;
	bool from_pins = false;
	sector_t mblk_no = ~0;
	unsigned int bit, set_bit, nr_bits;
	unsigned int zone_bits = zmd->zone_bits_per_mblk;
	unsigned long *bitmap;
	int n = 0;

	WARN_ON(chunk_block + nr_blocks > zmd->zone_nr_blocks);

	while (nr_blocks) {
		sector_t no = chunk_block >> RTIER_BLOCK_SHIFT_BITS;

		/* (Re)take the bitmap block when crossing a boundary;
		 * pinned blocks are released by the pins pool. */
		if (!mblk || mblk_no != no) {
			if (mblk && !from_pins)
				rtier_release_mblock(zmd, mblk);
			mblk = rtier_get_bitmap(zmd, zone, chunk_block, pins,
						&from_pins);
			if (IS_ERR(mblk))
				return PTR_ERR(mblk);
			mblk_no = no;
		}

		/* Get offset */
		bitmap = (unsigned long *) mblk->data;
		bit = chunk_block & RTIER_BLOCK_MASK_BITS;
		nr_bits = min(nr_blocks, zone_bits - bit);
		if (set)
			set_bit = find_next_bit(bitmap, zone_bits, bit);
		else
			set_bit = find_next_zero_bit(bitmap, zone_bits, bit);

		n += set_bit - bit;
		if (set_bit < zone_bits)
			break;

		nr_blocks -= nr_bits;
		chunk_block += nr_bits;
	}
	if (mblk && !from_pins)
		rtier_release_mblock(zmd, mblk);

	return n;
}

/*
 * Test if chunk_block is valid. If it is, the number of consecutive
 * valid blocks from chunk_block will be returned. The bitmap block
 * reference is held across both the test and the run count (the
 * historical two lookups of the same block are one here).
 */
int rtier_block_valid(struct rtier_metadata *zmd, struct dm_zone *zone,
		    sector_t chunk_block, struct rtier_bitmap_pins *pins)
{
	struct rtier_mblock *mblk;
	bool from_pins = false;
	unsigned int bit, set_bit, nr_bits;
	unsigned int zone_bits = zmd->zone_bits_per_mblk;
	unsigned long *bitmap;
	int n = 0, valid;

	/* Get bitmap block (from the pin pool when inline) */
	mblk = rtier_get_bitmap(zmd, zone, chunk_block, pins, &from_pins);
	if (IS_ERR(mblk))
		return PTR_ERR(mblk);

	/* Get offset */
	bitmap = (unsigned long *)mblk->data;
	bit = chunk_block & RTIER_BLOCK_MASK_BITS;
	valid = test_bit(bit, bitmap) != 0;
	if (valid <= 0) {
		if (!from_pins)
			rtier_release_mblock(zmd, mblk);
		return valid;
	}

	/* The block is valid: count the valid run from block, holding
	 * the reference across the bitmap-block boundaries. */
	while (1) {
		nr_bits = zone_bits - bit;
		set_bit = find_next_zero_bit(bitmap, zone_bits, bit);
		n += set_bit - bit;
		if (set_bit < zone_bits)
			break;
		if (nr_bits >= zmd->zone_nr_blocks - chunk_block)
			break;
		chunk_block += nr_bits;
		if (!from_pins)
			rtier_release_mblock(zmd, mblk);
		mblk = rtier_get_bitmap(zmd, zone, chunk_block, pins,
					&from_pins);
		if (IS_ERR(mblk))
			return PTR_ERR(mblk);
		bitmap = (unsigned long *)mblk->data;
		bit = chunk_block & RTIER_BLOCK_MASK_BITS;
	}
	if (!from_pins)
		rtier_release_mblock(zmd, mblk);

	return n;
}

/*
 * Find the first valid block from @chunk_block in @zone.
 * If such a block is found, its number is returned using
 * @chunk_block and the total number of valid blocks from @chunk_block
 * is returned.
 */
int rtier_first_valid_block(struct rtier_metadata *zmd, struct dm_zone *zone,
			  sector_t *chunk_block)
{
	sector_t start_block = *chunk_block;
	int ret;

	ret = rtier_to_next_set_block(zmd, zone, start_block,
				    zmd->zone_nr_blocks - start_block, 1,
				    NULL);
	if (ret < 0)
		return ret;

	start_block += ret;
	*chunk_block = start_block;

	return rtier_to_next_set_block(zmd, zone, start_block,
				     zmd->zone_nr_blocks - start_block, 0,
				     NULL);
}

/*
 * Count the number of bits set starting from bit up to bit + nr_bits - 1.
 */
static int rtier_count_bits(void *bitmap, int bit, int nr_bits)
{
	unsigned long *addr;
	int end = bit + nr_bits;
	int n = 0;

	while (bit < end) {
		if (((bit & (BITS_PER_LONG - 1)) == 0) &&
		    ((end - bit) >= BITS_PER_LONG)) {
			addr = (unsigned long *)bitmap + BIT_WORD(bit);
			if (*addr == ULONG_MAX) {
				n += BITS_PER_LONG;
				bit += BITS_PER_LONG;
				continue;
			}
		}

		if (test_bit(bit, bitmap))
			n++;
		bit++;
	}

	return n;
}

/*
 * Get a zone weight.
 */
int rtier_get_zone_weight(struct rtier_metadata *zmd, struct dm_zone *zone)
{
	struct rtier_mblock *mblk;
	bool fp;
	sector_t chunk_block = 0;
	unsigned int bit, nr_bits;
	unsigned int nr_blocks = zmd->zone_nr_blocks;
	void *bitmap;
	int n = 0;

	while (nr_blocks) {
		/* Get bitmap block */
		mblk = rtier_get_bitmap(zmd, zone, chunk_block, NULL, &fp);
		if (IS_ERR(mblk)) {
			/*
			 * Do not swallow the read error: a mapped zone whose
			 * weight is silently written as 0 would look empty to
			 * reclaim. The mount path propagates this error; the
			 * shadow-normalisation callers treat an unreadable
			 * (unmapped) zone as weightless on purpose.
			 */
			zone->weight = 0;
			return PTR_ERR(mblk);
		}

		/* Count bits in this block */
		bitmap = mblk->data;
		bit = chunk_block & RTIER_BLOCK_MASK_BITS;
		nr_bits = min(nr_blocks, zmd->zone_bits_per_mblk - bit);
		n += rtier_count_bits(bitmap, bit, nr_bits);

		rtier_release_mblock(zmd, mblk);

		nr_blocks -= nr_bits;
		chunk_block += nr_bits;
	}

	zone->weight = n;
	return 0;
}

/*
 * Sum of the weights of all zones, for rtier_status(). The walk uses
 * xa_for_each(), which is RCU-protected and non-sleeping: no map_lock
 * is taken, so the sum is an approximation (a zone weight may change
 * concurrently). That is acceptable for a status observation.
 */
void rtier_weight_sum_status(struct rtier_metadata *zmd,
			     unsigned long long *sum)
{
	struct dm_zone *zone;
	unsigned long idx;
	unsigned long long total = 0;

	xa_for_each(&zmd->zones, idx, zone)
		total += zone->weight;

	*sum = total;
}

/*
 * Per-class cache byte accounting for the tier status segment: valid
 * bytes of the cache data zones (SSD-resident data), valid bytes of
 * the cache buffer zones and free cache bytes. The walk uses
 * xa_for_each() like rtier_weight_sum_status(): RCU-protected, no
 * map_lock, instant approximation. Only cache zones exist on the
 * regular (SSD) device, so the split is the direct per-device byte
 * picture the global weight-sum cannot give.
 */
void rtier_tier_weight_status(struct rtier_metadata *zmd,
			      unsigned long long *cache_data_bytes,
			      unsigned long long *cache_buf_bytes,
			      unsigned long long *cache_free_bytes)
{
	struct dm_zone *zone;
	unsigned long idx;
	unsigned long long data = 0, buf = 0;

	xa_for_each(&zmd->zones, idx, zone) {
		if (!rtier_is_cache(zone))
			continue;
		if (rtier_is_buf(zone))
			buf += zone->weight;
		else
			data += zone->weight;
	}

	*cache_data_bytes = data * RTIER_BLOCK_SIZE;
	*cache_buf_bytes = buf * RTIER_BLOCK_SIZE;
	*cache_free_bytes = (unsigned long long)rtier_nr_unmap_cache_zones(zmd) *
		rtier_zone_nr_blocks(zmd) * RTIER_BLOCK_SIZE;
}
