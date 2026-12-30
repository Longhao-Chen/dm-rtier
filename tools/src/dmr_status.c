// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * dmradm --status: live status of a running rtier target. The kernel's
 * STATUSTYPE_INFO string is parsed field by field; the optional debug
 * extension (mblocks / reclaim / weight-sum, appended by the newer
 * module) is tolerated when absent so that the tool keeps working with
 * older kernel modules. Nothing here changes the target state.
 */
#include "dmr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <libgen.h>

#include <libdevmapper.h>

struct dmr_status_state {
	unsigned int	nr_zones, free_cache, cache;
	bool		has_seq;
	unsigned int	unmap_seq, seq;

	bool		ckpt_seen, ckpt_on;
	unsigned long long ckpt_gen;
	bool		ckpt_age_seen;
	unsigned long long ckpt_age_ms;

	bool		discard_seen;
	char		discard_state[16];
	unsigned int	disc_pending, disc_staged, disc_peak;

	bool		mblocks_seen;
	unsigned int	mblk_cached, mblk_dirty, mblk_min, mblk_max;

	bool		reclaim_seen[2];
	char		reclaim_state[2][16];
	bool		reclaim_kc_err_seen[2];
	int		reclaim_kc_err[2];

	bool		weight_sum_seen;
	unsigned long long weight_sum;

	struct dmr_status_tier tier;

	struct dmr_status_promote promote;

	struct dmr_status_shadow_obs shadow_obs;

	struct dmr_status_shadow shadow;

	struct dmr_status_biopath biopath;

	struct dmr_status_cwwork cwwork;

	struct dmr_status_pathb pathb;

	struct dmr_status_migrate migrate;

	struct dmr_status_params params;

	struct dmr_status_qos qos;
	struct dmr_status_geometry geometry;
};

/*
 * Parse the fixed-order STATUSTYPE_INFO string:
 *
 *   "%u zones %u/%u cache"
 *   [" %u/%u sequential"]                    (one segment per device
 *                                              without cache zones)
 *   " ckpt on|off gen N [age N|N/A]"
 *   " discard idle|scanning pending N staged N peak N"
 *   [" mblocks N cached N dirty N min N max"]  (debug extension)
 *   [" reclaim devN idle|busy|suspended [kc_err N]"]...
 *   [" weight-sum N"]                          (debug extension)
 *   [" tier hwm N free N gated yes|no
 *      [cache-weight N bzone-weight N cache-free N]"]  (debug extension)
 *   [" promote ..."]                           (debug extension)
 *   [" shadow-obs reads N writes N discards N"] (debug extension,
 *                                                 always emitted)
 *   [" shadow held N evictions N invals N reaped N eff on|off"]
 *                                                (debug extension)
 *   [" bio-path fast N slow N defer N defer-write N inline_us N"]
 *                                                (debug extension,
 *                                                 append-only tail)
 *
 * The debug extension is appended last by the kernel so that all
 * earlier fields keep their positions; a tool built against a newer
 * module must simply tolerate its absence.
 */
static int dmr_status_parse(const char *params, struct dmr_status_state *st)
{
	char *copy, *tok, *save = NULL;

	memset(st, 0, sizeof(*st));

	copy = strdup(params);
	if (!copy)
		return -1;

#define NEXT()		strtok_r(NULL, " ", &save)
#define NEED(t)							\
	do {							\
		(t) = NEXT();					\
		if (!(t))					\
			goto out;				\
	} while (0)
/* NULL-safe token compare: a NEED() can run out of tokens at the end
 * of the string and the caller must then treat the segment as absent. */
#define IS(t, s)	((t) && strcmp((t), (s)) == 0)

	tok = strtok_r(copy, " ", &save);
	if (!tok)
		goto err;
	if (sscanf(tok, "%u", &st->nr_zones) != 1)
		goto err;
	NEED(tok);
	if (strcmp(tok, "zones") != 0)
		goto err;
	NEED(tok);
	if (sscanf(tok, "%u/%u", &st->free_cache, &st->cache) != 2)
		goto err;
	NEED(tok);
	if (strcmp(tok, "cache") != 0)
		goto err;

	/* Optional seq segment (0 or 1 in the two-device model: the kernel
	 * skips the cache-only first device). */
	NEED(tok);
	if (sscanf(tok, "%u/%u", &st->unmap_seq, &st->seq) == 2) {
		NEED(tok);
		if (strcmp(tok, "sequential") != 0)
			goto err;
		st->has_seq = true;
		NEED(tok);
	}

	/* ckpt segment */
	if (IS(tok, "ckpt")) {
		NEED(tok);
		if (strcmp(tok, "on") == 0)
			st->ckpt_on = true;
		else if (strcmp(tok, "off") == 0)
			st->ckpt_on = false;
		else
			goto err;
		NEED(tok);
		if (strcmp(tok, "gen") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%llu", &st->ckpt_gen) != 1)
			goto err;
		st->ckpt_seen = true;
		NEED(tok);
		if (IS(tok, "age")) {
			NEED(tok);
			if (sscanf(tok, "%llu", &st->ckpt_age_ms) != 1) {
				/* "N/A": unknown age, not a parse error */
				if (strcmp(tok, "N/A") != 0)
					goto err;
			} else {
				st->ckpt_age_seen = true;
			}
			NEED(tok);
		}
	}

	/* discard segment */
	if (IS(tok, "discard")) {
		NEED(tok);
		if (strlen(tok) >= sizeof(st->discard_state))
			goto err;
		strcpy(st->discard_state, tok);
		NEED(tok);
		if (strcmp(tok, "pending") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->disc_pending) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "staged") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->disc_staged) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "peak") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->disc_peak) != 1)
			goto err;
		st->discard_seen = true;
		NEED(tok);
	}

	/* Debug extension: mblocks */
	if (IS(tok, "mblocks")) {
		NEED(tok);
		if (sscanf(tok, "%u", &st->mblk_cached) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "cached") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->mblk_dirty) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "dirty") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->mblk_min) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "min") != 0)
			goto err;
		NEED(tok);
		if (sscanf(tok, "%u", &st->mblk_max) != 1)
			goto err;
		NEED(tok);
		if (strcmp(tok, "max") != 0)
			goto err;
		st->mblocks_seen = true;
		NEED(tok);
	}

	/* Debug extension: one reclaim segment per device */
	while (IS(tok, "reclaim")) {
		unsigned int dev_idx;
		bool busy = false, suspended = false;

		NEED(tok);
		if (sscanf(tok, "dev%u", &dev_idx) != 1 ||
		    dev_idx >= 2)
			goto err;
		NEED(tok);
		if (strcmp(tok, "idle") == 0)
			;
		else if (strcmp(tok, "busy") == 0)
			busy = true;
		else if (strcmp(tok, "suspended") == 0)
			suspended = true;
		else
			goto err;
		st->reclaim_seen[dev_idx] = true;
		strcpy(st->reclaim_state[dev_idx],
		       suspended ? "suspended" : busy ? "busy" : "idle");
		NEED(tok);
		while (IS(tok, "kc_err")) {
			NEED(tok);
			if (sscanf(tok, "%d",
				   &st->reclaim_kc_err[dev_idx])
			    != 1)
				goto err;
			st->reclaim_kc_err_seen[dev_idx] = true;
			NEED(tok);
		}
	}

	/* Debug extension: weight-sum */
	if (IS(tok, "weight-sum")) {
		NEED(tok);
		if (sscanf(tok, "%llu", &st->weight_sum) != 1)
			goto err;
		st->weight_sum_seen = true;
		NEED(tok);
	}

	/* Debug extension: tier */
	if (IS(tok, "tier")) {
		int trc = dmr_status_parse_tier(&save, &tok, &st->tier);

		if (trc == 0)
			st->tier.seen = true;
		else if (trc < 0)
			goto err;
	}

	/* Debug extension: promote (appended after tier, last segment) */
	if (IS(tok, "promote")) {
		int prc = dmr_status_parse_promote(&save, &tok, &st->promote);

		if (prc == 0) {
			st->promote.seen = true;
		} else if (prc < 0)
			goto err;
	}

	/* Debug extension: shadow-obs (appended after promote, always
	 * emitted by kernels with the shadow observation). */
	if (IS(tok, "shadow-obs")) {
		int src = dmr_status_parse_shadow_obs(&save, &tok,
						      &st->shadow_obs);

		if (src == 0)
			st->shadow_obs.seen = true;
		else if (src < 0)
			goto err;
	}

	/* Debug extension: shadow (appended after shadow-obs, emitted
	 * only with tiering enabled or non-initial shadow state). */
	if (IS(tok, "shadow")) {
		int src = dmr_status_parse_shadow(&save, &tok,
						  &st->shadow);

		if (src == 0)
			st->shadow.seen = true;
		else if (src < 0)
			goto err;
	}

	/* Debug extension: bio-path (appended after the shadow
	 * segments, the append-only tail). */
	if (IS(tok, "bio-path")) {
		int brc = dmr_status_parse_biopath(&save, &tok,
						   &st->biopath);

		if (brc == 0)
			st->biopath.seen = true;
		else if (brc < 0)
			goto err;
	}

	/* Debug extension: cw-work (appended after bio-path, the
	 * append-only tail of the debug extension). */
	if (IS(tok, "cw-work")) {
		int crc = dmr_status_parse_cwwork(&save, &tok,
						  &st->cwwork);

		if (crc == 0)
			st->cwwork.seen = true;
		else if (crc < 0)
			goto err;
	}

	/* Debug extension: pathb (appended after cw-work, the
	 * append-only tail of the debug extension). */
	if (IS(tok, "pathb")) {
		int prc = dmr_status_parse_pathb(&save, &tok, &st->pathb);

		if (prc == 0)
			st->pathb.seen = true;
		else if (prc < 0)
			goto err;
	}

	/* Debug extension: migrate (appended after pathb, the unified
	 * migration view over reclaim + promote/swap). */
	if (IS(tok, "migrate")) {
		int prc = dmr_status_parse_migrate(&save, &tok, &st->migrate);

		if (prc == 0)
			st->migrate.seen = true;
		else if (prc < 0)
			goto err;
	}

	/* Debug extension: param (appended after migrate, the per-target
	 * effective parameter snapshot). */
	if (IS(tok, "param")) {
		int prc = dmr_status_parse_params(&save, &tok, &st->params);

		if (prc == 0)
			st->params.seen = true;
		else if (prc < 0)
			goto err;
	}

	/* Debug extension: qos (appended after param, the live copy-engine
	 * ioprio/throttle snapshot). */
	if (IS(tok, "qos")) {
		int prc = dmr_status_parse_qos(&save, &tok, &st->qos);

		if (prc == 0)
			st->qos.seen = true;
		else if (prc < 0)
			goto err;
	}

	/* Debug extension: geometry (appended after qos at the very tail):
	 * the effective zone size and its source. */
	if (IS(tok, "geometry")) {
		int prc = dmr_status_parse_geometry(&save, &tok,
						    &st->geometry);

		if (prc == 0)
			st->geometry.seen = true;
		else if (prc < 0)
			goto err;
	}

	goto out;

