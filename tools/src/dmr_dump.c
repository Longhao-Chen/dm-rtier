// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * dmradm --dump: read-only, full metadata dump of a regular + zoned
 * device pair. This is deliberately NOT a check: damaged metadata is
 * printed with INVALID annotations and the report is still produced,
 * so that debugging a half-dead device is possible. Nothing here ever
 * writes to any device.
 */
#include "dmr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <asm/byteorder.h>

/*
 * Super block validity, as far as the dump is concerned. The raw field
 * values are printed in all cases; the state only controls whether the
 * layout counts derived from the block may be used to address anything.
 */
enum dmr_dump_sb_state {
	DMR_DUMP_SB_OK,
	DMR_DUMP_SB_IOERR,
	DMR_DUMP_SB_MAGIC,
	DMR_DUMP_SB_CRC,
	DMR_DUMP_SB_VERSION,
};

struct dmr_dump_sb {
	__u64		block;
	unsigned int	state;
	__u32		stored_crc, calc_crc;
	struct dm_rtier_super sb;	/* stored values as read */

	/*
	 * Layout counts, only valid for addressing when counts_ok is
	 * set. They are never taken at face value: every count coming
	 * from disk is checked against the physical metadata bound
	 * before being used to size a buffer or derive an address.
	 */
	bool		counts_ok;
	unsigned int	nr_meta_blocks;
	unsigned int	nr_map_blocks;
	unsigned int	nr_shadow_blocks;
	unsigned int	nr_bitmap_blocks;
	unsigned int	nr_chunks;

	/* Per-field sanity, for the §2 annotations. */
	bool		f_meta, f_map, f_shadow, f_bitmap, f_chunks;
};

struct dmr_dump_map {
	bool		valid;
	unsigned int	nr_chunks;
	__u32		*dzone;		/* host endian */
	__u32		*bzone;
	unsigned int	nr_mapped, nr_buffered, nr_unmapped;
	unsigned int	nr_conflicts;
	unsigned int	nr_invalid_zones;
};

struct dmr_dump_conflict {
	unsigned int	chunk;
	unsigned int	zone;
	unsigned int	other;
	bool		is_bzone;
};

struct dmr_dump_zone {
	enum dmr_dump_role role;
	__u32		chunk;		/* owning chunk via dzone */
	__u32		bzone_chunk;	/* owning chunk via bzone */
	bool		weight_valid;
	unsigned int	weight;
	unsigned int	after_wp;
};

enum dmr_dump_ckpt_state {
	DMR_DUMP_CKPT_UNREADABLE,
	DMR_DUMP_CKPT_EMPTY,
	DMR_DUMP_CKPT_INVALID_MAGIC,
	DMR_DUMP_CKPT_INVALID_VERSION,
	DMR_DUMP_CKPT_CRC_MISMATCH,
	DMR_DUMP_CKPT_COUNT_MISMATCH,
	DMR_DUMP_CKPT_OK,
};

struct dmr_dump_ckpt {
	unsigned int	state;
	__u32		stored_crc, calc_crc;
	/* Full 4KB slot block: the struct occupies the first 512 bytes
	 * and the per-map-block CRC array the tail. */
	__u8		buf[DMR_BLOCK_SIZE];
};

/* One locate probe step (§4.5 replay). */
struct dmr_dump_probe {
	unsigned int	zone_id;
	const char	*dev_name;
	unsigned int	state;		/* DMR_DUMP_PROBE_* */
	__u64		gen;
};

enum {
	DMR_DUMP_PROBE_VALID,
	DMR_DUMP_PROBE_INVALID,
	DMR_DUMP_PROBE_EMPTY,
};

/* One sysfs attribute per device, read as a string ("n/a" on failure). */
struct dmr_dump_dev_env {
	char	queue_zoned[32];
	char	chunk_sectors[32];
	char	nr_zones[32];
	char	zone_append_max_bytes[32];
	char	max_open_zones[32];
	char	max_active_zones[32];
	char	write_same_max_bytes[32];
	char	write_granularity[32];
	char	logical_block_size[32];
	char	physical_block_size[32];
	char	minimum_io_size[32];
	char	optimal_io_size[32];
	char	rotational[32];
	char	scheduler[32];
	char	discard_granularity[32];
	char	discard_max_bytes[32];
	char	discard_zeroes_data[32];
	char	max_sectors_kb[32];
	char	iostats[32];
	char	device_model[64];
	char	device_firmware[64];
	char	device_serial[64];
	char	device_wwid[64];
};

struct dmr_dump_ctx {
	struct dmr_dev		*dev;
	struct dmr_dump_sb	sb[2];
	struct dmr_dump_sb	tertiary;
	int			active;		/* 0/1, -1 none */

	/* Recovery checkpoint */
	__u32			features;
	bool			tertiary_valid;
	unsigned int		ckpt_nr_map_blocks;	/* 0 = unknown */
	unsigned int		ckpt_nr_shadow_blocks;	/* 0 = unknown */
	struct dmr_dump_ckpt	ckpt[2];
	int			ckpt_chosen;		/* -1 none */

	/* Active set map and per-zone rows */
	struct dmr_dump_map	map;
	struct dmr_dump_conflict *conflicts;
	struct dmr_dump_zone	*zones;

	/* Locate probe replay */
	struct dmr_dump_probe	*probes;
	unsigned int		nr_probes;

	/* Two-set diffs (§4.4), computed once for both output modes */
	bool			diff_ok;
	unsigned int		diff_block_count;
	unsigned int		diff_chunk_count;
	unsigned int		diff_bitmap_zones;

	/* Environment (§7) */
	struct dmr_dump_dev_env	env[2];
	bool			module_loaded;
	char			module_refcnt[32];
	char			mod_ckpt_disable[32];
	char			mod_ckpt_interval_ms[32];
	char			mod_discard_batch_count[32];
	char			mod_reclaim_cache_free_hwm[32];
	char			mod_tier_enable[32];
	char			mod_tier_promote_ghost[32];
	char			mod_tier_promote_heat[32];
	char			mod_tier_heat_age_period[32];
	char			mod_migrate_batch[32];
	char			mod_migrate_emergency_free_hwm[32];
	char			mod_tier_promote_free_hwm[32];
	char			mod_tier_promote_heat_min[32];
	char			mod_tier_debug_copy_slice[32];
	char			mod_tier_shadow[32];
	char			mod_tier_shadow_pressure[32];
	char			mod_tier_debug_bdev_dying[32];
	char			mod_migrate_debug_cooldown_secs[32];
	char			mod_migrate_debug_ghost_cooldown_secs[32];
	char			mod_lru_throttle_hz[32];

	/* Explicit warnings, echoed in both output modes */
	char			*warnings[16];
	unsigned int		nr_warnings;
};

static struct dmr_block_dev *dump_smr(struct dmr_dev *dev)
{
	return &dev->bdev[dev->nr_bdev - 1];
}

static void dump_warn(struct dmr_dump_ctx *ctx, const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	int len;

	if (ctx->nr_warnings >= 16)
		return;

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	if (len <= 0)
		return;

	ctx->warnings[ctx->nr_warnings++] = strdup(buf);
}

/* Copy an on-disk byte array into a NUL-terminated, printable string. */
static void dump_str(char *dst, size_t size, const __u8 *src, size_t len)
{
	if (len >= size)
		len = size - 1;
	memcpy(dst, src, len);
	dst[len] = '\0';
}

static const char *dump_sb_state_str(unsigned int state)
{
	switch (state) {
	case DMR_DUMP_SB_OK:
		return "OK";
	case DMR_DUMP_SB_IOERR:
		return "INVALID (read failed)";
	case DMR_DUMP_SB_MAGIC:
		return "INVALID (magic mismatch)";
	case DMR_DUMP_SB_CRC:
		return "INVALID (CRC mismatch)";
	case DMR_DUMP_SB_VERSION:
		return "INVALID (version mismatch)";
	}
	return "INVALID";
}

static const char *dump_ckpt_state_str(unsigned int state)
{
	switch (state) {
	case DMR_DUMP_CKPT_OK:
		return "OK";
	case DMR_DUMP_CKPT_EMPTY:
		return "empty (never written)";
	case DMR_DUMP_CKPT_INVALID_MAGIC:
		return "INVALID (magic mismatch)";
	case DMR_DUMP_CKPT_INVALID_VERSION:
		return "INVALID (version mismatch)";
	case DMR_DUMP_CKPT_CRC_MISMATCH:
		return "INVALID (CRC mismatch)";
	case DMR_DUMP_CKPT_COUNT_MISMATCH:
		return "INVALID (map size mismatch)";
	}
	return "unreadable";
}

/* Short zone type labels for the one-line-per-zone table. */
static const char *dump_zone_type_str(struct blk_zone *zone)
{
	switch (dmr_zone_type(zone)) {
	case BLK_ZONE_TYPE_CONVENTIONAL:
		return "conv";
	case BLK_ZONE_TYPE_SEQWRITE_REQ:
		return "seq-req";
	case BLK_ZONE_TYPE_SEQWRITE_PREF:
		return "seq-pref";
	}
	return "unknown";
}

/* Condition string from the raw condition value (for the histogram). */
static const char *dump_cond_value_str(unsigned int cond)
{
	switch (cond) {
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

/*
 * Read one sysfs attribute into buf ("n/a" when missing). Reading the
 * environment is best effort by design: old kernels or foreign devices
 * simply report n/a.
 */
static void dump_sysfs_read(const char *path, char *buf, size_t size)
{
	FILE *f;
	size_t len;

	f = fopen(path, "r");
	if (!f) {
		snprintf(buf, size, "n/a");
		return;
	}
	if (!fgets(buf, size, f))
		snprintf(buf, size, "n/a");
	fclose(f);

	len = strlen(buf);
	while (len && (buf[len - 1] == '\n' || buf[len - 1] == ' '))
		buf[--len] = '\0';
}

static void dump_collect_env(struct dmr_dump_ctx *ctx)
{
	struct dmr_dump_dev_env *e;
	char path[PATH_MAX];
	int d;

	for (d = 0; d < ctx->dev->nr_bdev; d++) {
		struct dmr_block_dev *bdev = &ctx->dev->bdev[d];

		e = &ctx->env[d];
#define RD(q, f)							\
	do {								\
		snprintf(path, sizeof(path), "/sys/block/%s/queue/%s",	\
			 bdev->name, q);				\
		dump_sysfs_read(path, e->f, sizeof(e->f));		\
	} while (0)
		RD("zoned", queue_zoned);
		RD("chunk_sectors", chunk_sectors);
		RD("nr_zones", nr_zones);
		RD("zone_append_max_bytes", zone_append_max_bytes);
		RD("max_open_zones", max_open_zones);
		RD("max_active_zones", max_active_zones);
		RD("write_same_max_bytes", write_same_max_bytes);
		RD("write_granularity", write_granularity);
		RD("logical_block_size", logical_block_size);
		RD("physical_block_size", physical_block_size);
		RD("minimum_io_size", minimum_io_size);
		RD("optimal_io_size", optimal_io_size);
		RD("rotational", rotational);
		RD("scheduler", scheduler);
		RD("discard_granularity", discard_granularity);
		RD("discard_max_bytes", discard_max_bytes);
		RD("discard_zeroes_data", discard_zeroes_data);
		RD("max_sectors_kb", max_sectors_kb);
		RD("iostats", iostats);
#undef RD
#define RD2(q, f)							\
	do {								\
		snprintf(path, sizeof(path), "/sys/block/%s/device/%s",	\
			 bdev->name, q);				\
		dump_sysfs_read(path, e->f, sizeof(e->f));		\
	} while (0)
		RD2("model", device_model);
		RD2("firmware_rev", device_firmware);
		RD2("serial", device_serial);
		RD2("wwid", device_wwid);
#undef RD2
	}

	dump_sysfs_read("/sys/module/dm_rtier/refcnt", ctx->module_refcnt,
			sizeof(ctx->module_refcnt));
	ctx->module_loaded = strcmp(ctx->module_refcnt, "n/a") != 0;
	dump_sysfs_read("/sys/module/dm_rtier/parameters/ckpt_disable",
			ctx->mod_ckpt_disable, sizeof(ctx->mod_ckpt_disable));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/ckpt_interval_ms",
			ctx->mod_ckpt_interval_ms,
			sizeof(ctx->mod_ckpt_interval_ms));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/discard_batch_count",
			ctx->mod_discard_batch_count,
			sizeof(ctx->mod_discard_batch_count));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm",
			ctx->mod_reclaim_cache_free_hwm,
			sizeof(ctx->mod_reclaim_cache_free_hwm));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_enable",
			ctx->mod_tier_enable, sizeof(ctx->mod_tier_enable));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_promote_ghost",
			ctx->mod_tier_promote_ghost,
			sizeof(ctx->mod_tier_promote_ghost));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_promote_heat",
			ctx->mod_tier_promote_heat,
			sizeof(ctx->mod_tier_promote_heat));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_heat_age_period",
			ctx->mod_tier_heat_age_period,
			sizeof(ctx->mod_tier_heat_age_period));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/migrate_batch",
			ctx->mod_migrate_batch,
			sizeof(ctx->mod_migrate_batch));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/migrate_emergency_free_hwm",
			ctx->mod_migrate_emergency_free_hwm,
			sizeof(ctx->mod_migrate_emergency_free_hwm));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_promote_free_hwm",
			ctx->mod_tier_promote_free_hwm,
			sizeof(ctx->mod_tier_promote_free_hwm));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_promote_heat_min",
			ctx->mod_tier_promote_heat_min,
			sizeof(ctx->mod_tier_promote_heat_min));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_debug_copy_slice",
			ctx->mod_tier_debug_copy_slice,
			sizeof(ctx->mod_tier_debug_copy_slice));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_shadow",
			ctx->mod_tier_shadow, sizeof(ctx->mod_tier_shadow));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_shadow_pressure",
			ctx->mod_tier_shadow_pressure,
			sizeof(ctx->mod_tier_shadow_pressure));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/tier_debug_bdev_dying",
			ctx->mod_tier_debug_bdev_dying,
			sizeof(ctx->mod_tier_debug_bdev_dying));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/migrate_debug_cooldown_secs",
			ctx->mod_migrate_debug_cooldown_secs,
			sizeof(ctx->mod_migrate_debug_cooldown_secs));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/migrate_debug_ghost_cooldown_secs",
			ctx->mod_migrate_debug_ghost_cooldown_secs,
			sizeof(ctx->mod_migrate_debug_ghost_cooldown_secs));
	dump_sysfs_read("/sys/module/dm_rtier/parameters/lru_throttle_hz",
			ctx->mod_lru_throttle_hz,
			sizeof(ctx->mod_lru_throttle_hz));
}

