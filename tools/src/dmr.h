/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2016, Western Digital. All rights reserved.
 * Copyright (c) 2020 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Damien Le Moal (damien.lemoal@wdc.com)
 */
#ifndef __DMR_H__
#define __DMR_H__

#define _LARGEFILE64_SOURCE

#include "config.h"

#include <limits.h>
#include <stdbool.h>
#include <sys/types.h>
#include <linux/blkzoned.h>
#include <uuid/uuid.h>

/*
 * Length of textual representation of UUID, including trailing \0.
 * UUID_STR_LEN and UUID_LEN are not defined in uuid.h for util-linux
 * versions older than 2.19.
 */
#ifndef UUID_STR_LEN
#define UUID_STR_LEN	37
#endif

#ifndef UUIDLEN
#define UUID_LEN	(sizeof(uuid_t))
#endif

/* Unknown block zone type */
#define BLK_ZONE_TYPE_UNKNOWN	0

/*
 * Metadata version.
 */
#define DMR_META_VER	1

/*
 * On-disk super block magic. 'RTIR', deliberately different from the
 * dm-zoned magic ('DZBD') so that dmradm and dmzadm refuse to operate on
 * each other's metadata. Must be kept in sync with RTIER_MAGIC in the
 * kernel module (dm-rtier-internal.h).
 */
#define DMR_MAGIC	((((unsigned int)('R')) << 24) | \
			 (((unsigned int)('T')) << 16) | \
			 (((unsigned int)('I')) <<  8) | \
			 ((unsigned int)('R')))

/*
 * Recovery checkpoint super block magic. 'RTCK'. Must be kept in sync
 * with RTIER_CKPT_MAGIC in the kernel module (dm-rtier-internal.h).
 */
#define DMR_CKPT_MAGIC	((((unsigned int)('R')) << 24) | \
			 (((unsigned int)('T')) << 16) | \
			 (((unsigned int)('C')) <<  8) | \
			 ((unsigned int)('K')))

/*
 * Recovery checkpoint format version.
 */
#define DMR_CKPT_VER	1

/*
 * Super block feature flags. DMR_FEAT_CKPT indicates that a recovery
 * checkpoint is mirrored in the tertiary metadata area of the secondary
 * (zoned) device.
 */
#define DMR_FEAT_CKPT	(1 << 0)

/*
 * Maximum label and uuid length.
 */
#define DMR_LABEL_LEN	32
#define DMR_UUID_LEN	16

/*
 * On disk super block.
 * This uses a full 4KB block. This block is followed on disk
 * by the chunk mapping table to zones and the bitmap blocks
 * indicating block validity.
 * The overall resulting metadat format is:
 *    (1) Super block (1 block)
 *    (2) Chunk mapping table (nr_map_blocks)
 *    (3) Bitmap blocks (nr_bitmap_blocks)
 * with all blocks stored in consecutive cache zones starting
 * from the first cache zone found on disk.
 */
struct dm_rtier_super {

	/* Magic number */
	__le32		magic;			/*   4 */

	/* Metadata version number */
	__le32		version;		/*   8 */

	/* Generation number */
	__le64		gen;			/*  16 */

	/* This block number */
	__le64		sb_block;		/*  24 */

	/* The number of metadata blocks, including this super block */
	__le32		nr_meta_blocks;		/*  28 */

	/* The number of sequential zones reserved for reclaim */
	__le32		nr_reserved_seq;	/*  32 */

	/* The number of entries in the mapping table */
	__le32		nr_chunks;		/*  36 */

	/* The number of blocks used for the chunk mapping table */
	__le32		nr_map_blocks;		/*  40 */

	/* The number of blocks used for the block bitmaps */
	__le32		nr_bitmap_blocks;	/*  44 */

	/* Checksum */
	__le32		crc;			/*  48 */

	/* Fields added by Metadata version 2 */
	/* DM-Rtier label */
	__u8		dmr_label[DMR_LABEL_LEN]; /*  80 */

	/* DM-Rtier UUID */
	__u8		dmr_uuid[DMR_UUID_LEN];	/*  96 */

	/* Device UUID */
	__u8		dev_uuid[DMR_UUID_LEN];	/*  112 */

	/* Feature flags (see DMR_FEAT_*). 0 in legacy formats. */
	__le32		features;		/* 116 */

	/* Format-time capacity headroom, in zones (0 = none). */
	__le32		headroom_zones;		/* 120 */

	/*
	 * Number of 4KB blocks of the shadow table (nr_chunks __le32
	 * entries, appended after the chunk mapping table). 0 in
	 * legacy formats. The block count formula is shared with the
	 * kernel (dm-rtier-tier-shadow.h).
	 */
	__le32		nr_shadow_blocks;	/* 124 */