err:
	free(copy);
	return -1;
out:
	free(copy);
#undef NEXT
#undef NEED
	return 0;
}

/* Read one sysfs attribute ("n/a" when missing). */
static void status_sysfs_read(const char *path, char *buf, size_t size)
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

/*
 * Module identity self-check: dkms install replaces the .ko
 * on disk but never an already loaded module image, so after a rebuild
 * the kernel may keep running the old code while the status string shows
 * the new counters. Compare the srcversion of the running image
 * (/sys/module/dm_rtier/srcversion) with the srcversion of the module a
 * fresh modprobe would load (modinfo -F srcversion). Warn on stderr when
 * both sides are readable and differ. Stay silent when either side is
 * unavailable (no sysfs attribute, modinfo missing, module not
 * installed) or when they match: this is an advisory check only.
 */
static void status_warn_stale_module(void)
{
	char run_sv[64], disk_sv[64], cmd[128];
	FILE *f;
	size_t len;

	/* Running module image. */
	status_sysfs_read("/sys/module/dm_rtier/srcversion",
			  run_sv, sizeof(run_sv));
	if (strcmp(run_sv, "n/a") == 0)
		return;

	/* The module file modprobe would load now. */
	snprintf(cmd, sizeof(cmd), "modinfo -F srcversion dm_rtier 2>/dev/null");
	f = popen(cmd, "r");
	if (!f)
		return;
	if (!fgets(disk_sv, sizeof(disk_sv), f)) {
		pclose(f);
		return;
	}
	pclose(f);

	len = strlen(disk_sv);
	while (len && (disk_sv[len - 1] == '\n' || disk_sv[len - 1] == ' '))
		disk_sv[--len] = '\0';

	if (strcmp(run_sv, disk_sv) == 0)
		return;

	fprintf(stderr,
		"warning: running dm_rtier module (srcversion %s) differs "
		"from the installed\n"
		"  module (%s): the loaded image was not replaced after a "
		"rebuild. Reload with:\n"
		"  modprobe -r dm_rtier && modprobe dm_rtier\n",
		run_sv, disk_sv);
}

/* The registered target version, like dmr_init_dm(). */
static int status_target_version(unsigned int *ver)
{
	struct dm_task *dmt;
	struct dm_versions *tgt, *last_tgt;
	int ret = -1;

	if (!(dmt = dm_task_create(DM_DEVICE_LIST_VERSIONS)))
		return -1;

	dm_task_no_open_count(dmt);

	if (!dm_task_run(dmt))
		goto out;

	tgt = dm_task_get_versions(dmt);
	do {
		last_tgt = tgt;
		if (!strncmp("rtier", tgt->name, 5)) {
			ver[0] = tgt->version[0];
			ver[1] = tgt->version[1];
			ver[2] = tgt->version[2];
			ret = 0;
		}
		tgt = (void *) tgt + tgt->next;
	} while (last_tgt != tgt);

out:
	dm_task_destroy(dmt);

	return ret;
}

/*
 * Print the live zone table of the backing devices (-w). The devices
 * are opened read-only and the busy check is skipped (a live target's
 * backing devices always have a holder); the read is best effort and
 * races with concurrent writes, so no conclusion should be drawn from
 * a single snapshot.
 */
static int status_print_wp_view(struct dmr_dev *dev)
{
	unsigned int i;
	/*
	 * Failure is -1, not 1: the caller tests `< 0`, and every `goto out`
	 * below is a failure (a positive value would be reported as success
	 * with no table printed).
	 */
	int ret = -1, d;

	/*
	 * The view needs both backing devices: the regular device's
	 * capacity (its emulated zones are derived below) and the zoned
	 * device's live zone geometry. A single given device (or a dm
	 * device, refused earlier) must not fall through to
	 * dev->bdev[1] - beyond the array bounds when only one bdev was
	 * allocated - nor to a zero zone size below.
	 */
	if (dev->nr_bdev < 2) {
		fprintf(stderr,
			"%s: -w requires the two backing devices "
			"(regular then zoned)\n",
			dev->nr_bdev ? dev->bdev[0].path : "dm-rtier");
		return -1;
	}

	if (dmr_open_bdev(&dev->bdev[0], DMR_OP_DUMP_META,
			  dev->flags | DMR_METADATA_BDEV) < 0)
		return -1;
	for (d = 1; d < dev->nr_bdev; d++)
		if (dmr_open_bdev(&dev->bdev[d], DMR_OP_DUMP_META,
				  dev->flags) < 0)
			goto out;

	/*
	 * The second device seeds the emulated geometry below.
	 *
	 * A zoned second device answers this from sysfs, with no block I/O
	 * at all - --status gets polled by monitors, so that stays the fast
	 * path. A non-zoned one (an ordinary HDD) has no hardware zone size
	 * to read, so its zone size is taken from the super block at the
	 * device's local block 0 (no geometry needed for that read; both
	 * the primary and the tertiary copy live at local block 0 of their
	 * own device), falling back to the first device's copy. The
	 * capacity division below must never see a zero.
	 */
	dev->zone_nr_sectors = dev->bdev[1].zone_nr_sectors;
	dev->zone_nr_blocks = dev->bdev[1].zone_nr_blocks;

	if (!dev->zone_nr_sectors) {
		/*
		 * Probe each device at most once: the first probe's result
		 * decides both the order diagnostic and the seed, so a second
		 * read cannot silently change the decision (it could fail
		 * transiently and send us down the fallback).
		 */
		struct dmr_sb_probe probe;
		bool probed = (dmr_probe_sb(&dev->bdev[1], &probe) == 0);

		if (probed && !probe.is_tertiary) {
			/*
			 * A primary super block on the second device means
			 * the two devices were given in reverse order.
			 */
			fprintf(stderr,
				"%s: primary super block found on the second "
				"device: give the devices as <cache device> "
				"<capacity device>\n",
				dev->bdev[0].path);
			ret = -1;
			goto out;
		}
		if (!probed || !probe.zone_nr_blocks)
			probed = (dmr_probe_sb(&dev->bdev[0], &probe) == 0);

		if (probe.zone_nr_blocks) {
			dev->zone_nr_sectors =
				dmr_blk2sect(probe.zone_nr_blocks);
			dev->zone_nr_blocks = probe.zone_nr_blocks;
			dmr_set_bdev_zone_size(&dev->bdev[1],
					       dev->zone_nr_sectors);
		} else {
			fprintf(stderr,
				"%s: -w expects the capacity device second "
				"('%s' has no zone geometry and no readable "
				"super block; give the devices as <cache device> "
				"<capacity device>')\n",
				dev->bdev[0].path, dev->bdev[1].path);
			ret = -1;
			goto out;
		}
	}
	dev->capacity = dev->bdev[0].capacity;

	for (d = 1; d < dev->nr_bdev; d++) {
		if (dev->zone_nr_sectors != dev->bdev[d].zone_nr_sectors) {
			fprintf(stderr,
				"%s: zone_nr_sectors mismatch (%zu/%zu)\n",
				dev->bdev[d].name,
				dev->zone_nr_sectors,
				dev->bdev[d].zone_nr_sectors);
			goto out;
		}
		dev->zone_nr_blocks = dev->bdev[d].zone_nr_blocks;
	}

	{
		__u64 block_offset = 0;

		for (d = 1; d < dev->nr_bdev; d++) {
			dev->bdev[d].block_offset = block_offset;
			block_offset +=
				dev->bdev[d].nr_zones * dev->zone_nr_blocks;
		}
		dev->bdev[0].zone_nr_sectors = dev->zone_nr_sectors;
		dev->bdev[0].zone_nr_blocks = dev->zone_nr_blocks;
		dev->bdev[0].nr_zones =
			dev->bdev[0].capacity / dev->zone_nr_sectors;
		dev->bdev[0].runt_sectors =
			dev->bdev[0].capacity % dev->zone_nr_sectors;
		if (dev->bdev[0].runt_sectors)
			dev->bdev[0].nr_zones++;
		dev->bdev[0].block_offset = block_offset;
	}

	if (dmr_get_dev_zones(dev) < 0)
		goto out;

	printf("  live write pointers (best effort, races with concurrent "
	       "writes):\n");
	printf("       id dev      type    cond          wp_sector      "
	       "wp_block len       cap        role\n");
	for (i = 0; i < dev->nr_zones; i++) {
		struct blk_zone *zone = &dev->zones[i];
		struct dmr_block_dev *bdev = dmr_zone_to_bdev(dev, zone);
		__u64 cap = dmr_zone_capacity(zone);

		printf("%8u %-8s ", i, bdev->name);
		switch (dmr_zone_type(zone)) {
		case BLK_ZONE_TYPE_CONVENTIONAL:
			printf("%-7s ", "conv");
			break;
		case BLK_ZONE_TYPE_SEQWRITE_REQ:
			printf("%-7s ", "seq-req");
			break;
		case BLK_ZONE_TYPE_SEQWRITE_PREF:
			printf("%-7s ", "seq-pref");
			break;
		default:
			printf("%-7s ", "unknown");
			break;
		}
		printf("%-13s ", dmr_zone_cond_str(zone));
		if (dmr_zone_wp_sector(zone) == (__u64)-1)
			printf("%14s ", "-");
		else
			printf("%14llu ",
			       (unsigned long long)dmr_zone_wp_sector(zone));
		printf("%8u %10llu %10llu %s\n",
		       dmr_zone_wp_block(dev, zone),
		       (unsigned long long)dmr_zone_length(zone),
		       (unsigned long long)cap,
		       "?");	/* role unknown in the live view */
	}
	ret = 0;

out:
	for (d = 0; d < dev->nr_bdev; d++)
		dmr_close_bdev(&dev->bdev[d]);
	free(dev->zones);
	dev->zones = NULL;

	return ret;
}