/*
 * Read one super block leniently. The raw field values are always
 * recorded; when the block carries rtier metadata but some layout count
 * exceeds the physical metadata bound, counts_ok stays false and every
 * section depending on that count is skipped (marked INVALID) instead.
 */
static void dump_read_sb(struct dmr_dump_ctx *ctx, __u64 block, bool tertiary,
			 struct dmr_dump_sb *out)
{
	struct dmr_dev *dev = ctx->dev;
	struct dm_rtier_super *sb;
	__u8 buf[DMR_BLOCK_SIZE];
	/* 64-bit: max_nr_meta_zones * zone_nr_blocks is the device size in
	 * blocks and reaches 2^32 at 16 TiB, where a 32-bit product wraps
	 * to 0 and turns every metadata count into "out of range". */
	__u64 max_meta_blocks;

	memset(out, 0, sizeof(*out));
	out->block = block;

	if (dmr_read_block(dev, block, buf) != 0) {
		out->state = DMR_DUMP_SB_IOERR;
		return;
	}

	sb = (struct dm_rtier_super *)buf;
	memcpy(&out->sb, sb, sizeof(out->sb));

	if (__le32_to_cpu(sb->magic) != DMR_MAGIC) {
		out->state = DMR_DUMP_SB_MAGIC;
		return;
	}

	out->stored_crc = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	out->calc_crc = dmr_crc32(__le64_to_cpu(sb->gen), buf, DMR_BLOCK_SIZE);
	if (out->stored_crc != out->calc_crc) {
		out->state = DMR_DUMP_SB_CRC;
		return;
	}

	if (__le32_to_cpu(sb->version) != DMR_META_VER) {
		out->state = DMR_DUMP_SB_VERSION;
		return;
	}

	out->state = DMR_DUMP_SB_OK;

	if (tertiary) {
		/*
		 * The tertiary super block is authoritative for the
		 * identity and the feature flags only. Its geometry
		 * fields are stale after a recovery onto a different
		 * sized device and must never be used for addressing
		 * (same rule as the kernel's rtier_check_sb()).
		 */
		return;
	}

	out->nr_meta_blocks = __le32_to_cpu(sb->nr_meta_blocks);
	out->nr_map_blocks = __le32_to_cpu(sb->nr_map_blocks);
	out->nr_shadow_blocks = __le32_to_cpu(sb->nr_shadow_blocks);
	out->nr_bitmap_blocks = __le32_to_cpu(sb->nr_bitmap_blocks);
	out->nr_chunks = __le32_to_cpu(sb->nr_chunks);

	/*
	 * Clamp every disk count to the physical metadata bound before
	 * it is used to size a buffer or derive an address. An
	 * out-of-range count only invalidates the dependent section.
	 */
	max_meta_blocks = (__u64)dev->max_nr_meta_zones *
		dev->zone_nr_blocks;
	out->f_meta = out->nr_meta_blocks >= 1 &&
		out->nr_meta_blocks <= max_meta_blocks;
	out->f_map = out->nr_map_blocks >= 1 &&
		out->nr_map_blocks < out->nr_meta_blocks;
	out->f_shadow = out->nr_map_blocks + out->nr_shadow_blocks <
		out->nr_meta_blocks;
	out->f_bitmap = out->nr_bitmap_blocks ==
		out->nr_meta_blocks - 1 - out->nr_map_blocks -
		out->nr_shadow_blocks &&
		out->nr_bitmap_blocks ==
		dev->nr_zones * dev->zone_nr_bitmap_blocks;
	out->f_chunks = out->nr_chunks >= 1 &&
		out->nr_chunks <=
		(unsigned int)out->nr_map_blocks * DMR_MAP_ENTRIES;
	out->counts_ok = out->f_meta && out->f_map &&
		out->f_shadow && out->f_bitmap && out->f_chunks;
}

/*
 * Probe the primary, secondary and tertiary super blocks. Mirrors the
 * location logic of dmr_check_superblocks(): the primary set sits at
 * the metadata start block; when it is valid the secondary follows its
 * own metadata extent, otherwise consecutive zones are scanned for a
 * magic match (the same search domain as check).
 */
static void dump_probe_sbs(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	__u8 buf[DMR_BLOCK_SIZE];
	unsigned int i;

	ctx->active = -1;

	dump_read_sb(ctx, dev->sb_block, false, &ctx->sb[0]);

	if (ctx->sb[0].state == DMR_DUMP_SB_OK && ctx->sb[0].counts_ok) {
		unsigned int nr_meta_zones =
			DIV_ROUND_UP(ctx->sb[0].nr_meta_blocks,
				     dev->zone_nr_blocks);

		ctx->sb[1].block = ctx->sb[0].block +
			(__u64)nr_meta_zones * dev->zone_nr_blocks;
		dump_read_sb(ctx, ctx->sb[1].block, false, &ctx->sb[1]);
	} else {
		__u64 block;
		bool found = false;

		for (i = 0; i < dev->max_nr_meta_zones - 1; i++) {
			block = dev->sb_block +
				(__u64)(i + 1) * dev->zone_nr_blocks;
			if (dmr_read_block(dev, block, buf) != 0)
				continue;
			if (__le32_to_cpu(((struct dm_rtier_super *)buf)->magic)
			    == DMR_MAGIC) {
				dump_read_sb(ctx, block, false, &ctx->sb[1]);
				found = true;
				break;
			}
		}
		if (!found)
			ctx->sb[1].state = DMR_DUMP_SB_IOERR;
	}

	dump_read_sb(ctx, dump_smr(dev)->block_offset, true,
		     &ctx->tertiary);

	/* The active set is the valid one with the highest generation. */
	if (ctx->sb[0].state == DMR_DUMP_SB_OK &&
	    ctx->sb[1].state == DMR_DUMP_SB_OK) {
		ctx->active = __le64_to_cpu(ctx->sb[0].sb.gen) >=
			__le64_to_cpu(ctx->sb[1].sb.gen) ? 0 : 1;
	} else if (ctx->sb[0].state == DMR_DUMP_SB_OK) {
		ctx->active = 0;
	} else if (ctx->sb[1].state == DMR_DUMP_SB_OK) {
		ctx->active = 1;
	}
}

/*
 * §4.5: local replay of the metadata location walk. This mirrors the
 * walk order of dmr_locate_metadata() (first cache zone onwards) and
 * the secondary super block search domain of dmr_check_superblocks()
 * without adding a probe callback to the shared locate path. If the two
 * ever drift apart, t23 cross-checks the reported positions.
 */
static void dump_collect_probes(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	struct dmr_dump_probe *p;
	__u8 buf[DMR_BLOCK_SIZE];
	struct dm_rtier_super *sb;
	unsigned int sb_zone = dmr_block_zone_id(dev, dev->sb_block);
	unsigned int i, n;

	n = dev->max_nr_meta_zones + 1;	/* cache candidates + tertiary */
	ctx->probes = calloc(n, sizeof(struct dmr_dump_probe));
	if (!ctx->probes) {
		fprintf(stderr, "Not enough memory\n");
		return;
	}

	for (i = 0; i < dev->max_nr_meta_zones; i++) {
		unsigned int zone_id = sb_zone + i;
		struct dmr_block_dev *bdev;
		__u64 block;

		if (zone_id >= dev->nr_zones)
			break;
		p = &ctx->probes[ctx->nr_probes++];
		p->zone_id = zone_id;
		bdev = dmr_zone_to_bdev(dev, &dev->zones[zone_id]);
		p->dev_name = bdev->name;
		block = dev->sb_block + (__u64)i * dev->zone_nr_blocks;

		if (dmr_read_block(dev, block, buf) != 0) {
			p->state = DMR_DUMP_PROBE_EMPTY;
			continue;
		}
		sb = (struct dm_rtier_super *)buf;
		if (__le32_to_cpu(sb->magic) != DMR_MAGIC) {
			p->state = DMR_DUMP_PROBE_EMPTY;
			continue;
		}
		p->gen = __le64_to_cpu(sb->gen);
		{
			__u32 stored = __le32_to_cpu(sb->crc);
			__u32 calc;

			sb->crc = 0;
			calc = dmr_crc32(__le64_to_cpu(sb->gen), buf,
					 DMR_BLOCK_SIZE);
			p->state = stored == calc ?
				DMR_DUMP_PROBE_VALID : DMR_DUMP_PROBE_INVALID;
		}
	}

	/* The tertiary super block of the zoned device. */
	{
		struct dmr_block_dev *smr = dump_smr(dev);
		unsigned int zone_id = 0;

		p = &ctx->probes[ctx->nr_probes++];
		p->zone_id = zone_id;
		p->dev_name = smr->name;
		p->state = DMR_DUMP_PROBE_EMPTY;
		if (dmr_read_block(dev, smr->block_offset, buf) == 0) {
			sb = (struct dm_rtier_super *)buf;
			if (__le32_to_cpu(sb->magic) == DMR_MAGIC) {
				p->gen = __le64_to_cpu(sb->gen);
				p->state = ctx->tertiary.state ==
					DMR_DUMP_SB_OK ?
					DMR_DUMP_PROBE_VALID :
					DMR_DUMP_PROBE_INVALID;
			}
		}
	}
}

/*
 * Read the map table of one metadata set. @set must have counts_ok
 * (dump_probe_sbs() guarantees that for sets with a usable layout).
 */