	/*
	 * Zone size in 4KB blocks (the format's zone size), 0 in legacy
	 * formats. Kept byte-for-byte in sync with the kernel's
	 * struct rtier_super field of the same name (offset 124): the
	 * kernel cross-checks it against the geometry it runs with, and
	 * it is the only zone size source for a non-zoned secondary
	 * device. The super block *position* is a function of the zone
	 * size, so this can never be used to locate it.
	 */
	__le32		zone_nr_blocks;		/* 128 */

	/* Padding to full 512B sector */
	__u8		reserved[384];		/* 512 */

} __attribute__ ((packed));

/*
 * Chunk mapping entry: entries are indexed by chunk number
 * and give the zone ID (dzone_id) mapping the chunk. This zone
 * may be cache or sequential. If it is a sequential zone,
 * a second zone (bzone_id) used as a write buffer may also be
 * specified. This second zone will always be a cache zone.
 */
struct dm_rtier_map {
	__le32		dzone_id;
	__le32		bzone_id;
} __attribute__ ((packed));

/*
 * On-disk recovery checkpoint super block. Uses only 512 B but occupies
 * a full 4KB block. Stored in the tertiary metadata area of the secondary
 * device, immediately after the tertiary super block. Two slots are kept
 * (ping-pong). Each slot (v2 layout) holds this super block, a verbatim
 * copy of the chunk mapping table, a verbatim copy of the shadow table
 * and the per-block CRC array in its own blocks (one u32 per mirrored
 * block) - the CRC array moved out of the 4KB super block in v2, which
 * removed the old 896-map-block cap. Must be byte-identical to struct
 * rtier_ckpt_super in dm-rtier-internal.h.
 */
struct dm_rtier_ckpt_super {
	/* Magic number */
	__le32		magic;			/*   4 */

	/* Checkpoint format version */
	__le32		version;		/*   8 */

	/* Generation number */
	__le64		gen;			/*  16 */

	/* Checksum over this full 4KB block (see §3.5) */
	__le32		crc;			/*  20 */

	/* Number of chunk mapping table entries */
	__le32		nr_chunks;		/*  24 */

	/* Number of 4KB blocks in the mapping table copy */
	__le32		nr_map_blocks;		/*  28 */

	/* Number of 4KB blocks used for the block bitmaps.
	 * Informational only: recomputed on recovery from the new
	 * geometry (depends on total zone count), never copied. */
	__le32		nr_bitmap_blocks;	/*  32 */

	/* Number of sequential zones reserved for reclaim */
	__le32		nr_reserved_seq;	/*  36 */

	/* Number of metadata blocks (1 + nr_map_blocks + nr_bitmap_blocks).
	 * Informational only: recomputed on recovery, never copied. */
	__le32		nr_meta_blocks;		/*  40 */

	/* Number of zones on the primary (regular) device, i.e.
	 * DIV_ROUND_UP(dev[0].capacity, zone_nr_sectors), NOT the count of
	 * usable cache zones and NOT a zone-id boundary: with the secondary
	 * (zoned) device placed first, the zone-id boundary is nr_zoned_zones. */
	__le32		nr_cache_zones;		/*  44 */

	/* Number of 4KB blocks per zone */
	__le32		zone_nr_blocks;		/*  48 */

	/* Number of zones on the secondary (zoned) device. This is the global
	 * zone-id boundary between the secondary and primary devices (the
	 * secondary device comes first), and also detects a replaced or
	 * truncated secondary device. */
	__le32		nr_zoned_zones;		/*  52 */

	/* DM-Rtier UUID (target identity, must be preserved) */
	__u8		rtier_uuid[DMR_UUID_LEN];	/*  68 */

	/* DM-Rtier label (device name, must be preserved) */
	__u8		label[DMR_LABEL_LEN];	/* 100 */

	/*
	 * Number of 4KB blocks of the shadow table mirror that follows
	 * the mapping table copy in this checkpoint slot (v2 layout).
	 */
	__le32		nr_shadow_blocks;	/* 104 */

	/* Padding. Placed before timestamp so the __le64 below stays 8-byte
	 * aligned (offset 504), matching rtier_super's alignment style. */
	__u8		reserved[400];		/* 504 */

	/* Wall clock time of the checkpoint (seconds since epoch) */
	__le64		timestamp;		/* 512 */
} __attribute__ ((packed));

/*
 * dm-rtier creates 4KB block size devices, always.
 */
#define DMR_BLOCK_SHIFT		12
#define DMR_BLOCK_SIZE		(1 << DMR_BLOCK_SHIFT)
#define DMR_BLOCK_MASK		(DMR_BLOCK_SIZE - 1)