/*
 * Collected view of a live target, shared by the human and JSON printers
 * so the two agree on every value (only the formatting differs).
 */
struct dmr_status_view {
	char			dm_name[128];
	char			display_name[DMR_LABEL_LEN];
	unsigned int		ver[3];
	bool			ver_known;
	struct dm_info		info;
	bool			backend_seen;
	char			backend_devices[4096];
	struct dmr_status_state	st;
	bool			stat_seen;
	unsigned long long	rd_sect;
	unsigned long long	wr_sect;
	unsigned long		inflight;
	char			params[25][32];
	char			dev0_name[128];
	char			dev1_name[128];
	double			shadow_loss_rate;
	double			shadow_read_hit;
	double			shadow_write_hit;
	bool			heat;	/* --heat: dump the debugfs heat table */
	bool			show_params; /* --verbose: print PARAMETERS */
	char			heat_name[128]; /* metadata label (the heat-file key) */
};

/* Module parameter sysfs leaves, in display order (p1..p23). */
static const char *const dmr_status_param_paths[25] = {
	"/sys/module/dm_rtier/parameters/ckpt_disable",
	"/sys/module/dm_rtier/parameters/ckpt_interval_ms",
	"/sys/module/dm_rtier/parameters/discard_batch_count",
	"/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm",
	"/sys/module/dm_rtier/parameters/tier_enable",
	"/sys/module/dm_rtier/parameters/tier_promote_ghost",
	"/sys/module/dm_rtier/parameters/tier_promote_heat",
	"/sys/module/dm_rtier/parameters/tier_heat_age_period",
	"/sys/module/dm_rtier/parameters/migrate_batch",
	"/sys/module/dm_rtier/parameters/migrate_emergency_free_hwm",
	"/sys/module/dm_rtier/parameters/tier_promote_free_hwm",
	"/sys/module/dm_rtier/parameters/tier_promote_heat_min",
	"/sys/module/dm_rtier/parameters/tier_debug_copy_slice",
	"/sys/module/dm_rtier/parameters/tier_shadow",
	"/sys/module/dm_rtier/parameters/tier_shadow_pressure",
	"/sys/module/dm_rtier/parameters/tier_debug_bdev_dying",
	"/sys/module/dm_rtier/parameters/migrate_debug_cooldown_secs",
	"/sys/module/dm_rtier/parameters/lru_throttle_hz",
	"/sys/module/dm_rtier/parameters/reclaim_heartbeat",
	"/sys/module/dm_rtier/parameters/migrate_debug_ghost_cooldown_secs",
	"/sys/module/dm_rtier/parameters/flush_period",
	"/sys/module/dm_rtier/parameters/copy_throttle",
	"/sys/module/dm_rtier/parameters/swap_heat_margin",
	"/sys/module/dm_rtier/parameters/tier_debug_reclaim_invalidate_fail",
	"/sys/module/dm_rtier/parameters/tier_debug_zone_readonly",
};

static const char *const dmr_status_param_names[25] = {
	"ckpt_disable",
	"ckpt_interval_ms",
	"discard_batch_count",
	"reclaim_cache_free_hwm",
	"tier_enable",
	"tier_promote_ghost",
	"tier_promote_heat",
	"tier_heat_age_period",
	"migrate_batch",
	"migrate_emergency_free_hwm",
	"tier_promote_free_hwm",
	"tier_promote_heat_min",
	"tier_debug_copy_slice",
	"tier_shadow",
	"tier_shadow_pressure",
	"tier_debug_bdev_dying",
	"migrate_debug_cooldown_secs",
	"lru_throttle_hz",
	"reclaim_heartbeat",
	"migrate_debug_ghost_cooldown_secs",
	"flush_period",
	"copy_throttle",
	"swap_heat_margin",
	"tier_debug_reclaim_invalidate_fail",
	"tier_debug_zone_readonly",
};

/*
 * Shadow observation loss rate: the fraction of cache-side accesses that
 * invalidate a shadow (write or discard) over all observed accesses. A
 * zero denominator (no observation yet) reports 0.0.
 */
static double dmr_shadow_loss_rate(const struct dmr_status_shadow_obs *o)
{
	unsigned long long total = o->reads + o->writes + o->discards;

	if (!total)
		return 0.0;
	return (double)(o->writes + o->discards) / (double)total;
}

/*
 * Shadow observation hit rates: the fraction of reads (writes) served
 * from the cache over all reads (writes) - the miss side smr-reads
 * (smr-writes) is the denominator complement. A zero
 * denominator (no observation yet) reports 0.0.
 */
static double dmr_shadow_read_hit(const struct dmr_status_shadow_obs *o)
{
	unsigned long long total = o->reads + o->smr_reads;

	if (!total)
		return 0.0;
	return (double)o->reads / (double)total;
}

static double dmr_shadow_write_hit(const struct dmr_status_shadow_obs *o)
{
	unsigned long long total = o->writes + o->smr_writes;

	if (!total)
		return 0.0;
	return (double)o->writes / (double)total;
}

static void dmr_status_json_str(const char *src)
{
	char buf[8192];

	dmr_dump_json_escape(src, buf, sizeof(buf));
	printf("\"%s\"", buf);
}

/* Map the kernel's enum rtier_qos_class value to a name. The enum
 * values are fixed by shared/dm-rtier-qos.h: USER 0, RECLAIM 1,
 * PROMOTE 2, EMERGENCY 3. */
static const char *qos_class_name(unsigned int c)
{
	switch (c) {
	case 1: return "reclaim";
	case 2: return "promote";
	case 3: return "emergency";
	default: return "user";
	}
}

/*
 * Read + print the full per-chunk heat dump from debugfs.
 * Degrades to a warning (and no output) when debugfs is not
 * mounted or the file is missing (e.g. an older kernel).
 */
static void dmr_status_print_heat(const char *dm_name, bool json)
{
	char path[PATH_MAX];
	FILE *f;
	char line[256];
	int n = 0;

	snprintf(path, sizeof(path),
		 "/sys/kernel/debug/dm-rtier/%s/heat", dm_name);
	f = fopen(path, "r");
	if (!f) {
		fprintf(stderr,
			"--heat: cannot read %s (debugfs not mounted, or the "
			"kernel has no heat dump)\n", path);
		return;
	}

	if (json)
		printf(", \"heat\": [");
	else
		printf("  heat:\n");

	while (fgets(line, sizeof(line), f)) {
		unsigned int chunk, heat;
		char tier[16];

		if (sscanf(line, "chunk %u heat %u tier %15s",
			   &chunk, &heat, tier) != 3)
			continue;
		if (json)
			printf("%s{\"chunk\": %u, \"heat\": %u, \"tier\": \"%s\"}",
			       n ? "," : "", chunk, heat, tier);
		else
			printf("    chunk %u heat %u tier %s\n",
			       chunk, heat, tier);
		n++;
	}
	if (json)
		printf("]");

	fclose(f);
}