static int dump_read_map(struct dmr_dump_ctx *ctx, unsigned int set,
			 __u32 **dzone_out, __u32 **bzone_out)
{
	struct dmr_dev *dev = ctx->dev;
	struct dmr_dump_sb *s = &ctx->sb[set];
	struct dm_rtier_map *map;
	__u8 *buf;
	__u32 *dzone, *bzone;
	unsigned int b, c;

	/* Defensive: the callers guarantee counts_ok, but a bad count must
	 * never turn into an out-of-bounds index. */
	if (s->nr_chunks >
	    (size_t)s->nr_map_blocks * DMR_MAP_ENTRIES) {
		fprintf(stderr,
			"Invalid map: %u chunks do not fit %u map block(s)\n",
			s->nr_chunks, s->nr_map_blocks);
		return -1;
	}

	buf = malloc((size_t)s->nr_map_blocks * DMR_BLOCK_SIZE);
	if (!buf) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	for (b = 0; b < s->nr_map_blocks; b++) {
		if (dmr_read_block(dev, s->block + 1 + b,
				   buf + (b * DMR_BLOCK_SIZE)) != 0) {
			free(buf);
			return -1;
		}
	}

	dzone = calloc(s->nr_chunks, sizeof(__u32));
	bzone = calloc(s->nr_chunks, sizeof(__u32));
	if (!dzone || !bzone) {
		free(dzone);
		free(bzone);
		free(buf);
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	map = (struct dm_rtier_map *)buf;
	for (c = 0; c < s->nr_chunks; c++) {
		dzone[c] = __le32_to_cpu(map[c].dzone_id);
		bzone[c] = __le32_to_cpu(map[c].bzone_id);
	}
	free(buf);

	*dzone_out = dzone;
	*bzone_out = bzone;
	return 0;
}

/*
 * The set whose layout drives the map/bitmap/zone sections: the active
 * set when its counts are usable, otherwise the other valid set. Only
 * when no set has a usable layout do the dependent sections report
 * INVALID.
 */
static int dump_map_set(struct dmr_dump_ctx *ctx)
{
	if (ctx->active >= 0 && ctx->sb[ctx->active].counts_ok)
		return ctx->active;
	if (ctx->sb[0].state == DMR_DUMP_SB_OK && ctx->sb[0].counts_ok)
		return 0;
	if (ctx->sb[1].state == DMR_DUMP_SB_OK && ctx->sb[1].counts_ok)
		return 1;
	return -1;
}

/*
 * Collect the chunk mapping of the active set: parse the table, count
 * the summary values and detect conflicts (duplicate zone use and
 * dzone==bzone self references) in one pass, the same way check's
 * dmr_validate_chunk_mapping() does.
 */
static void dump_collect_map(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	unsigned int *seen_d = NULL, *seen_b = NULL;
	unsigned int c;
	int set = dump_map_set(ctx);

	ctx->map.valid = false;
	if (set < 0)
		return;

	if (dump_read_map(ctx, set, &ctx->map.dzone, &ctx->map.bzone) != 0)
		return;
	ctx->map.nr_chunks = ctx->sb[set].nr_chunks;
	ctx->map.valid = true;

	seen_d = calloc(dev->nr_zones, sizeof(unsigned int));
	seen_b = calloc(dev->nr_zones, sizeof(unsigned int));
	if (!seen_d || !seen_b) {
		free(seen_d);
		free(seen_b);
		fprintf(stderr, "Not enough memory\n");
		return;
	}
	ctx->conflicts = calloc(ctx->map.nr_chunks * 3,
				sizeof(struct dmr_dump_conflict));
	if (!ctx->conflicts) {
		free(seen_d);
		free(seen_b);
		fprintf(stderr, "Not enough memory\n");
		return;
	}

	for (c = 0; c < ctx->map.nr_chunks; c++) {
		__u32 d = ctx->map.dzone[c];
		__u32 b = ctx->map.bzone[c];
		unsigned int prev;

		if (d == DMR_MAP_UNMAPPED) {
			ctx->map.nr_unmapped++;
			if (b != DMR_MAP_UNMAPPED)
				/* unmapped chunk with a buffer zone */
				ctx->conflicts[ctx->map.nr_conflicts++] =
					(struct dmr_dump_conflict) {
						c, b, c, true };
			continue;
		}
		if (d >= dev->nr_zones) {
			ctx->map.nr_invalid_zones++;
			continue;
		}
		ctx->map.nr_mapped++;
		if (b != DMR_MAP_UNMAPPED)
			ctx->map.nr_buffered++;

		if (b == d) {
			/* self reference */
			ctx->conflicts[ctx->map.nr_conflicts++] =
				(struct dmr_dump_conflict) { c, d, c, false };
		}

		prev = seen_d[d] ? seen_d[d] : seen_b[d];
		if (prev) {
			ctx->conflicts[ctx->map.nr_conflicts++] =
				(struct dmr_dump_conflict) {
					c, d, prev - 1, false };
		}
		if (b != DMR_MAP_UNMAPPED && b < dev->nr_zones) {
			prev = seen_d[b] ? seen_d[b] : seen_b[b];
			if (prev) {
				ctx->conflicts[ctx->map.nr_conflicts++] =
					(struct dmr_dump_conflict) {
						c, b, prev - 1, true };
			}
		}

		seen_d[d] = c + 1;
		if (b != DMR_MAP_UNMAPPED && b < dev->nr_zones)
			seen_b[b] = c + 1;
	}

	free(seen_d);
	free(seen_b);
}

/*
 * Read a zone's bitmap and count the valid blocks. @after_wp (only
 * meaningful for sequential data zones) counts the valid blocks at or
 * past the write pointer.
 */
static int dump_zone_weight(struct dmr_dump_ctx *ctx, unsigned int zone_id,
			    unsigned int wp_block, unsigned int *weight,
			    unsigned int *after_wp)
{
	struct dmr_dev *dev = ctx->dev;
	struct dmr_meta_set mset;
	__u8 *buf = NULL;
	unsigned int b, w = 0, awp = 0;
	int set = dump_map_set(ctx);

	if (set < 0)
		return -1;

	memset(&mset, 0, sizeof(mset));
	mset.bitmap_block = ctx->sb[set].block + 1 +
		ctx->sb[set].nr_map_blocks +
		ctx->sb[set].nr_shadow_blocks;

	if (dmr_read_zone_bitmap(dev, &mset, zone_id, &buf) != 0)
		return -1;

	for (b = 0; b < dev->zone_nr_blocks; b++) {
		if (!dmr_test_bit(buf, b))
			continue;
		w++;
		if (b >= wp_block)
			awp++;
	}
	free(buf);

	*weight = w;
	if (after_wp)
		*after_wp = awp;
	return 0;
}

/*
 * Build the per-zone table: role, owning chunks, weight and the
 * "valid blocks after the write pointer" observation.
 */
static int dump_collect_zones(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	struct dmr_dump_geo geo;
	struct dmr_dump_map_view view;
	struct blk_zone *zone;
	unsigned int i;
	int set;

	/*
	 * The per-zone table is dereferenced by every printing section; an
	 * allocation failure must abort the dump, not leave ctx->zones NULL
	 * for the printers to walk (it used to return void and crash).
	 * nr_zones can reach DMR_MAX_ZONES (1M), so the allocation is not
	 * trivially small.
	 */
	ctx->zones = calloc(dev->nr_zones, sizeof(struct dmr_dump_zone));
	if (!ctx->zones) {
		fprintf(stderr, "Not enough memory\n");
		return -1;
	}

	geo.valid = false;
	geo.sb_block = dev->sb_block;
	set = dump_map_set(ctx);
	if (set >= 0) {
		geo.valid = true;
		geo.nr_meta_zones = DIV_ROUND_UP(ctx->sb[set].nr_meta_blocks,
						 dev->zone_nr_blocks);
	}

	view.valid = ctx->map.valid;
	view.nr_chunks = ctx->map.nr_chunks;
	view.dzone_id = ctx->map.dzone;
	view.bzone_id = ctx->map.bzone;

	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_dump_zone *z = &ctx->zones[i];
		unsigned int c;

		zone = &dev->zones[i];

		z->role = dmr_dump_zone_role(dev, zone, &geo, &view);
		z->chunk = DMR_MAP_UNMAPPED;
		z->bzone_chunk = DMR_MAP_UNMAPPED;

		if (ctx->map.valid) {
			for (c = 0; c < ctx->map.nr_chunks; c++) {
				if (ctx->map.dzone[c] == i &&
				    z->chunk == DMR_MAP_UNMAPPED)
					z->chunk = c;
				if (ctx->map.bzone[c] == i &&
				    z->bzone_chunk == DMR_MAP_UNMAPPED)
					z->bzone_chunk = c;
			}
		}

		/*
		 * The first zone of the zoned device has no data bitmap
		 * (it holds the tertiary metadata); everything else gets
		 * a weight, including the metadata zones (their bitmaps
		 * must be empty).
		 */
		if (z->role == DMR_DUMP_ROLE_TERTIARY_CKPT)
			continue;

		z->weight_valid = true;
		if (dump_zone_weight(ctx, i, 0, &z->weight, NULL) != 0)
			z->weight_valid = false;

		/*
		 * Shadow residue: an unmapped sequential zone whose
		 * on-disk bitmap is still non-zero. Either a held
		 * shadow (the zone data is the redundant copy of an
		 * SSD-resident chunk) or an orphan of a torn removal -
		 * the kernel's mount normalization resets the orphans
		 * automatically, so the label is informational.
		 */
		if (z->weight_valid && z->weight > 0 &&
		    z->chunk == DMR_MAP_UNMAPPED &&
		    z->bzone_chunk == DMR_MAP_UNMAPPED &&
		    dmr_zone_is_any_seq(dev, zone))
			z->role = DMR_DUMP_ROLE_SHADOW_RESIDUE;

		/*
		 * "valid after wp" only matters for hardware sequential
		 * data zones whose wp is a usable bound: there the hardware
		 * wp is an independent fact, so a valid block past it is
		 * corruption. Software sequential zones are random-writable
		 * (no wp), and read-only/offline hardware sequential zones
		 * report an invalid one, so there is no "after wp" concept
		 * for any of them - skip the after_wp count here.
		 */
		if (dmr_zone_wp_is_bound(dev, zone) &&
		    z->chunk != DMR_MAP_UNMAPPED && z->weight_valid) {
			unsigned int wp = dmr_zone_wp_block(dev, zone);

			z->after_wp = 0;
			dump_zone_weight(ctx, i, wp, &z->weight, &z->after_wp);
		}
	}

	return 0;
}

/*
 * Probe the two recovery checkpoint slots. Slot addresses depend on
 * nr_map_blocks and nr_shadow_blocks, which come from the tertiary
 * super block (or, in degraded mode, from slot A, which is always at
 * device-local block 1).
 */
static void dump_collect_ckpt(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	struct dmr_block_dev *smr = dump_smr(dev);
	struct dm_rtier_ckpt_super *a;
	__u8 buf[DMR_BLOCK_SIZE];
	unsigned int nr_map_blocks = 0;
	unsigned int nr_shadow_blocks = 0;
	unsigned int slot;
	__u64 gen[2] = { 0, 0 };

	ctx->ckpt_chosen = -1;
	ctx->tertiary_valid = ctx->tertiary.state == DMR_DUMP_SB_OK;
	if (ctx->tertiary_valid)
		ctx->features = __le32_to_cpu(ctx->tertiary.sb.features);

	if (ctx->tertiary_valid) {
		nr_map_blocks = __le32_to_cpu(ctx->tertiary.sb.nr_map_blocks);
		nr_shadow_blocks =
			__le32_to_cpu(ctx->tertiary.sb.nr_shadow_blocks);
	} else if (dmr_read_block(dev, smr->block_offset + 1, buf) == 0) {
		/*
		 * Degraded: take nr_map_blocks and nr_shadow_blocks from
		 * slot A, but only if that slot validates completely
		 * (magic, version, CRC), exactly like the recovery code
		 * does.
		 */
		a = (struct dm_rtier_ckpt_super *)buf;
		if (__le32_to_cpu(a->magic) == DMR_CKPT_MAGIC &&
		    __le32_to_cpu(a->version) == DMR_CKPT_VER) {
			__u32 stored = __le32_to_cpu(a->crc);

			a->crc = 0;
			if (dmr_crc32(__le64_to_cpu(a->gen), buf,
				      DMR_BLOCK_SIZE) == stored) {
				nr_map_blocks =
					__le32_to_cpu(a->nr_map_blocks);
				nr_shadow_blocks =
					__le32_to_cpu(a->nr_shadow_blocks);
			}
		}
	}

	if (!nr_map_blocks ||
	    !dmr_ckpt_map_blocks_valid(nr_map_blocks, nr_shadow_blocks,
				       dev->zone_nr_blocks)) {
		ctx->ckpt[0].state = DMR_DUMP_CKPT_UNREADABLE;
		ctx->ckpt[1].state = DMR_DUMP_CKPT_UNREADABLE;
		if (nr_map_blocks)
			dump_warn(ctx,
				  "checkpoint map size %u/%u out of range, "
				  "slots not decoded", nr_map_blocks,
				  nr_shadow_blocks);
		return;
	}
	ctx->ckpt_nr_map_blocks = nr_map_blocks;
	ctx->ckpt_nr_shadow_blocks = nr_shadow_blocks;

	for (slot = 0; slot < 2; slot++) {
		struct dmr_dump_ckpt *c = &ctx->ckpt[slot];
		struct dm_rtier_ckpt_super *sb;
		__u64 block = smr->block_offset +
			dmr_ckpt_slot_sb(nr_map_blocks, nr_shadow_blocks,
					 slot);
		__u32 stored;
		bool empty = true;
		unsigned int i;

		if (dmr_read_block(dev, block, c->buf) != 0) {
			c->state = DMR_DUMP_CKPT_UNREADABLE;
			continue;
		}
		for (i = 0; i < DMR_BLOCK_SIZE; i++) {
			if (c->buf[i]) {
				empty = false;
				break;
			}
		}
		if (empty) {
			c->state = DMR_DUMP_CKPT_EMPTY;
			continue;
		}

		sb = (struct dm_rtier_ckpt_super *)c->buf;

		if (__le32_to_cpu(sb->magic) != DMR_CKPT_MAGIC) {
			c->state = DMR_DUMP_CKPT_INVALID_MAGIC;
			continue;
		}
		if (__le32_to_cpu(sb->version) != DMR_CKPT_VER) {
			c->state = DMR_DUMP_CKPT_INVALID_VERSION;
			continue;
		}
		stored = __le32_to_cpu(sb->crc);
		sb->crc = 0;
		c->calc_crc = dmr_crc32(__le64_to_cpu(sb->gen), c->buf,
					DMR_BLOCK_SIZE);
		c->stored_crc = stored;
		if (stored != c->calc_crc) {
			c->state = DMR_DUMP_CKPT_CRC_MISMATCH;
			continue;
		}
		if (__le32_to_cpu(sb->nr_map_blocks) != nr_map_blocks ||
		    __le32_to_cpu(sb->nr_shadow_blocks) != nr_shadow_blocks ||
		    DIV_ROUND_UP(__le32_to_cpu(sb->nr_chunks),
				 DMR_MAP_ENTRIES) != nr_map_blocks ||
		    DIV_ROUND_UP(__le32_to_cpu(sb->nr_chunks),
				 DMR_SHADOW_ENTRIES) != nr_shadow_blocks) {
			c->state = DMR_DUMP_CKPT_COUNT_MISMATCH;
			continue;
		}

		c->state = DMR_DUMP_CKPT_OK;
		gen[slot] = __le64_to_cpu(sb->gen);
	}

	if (ctx->ckpt[0].state == DMR_DUMP_CKPT_OK &&
	    ctx->ckpt[1].state == DMR_DUMP_CKPT_OK)
		ctx->ckpt_chosen = gen[0] >= gen[1] ? 0 : 1;
	else if (ctx->ckpt[0].state == DMR_DUMP_CKPT_OK)
		ctx->ckpt_chosen = 0;
	else if (ctx->ckpt[1].state == DMR_DUMP_CKPT_OK)
		ctx->ckpt_chosen = 1;
}

/*
 * §4.4: two-set diffs, computed once so both output modes report the
 * same numbers. The diffs are guarded by both sets being fully valid:
 * an invalid or layout-divergent set is reported, never diffed (and
 * nothing is ever repaired - a divergence is the only on-disk evidence
 * of a metadata write torn in the middle).
 */
static bool dump_layouts_equal(const struct dmr_dump_sb *a,
			       const struct dmr_dump_sb *b)
{
	return a->nr_meta_blocks == b->nr_meta_blocks &&
		a->nr_map_blocks == b->nr_map_blocks &&
		a->nr_bitmap_blocks == b->nr_bitmap_blocks &&
		a->nr_chunks == b->nr_chunks;
}