/*
 * Upper bound on the number of zones a device may have. The kernel
 * enforces the same bound (RTIER_MAX_ZONES, kernel/dm-rtier.h) when it
 * derives the zone count of a non-zoned secondary device from the
 * recorded zone size; this one fails earlier, with a message naming the
 * offending zone size. Keep the two values in sync.
 */
#define DMR_MAX_ZONES		(1U << 20)

#define DMR_BLOCK_SHIFT_BITS	(DMR_BLOCK_SHIFT + 3)
#define DMR_BLOCK_SIZE_BITS	(DMR_BLOCK_SIZE << 3)
#define DMR_BLOCK_MASK_BITS	(DMR_BLOCK_SIZE_BITS - 1)

#define DMR_BLOCK_SECTORS_SHIFT	(DMR_BLOCK_SHIFT - 9)
#define DMR_BLOCK_SECTORS	(DMR_BLOCK_SIZE >> 9)
#define DMR_BLOCK_SECTORS_MASK	(DMR_BLOCK_SECTORS - 1)

#define dmr_blk2sect(b)		((b) << DMR_BLOCK_SECTORS_SHIFT)
#define dmr_sect2blk(s)		((s) >> DMR_BLOCK_SECTORS_SHIFT)

#define DIV_ROUND_UP(n, d)	(((n) + (d) - 1) / (d))

/*
 * Chunk mapping table metadata: 512 8-bytes entries per 4KB block.
 */
#define DMR_MAP_ENTRIES		(DMR_BLOCK_SIZE / sizeof(struct dm_rtier_map))
#define DMR_MAP_ENTRIES_MASK	(DMR_MAP_ENTRIES - 1)
#define DMR_MAP_UNMAPPED	UINT_MAX

/*
 * Shadow table metadata: one __le32 zone id per chunk, 1024 entries
 * per 4KB block. Same formula on both sides (dm-rtier-tier-shadow.h).
 */
#define DMR_SHADOW_ENTRIES		(DMR_BLOCK_SIZE / 4)

/*
 * Recovery checkpoint slot layout (v2) in the tertiary metadata zone of
 * the secondary (zoned) device, using device-local 4KB blocks:
 *
 *   block 0                                     tertiary super block
 *   block 1                                     slot A checkpoint SB
 *   block 2 .. 1 + nr_map_blocks                slot A map mirror
 *   then nr_shadow_blocks blocks                slot A shadow mirror
 *   then nr_crc_blocks blocks                   slot A per-block CRC array
 *   then slot B, same shape                    (ping-pong)
 *
 * A slot therefore occupies
 *   1 + nr_map_blocks + nr_shadow_blocks + nr_crc_blocks
 * blocks, with nr_crc_blocks =
 *   DIV_ROUND_UP((nr_map_blocks + nr_shadow_blocks) * 4, 4096).
 * The whole checkpoint area must fit in the single conventional zone
 * holding the tertiary SB:
 *   1 + 2 * slot_blocks <= zone_nr_blocks
 */
static inline unsigned int dmr_ckpt_nr_crc_blocks(
					unsigned int nr_map_blocks,
					unsigned int nr_shadow_blocks)
{
	return DIV_ROUND_UP(((__u64)nr_map_blocks + (__u64)nr_shadow_blocks) * 4,
			    DMR_BLOCK_SIZE);
}

/* Number of 4KB blocks occupied by one checkpoint slot. */
static inline unsigned int dmr_ckpt_slot_blocks(unsigned int nr_map_blocks,
						unsigned int nr_shadow_blocks)
{
	return 1 + nr_map_blocks + nr_shadow_blocks +
		dmr_ckpt_nr_crc_blocks(nr_map_blocks, nr_shadow_blocks);
}

static inline __u64 dmr_ckpt_slot_sb(unsigned int nr_map_blocks,
				     unsigned int nr_shadow_blocks,
				     unsigned int slot)
{
	if (slot == 0)
		return 1;
	return 1 + (__u64)dmr_ckpt_slot_blocks(nr_map_blocks,
					       nr_shadow_blocks);
}

static inline __u64 dmr_ckpt_slot_map(unsigned int nr_map_blocks,
				      unsigned int nr_shadow_blocks,
				      unsigned int slot, unsigned int i)
{
	return dmr_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot) + 1 + i;
}

static inline __u64 dmr_ckpt_slot_shadow(unsigned int nr_map_blocks,
					 unsigned int nr_shadow_blocks,
					 unsigned int slot, unsigned int i)
{
	return dmr_ckpt_slot_map(nr_map_blocks, nr_shadow_blocks, slot,
				 nr_map_blocks) + i;
}