static void dmr_status_print_legacy(struct dmr_status_view *v)
{
	const struct dmr_status_state *st = &v->st;
	bool debug_seen;
	char ws_buf[32], rd_buf[32], wr_buf[32];
	char srd_buf[32], swr_buf[32];
	char tcw_buf[32], tbw_buf[32], tcf_buf[32];
	int d;

	if (v->ver_known)
		printf("target %s: %u.%u.%u\n", v->dm_name, v->ver[0],
		       v->ver[1], v->ver[2]);
	else
		printf("target %s: version n/a\n", v->dm_name);
	printf("  device: %s (%u:%u)\n", v->dm_name, v->info.major,
	       v->info.minor);
	printf("  suspended: %s\n", v->info.suspended ? "yes" : "no");
	printf("  open count: %d\n", v->info.open_count);

	if (v->backend_seen)
		printf("  backend devices: %s\n", v->backend_devices);

	printf("  zones: %u total, %u free cache / %u cache\n",
	       st->nr_zones, st->free_cache, st->cache);
	printf("  device0 (%s): %u/%u cache\n",
	       v->dev0_name, st->free_cache, st->cache);
	if (st->has_seq)
		printf("  device1 (%s): %u/%u sequential\n",
		       v->dev1_name, st->unmap_seq, st->seq);
	else
		printf("  device1 (%s): no sequential accounting\n",
		       v->dev1_name);

	if (st->ckpt_seen) {
		printf("  ckpt: %s, gen %llu",
		       st->ckpt_on ? "on" : "off", st->ckpt_gen);
		if (st->ckpt_age_seen)
			printf(", age %llu ms (%llu s)\n", st->ckpt_age_ms,
			       st->ckpt_age_ms / 1000);
		else
			printf(", age N/A\n");
	} else {
		printf("  ckpt: n/a\n");
	}

	if (st->discard_seen)
		printf("  discard: %s, pending %u, staged %u, peak %u\n",
		       st->discard_state, st->disc_pending, st->disc_staged,
		       st->disc_peak);
	else
		printf("  discard: n/a\n");

	debug_seen = st->mblocks_seen || st->weight_sum_seen ||
		st->reclaim_seen[0] || st->reclaim_seen[1] || st->tier.seen ||
		st->promote.seen || st->shadow_obs.seen || st->shadow.seen ||
		st->biopath.seen || st->cwwork.seen || st->pathb.seen ||
		st->migrate.seen;
	if (st->mblocks_seen) {
		printf("  mblocks: %u cached (dirty %u, min %u, max %u)\n",
		       st->mblk_cached, st->mblk_dirty, st->mblk_min,
		       st->mblk_max);
	}
	for (d = 0; d < 2; d++) {
		if (!st->reclaim_seen[d])
			continue;
		printf("  reclaim dev%d: %s", d, st->reclaim_state[d]);
		if (st->reclaim_kc_err_seen[d])
			printf(" (kc_err %d)", st->reclaim_kc_err[d]);
		printf("\n");
	}
	if (st->weight_sum_seen)
		printf("  weight-sum: %llu (%s)\n",
		       st->weight_sum,
		       dmr_fmt_bytes(st->weight_sum * 4096, ws_buf,
				     sizeof(ws_buf)));
	if (st->tier.seen) {
		printf("  tier: hwm %u, free %u%%, gated %s",
		       st->tier.hwm, st->tier.free_pct,
		       st->tier.gated ? "yes" : "no");
		if (st->tier.weights_seen)
			printf(", cache-weight %s, bzone-weight "
			       "%s, cache-free %s",
			       dmr_fmt_bytes(st->tier.cache_weight, tcw_buf,
					     sizeof(tcw_buf)),
			       dmr_fmt_bytes(st->tier.bzone_weight, tbw_buf,
					     sizeof(tbw_buf)),
			       dmr_fmt_bytes(st->tier.cache_free, tcf_buf,
					     sizeof(tcf_buf)));
		printf("\n");
	}
	if (st->promote.seen) {
		printf("  promote: scans %llu, moved %llu, ghost %llu, "
		       "submits %llu, retries %llu, aborts %llu, "
		       "cooldowns %llu, gated %llu, alloc_fail %llu, "
		       "heat-sum %llu, eff-ghost %s, eff-heat %s, "
		       "eff-gate %s, degraded %s",
		       st->promote.scans, st->promote.moved, st->promote.ghost,
		       st->promote.submits, st->promote.retries,
		       st->promote.aborts, st->promote.cooldowns,
		       st->promote.gated, st->promote.alloc_fail,
		       st->promote.heat_sum,
		       st->promote.eff_ghost ? "on" : "off",
		       st->promote.eff_heat ? "on" : "off",
		       st->promote.gate_open ? "open" : "closed",
		       st->promote.degraded ? "yes" : "no");
		if (st->promote.ext_seen)
			printf(", queued %llu, resident %llu, "
			       "gave-up %llu, promote-err %llu, "
			       "ghost-drops %llu, drained %llu, "
			       "gated-scan %llu, suspended %s",
			       st->promote.queued, st->promote.resident,
			       st->promote.gave_up, st->promote.promote_err,
			       st->promote.ghost_drops, st->promote.drained,
			       st->promote.gated_scan,
			       st->promote.suspended ? "yes" : "no");
		if (st->promote.enq_ext_seen)
			printf(", batch-enq-fail %llu, "
			       "ghost-hit-promoting %llu, "
			       "ghost-hit-cooldown %llu",
			       st->promote.batch_enq_fail,
			       st->promote.ghost_hit_promoting,
			       st->promote.ghost_hit_cooldown);
		if (st->promote.heat_ext_seen) {
			unsigned int h;

			printf(", heat-hist");
			for (h = 0; h < DMR_HEAT_HIST_BUCKETS; h++)
				printf(" %u", st->promote.heat_hist[h]);
			printf(", heat-top");
			for (h = 0; h < st->promote.heat_top_nr; h++)
				printf(" %u:%u", st->promote.heat_top[h].chunk,
				       st->promote.heat_top[h].heat);
		}
		printf("\n");
	}
	if (st->shadow_obs.seen)
		printf("  shadow-obs: reads %llu, writes %llu, discards %llu, "
		       "smr-reads %llu, smr-writes %llu, loss rate %.4f, "
		       "read hit %.4f, write hit %.4f\n",
		       st->shadow_obs.reads, st->shadow_obs.writes,
		       st->shadow_obs.discards, st->shadow_obs.smr_reads,
		       st->shadow_obs.smr_writes, v->shadow_loss_rate,
		       v->shadow_read_hit, v->shadow_write_hit);
	if (st->shadow.seen) {
		printf("  shadow: held %llu, evictions %llu, invals %llu, "
		       "reaped %llu, eff %s",
		       st->shadow.held, st->shadow.evictions, st->shadow.invals,
		       st->shadow.reaped, st->shadow.eff ? "on" : "off");
		if (st->shadow.has_poisoned)
			printf(", poisoned %llu", st->shadow.poisoned);
		printf("\n");
	}
	if (st->biopath.seen)
		printf("  bio-path: fast %llu, slow %llu, defer %llu, "
		       "defer-write %llu, inline %llu us\n",
		       st->biopath.fast, st->biopath.slow, st->biopath.defer,
		       st->biopath.defer_write, st->biopath.inline_us);
	if (st->cwwork.seen)
		printf("  cw-work: create %llu, reuse %llu, collide %llu, "
		       "destroy %llu\n",
		       st->cwwork.create, st->cwwork.reuse,
		       st->cwwork.collide, st->cwwork.destroy);
	if (st->pathb.seen)
		printf("  pathb: readers-hi %llu, writers-hi %llu\n",
		       st->pathb.readers_peak, st->pathb.writers_peak);
	if (st->migrate.seen)
		printf("  migrate: promoted %llu, swapped %llu, "
		       "cooldown-skip %llu, no-candidate %llu, "
		       "vetoed %llu, swap-attempt %llu, swap-enq-fail %llu "
		       "(cache %llu, reclaim %llu, queued %llu, full %llu, "
		       "other %llu), ssd-read-sectors %llu (%s), "
		       "ssd-write-sectors %llu (%s), emergency %s\n",
		       st->migrate.promoted, st->migrate.swapped,
		       st->migrate.cooldown_skip, st->migrate.no_candidate,
		       st->migrate.vetoed, st->migrate.swap_attempts,
		       st->migrate.swap_enq_fail,
		       st->migrate.swap_enq_fail_cache,
		       st->migrate.swap_enq_fail_reclaim,
		       st->migrate.swap_enq_fail_queued,
		       st->migrate.swap_enq_fail_full,
		       st->migrate.swap_enq_fail_other,
		       st->migrate.ssd_read_sectors,
		       dmr_fmt_bytes(st->migrate.ssd_read_sectors * 512,
				     srd_buf, sizeof(srd_buf)),
		       st->migrate.ssd_write_sectors,
		       dmr_fmt_bytes(st->migrate.ssd_write_sectors * 512,
				     swr_buf, sizeof(swr_buf)),
		       st->migrate.emergency ? "yes" : "no");
	if (!debug_seen)
		printf("  (mblocks/reclaim/weight-sum/tier/promote/"
		       "shadow unavailable: "
		       "the loaded kernel module has no status debug "
		       "extension)\n");

	if (v->stat_seen)
		printf("  stat: read sectors %llu (%s), write sectors "
		       "%llu (%s), inflight %lu\n",
		       v->rd_sect,
		       dmr_fmt_bytes(v->rd_sect * 512, rd_buf,
				     sizeof(rd_buf)),
		       v->wr_sect,
		       dmr_fmt_bytes(v->wr_sect * 512, wr_buf,
				     sizeof(wr_buf)),
		       v->inflight);

	printf("  module params: ckpt_disable=%s ckpt_interval_ms=%s "
	       "discard_batch_count=%s reclaim_cache_free_hwm=%s "
	       "tier_enable=%s tier_promote_ghost=%s "
	       "tier_promote_heat=%s tier_heat_age_period=%s "
	       "migrate_batch=%s migrate_emergency_free_hwm=%s "
	       "tier_promote_free_hwm=%s tier_promote_heat_min=%s "
	       "tier_debug_copy_slice=%s tier_shadow=%s "
	       "tier_shadow_pressure=%s tier_debug_bdev_dying=%s "
	       "migrate_debug_cooldown_secs=%s lru_throttle_hz=%s "
	       "reclaim_heartbeat=%s migrate_debug_ghost_cooldown_secs=%s "
	       "flush_period=%s copy_throttle=%s swap_heat_margin=%s "
	       "tier_debug_reclaim_invalidate_fail=%s "
	       "tier_debug_zone_readonly=%s\n",
	       v->params[0], v->params[1], v->params[2], v->params[3],
	       v->params[4], v->params[5], v->params[6], v->params[7],
	       v->params[8], v->params[9], v->params[10], v->params[11],
	       v->params[12], v->params[13], v->params[14], v->params[15],
	       v->params[16], v->params[17], v->params[18], v->params[19],
	       v->params[20], v->params[21], v->params[22], v->params[23],
	       v->params[24]);
	printf("    (19 per-target effective values from the status param "
	       "segment; the 6 tier_debug_*/migrate_debug_* hooks are global)\n");

	if (st->geometry.seen) {
		printf("  geometry: %u blocks/zone (%u MiB), source %s, "
		       "capacity device %s\n",
		       st->geometry.zone_nr_blocks, st->geometry.zone_mb,
		       st->geometry.src, st->geometry.secondary);
	} else {
		printf("  (geometry unavailable: the loaded kernel module has "
		       "no geometry segment)\n");
	}

	if (st->qos.seen) {
		printf("  qos: reclaim0 class %s throttle %u jobs %u, "
		       "reclaim1 class %s throttle %u jobs %u, "
		       "promote class %s throttle %u jobs %u\n",
		       qos_class_name(st->qos.reclaim[0].qos_class),
		       st->qos.reclaim[0].throttle,
		       st->qos.reclaim[0].num_io_jobs,
		       qos_class_name(st->qos.reclaim[1].qos_class),
		       st->qos.reclaim[1].throttle,
		       st->qos.reclaim[1].num_io_jobs,
		       qos_class_name(st->qos.promote.qos_class),
		       st->qos.promote.throttle,
		       st->qos.promote.num_io_jobs);
	} else {
		printf("  (qos unavailable: the loaded kernel module has no "
		       "QoS status segment)\n");
	}

	if (v->heat)
		dmr_status_print_heat(v->heat_name, false);
}