static void dump_collect_diffs(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	__u32 *dzone1 = NULL, *bzone1 = NULL;
	__u8 bufa[DMR_BLOCK_SIZE], bufb[DMR_BLOCK_SIZE];
	unsigned int b, c, i;
	int set = ctx->active, other;

	if (set < 0)
		return;
	other = set ? 0 : 1;

	if (ctx->sb[other].state != DMR_DUMP_SB_OK) {
		dump_warn(ctx, "two-set diff unavailable: %s set is "
			  "INVALID (nothing repaired)",
			  other == 0 ? "primary" : "secondary");
		return;
	}
	/*
	 * Both layouts must be usable: dump_read_map() sizes its buffer from
	 * nr_map_blocks and indexes it by nr_chunks, and dump_layouts_equal()
	 * does not compare every field, so a CRC-valid set with an
	 * out-of-range count (counts_ok false) would reach the parser and
	 * read past the buffer. The block scan below also uses the raw
	 * nr_meta_blocks as its bound; counts_ok implies it is within the
	 * physical metadata area.
	 */
	if (!ctx->sb[set].counts_ok || !ctx->sb[other].counts_ok) {
		dump_warn(ctx, "two-set diff unavailable: a set has "
			  "out-of-range layout counts (nothing repaired)");
		return;
	}
	if (!dump_layouts_equal(&ctx->sb[set], &ctx->sb[other])) {
		dump_warn(ctx, "two-set diff unavailable: the two sets "
			  "claim different layouts (nothing repaired)");
		return;
	}

	ctx->diff_ok = true;

	/* Block-level diff of the whole metadata area (skip the SB). */
	for (b = 1; b < ctx->sb[set].nr_meta_blocks; b++) {
		if (dmr_read_block(dev, ctx->sb[set].block + b, bufa) != 0 ||
		    dmr_read_block(dev, ctx->sb[other].block + b,
				   bufb) != 0) {
			ctx->diff_ok = false;
			return;
		}
		if (memcmp(bufa, bufb, DMR_BLOCK_SIZE) != 0)
			ctx->diff_block_count++;
	}

	/* Map diff: per-chunk comparison of the two parsed tables. */
	if (dump_read_map(ctx, other, &dzone1, &bzone1) != 0) {
		ctx->diff_ok = false;
		return;
	}
	for (c = 0; c < ctx->map.nr_chunks; c++) {
		if (dzone1[c] != ctx->map.dzone[c] ||
		    bzone1[c] != ctx->map.bzone[c])
			ctx->diff_chunk_count++;
	}

	/* Bitmap diff: per-zone, per-block bit comparison. */
	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_meta_set mset_a, mset_b;
		__u8 *bma = NULL, *bmb = NULL;
		bool differ = false;

		/*
		 * The tertiary zone has no data bitmap, mirror the
		 * skip in check's dmr_check_bitmaps().
		 */
		if (dmr_zone_is_tertiary(dev, &dev->zones[i]))
			continue;

		memset(&mset_a, 0, sizeof(mset_a));
		memset(&mset_b, 0, sizeof(mset_b));
		mset_a.bitmap_block = ctx->sb[set].block + 1 +
			ctx->sb[set].nr_map_blocks +
			ctx->sb[set].nr_shadow_blocks;
		mset_b.bitmap_block = ctx->sb[other].block + 1 +
			ctx->sb[other].nr_map_blocks +
			ctx->sb[other].nr_shadow_blocks;

		if (dmr_read_zone_bitmap(dev, &mset_a, i, &bma) != 0 ||
		    dmr_read_zone_bitmap(dev, &mset_b, i, &bmb) != 0) {
			free(bma);
			free(bmb);
			ctx->diff_ok = false;
			free(dzone1);
			free(bzone1);
			return;
		}
		differ = memcmp(bma, bmb,
				dev->zone_nr_bitmap_blocks * DMR_BLOCK_SIZE)
			!= 0;
		free(bma);
		free(bmb);
		if (differ)
			ctx->diff_bitmap_zones++;
	}

	free(dzone1);
	free(bzone1);
}

/*
 * Report whether the backing devices are in use by a live DM target.
 * The open itself succeeded because the busy check is skipped for the
 * dump operation (a live target's backing devices always have a
 * holder); this is where the user learns that the read-back may be
 * torn.
 */
static void dump_check_online(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	int d;

	for (d = 0; d < dev->nr_bdev; d++) {
		char holder[PATH_MAX] = "";

		if (dmr_get_bdev_holder(&dev->bdev[d], holder) < 0)
			continue;
		if (!strlen(holder))
			continue;
		dump_warn(ctx,
			  "device %s is held by DM device %s: the target "
			  "may be live, read-back can be inconsistent "
			  "(torn data)", dev->bdev[d].name, holder);
	}
}

/* ------------------------------------------------------------------ */
/* Human-readable output                                               */
/* ------------------------------------------------------------------ */

static void dump_print_sb_fields(struct dmr_dump_ctx *ctx,
				 struct dmr_dump_sb *s, bool tertiary,
				 const char *what, int ind)
{
	char str[64];
	char uuid_hex[DMR_UUID_LEN * 2 + 1];
	unsigned int i;

	printf("%*s%s at global block %llu (zone %u): %s\n",
	       ind, "", what, (unsigned long long)s->block,
	       dmr_block_zone_id(ctx->dev, s->block),
	       dump_sb_state_str(s->state));

	if (s->state == DMR_DUMP_SB_IOERR)
		return;

	dump_str(str, sizeof(str), (const __u8 *)&s->sb.magic, 4);
	printf("%*s  magic: 0x%08x (ascii \"%s\")\n",
	       ind, "", __le32_to_cpu(s->sb.magic), str);
	printf("%*s  version: %u\n", ind, "",
	       __le32_to_cpu(s->sb.version));
	printf("%*s  gen: %llu\n", ind, "",
	       (unsigned long long)__le64_to_cpu(s->sb.gen));
	printf("%*s  sb_block: %llu\n", ind, "",
	       (unsigned long long)__le64_to_cpu(s->sb.sb_block));
	printf("%*s  crc: stored 0x%08x, computed 0x%08x (%s)\n",
	       ind, "", s->stored_crc, s->calc_crc,
	       (s->state != DMR_DUMP_SB_CRC) ? "match" : "MISMATCH");
	printf("%*s  features: 0x%x%s\n", ind, "",
	       __le32_to_cpu(s->sb.features),
	       (__le32_to_cpu(s->sb.features) & DMR_FEAT_CKPT) ?
			" (CKPT)" : "");
	/*
	 * The recorded zone size: 0 means a format that predates the field
	 * (it was reserved padding then). It is the only zone size source for
	 * a non-zoned capacity device, and the kernel cross-checks it against
	 * the geometry it runs with, so it has to be visible here.
	 */
	printf("%*s  zone_nr_blocks: %u%s\n", ind, "",
	       __le32_to_cpu(s->sb.zone_nr_blocks),
	       __le32_to_cpu(s->sb.zone_nr_blocks) ? "" :
			" (legacy: not recorded)");
	dump_str(str, sizeof(str), s->sb.dmr_label, DMR_LABEL_LEN);
	printf("%*s  label: \"%s\"\n", ind, "", str);
	for (i = 0; i < DMR_UUID_LEN; i++)
		sprintf(uuid_hex + i * 2, "%02x", s->sb.dmr_uuid[i]);
	printf("%*s  dmr_uuid: %s\n", ind, "", uuid_hex);
	for (i = 0; i < DMR_UUID_LEN; i++)
		sprintf(uuid_hex + i * 2, "%02x", s->sb.dev_uuid[i]);
	printf("%*s  dev_uuid: %s\n", ind, "", uuid_hex);

	if (tertiary) {
		printf("%*s  (identity and features only: the geometry "
		       "fields below are stale after a recovery)\n",
		       ind, "");
	}

#define PCOUNT(name, val, ok)						\
	printf("%*s  %s: %u%s\n", ind, "", name, val,			\
	       (ok) ? "" : (tertiary) ? " (not validated)" : " INVALID")
	PCOUNT("nr_meta_blocks", __le32_to_cpu(s->sb.nr_meta_blocks),
	       s->f_meta);
	PCOUNT("nr_reserved_seq", __le32_to_cpu(s->sb.nr_reserved_seq), true);
	PCOUNT("nr_chunks", __le32_to_cpu(s->sb.nr_chunks), s->f_chunks);
	PCOUNT("nr_map_blocks", __le32_to_cpu(s->sb.nr_map_blocks), s->f_map);
	PCOUNT("nr_shadow_blocks", __le32_to_cpu(s->sb.nr_shadow_blocks),
	       s->f_shadow);
	PCOUNT("nr_bitmap_blocks", __le32_to_cpu(s->sb.nr_bitmap_blocks),
	       s->f_bitmap);
#undef PCOUNT
	printf("%*s  headroom_zones: %u\n", ind, "",
	       __le32_to_cpu(s->sb.headroom_zones));
}

static void dump_print_section1(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	int d;

	printf("== §1 Geometry ==\n");
	for (d = 0; d < dev->nr_bdev; d++) {
		struct dmr_block_dev *bdev = &dev->bdev[d];

		printf("  device %d: %s\n", d, bdev->path);
		printf("    type: %s\n",
		       bdev->type == DMR_TYPE_REGULAR ? "Regular" :
		       bdev->type == DMR_TYPE_ZONED_HM ?
				"Host-managed" : "Host-aware");
		printf("    capacity: %llu sectors (%llu GiB)\n",
		       (unsigned long long)bdev->capacity,
		       (unsigned long long)
		       ((bdev->capacity << 9) / (1024ULL * 1024 * 1024)));
		printf("    quantized: %llu sectors (%u zones x %zu)\n",
		       (unsigned long long)
		       ((__u64)bdev->nr_zones * dev->zone_nr_sectors),
		       bdev->nr_zones, dev->zone_nr_sectors);
		printf("    zones: %u\n", bdev->nr_zones);
		printf("    block_offset (global 4KB blocks): %llu\n",
		       (unsigned long long)bdev->block_offset);
		printf("    runt_sectors: %llu\n",
		       (unsigned long long)bdev->runt_sectors);
	}

	printf("  global:\n");
	printf("    zone size: %zu 512-byte sectors (%zu MiB), "
	       "%zu 4KB blocks\n",
	       dev->zone_nr_sectors,
	       (dev->zone_nr_sectors << 9) / (1024 * 1024),
	       dev->zone_nr_blocks);
	printf("    total zones: %u\n", dev->nr_zones);
	printf("    zone id boundary (nr_zoned_zones): %u\n",
	       dump_smr(dev)->nr_zones);
	printf("    global sectors: %llu\n",
	       (unsigned long long)dev->global_sectors);
	printf("    chunks (nr_chunks): %u\n", dev->nr_chunks);
	printf("    usable zones: %u\n", dev->nr_usable_zones);
	printf("    reserved seq zones: %u\n", dev->nr_reserved_seq);
}

/*
 * Regime-aware description of the two metadata sets' super block
 * generations (section 2 comparison):
 *
 * - equal generations are the legacy / fresh-format / post-repair state
 *   (the pre-stagger flush protocol left both sets on the same value);
 * - one generation apart is the staggered regime (the C regime): the log
 *   commits at primary + 1 and the primary completes at primary + 2, so a
 *   healthy mirror pair is exactly one generation apart and never ties;
 * - anything else is an anomaly worth flagging.
 *
 * The raw generations are printed next to this line; the actual content
 * agreement verdict comes from the two-set diff section.
 */
static const char *dump_gens_state(unsigned long long g0,
				   unsigned long long g1)
{
	unsigned long long diff;

	if (g0 == g1)
		return "match (legacy: equal generations)";
	diff = g0 > g1 ? g0 - g1 : g1 - g0;
	if (diff == 1)
		return "one generation apart (staggered regime)";
	return "DIFFER";
}

/*
 * Human-readable dump of the second section (super blocks).
 */
static void dump_print_section2(struct dmr_dump_ctx *ctx)
{
	unsigned int i;

	printf("== §2 Super blocks ==\n");

	if (ctx->sb[0].state != DMR_DUMP_SB_IOERR)
		dump_print_sb_fields(ctx, &ctx->sb[0], false, "primary", 2);
	else
		printf("  primary at global block %llu: INVALID (read "
		       "failed)\n", (unsigned long long)ctx->sb[0].block);

	if (ctx->sb[1].state != DMR_DUMP_SB_IOERR)
		dump_print_sb_fields(ctx, &ctx->sb[1], false, "secondary", 2);
	else
		printf("  secondary: INVALID (not found)\n");

	dump_print_sb_fields(ctx, &ctx->tertiary, true, "tertiary", 2);

	printf("  comparison:\n");
	if (ctx->sb[0].state == DMR_DUMP_SB_OK &&
	    ctx->sb[1].state == DMR_DUMP_SB_OK) {
		printf("    primary gen %llu, secondary gen %llu\n",
		       (unsigned long long)__le64_to_cpu(ctx->sb[0].sb.gen),
		       (unsigned long long)__le64_to_cpu(ctx->sb[1].sb.gen));
		printf("    active: %s\n", ctx->active == 0 ?
		       "primary" : "secondary");
		printf("    gens: %s\n",
		       dump_gens_state(
			       (unsigned long long)
			       __le64_to_cpu(ctx->sb[0].sb.gen),
			       (unsigned long long)
			       __le64_to_cpu(ctx->sb[1].sb.gen)));
	} else if (ctx->active >= 0) {
		printf("    active: %s (the other set is INVALID)\n",
		       ctx->active == 0 ? "primary" : "secondary");
	} else {
		printf("    active: none (no valid super block, map and "
		       "bitmap sections unavailable)\n");
	}

	printf("  locate probe (replay of the metadata location walk):\n");
	for (i = 0; i < ctx->nr_probes; i++) {
		struct dmr_dump_probe *p = &ctx->probes[i];

		if (p->state == DMR_DUMP_PROBE_VALID)
			printf("    zone %u (%s): valid super block "
			       "(gen %llu)\n",
			       p->zone_id, p->dev_name,
			       (unsigned long long)p->gen);
		else if (p->state == DMR_DUMP_PROBE_INVALID)
			printf("    zone %u (%s): invalid super block "
			       "(magic or CRC)\n",
			       p->zone_id, p->dev_name);
		else
			printf("    zone %u (%s): empty\n",
			       p->zone_id, p->dev_name);
	}
}