static inline __u64 dmr_ckpt_slot_crc(unsigned int nr_map_blocks,
				      unsigned int nr_shadow_blocks,
				      unsigned int slot, unsigned int i)
{
	return dmr_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks, slot) +
		1 + nr_map_blocks + nr_shadow_blocks + i;
}

/* Total number of blocks used by the tertiary SB plus both slots. */
static inline __u64 dmr_ckpt_nr_blocks(unsigned int nr_map_blocks,
				       unsigned int nr_shadow_blocks)
{
	return 1 + 2 * (__u64)dmr_ckpt_slot_blocks(nr_map_blocks,
						  nr_shadow_blocks);
}

/*
 * Sanity check the map and shadow table block counts before they are
 * used to size buffers or derive slot addresses. Values coming from
 * disk are untrusted: an oversized one overflows the CRC array, and a
 * huge one overflows the "nr * DMR_BLOCK_SIZE" allocation size
 * computation. The only upper bound now is the zone capacity (the v1
 * 896-map-block cap died with the CRC array moving out of the 4KB
 * checkpoint super block).
 */
static inline int dmr_ckpt_map_blocks_valid(unsigned int nr_map_blocks,
					    unsigned int nr_shadow_blocks,
					    __u64 zone_nr_blocks)
{
	if (!nr_map_blocks)
		return 0;
	if (zone_nr_blocks &&
	    dmr_ckpt_nr_blocks(nr_map_blocks, nr_shadow_blocks) >
	    zone_nr_blocks)
		return 0;
	return 1;
}

/*
 * Default number of sequential zones reserved for reclaim.
 */
#define DMR_NR_RESERVED_SEQ	16

/*
 * Default percentage of the regular device held back from the exposed
 * capacity, so that a slightly smaller replacement device can still be
 * recovered onto (see --reserve).
 */
#define DMR_RESERVE_PCT		3

/*
 * Device types.
 */
enum dmr_dev_type {
	DMR_TYPE_ZONED_HA = 1,
	DMR_TYPE_ZONED_HM,
	DMR_TYPE_REGULAR,
};

/*
 * Device flags.
 */
#define DMR_VERBOSE		0x00000001
#define DMR_VVERBOSE		0x00000002
#define DMR_REPAIR		0x00000004
#define DMR_OVERWRITE		0x00000008
#define DMR_METADATA_BDEV	0x00000010
#define DMR_DRY_RUN		0x00000020
#define DMR_ALLOW_MISSING_TERTIARY 0x00000040
#define DMR_DUMP_MAP		0x00000080
#define DMR_DUMP_ZONES		0x00000100
#define DMR_JSON		0x00000200
#define DMR_STATUS_WP		0x00000400
#define DMR_STATUS_HEAT		0x00000800
#define DMR_STATUS_LEGACY	0x00001000

/*
 * Operations.
 */
enum dmr_op {
	DMR_OP_FORMAT = 1,
	DMR_OP_CHECK,
	DMR_OP_REPAIR,
	DMR_OP_RELABEL,
	DMR_OP_START,
	DMR_OP_STOP,
	DMR_OP_RECOVER,
	DMR_OP_DUMP,
	DMR_OP_DUMP_META,
	DMR_OP_STATUS,
};

/*
 * Block device descriptor.
 */
struct dmr_block_dev {
	char		*path;
	char		*name;
	char		*serial;

	enum dmr_dev_type type;
	bool		direct_io;

	uuid_t		uuid;
	__u64		capacity;
	__u64		runt_sectors;	/* capacity % zone_nr_sectors (0 = none) */

	__u64		block_offset;

	size_t		zone_nr_sectors;
	size_t		zone_nr_blocks;

	unsigned int	nr_zones;

	int		fd;
};

/**
 * Result of probing a device's local block 0 for a super block.
 *
 * Both the primary super block (on the first device) and the tertiary one
 * (on the secondary device) live at local block 0 of their own device, so
 * this read needs no geometry - which is what makes it usable as the zone
 * size source for a non-zoned secondary device, and as the device order
 * discriminator for single-device auto-pairing (only the secondary device
 * carries a copy with sb_block == 0).
 */
struct dmr_sb_probe {
	unsigned int	zone_nr_blocks;	/* 0 = legacy, not recorded */
	__u64		sb_block;
	bool		is_tertiary;
};

/*
 * Device descriptor.
 */
struct dmr_dev {

	/* Device block devices */
	struct dmr_block_dev *bdev;
	int		nr_bdev;
	int		op;
	unsigned int	flags;
	/* Explicit metadata set to keep on an equal-generation torn pair
	 * (--force-set=0|1); -1 = unset. */
	int		force_set;
	char		label[DMR_LABEL_LEN];
	char		new_label[DMR_LABEL_LEN];
	uuid_t		uuid;