static const char *status_on(bool enabled)
{
	return enabled ? "on" : "off";
}

static void status_capacity_row(const char *role, const char *device,
				bool seen, unsigned int free, unsigned int total)
{
	printf("  %-15s %-16s ", role, device);
	if (seen)
		printf("%9u / %-9u", free, total);
	else
		printf("%21s", "unavailable");
	if (seen && total)
		printf(" %7.1f%%\n", 100.0 * free / total);
	else
		printf(" %8s\n", "-");
}

static const char *status_size(unsigned long long n, char *buf, size_t size)
{
	static const char *const units[] = { "B", "KiB", "MiB", "GiB", "TiB",
					    "PiB", "EiB" };
	double value = n;
	unsigned int i = 0;

	while (value >= 1024 && i + 1 < DM_ARRAY_SIZE(units)) {
		value /= 1024;
		i++;
	}
	if (i)
		snprintf(buf, size, "%.3f %s", value, units[i]);
	else
		snprintf(buf, size, "%llu B", n);
	return buf;
}

static void status_print_promotion(const struct dmr_status_promote *p)
{
	if (!p->seen) {
		printf("  Promotion        unavailable\n");
		return;
	}
	printf("  Promotion        gate %s, ghost %s, heat %s, degraded %s\n",
	       p->gate_open ? "open" : "closed", status_on(p->eff_ghost),
	       status_on(p->eff_heat), p->degraded ? "yes" : "no");
	printf("    Work           moved %llu, scans %llu, ghost entries %llu\n",
	       p->moved, p->scans, p->ghost);
	printf("    Attempts       submits %llu, retries %llu, aborts %llu\n",
	       p->submits, p->retries, p->aborts);
	printf("    Limits         cooldowns %llu, gated %llu, allocation failures %llu\n",
	       p->cooldowns, p->gated, p->alloc_fail);
	if (p->ext_seen) {
		printf("    Queue          queued %llu, resident %llu, suspended %s\n",
		       p->queued, p->resident, p->suspended ? "yes" : "no");
		printf("    Outcomes       gave up %llu, errors %llu, drained %llu\n",
		       p->gave_up, p->promote_err, p->drained);
		printf("    Skips          ghost drops %llu, gated scans %llu\n",
		       p->ghost_drops, p->gated_scan);
	}
	if (p->enq_ext_seen) {
		printf("    Enqueue        batch failures %llu\n", p->batch_enq_fail);
		printf("    Ghost hits     promoting %llu, cooldown %llu\n",
		       p->ghost_hit_promoting, p->ghost_hit_cooldown);
	}
}

static void status_print_migration(const struct dmr_status_migrate *m)
{
	if (!m->seen) {
		printf("  Migration        unavailable\n");
		return;
	}
	printf("  Migration        promoted %llu, swapped %llu, emergency %s\n",
	       m->promoted, m->swapped, status_on(m->emergency));
	printf("    Candidates     cooldown skips %llu, no candidate %llu\n",
	       m->cooldown_skip, m->no_candidate);
	printf("    Swap           attempts %llu, vetoed %llu, enqueue failures %llu\n",
	       m->swap_attempts, m->vetoed, m->swap_enq_fail);
	printf("    Swap failures  cache %llu, reclaim %llu, already queued %llu\n",
	       m->swap_enq_fail_cache, m->swap_enq_fail_reclaim,
	       m->swap_enq_fail_queued);
	printf("                   full %llu, other %llu\n",
	       m->swap_enq_fail_full, m->swap_enq_fail_other);
}

static const char *status_percent(bool available, double ratio, char *buf,
				  size_t size)
{
	if (!available)
		return "-";
	snprintf(buf, size, "%.2f%%", 100 * ratio);
	return buf;
}

static void status_print_io(const struct dmr_status_view *v)
{
	const struct dmr_status_shadow_obs *o = &v->st.shadow_obs;
	const struct dmr_status_migrate *m = &v->st.migrate;
	char read[32], write[32], loss[32];

	printf("\nI/O COUNTERS (cumulative)\n");
	if (o->seen) {
		printf("  SSD hit rate     read %s, write %s (by request)\n",
		       status_percent(o->misses_seen && (o->reads || o->smr_reads),
				      v->shadow_read_hit, read, sizeof(read)),
		       status_percent(o->misses_seen && (o->writes || o->smr_writes),
				      v->shadow_write_hit, write, sizeof(write)));
		printf("  SSD requests     read %llu, write %llu, discard %llu\n",
		       o->reads, o->writes, o->discards);
		if (o->misses_seen)
			printf("  Capacity reqs.   read %llu, write %llu\n",
			       o->smr_reads, o->smr_writes);
		else
			printf("  Capacity reqs.   unavailable\n");
		printf("  Shadow loss rate %s (SSD writes + discards / SSD requests)\n",
		       status_percent(o->reads || o->writes || o->discards,
				      v->shadow_loss_rate, loss, sizeof(loss)));
	} else {
		printf("  SSD observation  unavailable\n");
	}
	if (v->stat_seen) {
		printf("  Target I/O       read %s (%llu sectors)\n",
		       status_size(v->rd_sect * 512, read, sizeof(read)), v->rd_sect);
		printf("                   wrote %s (%llu sectors), in flight %lu (current)\n",
		       status_size(v->wr_sect * 512, write, sizeof(write)), v->wr_sect,
		       v->inflight);
	} else {
		printf("  Target I/O       unavailable\n");
	}
	if (m->seen) {
		printf("  Migration SSD    read %s (%llu sectors)\n",
		       status_size(m->ssd_read_sectors * 512, read, sizeof(read)),
		       m->ssd_read_sectors);
		printf("                   wrote %s (%llu sectors)\n",
		       status_size(m->ssd_write_sectors * 512, write, sizeof(write)),
		       m->ssd_write_sectors);
	}
}

static void status_print_diagnostics(const struct dmr_status_state *st)
{
	const struct dmr_status_promote *p = &st->promote;
	unsigned int i;

	printf("\nDIAGNOSTICS\n");
	if (st->biopath.seen) {
		printf("  Bio path         fast %llu, slow %llu, deferred %llu\n",
		       st->biopath.fast, st->biopath.slow, st->biopath.defer);
		printf("                   deferred writes %llu, inline time %llu us\n",
		       st->biopath.defer_write, st->biopath.inline_us);
	}
	if (st->cwwork.seen) {
		printf("  Chunk work       created %llu, reused %llu\n",
		       st->cwwork.create, st->cwwork.reuse);
		printf("                   collisions %llu, destroyed %llu\n",
		       st->cwwork.collide, st->cwwork.destroy);
	}
	if (st->pathb.seen)
		printf("  Path B peaks     readers %llu, writers %llu\n",
		       st->pathb.readers_peak, st->pathb.writers_peak);
	if (st->qos.seen) {
		for (i = 0; i < DM_ARRAY_SIZE(st->qos.reclaim); i++)
			printf("  QoS reclaim %u    class %s, throttle %u%%, jobs %u\n", i,
			       qos_class_name(st->qos.reclaim[i].qos_class),
			       st->qos.reclaim[i].throttle, st->qos.reclaim[i].num_io_jobs);
		printf("  QoS promotion    class %s, throttle %u%%, jobs %u\n",
		       qos_class_name(st->qos.promote.qos_class),
		       st->qos.promote.throttle, st->qos.promote.num_io_jobs);
	} else {
		printf("  QoS              unavailable\n");
	}
	if (p->seen)
		printf("  Heat sum         %llu\n", p->heat_sum);
	if (p->heat_ext_seen) {
		printf("  Heat histogram (64 power-law buckets, 8 rows x 8 columns)\n");
		for (i = 0; i < DM_ARRAY_SIZE(p->heat_hist); i++) {
			if (i % 8 == 0) {
				unsigned int lo, hi;

				dmr_heat_hist_row_range(i / 8, &lo, &hi);
				printf("    %u-%u:", lo, hi);
			}
			printf(" %u", p->heat_hist[i]);
			if (i % 8 == 7)
				printf("\n");
		}
		printf("  Heat top (chunk:heat)%s", p->heat_top_nr ? "\n" : " none\n");
		for (i = 0; i < p->heat_top_nr; i++) {
			if (i % 4 == 0)
				printf("   ");
			printf(" %u:%u", p->heat_top[i].chunk, p->heat_top[i].heat);
			if (i % 4 == 3 || i + 1 == p->heat_top_nr)
				printf("\n");
		}
	}
}