static void dump_print_section3(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	unsigned int slot;
	int ind = 2;

	printf("== §3 Recovery checkpoint (SMR zone 0) ==\n");

	if (!ctx->tertiary_valid)
		printf("  features: unknown (tertiary super block INVALID)\n");
	else if (ctx->features & DMR_FEAT_CKPT)
		printf("  features: 0x%x (CKPT)\n", ctx->features);
	else {
		printf("  features: 0x%x (checkpoint never enabled)\n",
		       ctx->features);
		printf("  (slot area not decoded)\n");
		return;
	}

	if (!ctx->ckpt_nr_map_blocks) {
		printf("  slots: unreadable (map size unknown)\n");
		return;
	}

	for (slot = 0; slot < 2; slot++) {
		struct dmr_dump_ckpt *c = &ctx->ckpt[slot];
		struct dm_rtier_ckpt_super *s =
			(struct dm_rtier_ckpt_super *)c->buf;
		__u64 sb_block = dmr_ckpt_slot_sb(ctx->ckpt_nr_map_blocks,
						  ctx->ckpt_nr_shadow_blocks,
						  slot);
		char str[64], uuid_hex[DMR_UUID_LEN * 2 + 1];
		char tbuf[64];
		time_t ts;
		unsigned int i;

		printf("%*sslot %c at device-local block %llu: %s\n",
		       ind, "", slot ? 'B' : 'A',
		       (unsigned long long)sb_block,
		       dump_ckpt_state_str(c->state));
		if (c->state != DMR_DUMP_CKPT_OK &&
		    c->state != DMR_DUMP_CKPT_CRC_MISMATCH &&
		    c->state != DMR_DUMP_CKPT_COUNT_MISMATCH)
			continue;

		printf("%*s  magic: 0x%08x\n", ind, "",
		       __le32_to_cpu(s->magic));
		printf("%*s  version: %u\n", ind, "",
		       __le32_to_cpu(s->version));
		printf("%*s  gen: %llu\n", ind, "",
		       (unsigned long long)__le64_to_cpu(s->gen));
		printf("%*s  crc: stored 0x%08x, computed 0x%08x (%s)\n",
		       ind, "", c->stored_crc, c->calc_crc,
		       c->state == DMR_DUMP_CKPT_CRC_MISMATCH ?
		       "MISMATCH" : "match");
		ts = (time_t)__le64_to_cpu(s->timestamp);
		if (ctime_r(&ts, tbuf))
			tbuf[strlen(tbuf) - 1] = '\0';
		else
			snprintf(tbuf, sizeof(tbuf), "n/a");
		printf("%*s  timestamp: %llu (%s)\n", ind, "",
		       (unsigned long long)__le64_to_cpu(s->timestamp),
		       tbuf);
		printf("%*s  nr_chunks: %u\n", ind, "",
		       __le32_to_cpu(s->nr_chunks));
		printf("%*s  nr_map_blocks: %u\n", ind, "",
		       __le32_to_cpu(s->nr_map_blocks));
		printf("%*s  nr_shadow_blocks: %u\n", ind, "",
		       __le32_to_cpu(s->nr_shadow_blocks));
		printf("%*s  nr_bitmap_blocks: %u\n", ind, "",
		       __le32_to_cpu(s->nr_bitmap_blocks));
		printf("%*s  nr_reserved_seq: %u\n", ind, "",
		       __le32_to_cpu(s->nr_reserved_seq));
		printf("%*s  nr_meta_blocks: %u\n", ind, "",
		       __le32_to_cpu(s->nr_meta_blocks));
		printf("%*s  nr_cache_zones: %u\n", ind, "",
		       __le32_to_cpu(s->nr_cache_zones));
		printf("%*s  zone_nr_blocks: %u\n", ind, "",
		       __le32_to_cpu(s->zone_nr_blocks));
		printf("%*s  nr_zoned_zones: %u\n", ind, "",
		       __le32_to_cpu(s->nr_zoned_zones));
		for (i = 0; i < DMR_UUID_LEN; i++)
			sprintf(uuid_hex + i * 2, "%02x", s->rtier_uuid[i]);
		printf("%*s  rtier_uuid: %s\n", ind, "", uuid_hex);
		dump_str(str, sizeof(str), s->label, DMR_LABEL_LEN);
		printf("%*s  label: \"%s\"\n", ind, "", str);

		if (c->state == DMR_DUMP_CKPT_OK) {
			/*
			 * Per-block CRC array (its own blocks in the v2
			 * layout): stored vs recomputed over the map
			 * and shadow mirrors.
			 */
			struct dmr_block_dev *smr = dump_smr(dev);
			unsigned int nr_crc_blocks =
				dmr_ckpt_nr_crc_blocks(
					ctx->ckpt_nr_map_blocks,
					ctx->ckpt_nr_shadow_blocks);
			unsigned int nr_mirror = ctx->ckpt_nr_map_blocks +
				ctx->ckpt_nr_shadow_blocks;
			__u32 *crc_array;
			unsigned int mismatch = 0;
			__u8 mbuf[DMR_BLOCK_SIZE];

			crc_array = malloc((size_t)nr_crc_blocks *
					   DMR_BLOCK_SIZE);
			if (!crc_array) {
				printf("%*s  map block CRC: not checked "
				       "(no memory)\n", ind, "");
				continue;
			}
			for (i = 0; i < nr_crc_blocks; i++) {
				if (dmr_read_block(dev,
					smr->block_offset +
					dmr_ckpt_slot_crc(
						ctx->ckpt_nr_map_blocks,
						ctx->ckpt_nr_shadow_blocks,
						slot, i),
					(__u8 *)crc_array +
					(i << DMR_BLOCK_SHIFT)) != 0) {
					memset((__u8 *)crc_array +
					       (i << DMR_BLOCK_SHIFT),
					       0xff, DMR_BLOCK_SIZE);
				}
			}

			for (i = 0; i < nr_mirror; i++) {
				__u32 calc;
				__u64 mblock = (i < ctx->ckpt_nr_map_blocks) ?
					dmr_ckpt_slot_map(
						ctx->ckpt_nr_map_blocks,
						ctx->ckpt_nr_shadow_blocks,
						slot, i) :
					dmr_ckpt_slot_shadow(
						ctx->ckpt_nr_map_blocks,
						ctx->ckpt_nr_shadow_blocks,
						slot,
						i - ctx->ckpt_nr_map_blocks);

				if (dmr_read_block(dev,
						   smr->block_offset + mblock,
						   mbuf) == 0)
					calc = dmr_crc32(0, mbuf,
							 DMR_BLOCK_SIZE);
				else
					calc = (__u32)-1;
				if (calc != __le32_to_cpu(crc_array[i]))
					mismatch++;
			}
			free(crc_array);
			if (mismatch)
				printf("%*s  mirror block CRC: %u/%u "
				       "MISMATCH\n", ind, "", mismatch,
				       nr_mirror);
			else
				printf("%*s  mirror block CRC: all %u match\n",
				       ind, "", nr_mirror);
		} else {
			printf("%*s  map block CRC: not checked\n", ind, "");
		}
	}

	if (ctx->ckpt_chosen >= 0) {
		struct dm_rtier_ckpt_super *s =
			(struct dm_rtier_ckpt_super *)
			ctx->ckpt[ctx->ckpt_chosen].buf;
		unsigned int min_zones;

		printf("  chosen slot: %c (gen %llu)\n",
		       ctx->ckpt_chosen ? 'B' : 'A',
		       (unsigned long long)__le64_to_cpu(s->gen));

		if (dmr_recover_min_ssd_zones(dev, s, &min_zones) != 0) {
			/*
			 * No zone size in the checkpoint: the minimum capacity
			 * is not derivable, so say so instead of printing a
			 * fabricated count (this call used to divide by a zero
			 * zone size).
			 */
			printf("  minimum replacement SSD: unknown "
			       "(no zone size recorded)\n");
			return;
		}
		printf("  minimum replacement SSD: ~%u zones (%llu MiB)\n",
		       min_zones,
		       (unsigned long long)(((__u64)min_zones *
					     dev->zone_nr_sectors) >> 11));
	} else {
		printf("  chosen slot: none (no valid slot)\n");
	}
}

static void dump_print_section4(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	unsigned int c, i;

	printf("== §4 Chunk mapping table ==\n");

	if (!ctx->map.valid) {
		printf("  INVALID (no valid super block layout available)\n");
		return;
	}
	if (dump_map_set(ctx) >= 0)
		printf("  source set: %s\n",
		       dump_map_set(ctx) == 0 ? "primary" : "secondary");

	printf("  chunks: total %u, mapped %u, buffered %u, unmapped %u\n",
	       ctx->map.nr_chunks, ctx->map.nr_mapped,
	       ctx->map.nr_buffered, ctx->map.nr_unmapped);
	printf("  conflicts: %u, out-of-range zone ids: %u\n",
	       ctx->map.nr_conflicts, ctx->map.nr_invalid_zones);

	/* residency: dzone on the SMR vs on the SSD */
	{
		unsigned int on_smr = 0, on_ssd = 0;

		for (c = 0; c < ctx->map.nr_chunks; c++) {
			__u32 d = ctx->map.dzone[c];

			if (d == DMR_MAP_UNMAPPED || d >= dev->nr_zones)
				continue;
			if (d < dump_smr(dev)->nr_zones)
				on_smr++;
			else
				on_ssd++;
		}
		printf("  residency: %u chunks on SMR data zones, %u on SSD "
		       "cache zones\n", on_smr, on_ssd);
	}

	/* chunks with a write buffer + stale (empty) buffers */
	{
		unsigned int stale = 0;

		for (c = 0; c < ctx->map.nr_chunks; c++) {
			__u32 b = ctx->map.bzone[c];

			if (b == DMR_MAP_UNMAPPED || b >= dev->nr_zones)
				continue;
			if (ctx->zones[b].weight_valid &&
			    ctx->zones[b].weight == 0)
				stale++;
		}
		printf("  buffered chunks: %u (empty buffer zones: %u)\n",
		       ctx->map.nr_buffered, stale);
	}

	/* "valid blocks after the write pointer" report (no cleanup:
	 * this is a dump, not a check) */
	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_dump_zone *z = &ctx->zones[i];

		if (z->weight_valid && z->after_wp)
			printf("  zone %u: %u valid block(s) after wp "
			       "(reported only, not cleaned)\n",
			       i, z->after_wp);
	}

	if (ctx->map.nr_conflicts) {
		printf("  conflicts:\n");
		for (i = 0; i < ctx->map.nr_conflicts; i++) {
			struct dmr_dump_conflict *k = &ctx->conflicts[i];

			if (k->is_bzone && k->chunk == k->other)
				printf("    chunk %u: buffer zone %u is also "
				       "its data zone\n", k->chunk, k->zone);
			else if (k->is_bzone)
				printf("    chunk %u: buffer zone %u also "
				       "used by chunk %u\n",
				       k->chunk, k->zone, k->other);
			else
				printf("    chunk %u: data zone %u also used "
				       "by chunk %u\n",
				       k->chunk, k->zone, k->other);
		}
	}

	/* §4.4: two-set diffs (reported only, never repaired) */
	if (ctx->diff_ok) {
		printf("  two-set diff (reported only, NOT repaired):\n");
		printf("    block-level: %u block(s) differ\n",
		       ctx->diff_block_count);
		printf("    mapping: %u chunk(s) differ\n",
		       ctx->diff_chunk_count);
		printf("    bitmaps: %u zone(s) differ\n",
		       ctx->diff_bitmap_zones);
	} else if (ctx->diff_block_count == 0 && !ctx->diff_ok) {
		/* unreadable diff: already warned */
	}

	if (!(ctx->dev->flags & DMR_DUMP_MAP)) {
		printf("  (use --dump-map for the full table and the "
		       "zone->chunk reverse table)\n");
		return;
	}

	printf("  chunk -> zone mapping:\n");
	for (c = 0; c < ctx->map.nr_chunks; c++) {
		__u32 d = ctx->map.dzone[c];
		__u32 b = ctx->map.bzone[c];

		if (d == DMR_MAP_UNMAPPED && b == DMR_MAP_UNMAPPED)
			continue;
		printf("    chunk %6u: dzone %10u  bzone %10u\n",
		       c, d, b);
	}

	printf("  zone -> chunk reverse mapping:\n");
	for (i = 0; i < dev->nr_zones; i++) {
		unsigned int n = 0;

		for (c = 0; c < ctx->map.nr_chunks; c++)
			if (ctx->map.dzone[c] == i ||
			    ctx->map.bzone[c] == i)
				n++;
		if (!n)
			continue;
		printf("    zone %6u (%s):", i, dmr_dump_role_name(
		       ctx->zones[i].role));
		for (c = 0; c < ctx->map.nr_chunks; c++) {
			if (ctx->map.dzone[c] == i)
				printf(" chunk %u(dzone)", c);
			if (ctx->map.bzone[c] == i)
				printf(" chunk %u(bzone)", c);
		}
		printf("\n");
	}
}

static void dump_print_section5(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	struct blk_zone *zone;
	struct dmr_block_dev *bdev;
	unsigned int i, shown = 0;
	bool full = ctx->dev->flags & DMR_DUMP_ZONES;
	char chunkbuf[16], bzonebuf[16], wtbuf[16];

	printf("== §5 Zone table ==\n");
	printf("     id dev      type    cond          wp_sector      "
	       "wp_block len       cap        shorter reset non_seq runt "
	       "usable role           chunk   bzone   weight\n");

	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_dump_zone *z = &ctx->zones[i];
		__u64 cap;
		bool non_free = z->role != DMR_DUMP_ROLE_FREE &&
			z->role != DMR_DUMP_ROLE_UNKNOWN;

		if (!full && !non_free)
			continue;
		shown++;

		zone = &dev->zones[i];
		bdev = dmr_zone_to_bdev(dev, zone);
		cap = dmr_zone_capacity(zone);

		if (z->chunk == DMR_MAP_UNMAPPED)
			strcpy(chunkbuf, "-");
		else
			snprintf(chunkbuf, sizeof(chunkbuf), "%u", z->chunk);
		if (z->bzone_chunk == DMR_MAP_UNMAPPED)
			strcpy(bzonebuf, "-");
		else
			snprintf(bzonebuf, sizeof(bzonebuf), "%u",
				 z->bzone_chunk);
		if (!z->weight_valid)
			strcpy(wtbuf, "n/a");
		else
			snprintf(wtbuf, sizeof(wtbuf), "%u", z->weight);

		printf("%6u %-8s %-7s %-13s ",
		       i, bdev->name, dump_zone_type_str(zone),
		       dmr_zone_cond_str(zone));
		if (dmr_zone_wp_sector(zone) == (__u64)-1)
			printf("%14s ", "-");
		else
			printf("%14llu ",
			       (unsigned long long)dmr_zone_wp_sector(zone));
		printf("%8u %10llu %10llu %7s %5d %7d %4s %6s %-15s "
		       "%7s %7s %7s\n",
		       dmr_zone_wp_block(dev, zone),
		       (unsigned long long)dmr_zone_length(zone),
		       (unsigned long long)cap,
		       cap != dmr_zone_length(zone) ? "yes" : "-",
		       dmr_zone_need_reset(zone),
		       dmr_zone_non_seq(zone),
		       dmr_zone_is_runt(dev, zone) ? "yes" : "-",
		       dmr_zone_is_usable(dev, zone) ? "yes" : "no",
		       dmr_dump_role_name(z->role),
		       chunkbuf, bzonebuf, wtbuf);
	}

	printf("  shown: %u of %u zones (use --dump-zones for the full "
	       "table)\n", shown, dev->nr_zones);
}

/* --dump-bitmap=<id>: block-by-block validity of one zone's bitmap.
 * The human and JSON printers share this collector so that the two
 * outputs stay single-source (the same zone/bitmap data, only the
 * formatting differs): --dump --json --dump-bitmap=N must print the
 * bitmap like the human path, never silently drop the option. */