	/* Device info */
	__u64		capacity;
	/* Quantized global space: Σ nr_zones × zone_nr_sectors. The raw
	 * capacity sum is smaller by the runt gap(s); use this for anything
	 * that walks the global sector space. */
	__u64		global_sectors;

	unsigned int	nr_zones;
	unsigned int	nr_meta_zones;
	unsigned int	nr_meta_blocks;
	unsigned int	nr_reserved_seq;
	unsigned int	nr_chunks;
	unsigned int	nr_usable_zones;
	unsigned int	max_nr_meta_zones;
	unsigned int	last_meta_zone;
	unsigned int	total_nr_meta_zones;
	unsigned int	nr_cache_zones;

	struct blk_zone	*zones;

	size_t		zone_nr_sectors;
	size_t		zone_nr_blocks;

	/* First metadata zone */
	unsigned int	sb_version;
	struct blk_zone	*sb_zone;
	__u64		sb_block;

	/* Zone bitmaps */
	size_t		zone_nr_bitmap_blocks;
	unsigned int	nr_bitmap_blocks;
	__u64		bitmap_block;

	/* Mapping table */
	unsigned int	nr_map_blocks;
	__u64		map_block;

	/* Shadow table (nr_chunks __le32 zone ids, right after the map). */
	unsigned int	nr_shadow_blocks;
	__u64		shadow_block;

	/* Feature flags (DMR_FEAT_*), read from the super block. */
	__u32		features;

	/* Format-time capacity headroom, in zones (0 = none). */
	unsigned int	headroom_zones;

	/* --reserve percentage (0 = disabled). */
	unsigned int	reserve_pct;

	/*
	 * Explicit zone size in MiB for a secondary device that has no
	 * hardware zone size (--zone-size). Unset: the value recorded on
	 * disk (read back from the secondary device's local block 0) is
	 * used, and only failing that the built-in default.
	 */
	unsigned int	zone_size_mb;
	bool		zone_size_given;
	/* Zone size source (DMR_ZONE_SZ_*), for --dump. */
	int		zone_size_src;

	/* --recover-from-smr: file to back up the tertiary SB into before it is
	 * rebuilt (NULL = no backup). */
	char		*backup_tertiary;

	/* --dump-bitmap=<id>: dump one zone's bitmap block by block. */
	bool		dump_bitmap_set;
	unsigned int	dump_bitmap_id;

	/* --start: per-target ctr table key=value overrides, appended
	 * after the two device paths. */
#define DMR_MAX_CTR_PARAMS	15
#define DMR_CTR_PARAM_LEN	64
	char		ctr_params[DMR_MAX_CTR_PARAMS][DMR_CTR_PARAM_LEN];
	unsigned int	nr_ctr_params;

};

/*
 * In-memory representation of a metadata set.
 */
struct dmr_meta_set {

	int		id;
	unsigned int	flags;

	__u64		sb_block;
	__u64		map_block;
	__u64		bitmap_block;

	__u8		buf[DMR_BLOCK_SIZE];
	__u8		*map_buf;
	__u8		*shadow_buf;

	__u64		gen;

	unsigned int	nr_mapped_chunks;
	unsigned int	nr_buf_chunks;

	unsigned int	error_count;
	unsigned int	total_error_count;

};

/*
 * Bitmap operations.
 */
static inline int dmr_test_bit(__u8 *bitmap,
			       unsigned int bit)
{
	return bitmap[bit >> 3] & (1 << (bit & 0x7));
}
static inline void dmr_set_bit(__u8 *bitmap,
			       unsigned int bit)
{
	bitmap[bit >> 3] |= 1 << (bit & 0x7);
}
static inline void dmr_clear_bit(__u8 *bitmap,
				 unsigned int bit)
{
	bitmap[bit >> 3] &= ~(1 << (bit & 0x7));
}

/*
 * Metadata set flags.
 */
#define DMR_MSET_SB_VALID	0x00000001
#define DMR_MSET_MAP_VALID	0x00000002
#define DMR_MSET_BITMAP_VALID	0x00000004
#define DMR_MSET_VALID		(DMR_MSET_SB_VALID |  \
				 DMR_MSET_MAP_VALID |	\
				 DMR_MSET_BITMAP_VALID)

#define dmr_bdev_is_ha(bdev)	((bdev)->type == DMR_TYPE_ZONED_HA)
#define dmr_bdev_is_hm(bdev)	((bdev)->type == DMR_TYPE_ZONED_HM)
#define dmr_bdev_is_zoned(bdev)	(dmr_bdev_is_ha(bdev) || dmr_bdev_is_hm(bdev))