static void status_print_parameters(const struct dmr_status_view *v)
{
	static const struct {
		const char *name;
		unsigned int group;
	} groups[] = {
		{ "Reclaim and promotion", 0 }, { "Shadow and I/O", 1 },
		{ "Checkpoint and discard", 2 }, { "Debug hooks (module-wide)", 3 },
	};
	static const unsigned char param_group[] = {
		2, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3,
		1, 1, 3, 3, 1, 0, 3, 2, 1, 0, 3, 3,
	};
	unsigned int g, i;

	_Static_assert(DM_ARRAY_SIZE(param_group) == DM_ARRAY_SIZE(dmr_status_param_names),
		       "a group is required for every status parameter");
	printf("\nPARAMETERS (%s)\n", v->st.params.seen ? "effective for this target" :
	       "module defaults; effective values unavailable");
	for (g = 0; g < DM_ARRAY_SIZE(groups); g++) {
		printf("  %s\n", groups[g].name);
		for (i = 0; i < DM_ARRAY_SIZE(param_group); i++)
			if (param_group[i] == groups[g].group)
				printf("    %-36s %s\n", dmr_status_param_names[i], v->params[i]);
	}
}

static void dmr_status_print_human(const struct dmr_status_view *v)
{
	const struct dmr_status_state *st = &v->st;
	const char *capacity = "Capacity tier";
	char a[32], b[32], c[32];
	unsigned int i;

	if (st->geometry.seen && strcmp(st->geometry.secondary, "regular") == 0)
		capacity = "HDD capacity";
	else if (st->geometry.seen && strcmp(st->geometry.secondary, "zoned") == 0)
		capacity = "SMR capacity";
	if (v->display_name[0] && strcmp(v->display_name, v->dm_name) != 0)
		printf("%s [%s]", v->display_name, v->dm_name);
	else
		printf("%s", v->dm_name);
	printf(" (%u:%u)  |  %s  |  open: %d\n", v->info.major, v->info.minor,
	       v->info.suspended ? "Suspended" : "Active", v->info.open_count);
	if (v->ver_known)
		printf("  Target version: %u.%u.%u\n", v->ver[0], v->ver[1], v->ver[2]);
	else
		printf("  Target version: unavailable\n");
	if (st->migrate.seen && st->migrate.emergency)
		printf("  Attention: emergency reclaim active\n");
	if (st->promote.seen && st->promote.degraded)
		printf("  Attention: promotion degraded\n");

	printf("\nCAPACITY\n");
	printf("  %-15s %-16s %21s %8s\n", "TIER", "DEVICE", "FREE / TOTAL ZONES", "FREE %");
	status_capacity_row("SSD cache", v->dev0_name, true, st->free_cache, st->cache);
	status_capacity_row(capacity, v->dev1_name, st->has_seq, st->unmap_seq, st->seq);
	printf("  Total zones      %u\n", st->nr_zones);
	if (st->geometry.seen)
		printf("  Geometry         %u MiB/zone (%u blocks), source %s, %s backend\n",
		       st->geometry.zone_mb, st->geometry.zone_nr_blocks,
		       st->geometry.src, st->geometry.secondary);
	else
		printf("  Geometry         unavailable\n");
	if (v->backend_seen)
		printf("  Backend devices  %s\n", v->backend_devices);

	printf("\nTIERING\n");
	if (st->tier.seen) {
		printf("  Reclaim gate     %s (policy free %u%%, threshold %u%%)\n",
		       st->tier.gated ? "gated" : "open", st->tier.free_pct, st->tier.hwm);
		if (st->tier.weights_seen)
			printf("  Cache data       %s, buffer data %s, free %s\n",
			       status_size(st->tier.cache_weight, a, sizeof(a)),
			       status_size(st->tier.bzone_weight, b, sizeof(b)),
			       status_size(st->tier.cache_free, c, sizeof(c)));
	} else {
		printf("  Reclaim gate     unavailable\n");
	}
	for (i = 0; i < DM_ARRAY_SIZE(st->reclaim_seen); i++) {
		if (!st->reclaim_seen[i])
			continue;
		printf("  Reclaim dev%u     %s", i, st->reclaim_state[i]);
		if (st->reclaim_kc_err_seen[i])
			printf(" (kc_err %d)", st->reclaim_kc_err[i]);
		printf("\n");
	}
	status_print_promotion(&st->promote);
	status_print_migration(&st->migrate);
	if (st->shadow.seen) {
		printf("  Shadow           %s, held %llu, evictions %llu\n",
		       status_on(st->shadow.eff), st->shadow.held, st->shadow.evictions);
		printf("                   invalidated %llu, reaped %llu",
		       st->shadow.invals, st->shadow.reaped);
		if (st->shadow.has_poisoned)
			printf(", poisoned %llu", st->shadow.poisoned);
		printf("\n");
	}

	printf("\nPERSISTENCE\n");
	if (st->ckpt_seen) {
		printf("  Checkpoint       %s, generation %llu", status_on(st->ckpt_on),
		       st->ckpt_gen);
		if (st->ckpt_age_seen)
			printf(", age %llu.%03llu s\n", st->ckpt_age_ms / 1000,
			       st->ckpt_age_ms % 1000);
		else
			printf(", age unavailable\n");
	} else {
		printf("  Checkpoint       unavailable\n");
	}
	if (st->discard_seen)
		printf("  SSD discard      %s, pending %u, staged %u, peak %u\n",
		       st->discard_state, st->disc_pending, st->disc_staged, st->disc_peak);
	else
		printf("  SSD discard      unavailable\n");
	if (st->mblocks_seen)
		printf("  Metadata cache   cached %u, dirty %u, min %u, max %u\n",
		       st->mblk_cached, st->mblk_dirty, st->mblk_min, st->mblk_max);
	if (st->weight_sum_seen)
		printf("  Valid data       %llu blocks (%s)\n", st->weight_sum,
		       status_size(st->weight_sum * DMR_BLOCK_SIZE, a, sizeof(a)));

	status_print_io(v);
	status_print_diagnostics(st);
	if (v->show_params)
		status_print_parameters(v);
	if (v->heat)
		dmr_status_print_heat(v->heat_name, false);
}