static void dump_json_str(const char *src);

struct dump_bitmap_info {
	unsigned int zone_id;
	enum dmr_dump_role role;
	bool no_bitmap;		/* tertiary/ckpt zone: no data bitmap */
	bool layout_bad;
	bool read_failed;
	__u8 *buf;		/* owned, caller frees */
	unsigned int valid_count, first, last;
};

static int dump_bitmap_collect(struct dmr_dump_ctx *ctx, unsigned int zone_id,
			       struct dump_bitmap_info *info)
{
	struct dmr_dev *dev = ctx->dev;
	struct blk_zone *zone;
	struct dmr_meta_set mset;
	unsigned int b;
	int set = dump_map_set(ctx);

	memset(info, 0, sizeof(*info));
	info->zone_id = zone_id;

	if (zone_id >= dev->nr_zones) {
		fprintf(stderr, "Zone id %u out of range (max %u)\n",
			zone_id, dev->nr_zones - 1);
		return -1;
	}
	zone = &dev->zones[zone_id];
	info->role = ctx->zones[zone_id].role;

	/* The first zone of the zoned device has no data bitmap (its
	 * blocks hold the tertiary metadata), same skip as check. */
	if (info->role == DMR_DUMP_ROLE_TERTIARY_CKPT) {
		info->no_bitmap = true;
		return 0;
	}

	if (set < 0 || !ctx->sb[set].counts_ok) {
		info->layout_bad = true;
		return 0;
	}

	memset(&mset, 0, sizeof(mset));
	mset.bitmap_block = ctx->sb[set].block + 1 +
		ctx->sb[set].nr_map_blocks +
		ctx->sb[set].nr_shadow_blocks;
	if (dmr_read_zone_bitmap(dev, &mset, zone_id, &info->buf) != 0) {
		info->read_failed = true;
		return 0;
	}

	for (b = 0; b < dev->zone_nr_blocks; b++) {
		if (!dmr_test_bit(info->buf, b))
			continue;
		info->valid_count++;
		info->last = b;
		if (info->valid_count == 1)
			info->first = b;
	}
	if (!info->valid_count)
		info->first = info->last = 0;

	/* Silence "set but not used" when the only caller is the
	 * json path's guard (the human path uses @zone too). */
	(void)zone;

	return 0;
}

static void dump_print_bitmap(struct dmr_dump_ctx *ctx, unsigned int zone_id)
{
	struct dmr_dev *dev = ctx->dev;
	struct dump_bitmap_info info;
	struct blk_zone *zone;
	__u8 *buf;
	unsigned int b, start;
	bool in_valid;

	if (dump_bitmap_collect(ctx, zone_id, &info) != 0)
		return;

	printf("== Zone %u bitmap ==\n", zone_id);
	printf("  role: %s\n", dmr_dump_role_name(info.role));

	if (info.no_bitmap) {
		printf("  (no data bitmap for this zone: it holds the "
		       "tertiary metadata)\n");
		return;
	}
	if (info.layout_bad) {
		printf("  INVALID (no valid super block layout available)\n");
		return;
	}
	if (info.read_failed) {
		printf("  INVALID (bitmap read failed)\n");
		return;
	}

	buf = info.buf;
	zone = &dev->zones[zone_id];
	printf("  valid blocks: %u (first %u, last %u)\n",
	       info.valid_count, info.first, info.last);

	if (dmr_zone_is_hw_seq(dev, zone)) {
		unsigned int wp = dmr_zone_wp_block(dev, zone);

		printf("  wp_block: %u (blocks at/after wp: %s)\n",
		       wp,
		       ctx->zones[zone_id].weight_valid ?
		       (ctx->zones[zone_id].after_wp ? "valid exist" :
			"none valid") : "n/a");
	}

	printf("  runs:\n");
	in_valid = dmr_test_bit(buf, 0) != 0;
	start = 0;
	for (b = 1; b <= dev->zone_nr_blocks; b++) {
		bool valid = b < dev->zone_nr_blocks &&
			dmr_test_bit(buf, b) != 0;

		if (valid == in_valid && b < dev->zone_nr_blocks)
			continue;
		printf("    blocks %8u-%8u %s\n", start, b - 1,
		       in_valid ? "valid" : "invalid");
		start = b;
		in_valid = valid;
	}

	free(buf);
}

static void dump_print_json_bitmap(struct dmr_dump_ctx *ctx,
				   unsigned int zone_id)
{
	struct dmr_dev *dev = ctx->dev;
	struct dump_bitmap_info info;
	__u8 *buf;
	unsigned int b, start;
	bool in_valid;

	if (dump_bitmap_collect(ctx, zone_id, &info) != 0) {
		printf(",\"bitmap\":{\"error\":\"out of range\"}");
		return;
	}

	printf(",\"bitmap\":{");
	printf("\"zone\":%u,\"role\":", zone_id);
	dump_json_str(dmr_dump_role_name(info.role));
	if (info.no_bitmap) {
		printf(",\"no_bitmap\":true}");
		return;
	}
	if (info.layout_bad) {
		printf(",\"layout_invalid\":true}");
		return;
	}
	if (info.read_failed) {
		printf(",\"read_failed\":true}");
		return;
	}

	buf = info.buf;
	printf(",\"valid_blocks\":%u,\"first\":%u,\"last\":%u",
	       info.valid_count, info.first, info.last);
	printf(",\"runs\":[");
	in_valid = dmr_test_bit(buf, 0) != 0;
	start = 0;
	{
		bool first_run = true;

		for (b = 1; b <= dev->zone_nr_blocks; b++) {
			bool valid = b < dev->zone_nr_blocks &&
				dmr_test_bit(buf, b) != 0;

			if (valid == in_valid && b < dev->zone_nr_blocks)
				continue;
			if (!first_run)
				printf(",");
			printf("[%u,%u,%s]", start, b - 1,
			       in_valid ? "valid" : "invalid");
			first_run = false;
			start = b;
			in_valid = valid;
		}
	}
	printf("]}");

	free(buf);
}