#define dmr_zone_type(z)	(z)->type
#define dmr_zone_unknown(z)	((z)->type == BLK_ZONE_TYPE_UNKNOWN)
#define dmr_zone_conv(z)	((z)->type == BLK_ZONE_TYPE_CONVENTIONAL)
#define dmr_zone_seq_req(z)	((z)->type == BLK_ZONE_TYPE_SEQWRITE_REQ)
#define dmr_zone_seq_pref(z)	((z)->type == BLK_ZONE_TYPE_SEQWRITE_PREF)
#define dmr_zone_rnd(z)		(dmr_zone_conv(z) || dmr_zone_seq_pref(z))

static inline bool dmr_zone_is_cache(struct dmr_dev *dev, struct blk_zone *zone)
{
	if (dev->nr_bdev > 1)
		return dmr_zone_unknown(zone);
	return dmr_zone_rnd(zone);
}

static inline const char *dmr_zone_type_str(struct blk_zone *zone)
{
	switch (dmr_zone_type(zone)) {
	case BLK_ZONE_TYPE_CONVENTIONAL:
		return( "Conventional" );
	case BLK_ZONE_TYPE_SEQWRITE_REQ:
		return( "Sequential-write-required" );
	case BLK_ZONE_TYPE_SEQWRITE_PREF:
		return( "Sequential-write-preferred" );
	}
	return( "Unknown-type" );
}

#define dmr_zone_cond(z)	(z)->cond

static inline const char *dmr_zone_cond_str(struct blk_zone *zone)
{
	switch (dmr_zone_cond(zone)) {
	case BLK_ZONE_COND_NOT_WP:
		return "Not-write-pointer";
	case BLK_ZONE_COND_EMPTY:
		return "Empty";
	case BLK_ZONE_COND_IMP_OPEN:
		return "Implicit-open";
	case BLK_ZONE_COND_EXP_OPEN:
		return "Explicit-open";
	case BLK_ZONE_COND_CLOSED:
		return "Closed";
	case BLK_ZONE_COND_READONLY:
		return "Read-only";
	case BLK_ZONE_COND_FULL:
		return "Full";
	case BLK_ZONE_COND_OFFLINE:
		return "Offline";
	}
	return "Unknown-condition";
}

#define dmr_zone_empty(z)	(dmr_zone_cond(z) == BLK_ZONE_COND_EMPTY)
#define dmr_zone_full(z)	(dmr_zone_cond(z) == BLK_ZONE_COND_FULL)

#define dmr_zone_sector(z)	(z)->start
#define dmr_zone_id(dev, zone)	((unsigned int)(dmr_zone_sector(zone) / (dev)->zone_nr_sectors))

/*
 * Software sequential zone: an SMR conventional zone other than zone 0.
 * The kernel treats these as part of the sequential pool (RTIER_SEQ_SOFT),
 * but they are random-writable: no hardware write pointer and no software
 * wp either. Zone 0 stays conventional (rnd) as the tertiary super block +
 * checkpoint home. Mirrors rtier_init_zone().
 */
static inline bool dmr_zone_is_soft_seq(struct dmr_dev *dev,
					struct blk_zone *zone)
{
	return dmr_zone_conv(zone) && dmr_zone_id(dev, zone) != 0;
}

/*
 * Hardware sequential zone: seq-req or seq-pref, the only class with a
 * write pointer (and the "valid block after wp" semantics that comes with
 * it). Mirrors rtier_is_seq().
 */
static inline bool dmr_zone_is_hw_seq(struct dmr_dev *dev,
				      struct blk_zone *zone)
{
	return dmr_zone_seq_req(zone) || dmr_zone_seq_pref(zone);
}

/*
 * Any sequential-pool zone: hardware (seq-req / seq-pref) or software
 * (conventional non-zone-0). Mirrors rtier_is_any_seq().
 */
static inline bool dmr_zone_is_any_seq(struct dmr_dev *dev,
				       struct blk_zone *zone)
{
	return dmr_zone_is_hw_seq(dev, zone) ||
		dmr_zone_is_soft_seq(dev, zone);
}

#define dmr_zone_length(z)	(z)->len
#define dmr_zone_wp_sector(z)	(z)->wp
#define dmr_zone_need_reset(z)	(int)(z)->reset
#define dmr_zone_non_seq(z)	(int)(z)->non_seq

unsigned int dmr_block_zone_id(struct dmr_dev *dev, __u64 block);
struct dmr_block_dev *dmr_block_to_bdev(struct dmr_dev *dev,
					__u64 block, __u64 *ret_block);