static void dmr_status_print_json(struct dmr_status_view *v)
{
	const struct dmr_status_state *st = &v->st;
	bool first;
	int d, i;

	printf("{\n");

	printf("  \"target\": ");
	dmr_status_json_str(v->dm_name);
	printf(",\n");
	if (v->ver_known)
		printf("  \"target_version\": \"%u.%u.%u\",\n",
		       v->ver[0], v->ver[1], v->ver[2]);
	else
		printf("  \"target_version\": null,\n");
	printf("  \"device\": {\"name\": ");
	dmr_status_json_str(v->dm_name);
	printf(", \"major\": %u, \"minor\": %u},\n",
	       v->info.major, v->info.minor);
	printf("  \"suspended\": %s,\n",
	       v->info.suspended ? "true" : "false");
	printf("  \"open_count\": %d,\n", v->info.open_count);

	if (v->backend_seen) {
		printf("  \"backend_devices\": ");
		dmr_status_json_str(v->backend_devices);
		printf(",\n");
	}

	printf("  \"zones\": {\"total\": %u, \"free_cache\": %u, "
	       "\"cache\": %u},\n",
	       st->nr_zones, st->free_cache, st->cache);
	printf("  \"devices\": [\n");
	printf("    {\"name\": ");
	dmr_status_json_str(v->dev0_name);
	printf(", \"cache_only\": true, \"cache_unmapped\": %u, "
	       "\"cache\": %u},\n",
	       st->free_cache, st->cache);
	if (st->has_seq) {
		printf("    {\"name\": ");
		dmr_status_json_str(v->dev1_name);
		printf(", \"seq_unmapped\": %u, \"seq\": %u}\n",
		       st->unmap_seq, st->seq);
	} else {
		printf("    {\"name\": ");
		dmr_status_json_str(v->dev1_name);
		printf(", \"no_accounting\": true}\n");
	}
	printf("  ],\n");

	if (st->ckpt_seen) {
		printf("  \"ckpt\": {\"enabled\": %s, \"gen\": %llu",
		       st->ckpt_on ? "true" : "false", st->ckpt_gen);
		if (st->ckpt_age_seen)
			printf(", \"age_ms\": %llu, \"age_s\": %llu}",
			       st->ckpt_age_ms, st->ckpt_age_ms / 1000);
		else
			printf(", \"age_ms\": null, \"age_s\": null}");
		printf(",\n");
	} else {
		printf("  \"ckpt\": null,\n");
	}

	if (st->discard_seen)
		printf("  \"discard\": {\"state\": \"%s\", \"pending\": %u, "
		       "\"staged\": %u, \"peak\": %u},\n",
		       st->discard_state, st->disc_pending, st->disc_staged,
		       st->disc_peak);
	else
		printf("  \"discard\": null,\n");

	if (st->mblocks_seen)
		printf("  \"mblocks\": {\"cached\": %u, \"dirty\": %u, "
		       "\"min\": %u, \"max\": %u},\n",
		       st->mblk_cached, st->mblk_dirty, st->mblk_min,
		       st->mblk_max);

	printf("  \"reclaim\": [");
	first = true;
	for (d = 0; d < 2; d++) {
		if (!st->reclaim_seen[d])
			continue;
		if (!first)
			printf(", ");
		printf("{\"dev\": %d, \"state\": \"%s\"", d,
		       st->reclaim_state[d]);
		if (st->reclaim_kc_err_seen[d])
			printf(", \"kc_err\": %d", st->reclaim_kc_err[d]);
		printf("}");
		first = false;
	}
	printf("],\n");

	if (st->weight_sum_seen)
		printf("  \"weight_sum\": %llu, "
		       "\"weight_bytes\": %llu,\n",
		       st->weight_sum, st->weight_sum * 4096);

	if (st->tier.seen) {
		printf("  \"tier\": {\"hwm\": %u, \"free_pct\": %u, "
		       "\"gated\": %s",
		       st->tier.hwm, st->tier.free_pct,
		       st->tier.gated ? "true" : "false");
		if (st->tier.weights_seen)
			printf(", \"cache_weight\": %llu, "
			       "\"bzone_weight\": %llu, "
			       "\"cache_free\": %llu",
			       st->tier.cache_weight, st->tier.bzone_weight,
			       st->tier.cache_free);
		printf("},\n");
	}

	if (st->promote.seen) {
		printf("  \"promote\": {\"scans\": %llu, \"moved\": %llu, "
		       "\"ghost\": %llu, \"submits\": %llu, "
		       "\"retries\": %llu, \"aborts\": %llu, "
		       "\"cooldowns\": %llu, \"gated\": %llu, "
		       "\"alloc_fail\": %llu, \"heat_sum\": %llu, "
		       "\"eff_ghost\": %s, \"eff_heat\": %s, "
		       "\"gate_open\": %s, \"degraded\": %s",
		       st->promote.scans, st->promote.moved,
		       st->promote.ghost, st->promote.submits,
		       st->promote.retries, st->promote.aborts,
		       st->promote.cooldowns, st->promote.gated,
		       st->promote.alloc_fail, st->promote.heat_sum,
		       st->promote.eff_ghost ? "true" : "false",
		       st->promote.eff_heat ? "true" : "false",
		       st->promote.gate_open ? "true" : "false",
		       st->promote.degraded ? "true" : "false");
		if (st->promote.ext_seen)
			printf(", \"queued\": %llu, \"resident\": %llu, "
			       "\"gave_up\": %llu, \"promote_err\": %llu, "
			       "\"ghost_drops\": %llu, \"drained\": %llu, "
			       "\"gated_scan\": %llu, \"suspended\": %s",
			       st->promote.queued, st->promote.resident,
			       st->promote.gave_up, st->promote.promote_err,
			       st->promote.ghost_drops, st->promote.drained,
			       st->promote.gated_scan,
			       st->promote.suspended ? "true" : "false");
		if (st->promote.enq_ext_seen)
			printf(", \"batch_enq_fail\": %llu, "
			       "\"ghost_hit_promoting\": %llu, "
			       "\"ghost_hit_cooldown\": %llu",
			       st->promote.batch_enq_fail,
			       st->promote.ghost_hit_promoting,
			       st->promote.ghost_hit_cooldown);
		if (st->promote.heat_ext_seen) {
			unsigned int h;

			printf(", \"heat_hist\": [");
			for (h = 0; h < DMR_HEAT_HIST_BUCKETS; h++)
				printf("%s%u", h ? "," : "", st->promote.heat_hist[h]);
			printf("], \"heat_top\": [");
			for (h = 0; h < st->promote.heat_top_nr; h++)
				printf("%s{\"chunk\": %u, \"heat\": %u}",
				       h ? "," : "",
				       st->promote.heat_top[h].chunk,
				       st->promote.heat_top[h].heat);
			printf("]");
		}
		printf("},\n");
	}

	if (st->shadow_obs.seen)
		printf("  \"shadow_obs\": {\"reads\": %llu, \"writes\": %llu, "
		       "\"discards\": %llu, \"smr_reads\": %llu, "
		       "\"smr_writes\": %llu, \"loss_rate\": %.6f, "
		       "\"read_hit_rate\": %.6f, \"write_hit_rate\": %.6f},\n",
		       st->shadow_obs.reads, st->shadow_obs.writes,
		       st->shadow_obs.discards, st->shadow_obs.smr_reads,
		       st->shadow_obs.smr_writes, v->shadow_loss_rate,
		       v->shadow_read_hit, v->shadow_write_hit);

	if (st->shadow.seen) {
		printf("  \"shadow\": {\"held\": %llu, \"evictions\": %llu, "
		       "\"invals\": %llu, \"reaped\": %llu, \"eff\": %s",
		       st->shadow.held, st->shadow.evictions,
		       st->shadow.invals, st->shadow.reaped,
		       st->shadow.eff ? "true" : "false");
		if (st->shadow.has_poisoned)
			printf(", \"poisoned\": %llu", st->shadow.poisoned);
		printf("},\n");
	}

	if (st->biopath.seen)
		printf("  \"bio_path\": {\"fast\": %llu, \"slow\": %llu, "
		       "\"defer\": %llu, \"defer_write\": %llu, "
		       "\"inline_us\": %llu},\n",
		       st->biopath.fast, st->biopath.slow, st->biopath.defer,
		       st->biopath.defer_write, st->biopath.inline_us);

	if (st->cwwork.seen)
		printf("  \"cw_work\": {\"create\": %llu, \"reuse\": %llu, "
		       "\"collide\": %llu, \"destroy\": %llu},\n",
		       st->cwwork.create, st->cwwork.reuse,
		       st->cwwork.collide, st->cwwork.destroy);

	if (st->pathb.seen)
		printf("  \"pathb\": {\"readers_hi\": %llu, "
		       "\"writers_hi\": %llu},\n",
		       st->pathb.readers_peak, st->pathb.writers_peak);

	if (st->migrate.seen)
		printf("  \"migrate\": {\"promoted\": %llu, \"swapped\": %llu, "
		       "\"cooldown_skip\": %llu, \"no_candidate\": %llu, "
		       "\"vetoed\": %llu, \"swap_attempts\": %llu, "
		       "\"swap_enq_fail\": %llu, \"swap_enq_fail_cache\": %llu, "
		       "\"swap_enq_fail_reclaim\": %llu, "
		       "\"swap_enq_fail_queued\": %llu, "
		       "\"swap_enq_fail_full\": %llu, "
		       "\"swap_enq_fail_other\": %llu, "
		       "\"ssd_read_sectors\": %llu, "
		       "\"ssd_read_bytes\": %llu, \"ssd_write_sectors\": %llu, "
		       "\"ssd_write_bytes\": %llu, \"emergency\": %s},\n",
		       st->migrate.promoted, st->migrate.swapped,
		       st->migrate.cooldown_skip, st->migrate.no_candidate,
		       st->migrate.vetoed, st->migrate.swap_attempts,
		       st->migrate.swap_enq_fail,
		       st->migrate.swap_enq_fail_cache,
		       st->migrate.swap_enq_fail_reclaim,
		       st->migrate.swap_enq_fail_queued,
		       st->migrate.swap_enq_fail_full,
		       st->migrate.swap_enq_fail_other,
		       st->migrate.ssd_read_sectors,
		       st->migrate.ssd_read_sectors * 512,
		       st->migrate.ssd_write_sectors,
		       st->migrate.ssd_write_sectors * 512,
		       st->migrate.emergency ? "true" : "false");

	if (v->stat_seen)
		printf("  \"stat\": {\"read_sectors\": %llu, "
		       "\"read_bytes\": %llu, \"write_sectors\": %llu, "
		       "\"write_bytes\": %llu, \"inflight\": %lu},\n",
		       v->rd_sect, v->rd_sect * 512,
		       v->wr_sect, v->wr_sect * 512, v->inflight);

	printf("  \"module_params\": {");
	first = true;
	for (i = 0; i < 25; i++) {
		if (!first)
			printf(", ");
		printf("\"%s\": \"%s\"", dmr_status_param_names[i],
		       v->params[i]);
		first = false;
	}
	printf("}");

	if (st->qos.seen) {
		printf(",\n  \"qos\": {"
		       "\"reclaim0\": {\"class\": \"%s\", \"throttle\": %u, "
		       "\"jobs\": %u}, "
		       "\"reclaim1\": {\"class\": \"%s\", \"throttle\": %u, "
		       "\"jobs\": %u}, "
		       "\"promote\": {\"class\": \"%s\", \"throttle\": %u, "
		       "\"jobs\": %u}}",
		       qos_class_name(st->qos.reclaim[0].qos_class),
		       st->qos.reclaim[0].throttle,
		       st->qos.reclaim[0].num_io_jobs,
		       qos_class_name(st->qos.reclaim[1].qos_class),
		       st->qos.reclaim[1].throttle,
		       st->qos.reclaim[1].num_io_jobs,
		       qos_class_name(st->qos.promote.qos_class),
		       st->qos.promote.throttle,
		       st->qos.promote.num_io_jobs);
	}

	if (st->geometry.seen)
		printf(",\n  \"geometry\": {\"zone_nr_blocks\": %u, "
		       "\"zone_mb\": %u, \"src\": \"%s\", "
		       "\"secondary\": \"%s\"}",
		       st->geometry.zone_nr_blocks, st->geometry.zone_mb,
		       st->geometry.src, st->geometry.secondary);

	if (v->heat)
		dmr_status_print_heat(v->heat_name, true);

	printf("\n}\n");
}