static void dump_print_section6(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	unsigned int i;
	unsigned int free_cache = 0, free_seq = 0, ro_off = 0;
	struct {
		enum dmr_dump_role role;
		unsigned int cond;
		unsigned int count;
	} hist[16];
	unsigned int n_hist = 0;

	printf("== §6 Derived statistics ==\n");

	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_dump_zone *z = &ctx->zones[i];
		struct blk_zone *zone = &dev->zones[i];
		unsigned int j;

		if (z->role == DMR_DUMP_ROLE_CACHE) {
			free_cache++;
		} else if (z->role == DMR_DUMP_ROLE_FREE) {
			if (dmr_zone_is_any_seq(dev, zone))
				free_seq++;
		}
		if (z->role == DMR_DUMP_ROLE_READONLY ||
		    z->role == DMR_DUMP_ROLE_OFFLINE)
			ro_off++;

		for (j = 0; j < n_hist; j++) {
			if (hist[j].role == z->role &&
			    hist[j].cond == dmr_zone_cond(zone)) {
				hist[j].count++;
				break;
			}
		}
		if (j == n_hist && n_hist < 16) {
			hist[n_hist].role = z->role;
			hist[n_hist].cond = dmr_zone_cond(zone);
			hist[n_hist].count = 1;
			n_hist++;
		}
	}

	printf("  free cache zones: %u\n", free_cache);
	printf("  free seq zones: %u\n", free_seq);
	printf("  readonly + offline zones: %u\n", ro_off);
	printf("  reclaim reserve: up to %u of the free sequential zones "
	       "(a kernel in-memory fact, not distinguishable on disk)\n",
	       dev->nr_reserved_seq);

	printf("  zone occupancy (role x condition):\n");
	for (i = 0; i < n_hist; i++)
		printf("    %-15s %-13s %u\n",
		       dmr_dump_role_name(hist[i].role),
		       dump_cond_value_str(hist[i].cond),
		       hist[i].count);

	/* per-role byte summary: the direct answer to "how much of what
	 * sits where" without awk-ing the zone table. Capacity comes
	 * from the zone report where present (sequential-write-required
	 * zones); conventional zones report capacity 0, so fall back to
	 * the quantized zone size. */
	{
		unsigned int rz[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
		unsigned long long cap[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
		unsigned long long valid[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
		unsigned int r;

		for (i = 0; i < dev->nr_zones; i++) {
			struct dmr_dump_zone *z = &ctx->zones[i];
			struct blk_zone *zone = &dev->zones[i];
			unsigned long long zcap;

			if (z->role > DMR_DUMP_ROLE_SHADOW_RESIDUE)
				continue;
			r = (unsigned int)z->role;
			rz[r]++;
			zcap = zone->capacity ? zone->capacity :
				((unsigned long long)dev->zone_nr_blocks << 3);
			cap[r] += zcap << 9;
			if (z->weight_valid)
				valid[r] += (unsigned long long)z->weight *
					DMR_BLOCK_SIZE;
		}
		printf("  role summary (zones | capacity bytes | "
		       "valid bytes):\n");
		for (r = DMR_DUMP_ROLE_META_SET0;
		     r <= DMR_DUMP_ROLE_SHADOW_RESIDUE; r++) {
			if (!rz[r])
				continue;
			printf("    %-15s %4u | %14llu | %14llu\n",
			       dmr_dump_role_name((enum dmr_dump_role)r),
			       rz[r], cap[r], valid[r]);
		}
		if (rz[DMR_DUMP_ROLE_UNKNOWN])
			printf("    %-15s %4u | %14llu | %14llu\n",
			       dmr_dump_role_name(DMR_DUMP_ROLE_UNKNOWN),
			       rz[DMR_DUMP_ROLE_UNKNOWN],
			       cap[DMR_DUMP_ROLE_UNKNOWN],
			       valid[DMR_DUMP_ROLE_UNKNOWN]);
	}

	/* chunk utilization: weight / zone_nr_blocks distribution */
	if (ctx->map.valid) {
		unsigned int empty = 0, lt50 = 0, lt90 = 0, full = 0,
			unmapped = 0, no_w = 0;
		unsigned int c;

		for (c = 0; c < ctx->map.nr_chunks; c++) {
			__u32 d = ctx->map.dzone[c];

			if (d == DMR_MAP_UNMAPPED) {
				unmapped++;
				continue;
			}
			if (d >= dev->nr_zones ||
			    !ctx->zones[d].weight_valid) {
				no_w++;
				continue;
			}
			if (ctx->zones[d].weight == 0)
				empty++;
			else if (ctx->zones[d].weight * 100 <
				 dev->zone_nr_blocks * 50)
				lt50++;
			else if (ctx->zones[d].weight * 100 <
				 dev->zone_nr_blocks * 90)
				lt90++;
			else
				full++;
		}
		printf("  chunk utilization (weight / zone size):\n");
		printf("    unmapped: %u\n", unmapped);
		printf("    empty: %u\n", empty);
		printf("    < 50%%: %u\n", lt50);
		printf("    < 90%%: %u\n", lt90);
		printf("    full: %u\n", full);
		if (no_w)
			printf("    unknown (no valid layout): %u\n", no_w);
	}
}

static void dump_print_section7(struct dmr_dump_ctx *ctx)
{
	int d;

	printf("== §7 Environment ==\n");
	printf("  module dm_rtier: %s\n",
	       ctx->module_loaded ? "loaded" : "not loaded");
	printf("  module refcnt: %s\n", ctx->module_refcnt);
	printf("  module params (defaults): ckpt_disable=%s ckpt_interval_ms=%s "
	       "discard_batch_count=%s reclaim_cache_free_hwm=%s\n",
	       ctx->mod_ckpt_disable, ctx->mod_ckpt_interval_ms,
	       ctx->mod_discard_batch_count,
	       ctx->mod_reclaim_cache_free_hwm);
	printf("  tier params (defaults): tier_enable=%s tier_promote_ghost=%s "
	       "tier_promote_heat=%s tier_heat_age_period=%s "
	       "migrate_batch=%s migrate_emergency_free_hwm=%s "
	       "tier_promote_free_hwm=%s tier_promote_heat_min=%s "
	       "tier_debug_copy_slice=%s tier_shadow=%s "
	       "tier_shadow_pressure=%s tier_debug_bdev_dying=%s "
	       "migrate_debug_cooldown_secs=%s "
	       "migrate_debug_ghost_cooldown_secs=%s lru_throttle_hz=%s\n",
	       ctx->mod_tier_enable, ctx->mod_tier_promote_ghost,
	       ctx->mod_tier_promote_heat, ctx->mod_tier_heat_age_period,
	       ctx->mod_migrate_batch, ctx->mod_migrate_emergency_free_hwm,
	       ctx->mod_tier_promote_free_hwm, ctx->mod_tier_promote_heat_min,
	       ctx->mod_tier_debug_copy_slice, ctx->mod_tier_shadow,
	       ctx->mod_tier_shadow_pressure,
	       ctx->mod_tier_debug_bdev_dying,
	       ctx->mod_migrate_debug_cooldown_secs,
	       ctx->mod_migrate_debug_ghost_cooldown_secs,
	       ctx->mod_lru_throttle_hz);

	for (d = 0; d < ctx->dev->nr_bdev; d++) {
		struct dmr_dump_dev_env *e = &ctx->env[d];

		printf("  device %s:\n", ctx->dev->bdev[d].name);
#define PV(l, f) printf("    %-24s %s\n", l, e->f)
		PV("queue/zoned", queue_zoned);
		PV("queue/chunk_sectors", chunk_sectors);
		PV("queue/nr_zones", nr_zones);
		PV("queue/zone_append_max_bytes", zone_append_max_bytes);
		PV("queue/max_open_zones", max_open_zones);
		PV("queue/max_active_zones", max_active_zones);
		PV("queue/write_same_max_bytes", write_same_max_bytes);
		PV("queue/write_granularity", write_granularity);
		PV("queue/logical_block_size", logical_block_size);
		PV("queue/physical_block_size", physical_block_size);
		PV("queue/minimum_io_size", minimum_io_size);
		PV("queue/optimal_io_size", optimal_io_size);
		PV("queue/rotational", rotational);
		PV("queue/scheduler", scheduler);
		PV("queue/discard_granularity", discard_granularity);
		PV("queue/discard_max_bytes", discard_max_bytes);
		PV("queue/discard_zeroes_data", discard_zeroes_data);
		PV("queue/max_sectors_kb", max_sectors_kb);
		PV("queue/iostats", iostats);
		PV("device/model", device_model);
		PV("device/firmware_rev", device_firmware);
		PV("device/serial", device_serial);
		PV("device/wwid", device_wwid);
#undef PV
	}
}

static void dump_print_human(struct dmr_dump_ctx *ctx)
{
	unsigned int i;

	printf("dm-rtier metadata dump (%s, %s)\n",
	       ctx->dev->bdev[0].path, ctx->dev->bdev[1].path);
	printf("\n");
	dump_print_section1(ctx);
	printf("\n");
	dump_print_section2(ctx);
	printf("\n");
	dump_print_section3(ctx);
	printf("\n");
	dump_print_section4(ctx);
	printf("\n");
	dump_print_section5(ctx);
	printf("\n");
	dump_print_section6(ctx);
	printf("\n");
	dump_print_section7(ctx);

	if (ctx->dev->dump_bitmap_set)
		dump_print_bitmap(ctx, ctx->dev->dump_bitmap_id);

	if (ctx->nr_warnings) {
		printf("\n== Warnings ==\n");
		for (i = 0; i < ctx->nr_warnings; i++)
			printf("  %s\n", ctx->warnings[i]);
	}
}

/* ------------------------------------------------------------------ */
/* JSON output                                                         */
/* ------------------------------------------------------------------ */

static void dump_json_str(const char *src)
{
	char buf[1024];

	dmr_dump_json_escape(src, buf, sizeof(buf));
	printf("\"%s\"", buf);
}

static void dump_print_json_sb(struct dmr_dump_ctx *ctx,
			       struct dmr_dump_sb *s, bool tertiary)
{
	char str[64];
	char uuid_hex[DMR_UUID_LEN * 2 + 1];
	unsigned int i;

	printf("{\"block\":%llu,\"zone\":%u,\"state\":",
	       (unsigned long long)s->block,
	       dmr_block_zone_id(ctx->dev, s->block));
	dump_json_str(dump_sb_state_str(s->state));
	if (s->state == DMR_DUMP_SB_IOERR) {
		printf("}");
		return;
	}

	printf(",\"magic\":\"0x%08x\"", __le32_to_cpu(s->sb.magic));
	printf(",\"version\":%u", __le32_to_cpu(s->sb.version));
	printf(",\"gen\":%llu",
	       (unsigned long long)__le64_to_cpu(s->sb.gen));
	printf(",\"sb_block\":%llu",
	       (unsigned long long)__le64_to_cpu(s->sb.sb_block));
	printf(",\"crc_stored\":\"0x%08x\"", s->stored_crc);
	printf(",\"crc_computed\":\"0x%08x\"", s->calc_crc);
	printf(",\"crc_match\":%s",
	       s->state != DMR_DUMP_SB_CRC ? "true" : "false");
	printf(",\"features\":\"0x%x\"", __le32_to_cpu(s->sb.features));
	printf(",\"features_ckpt\":%s",
	       (__le32_to_cpu(s->sb.features) & DMR_FEAT_CKPT) ?
	       "true" : "false");
	printf(",\"zone_nr_blocks\":%u",
	       __le32_to_cpu(s->sb.zone_nr_blocks));
	dump_str(str, sizeof(str), s->sb.dmr_label, DMR_LABEL_LEN);
	printf(",\"label\":");
	dump_json_str(str);
	for (i = 0; i < DMR_UUID_LEN; i++)
		sprintf(uuid_hex + i * 2, "%02x", s->sb.dmr_uuid[i]);
	printf(",\"dmr_uuid\":\"%s\"", uuid_hex);
	for (i = 0; i < DMR_UUID_LEN; i++)
		sprintf(uuid_hex + i * 2, "%02x", s->sb.dev_uuid[i]);
	printf(",\"dev_uuid\":\"%s\"", uuid_hex);
	printf(",\"tertiary\":%s", tertiary ? "true" : "false");
#define PJ(name, val, ok)						\
	printf(",\"%s\":%u,\"%s_valid\":%s", name, val, name,		\
	       ok ? "true" : "false")
	PJ("nr_meta_blocks", __le32_to_cpu(s->sb.nr_meta_blocks), s->f_meta);
	PJ("nr_reserved_seq", __le32_to_cpu(s->sb.nr_reserved_seq), true);
	PJ("nr_chunks", __le32_to_cpu(s->sb.nr_chunks), s->f_chunks);
	PJ("nr_map_blocks", __le32_to_cpu(s->sb.nr_map_blocks), s->f_map);
	PJ("nr_shadow_blocks", __le32_to_cpu(s->sb.nr_shadow_blocks),
	   s->f_shadow);
	PJ("nr_bitmap_blocks", __le32_to_cpu(s->sb.nr_bitmap_blocks),
	   s->f_bitmap);
#undef PJ
	printf(",\"headroom_zones\":%u}",
	       __le32_to_cpu(s->sb.headroom_zones));
}

static void dump_print_json(struct dmr_dump_ctx *ctx)
{
	struct dmr_dev *dev = ctx->dev;
	unsigned int i;
	int d;

	printf("{");

	/* section1 */
	printf("\"section1\":{");
	printf("\"devices\":[");
	for (d = 0; d < dev->nr_bdev; d++) {
		struct dmr_block_dev *bdev = &dev->bdev[d];

		if (d)
			printf(",");
		printf("{\"name\":");
		dump_json_str(bdev->name);
		printf(",\"path\":");
		dump_json_str(bdev->path);
		printf(",\"type\":\"%s\"",
		       bdev->type == DMR_TYPE_REGULAR ? "regular" :
		       bdev->type == DMR_TYPE_ZONED_HM ?
			"host-managed" : "host-aware");
		printf(",\"capacity_sectors\":%llu",
		       (unsigned long long)bdev->capacity);
		printf(",\"quantized_sectors\":%llu",
		       (unsigned long long)
		       ((__u64)bdev->nr_zones * dev->zone_nr_sectors));
		printf(",\"nr_zones\":%u", bdev->nr_zones);
		printf(",\"block_offset_blocks\":%llu",
		       (unsigned long long)bdev->block_offset);
		printf(",\"runt_sectors\":%llu}",
		       (unsigned long long)bdev->runt_sectors);
	}
	printf("],\"zone_nr_sectors\":%zu,\"zone_nr_blocks\":%zu,",
	       dev->zone_nr_sectors, dev->zone_nr_blocks);
	printf("\"nr_zones\":%u,\"zone_id_boundary_nr_zoned_zones\":%u,",
	       dev->nr_zones, dump_smr(dev)->nr_zones);
	printf("\"global_sectors\":%llu,\"nr_chunks\":%u,",
	       (unsigned long long)dev->global_sectors, dev->nr_chunks);
	printf("\"nr_usable_zones\":%u,\"nr_reserved_seq\":%u}",
	       dev->nr_usable_zones, dev->nr_reserved_seq);

	/* section2 */
	printf(",\"section2\":{");
	printf("\"primary\":");
	dump_print_json_sb(ctx, &ctx->sb[0], false);
	printf(",\"secondary\":");
	dump_print_json_sb(ctx, &ctx->sb[1], false);
	printf(",\"tertiary\":");
	dump_print_json_sb(ctx, &ctx->tertiary, true);
	printf(",\"comparison\":{");
	if (ctx->active >= 0) {
		printf("\"active\":\"%s\"",
		       ctx->active == 0 ? "primary" : "secondary");
		if (ctx->sb[0].state == DMR_DUMP_SB_OK &&
		    ctx->sb[1].state == DMR_DUMP_SB_OK) {
			printf(",\"primary_gen\":%llu",
			       (unsigned long long)
			       __le64_to_cpu(ctx->sb[0].sb.gen));
			printf(",\"secondary_gen\":%llu",
			       (unsigned long long)
			       __le64_to_cpu(ctx->sb[1].sb.gen));
			printf(",\"gens_match\":%s",
			       __le64_to_cpu(ctx->sb[0].sb.gen) ==
			       __le64_to_cpu(ctx->sb[1].sb.gen) ?
			       "true" : "false");
			printf(",\"gens_state\":\"%s\"",
			       dump_gens_state(
				       (unsigned long long)
				       __le64_to_cpu(ctx->sb[0].sb.gen),
				       (unsigned long long)
				       __le64_to_cpu(ctx->sb[1].sb.gen)));
		}
	} else {
		printf("\"active\":null");
	}
	printf("},\"locate_probe\":[");
	for (i = 0; i < ctx->nr_probes; i++) {
		struct dmr_dump_probe *p = &ctx->probes[i];

		if (i)
			printf(",");
		printf("{\"zone\":%u,\"dev\":", p->zone_id);
		dump_json_str(p->dev_name);
		printf(",\"result\":\"%s\"",
		       p->state == DMR_DUMP_PROBE_VALID ? "valid" :
		       p->state == DMR_DUMP_PROBE_INVALID ? "invalid" :
		       "empty");
		if (p->state != DMR_DUMP_PROBE_EMPTY)
			printf(",\"gen\":%llu",
			       (unsigned long long)p->gen);
		printf("}");
	}
	printf("]}");

	/* section3 */
	printf(",\"section3\":{");
	if (!ctx->tertiary_valid)
		printf("\"features\":\"unknown\"");
	else
		printf("\"features\":\"0x%x\",\"features_ckpt\":%s",
		       ctx->features,
		       (ctx->features & DMR_FEAT_CKPT) ? "true" : "false");
	printf(",\"slots\":[");
	for (i = 0; i < 2; i++) {
		struct dmr_dump_ckpt *c = &ctx->ckpt[i];
		struct dm_rtier_ckpt_super *s =
			(struct dm_rtier_ckpt_super *)c->buf;
		char str[64];
		unsigned int j;

		if (i)
			printf(",");
		printf("{\"slot\":\"%c\",\"state\":", i ? 'B' : 'A');
		dump_json_str(dump_ckpt_state_str(c->state));
		if (c->state == DMR_DUMP_CKPT_OK ||
		    c->state == DMR_DUMP_CKPT_CRC_MISMATCH ||
		    c->state == DMR_DUMP_CKPT_COUNT_MISMATCH) {
			printf(",\"magic\":\"0x%08x\"",
			       __le32_to_cpu(s->magic));
			printf(",\"version\":%u",
			       __le32_to_cpu(s->version));
			printf(",\"gen\":%llu",
			       (unsigned long long)__le64_to_cpu(s->gen));
			printf(",\"crc_stored\":\"0x%08x\"",
			       c->stored_crc);
			printf(",\"crc_computed\":\"0x%08x\"",
			       c->calc_crc);
			printf(",\"crc_match\":%s",
			       c->state == DMR_DUMP_CKPT_CRC_MISMATCH ?
			       "false" : "true");
			printf(",\"timestamp\":%llu",
			       (unsigned long long)
			       __le64_to_cpu(s->timestamp));
			printf(",\"nr_chunks\":%u",
			       __le32_to_cpu(s->nr_chunks));
			printf(",\"nr_map_blocks\":%u",
			       __le32_to_cpu(s->nr_map_blocks));
			printf(",\"nr_shadow_blocks\":%u",
			       __le32_to_cpu(s->nr_shadow_blocks));
			printf(",\"nr_bitmap_blocks\":%u",
			       __le32_to_cpu(s->nr_bitmap_blocks));
			printf(",\"nr_reserved_seq\":%u",
			       __le32_to_cpu(s->nr_reserved_seq));
			printf(",\"nr_meta_blocks\":%u",
			       __le32_to_cpu(s->nr_meta_blocks));
			printf(",\"nr_cache_zones\":%u",
			       __le32_to_cpu(s->nr_cache_zones));
			printf(",\"zone_nr_blocks\":%u",
			       __le32_to_cpu(s->zone_nr_blocks));
			printf(",\"nr_zoned_zones\":%u",
			       __le32_to_cpu(s->nr_zoned_zones));
			for (j = 0; j < DMR_UUID_LEN; j++)
				sprintf(str + j * 2, "%02x",
					s->rtier_uuid[j]);
			printf(",\"rtier_uuid\":\"%s\"", str);
			dump_str(str, sizeof(str), s->label, DMR_LABEL_LEN);
			printf(",\"label\":");
			dump_json_str(str);
		}
		printf("}");
	}
	printf("],\"chosen\":");
	if (ctx->ckpt_chosen >= 0)
		printf("\"%c\"", ctx->ckpt_chosen ? 'B' : 'A');
	else
		printf("null");
	printf("}");

	/* section4 */
	printf(",\"section4\":{");
	if (ctx->map.valid) {
		printf("\"source\":\"%s\"",
		       dump_map_set(ctx) == 0 ? "primary" : "secondary");
		printf(",\"total\":%u,\"mapped\":%u,\"buffered\":%u,"
		       "\"unmapped\":%u,\"conflicts\":%u,"
		       "\"invalid_zones\":%u",
		       ctx->map.nr_chunks, ctx->map.nr_mapped,
		       ctx->map.nr_buffered, ctx->map.nr_unmapped,
		       ctx->map.nr_conflicts, ctx->map.nr_invalid_zones);
		printf(",\"diff\":{");
		if (ctx->diff_ok) {
			printf("\"blocks\":%u,\"chunks\":%u,\"zones\":%u",
			       ctx->diff_block_count, ctx->diff_chunk_count,
			       ctx->diff_bitmap_zones);
		} else {
			printf("\"unavailable\":true");
		}
		printf("},\"chunks\":[");
		for (i = 0; i < ctx->map.nr_chunks; i++) {
			if (i)
				printf(",");
			/*
			 * "unmapped" is null, the same encoding the zone
			 * table uses for its chunk/bzone fields. It used to
			 * be 0, which is a valid zone id (zone 0 is the
			 * tertiary/checkpoint zone), so a script reading the
			 * array saw every unmapped chunk as "mapped to
			 * zone 0".
			 */
			printf("[");
			if (ctx->map.dzone[i] == DMR_MAP_UNMAPPED)
				printf("null");
			else
				printf("%u", ctx->map.dzone[i]);
			printf(",");
			if (ctx->map.bzone[i] == DMR_MAP_UNMAPPED)
				printf("null");
			else
				printf("%u", ctx->map.bzone[i]);
			printf("]");
		}
		printf("]}");
	} else {
		printf("\"invalid\":true}");
	}

	/* section5 */
	printf(",\"section5\":{\"zones\":[");
	for (i = 0; i < dev->nr_zones; i++) {
		struct dmr_dump_zone *z = &ctx->zones[i];
		struct blk_zone *zone = &dev->zones[i];
		struct dmr_block_dev *bdev = dmr_zone_to_bdev(dev, zone);
		__u64 cap = dmr_zone_capacity(zone);

		if (i)
			printf(",");
		printf("{\"id\":%u,\"dev\":", i);
		dump_json_str(bdev->name);
		printf(",\"type\":\"%s\",\"cond\":\"%s\"",
		       dump_zone_type_str(zone),
		       dmr_zone_cond_str(zone));
		if (dmr_zone_wp_sector(zone) == (__u64)-1)
			printf(",\"wp_sector\":null");
		else
			printf(",\"wp_sector\":%llu",
			       (unsigned long long)dmr_zone_wp_sector(zone));
		printf(",\"wp_block\":%u,\"len\":%llu,\"cap\":%llu",
		       dmr_zone_wp_block(dev, zone),
		       (unsigned long long)dmr_zone_length(zone),
		       (unsigned long long)cap);
		printf(",\"shorter\":%s,\"reset\":%d,\"non_seq\":%d",
		       cap != dmr_zone_length(zone) ? "true" : "false",
		       dmr_zone_need_reset(zone),
		       dmr_zone_non_seq(zone));
		printf(",\"runt\":%s,\"usable\":%s,\"role\":",
		       dmr_zone_is_runt(dev, zone) ? "true" : "false",
		       dmr_zone_is_usable(dev, zone) ? "true" : "false");
		dump_json_str(dmr_dump_role_name(z->role));
		if (z->chunk == DMR_MAP_UNMAPPED)
			printf(",\"chunk\":null");
		else
			printf(",\"chunk\":%u", z->chunk);
		if (z->bzone_chunk == DMR_MAP_UNMAPPED)
			printf(",\"bzone\":null");
		else
			printf(",\"bzone\":%u", z->bzone_chunk);
		if (z->weight_valid)
			printf(",\"weight\":%u", z->weight);
		else
			printf(",\"weight\":null");
		printf("}");
	}
	printf("]}");

	/* section6 */
	printf(",\"section6\":{");
	{
		unsigned int free_cache = 0, free_seq = 0, ro_off = 0;
		struct {
			enum dmr_dump_role role;
			unsigned int cond;
			unsigned int count;
		} hist[16];
		unsigned int n_hist = 0;
		unsigned int c;

		for (i = 0; i < dev->nr_zones; i++) {
			struct dmr_dump_zone *z = &ctx->zones[i];
			struct blk_zone *zone = &dev->zones[i];
			unsigned int j;

			if (z->role == DMR_DUMP_ROLE_CACHE) {
				free_cache++;
			} else if (z->role == DMR_DUMP_ROLE_FREE) {
				if (dmr_zone_is_any_seq(dev, zone))
					free_seq++;
			}
			if (z->role == DMR_DUMP_ROLE_READONLY ||
			    z->role == DMR_DUMP_ROLE_OFFLINE)
				ro_off++;

			for (j = 0; j < n_hist; j++) {
				if (hist[j].role == z->role &&
				    hist[j].cond == dmr_zone_cond(zone)) {
					hist[j].count++;
					break;
				}
			}
			if (j == n_hist && n_hist < 16) {
				hist[n_hist].role = z->role;
				hist[n_hist].cond = dmr_zone_cond(zone);
				hist[n_hist].count = 1;
				n_hist++;
			}
		}
		printf("\"free_cache_zones\":%u,\"free_seq_zones\":%u,"
		       "\"readonly_offline_zones\":%u,"
		       "\"reserved_seq\":%u",
		       free_cache, free_seq, ro_off,
		       dev->nr_reserved_seq);
		printf(",\"occupancy\":[");
		for (i = 0; i < n_hist; i++) {
			if (i)
				printf(",");
			printf("{\"role\":");
			dump_json_str(dmr_dump_role_name(hist[i].role));
			printf(",\"cond\":");
			dump_json_str(dump_cond_value_str(hist[i].cond));
			printf(",\"count\":%u}", hist[i].count);
		}
		printf("],\"role_summary\":[");
		{
			unsigned int rz[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
			unsigned long long cap[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
			unsigned long long valid[DMR_DUMP_ROLE_SHADOW_RESIDUE + 1] = { 0 };
			unsigned int r;
			bool first = true;

			for (i = 0; i < dev->nr_zones; i++) {
				struct dmr_dump_zone *z = &ctx->zones[i];
				struct blk_zone *zone = &dev->zones[i];
				unsigned long long zcap;

				if (z->role > DMR_DUMP_ROLE_SHADOW_RESIDUE)
					continue;
				r = (unsigned int)z->role;
				rz[r]++;
				zcap = zone->capacity ? zone->capacity :
					((unsigned long long)dev->zone_nr_blocks
					 << 3);
				cap[r] += zcap << 9;
				if (z->weight_valid)
					valid[r] +=
						(unsigned long long)z->weight *
						DMR_BLOCK_SIZE;
			}
			for (r = DMR_DUMP_ROLE_META_SET0;
			     r <= DMR_DUMP_ROLE_SHADOW_RESIDUE; r++) {
				if (!rz[r])
					continue;
				if (!first)
					printf(",");
				first = false;
				printf("{\"role\":");
				dump_json_str(dmr_dump_role_name(
						(enum dmr_dump_role)r));
				printf(",\"zones\":%u,\"capacity_bytes\":%llu,"
				       "\"valid_bytes\":%llu}",
				       rz[r], cap[r], valid[r]);
			}
			if (rz[DMR_DUMP_ROLE_UNKNOWN]) {
				if (!first)
					printf(",");
				printf("{\"role\":");
				dump_json_str(dmr_dump_role_name(
						DMR_DUMP_ROLE_UNKNOWN));
				printf(",\"zones\":%u,\"capacity_bytes\":%llu,"
				       "\"valid_bytes\":%llu}",
				       rz[DMR_DUMP_ROLE_UNKNOWN],
				       cap[DMR_DUMP_ROLE_UNKNOWN],
				       valid[DMR_DUMP_ROLE_UNKNOWN]);
			}
		}
		printf("],\"utilization\":{");
		if (ctx->map.valid) {
			unsigned int empty = 0, lt50 = 0, lt90 = 0,
				full = 0, unmapped = 0, no_w = 0;

			for (c = 0; c < ctx->map.nr_chunks; c++) {
				__u32 d = ctx->map.dzone[c];

				if (d == DMR_MAP_UNMAPPED) {
					unmapped++;
					continue;
				}
				if (d >= dev->nr_zones ||
				    !ctx->zones[d].weight_valid) {
					no_w++;
					continue;
				}
				if (ctx->zones[d].weight == 0)
					empty++;
				else if (ctx->zones[d].weight * 100 <
					 dev->zone_nr_blocks * 50)
					lt50++;
				else if (ctx->zones[d].weight * 100 <
					 dev->zone_nr_blocks * 90)
					lt90++;
				else
					full++;
			}
			printf("\"unmapped\":%u,\"empty\":%u,\"lt50\":%u,"
			       "\"lt90\":%u,\"full\":%u,\"unknown\":%u",
			       unmapped, empty, lt50, lt90, full, no_w);
		} else {
			printf("\"unavailable\":true");
		}
		printf("}");
	}
	printf("}");

	/* section7 */
	printf(",\"section7\":{");
	printf("\"module_loaded\":%s",
	       ctx->module_loaded ? "true" : "false");
	printf(",\"module_refcnt\":\"%s\"", ctx->module_refcnt);
	printf(",\"module_params\":{\"ckpt_disable\":\"%s\","
	       "\"ckpt_interval_ms\":\"%s\",\"discard_batch_count\":\"%s\","
	       "\"reclaim_cache_free_hwm\":\"%s\","
	       "\"tier_enable\":\"%s\",\"tier_promote_ghost\":\"%s\","
	       "\"tier_promote_heat\":\"%s\","
	       "\"tier_heat_age_period\":\"%s\","
	       "\"migrate_batch\":\"%s\","
	       "\"migrate_emergency_free_hwm\":\"%s\","
	       "\"tier_promote_free_hwm\":\"%s\","
	       "\"tier_promote_heat_min\":\"%s\","
	       "\"tier_debug_copy_slice\":\"%s\","
	       "\"tier_shadow\":\"%s\","
	       "\"tier_shadow_pressure\":\"%s\","
	       "\"tier_debug_bdev_dying\":\"%s\","
	       "\"migrate_debug_cooldown_secs\":\"%s\","
	       "\"migrate_debug_ghost_cooldown_secs\":\"%s\","
	       "\"lru_throttle_hz\":\"%s\"}",
	       ctx->mod_ckpt_disable, ctx->mod_ckpt_interval_ms,
	       ctx->mod_discard_batch_count,
	       ctx->mod_reclaim_cache_free_hwm,
	       ctx->mod_tier_enable, ctx->mod_tier_promote_ghost,
	       ctx->mod_tier_promote_heat, ctx->mod_tier_heat_age_period,
	       ctx->mod_migrate_batch, ctx->mod_migrate_emergency_free_hwm,
	       ctx->mod_tier_promote_free_hwm,
	       ctx->mod_tier_promote_heat_min,
	       ctx->mod_tier_debug_copy_slice,
	       ctx->mod_tier_shadow, ctx->mod_tier_shadow_pressure,
	       ctx->mod_tier_debug_bdev_dying,
	       ctx->mod_migrate_debug_cooldown_secs,
	       ctx->mod_migrate_debug_ghost_cooldown_secs,
	       ctx->mod_lru_throttle_hz);
	printf(",\"devices\":[");
	for (d = 0; d < dev->nr_bdev; d++) {
		struct dmr_dump_dev_env *e = &ctx->env[d];

		if (d)
			printf(",");
		printf("{\"name\":");
		dump_json_str(dev->bdev[d].name);
#define JV(n, f) printf(",\"%s\":", n); dump_json_str(e->f)
		JV("queue_zoned", queue_zoned);
		JV("chunk_sectors", chunk_sectors);
		JV("nr_zones", nr_zones);
		JV("zone_append_max_bytes", zone_append_max_bytes);
		JV("max_open_zones", max_open_zones);
		JV("max_active_zones", max_active_zones);
		JV("write_same_max_bytes", write_same_max_bytes);
		JV("write_granularity", write_granularity);
		JV("logical_block_size", logical_block_size);
		JV("physical_block_size", physical_block_size);
		JV("minimum_io_size", minimum_io_size);
		JV("optimal_io_size", optimal_io_size);
		JV("rotational", rotational);
		JV("scheduler", scheduler);
		JV("discard_granularity", discard_granularity);
		JV("discard_max_bytes", discard_max_bytes);
		JV("discard_zeroes_data", discard_zeroes_data);
		JV("max_sectors_kb", max_sectors_kb);
		JV("iostats", iostats);
		JV("device_model", device_model);
		JV("device_firmware_rev", device_firmware);
		JV("device_serial", device_serial);
		JV("device_wwid", device_wwid);
#undef JV
		printf("}");
	}
	printf("]}");

	/* --dump-bitmap: same data as the human output (shared
	 * collector), so --json never silently drops the option. */
	if (ctx->dev->dump_bitmap_set)
		dump_print_json_bitmap(ctx, ctx->dev->dump_bitmap_id);

	/* warnings */
	printf(",\"warnings\":[");
	for (i = 0; i < ctx->nr_warnings; i++) {
		if (i)
			printf(",");
		dump_json_str(ctx->warnings[i]);
	}
	printf("]");

	printf("}\n");
}

/* ------------------------------------------------------------------ */

int dmr_dump(struct dmr_dev *dev)
{
	struct dmr_dump_ctx ctx;
	bool any_magic;
	unsigned int i;
	int ret = 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.dev = dev;
	ctx.active = -1;
	ctx.ckpt_chosen = -1;

	if (dmr_locate_metadata(dev, 0) < 0) {
		fprintf(stderr, "Failed to locate metadata\n");
		return 1;
	}

	dump_probe_sbs(&ctx);

	/*
	 * No rtier magic anywhere: the device pair carries no rtier
	 * metadata at all (blank disk or a foreign format). There is
	 * nothing to report, so fail - unlike damaged-but-present
	 * metadata, which still produces a (fully annotated) report.
	 */
	any_magic = ctx.sb[0].state == DMR_DUMP_SB_OK ||
		ctx.sb[0].state == DMR_DUMP_SB_CRC ||
		ctx.sb[0].state == DMR_DUMP_SB_VERSION ||
		ctx.sb[1].state == DMR_DUMP_SB_OK ||
		ctx.sb[1].state == DMR_DUMP_SB_CRC ||
		ctx.sb[1].state == DMR_DUMP_SB_VERSION ||
		ctx.tertiary.state == DMR_DUMP_SB_OK ||
		ctx.tertiary.state == DMR_DUMP_SB_CRC ||
		ctx.tertiary.state == DMR_DUMP_SB_VERSION;
	if (!any_magic) {
		fprintf(stderr, "no rtier metadata found\n");
		return 1;
	}

	dump_check_online(&ctx);
	dump_collect_probes(&ctx);
	dump_collect_ckpt(&ctx);
	dump_collect_map(&ctx);
	if (dump_collect_zones(&ctx) != 0) {
		/* The per-zone table is gone: every printing section
		 * dereferences it, so stop here with a clean error. */
		free(ctx.map.dzone);
		free(ctx.map.bzone);
		free(ctx.conflicts);
		free(ctx.probes);
		return 1;
	}
	dump_collect_diffs(&ctx);
	dump_collect_env(&ctx);

	if (dev->flags & DMR_JSON)
		dump_print_json(&ctx);
	else
		dump_print_human(&ctx);

	free(ctx.map.dzone);
	free(ctx.map.bzone);
	free(ctx.conflicts);
	free(ctx.zones);
	free(ctx.probes);
	for (i = 0; i < ctx.nr_warnings; i++)
		free(ctx.warnings[i]);

	return ret;
}