struct dmr_block_dev *dmr_sector_to_bdev(struct dmr_dev *dev,
					 __u64 sector, __u64 *ret_sector);
static inline struct dmr_block_dev *dmr_zone_to_bdev(struct dmr_dev *dev,
						     struct blk_zone *zone)
{
	return dmr_sector_to_bdev(dev, zone->start, NULL);
}

/*
 * The tertiary/checkpoint zone: the first zone of the capacity (last) device.
 * It carries the tertiary super block and both checkpoint slots and has no
 * data bitmap, so check/dump must skip it.
 *
 * Identified by *position*, not by zoned-ness: a non-zoned capacity device
 * (an ordinary HDD) is emulated into conventional zones, so a
 * dmr_bdev_is_zoned() test would never match it and the zone would be treated
 * as an ordinary free data zone (wrong role, and --check would validate a
 * bitmap slot it does not own). Mirrors the kernel's rtier_is_meta(zone 0)
 * and its skip in rtier_update_zone().
 */
static inline bool dmr_zone_is_tertiary(struct dmr_dev *dev,
					struct blk_zone *zone)
{
	struct dmr_block_dev *bdev = dmr_zone_to_bdev(dev, zone);

	return bdev == &dev->bdev[dev->nr_bdev - 1] &&
		dmr_zone_sector(zone) == dmr_blk2sect(bdev->block_offset);
}

/*
 * A runt zone is a shorter last zone (device capacity not a multiple of the
 * zone size). It can only be detected by length: the kernel reports the runt
 * zone's condition as EMPTY on null_blk and as OFFLINE on a real HM-SMR drive,
 * so the condition alone is not reliable. This predicate is only valid because
 * dmr_get_dev_zones() rejects a short zone that is not the last one of its
 * device (the check there uses the device-local start), so "length differs"
 * here means "the last zone of the device is short". Anyone changing the zone
 * walk must re-verify that invariant.
 */
static inline bool dmr_zone_is_runt(struct dmr_dev *dev, struct blk_zone *zone)
{
	return dmr_zone_length(zone) != dev->zone_nr_sectors;
}

/*
 * Whether a zone counts as usable: not read-only, not offline, and - on the
 * zoned device only - not a runt zone. The regular device's runt zone still
 * counts as usable (the kernel's rtier_emulate_zones() increments
 * nr_useable_zones before marking the zone OFFLINE); it is simply never
 * allocatable. This is the single implementation used by
 * dmr_locate_metadata() and the unit tests. "Counted as usable" and
 * "allocatable" are two different things, do not conflate them.
 */
static inline bool dmr_zone_is_usable(struct dmr_dev *dev, struct blk_zone *zone)
{
	if (dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY ||
	    dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE)
		return false;

	if (dmr_zone_is_runt(dev, zone) &&
	    dmr_bdev_is_zoned(dmr_zone_to_bdev(dev, zone)))
		return false;

	return true;
}

/*
 * Health classification of a mapped data zone for map structural checking.
 * READONLY is deliberately not an error: the kernel keeps the mapping
 * readable, returns -EROFS on writes and discards, and quarantines the zone
 * from allocation. --check therefore only warns and must not let --repair
 * unmap the chunk. OFFLINE is a hard structural error; a runt zone is kept
 * separate because it needs the device geometry, not just the condition.
 */
enum dmr_zone_health {
	DMR_ZONE_HEALTH_OK,
	DMR_ZONE_HEALTH_READONLY,
	DMR_ZONE_HEALTH_OFFLINE,
};

static inline enum dmr_zone_health
dmr_zone_health(struct blk_zone *zone)
{
	if (dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE)
		return DMR_ZONE_HEALTH_OFFLINE;
	if (dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY)
		return DMR_ZONE_HEALTH_READONLY;
	return DMR_ZONE_HEALTH_OK;
}

/*
 * Number of written blocks in a zone, that is, the zone write pointer
 * position relative to the start of the zone, in blocks.
 *
 * The write pointer of a zone is only meaningful for sequential write
 * required zones that are neither full, read-only nor offline: for all
 * other zones the kernel reports an invalid write pointer position
 * (ULLONG_MAX), so "wp - start" must never be used directly. A full zone
 * is entirely written, hence its write pointer is at the end of the zone.
 */
static inline unsigned int dmr_zone_wp_block(struct dmr_dev *dev,
					     struct blk_zone *zone)
{
	unsigned int wp_block;

	if (dmr_zone_full(zone))
		return dev->zone_nr_blocks;

	if (dmr_zone_wp_sector(zone) == (__u64)-1 ||
	    dmr_zone_wp_sector(zone) < dmr_zone_sector(zone))
		return 0;