int dmr_status(struct dmr_dev *dev, char *dm_name)
{
	struct dmr_status_view v;
	struct dm_task *dmt;
	char dm_dev[PATH_MAX];
	char params_buf[4096];
	uint64_t start, length;
	char *target_type = NULL, *params = NULL;
	int ret = 1, d;

	memset(&v, 0, sizeof(v));
	v.heat = !!(dev->flags & DMR_STATUS_HEAT);
	/* The parameter table is long (25 entries); keep it out of the
	 * default report and show it on --verbose, like the other optional
	 * detail views (-w / -H). JSON is unchanged: module_params stays a
	 * stable machine-readable field. */
	v.show_params = !!(dev->flags & DMR_VERBOSE);

	dm_log_with_errno_init(NULL);

	if (dev->flags & DMR_VVERBOSE)
		dm_log_init_verbose(1);

	/* The device names are normally set by dmr_open_bdev(); --status
	 * does not open the backing devices (except with -w), so set
	 * them from the paths for display. */
	for (d = 0; d < dev->nr_bdev; d++)
		dev->bdev[d].name = basename(dev->bdev[d].path);

	snprintf(v.dm_name, sizeof(v.dm_name), "%s", dm_name);
	snprintf(v.dev0_name, sizeof(v.dev0_name), "%s", dev->bdev[0].name);
	if (dev->nr_bdev > 1)
		snprintf(v.dev1_name, sizeof(v.dev1_name), "%s",
			 dev->bdev[1].name);

	sprintf(dm_dev, "/dev/%s", dm_name);

	/* The holder may be any DM device: verify the target type. */
	if (dmr_check_dm_target(dev, dm_dev) < 0) {
		fprintf(stderr,
			"%s: dm device %s is not a rtier target device\n",
			dev->bdev[0].name, dm_name);
		return 1;
	}

	snprintf(v.display_name, sizeof(v.display_name), "%s", dev->label);

	/* Module identity self-check: a dkms install replaces the .ko on
	 * disk but not an already loaded module image, so after a rebuild
	 * the kernel can silently keep running the old code. Warn (stderr,
	 * both human and JSON) when the loaded image's srcversion differs
	 * from the installed module's. */
	status_warn_stale_module();
	/* dmr_check_dm_target() overwrites dev->label with the DM device name.
	 * The kernel keys the debugfs heat file by the metadata label (not the
	 * DM name), so a manually-created DM device whose name differs from the
	 * label would otherwise fail to find it (LOW-3). Read the label from the
	 * backing device's local block-0 superblock (primary on the SSD and
	 * tertiary on the SMR carry the same label); fall back to the DM name
	 * when the read fails (degraded/unreadable backing device). */
	if (v.heat &&
	    dmr_read_sb_label(dev->bdev[0].path, v.heat_name,
			      sizeof(v.heat_name)) == 0)
		;
	else
		snprintf(v.heat_name, sizeof(v.heat_name), "%s", dev->label);

	/* STATUSTYPE_INFO string */
	if (!(dmt = dm_task_create(DM_DEVICE_STATUS))) {
		fprintf(stderr, "dm_task_create failed\n");
		return 1;
	}
	if (!dm_task_set_name(dmt, dm_dev)) {
		dm_task_destroy(dmt);
		fprintf(stderr, "dm_task_set_name failed\n");
		return 1;
	}
	dm_task_no_open_count(dmt);
	if (!dm_task_run(dmt)) {
		dm_task_destroy(dmt);
		fprintf(stderr, "dm_task_run failed\n");
		return 1;
	}
	if (!dm_task_get_info(dmt, &v.info)) {
		dm_task_destroy(dmt);
		fprintf(stderr, "dm_task_get_info failed\n");
		return 1;
	}
	dm_get_next_target(dmt, NULL, &start, &length, &target_type, &params);
	if (!params) {
		dm_task_destroy(dmt);
		fprintf(stderr, "no status string\n");
		return 1;
	}
	snprintf(params_buf, sizeof(params_buf), "%s", params);
	dm_task_destroy(dmt);

	if (dmr_status_parse(params_buf, &v.st) != 0) {
		fprintf(stderr,
			"Failed to parse the status string of %s "
			"(module/tool mismatch?)\n", dm_name);
		return 1;
	}

	/* Target version. */
	if (status_target_version(v.ver) != 0)
		v.ver_known = false;
	else
		v.ver_known = true;

	/* Backend device numbers from the table. */
	{
		struct dm_task *tdmt;

		if ((tdmt = dm_task_create(DM_DEVICE_TABLE))) {
			char *tparams = NULL, *ttype = NULL;

			if (dm_task_set_name(tdmt, dm_dev) &&
			    dm_task_run(tdmt)) {
				dm_get_next_target(tdmt, NULL, &start,
						   &length, &ttype, &tparams);
				if (tparams) {
					snprintf(v.backend_devices,
						 sizeof(v.backend_devices),
						 "%s", tparams);
					v.backend_seen = true;
					/* The table is the authoritative source
					 * of the two backing device names: a
					 * single-device --status only has the
					 * user-given bdev[0] name and leaves
					 * dev1_name empty. Resolve the leading
					 * major:minor tokens (the key=value ctr
					 * parameters follow them) to names via
					 * /sys/dev/block/<major:minor> (a
					 * symlink whose tail is the device
					 * name). Parse a copy: the raw
					 * major:minor string is printed
					 * verbatim later. */
					{
						char tmp[4096];
						char *save = NULL, *tok;
						char devpath[64];
						char link[PATH_MAX];
						ssize_t len;
						int slot = 0;

						snprintf(tmp, sizeof(tmp), "%s",
							 v.backend_devices);
						for (tok = strtok_r(tmp, " ", &save);
						     tok && slot < 2;
						     tok = strtok_r(NULL, " ",
								    &save)) {
							if (strchr(tok, '='))
								break;
							snprintf(devpath,
								 sizeof(devpath),
								 "/sys/dev/block/%s",
								 tok);
							len = readlink(devpath, link,
								       sizeof(link) - 1);
							if (len <= 0)
								continue;
							link[len] = '\0';
							if (slot == 0)
								snprintf(v.dev0_name,
									 sizeof(v.dev0_name),
									 "%s",
									 basename(link));
							else
								snprintf(v.dev1_name,
									 sizeof(v.dev1_name),
									 "%s",
									 basename(link));
							slot++;
						}
					}
				}
			}
			dm_task_destroy(tdmt);
		}
	}

	/* DM device stat counters. */
	{
		char path[PATH_MAX];
		char statbuf[256];

		snprintf(path, sizeof(path), "/sys/block/%s/stat", dm_name);
		status_sysfs_read(path, statbuf, sizeof(statbuf));
		if (sscanf(statbuf, "%*u %*u %llu %*u %*u %*u %llu %*u %lu",
			   &v.rd_sect, &v.wr_sect, &v.inflight) == 3)
			v.stat_seen = true;
	}

	/* Module parameters: the 19 per-target behaviour/tuning values
	 * come from the status "param" segment (the effective values the
	 * target actually uses); the 6 debug hooks stay global and keep
	 * reading sysfs. On a kernel without the "param" segment every
	 * value falls back to sysfs (the legacy behaviour). */
#define FILL_PER(idx, field)						\
	do {								\
		if (v.st.params.seen)					\
			snprintf(v.params[idx], sizeof(v.params[idx]),	\
				 "%u", v.st.params.field);		\
		else							\
			status_sysfs_read(dmr_status_param_paths[idx],	\
					  v.params[idx],			\
					  sizeof(v.params[idx]));	\
	} while (0)

	/* ckpt_disable is a bool: keep the sysfs "N"/"Y" convention. */
	if (v.st.params.seen)
		snprintf(v.params[0], sizeof(v.params[0]), "%c",
			 v.st.params.ckpt_disable ? 'Y' : 'N');
	else
		status_sysfs_read(dmr_status_param_paths[0], v.params[0],
				  sizeof(v.params[0]));
	FILL_PER(1, ckpt_interval_ms);
	FILL_PER(2, discard_batch_count);
	FILL_PER(3, reclaim_cache_free_hwm);
	FILL_PER(4, tier_enable);
	FILL_PER(5, tier_promote_ghost);
	FILL_PER(6, tier_promote_heat);
	FILL_PER(7, tier_heat_age_period);
	FILL_PER(8, migrate_batch);
	FILL_PER(9, migrate_emergency_free_hwm);
	FILL_PER(10, tier_promote_free_hwm);
	FILL_PER(11, tier_promote_heat_min);
	FILL_PER(13, tier_shadow);
	FILL_PER(14, tier_shadow_pressure);
	FILL_PER(17, lru_throttle_hz);
	FILL_PER(18, reclaim_heartbeat);
	FILL_PER(20, flush_period);
	FILL_PER(21, copy_throttle);
	FILL_PER(22, swap_heat_margin);
#undef FILL_PER

	/* 6 debug hooks: global, always from sysfs (the last two were
	 * missing from the printed list until the audit). */
	status_sysfs_read(dmr_status_param_paths[12], v.params[12],
			  sizeof(v.params[12]));
	status_sysfs_read(dmr_status_param_paths[15], v.params[15],
			  sizeof(v.params[15]));
	status_sysfs_read(dmr_status_param_paths[16], v.params[16],
			  sizeof(v.params[16]));
	status_sysfs_read(dmr_status_param_paths[19], v.params[19],
			  sizeof(v.params[19]));
	status_sysfs_read(dmr_status_param_paths[23], v.params[23],
			  sizeof(v.params[23]));
	status_sysfs_read(dmr_status_param_paths[24], v.params[24],
			  sizeof(v.params[24]));

	v.shadow_loss_rate = dmr_shadow_loss_rate(&v.st.shadow_obs);
	v.shadow_read_hit = dmr_shadow_read_hit(&v.st.shadow_obs);
	v.shadow_write_hit = dmr_shadow_write_hit(&v.st.shadow_obs);

	if (dev->flags & DMR_JSON) {
		if (dev->flags & DMR_STATUS_WP)
			fprintf(stderr, "-w ignored in --json mode\n");
		dmr_status_print_json(&v);
		ret = 0;
		return ret;
	}

	if (dev->flags & DMR_STATUS_LEGACY)
		dmr_status_print_legacy(&v);
	else
		dmr_status_print_human(&v);

	ret = 0;

	if (dev->flags & DMR_STATUS_WP)
		if (status_print_wp_view(dev) < 0)
			ret = 1;

	return ret;
}