	wp_block = dmr_sect2blk(dmr_zone_wp_sector(zone) -
				dmr_zone_sector(zone));

	return wp_block > dev->zone_nr_blocks ?
		dev->zone_nr_blocks : wp_block;
}

/*
 * Whether a zone's hardware write pointer is a usable upper bound.
 * Read-only and offline zones report an invalid write pointer that
 * dmr_zone_wp_block() clamps to zero, so using that zero as a bound would
 * declare every valid block "after the wp" and, on repair, clear the whole
 * bitmap. The kernel reads such zones bitmap-authoritative
 * (kernel/dm-rtier-target.c:363-374); AGENTS.md item 3 requires the same
 * rescue rule here.
 */
static inline bool dmr_zone_wp_is_bound(struct dmr_dev *dev,
					struct blk_zone *zone)
{
	return dmr_zone_is_hw_seq(dev, zone) &&
		dmr_zone_health(zone) == DMR_ZONE_HEALTH_OK;
}

int dmr_open_bdev(struct dmr_block_dev *dev, enum dmr_op op, int flags);
void dmr_close_bdev(struct dmr_block_dev *dev);
int dmr_get_bdev_holder(struct dmr_block_dev *dev, char *holder);
int dmr_bdev_name_is_zoned(const char *name);
int dmr_bdev_is_dm(const char *name);
/*
 * @given_tertiary_out (may be NULL): whether the given device carries the
 * tertiary super block copy, i.e. is the capacity device. Only meaningful
 * for a non-zoned given device; it lets the caller assemble the pair
 * without probing the same block twice.
 */
int dmr_find_partner(const char *given_path, int given_zoned,
		     char ***matches_out, unsigned int *nr_out,
		     bool *given_tertiary_out);
int dmr_read_sb_label(const char *path, char *label, size_t len);

int dmr_sync_dev(struct dmr_dev *dev);
int dmr_get_dev_zones(struct dmr_dev *dev);
int dmr_probe_sb(struct dmr_block_dev *bdev, struct dmr_sb_probe *out);
int dmr_set_bdev_zone_size(struct dmr_block_dev *bdev, size_t zone_nr_sectors);

/* Zone size sources (dev->zone_size_src), for --dump. */
#define DMR_ZONE_SZ_HW		0	/* zoned device chunk_sectors */
#define DMR_ZONE_SZ_SB		1	/* super block at local block 0 */
#define DMR_ZONE_SZ_OPTION	2	/* --zone-size */
#define DMR_ZONE_SZ_DEFAULT	3	/* built-in default */

/* Built-in zone size (MiB) for a non-zoned secondary device when neither
 * the super block nor --zone-size provides one (format of a blank device).
 * Must match the kernel's zone_size_mb module parameter default. */
#define DMR_ZONE_SIZE_MB_DEFAULT	64
int dmr_reset_zone(struct dmr_dev *dev, struct blk_zone *zone);
int dmr_reset_zones(struct dmr_dev *dev);
int dmr_write_block(struct dmr_dev *dev, __u64 block, __u8 *buf);
int dmr_read_block(struct dmr_dev *dev, __u64 block, __u8 *buf);
void dmr_get_label(struct dmr_dev *dev, char *label, bool check);

__u32 dmr_crc32(__u32 crc, const void *address, size_t length);

int dmr_locate_metadata(struct dmr_dev *dev, unsigned int nr_chunks_override);
int dmr_recover(struct dmr_dev *dev);
int dmr_dump_ckpt(struct dmr_dev *dev);
int dmr_dump(struct dmr_dev *dev);
int dmr_status(struct dmr_dev *dev, char *dm_name);
int dmr_write_super(struct dmr_dev *dev, __u64 gen, __u64 offset,
		    __u32 features, bool tertiary);
int dmr_write_ckpt_slot(struct dmr_dev *dev, __u8 *map_buf,
			__u8 *shadow_buf, __u64 gen, unsigned int slot);
int dmr_read_ckpt(struct dmr_dev *dev, struct dm_rtier_ckpt_super *ckpt,
		  __u8 *map_buf, __u8 *shadow_buf); /* slot index or -errno */
int dmr_format(struct dmr_dev *dev);
int dmr_check(struct dmr_dev *dev);
int dmr_repair(struct dmr_dev *dev);
int dmr_relabel(struct dmr_dev *dev);
int dmr_init_dm(int log_level);
int dmr_start(struct dmr_dev *dev);
int dmr_stop(struct dmr_dev *dev, char *dm_dev);
int dmr_load_module(const char *modname, int log_level);

#endif /* __DMR_H__ */
