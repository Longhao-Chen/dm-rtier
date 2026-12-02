// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2016, Western Digital.  All rights reserved.
 * Copyright (c) 2020 Western Digital Corporation or its affiliates.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Damien Le Moal (damien.lemoal@wdc.com)
 */
#include "dmr.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>

static const char modname[] = "dm-rtier";

/*
 * Print usage.
 */
static void dmradm_usage(void)
{
	printf("Usage: dmradm <operation> <device(s)> [options]\n");
	printf("Operations (bare-word form is the default; the \"--\" prefix\n"
	       "spelling, e.g. --start, is accepted as a compatibility alias):\n"
	       "  version | -v : Print version number and exit\n"
	       "  help | -h	 : General help message\n"
	       "  format	 : Format a block device metadata\n"
	       "  check	 : Check a block device metadata\n"
	       "  repair	 : Repair a block device metadata\n"
	       "  relabel	 : Change the device label\n"
	       "  start	 : Start the device-mapper target\n"
	       "  stop	 : Stop the device-mapper target\n"
	       "  dump	 : Dump the device metadata, read-only and\n"
	       "                   lenient (damaged metadata is annotated,\n"
	       "                   not fatal)\n"
	       "  status	 : Print the live status of a running\n"
	       "                   device-mapper target\n"
	       "  dump-ckpt	 : Print the recovery checkpoint stored on\n"
	       "                   the capacity device (read-only, single\n"
	       "                   device; zoned or plain)\n"
	       "  recover-from-smr : Rebuild the metadata of a replacement\n"
	       "                   regular device from the recovery checkpoint\n");

	printf("Devices\n"
	       "  A target is exactly two devices: a regular block device\n"
	       "  (metadata and cache) followed by either one host-managed\n"
	       "  zoned block device or one plain block device (an ordinary\n"
	       "  HDD, which needs --zone-size at format time; the value is\n"
	       "  then recorded on disk). --dump-ckpt takes the second\n"
	       "  (capacity) device alone.\n");

	printf("General options\n"
	       "  --verbose	: Verbose output (status: also print the\n"
	       "                   PARAMETERS section)\n"
	       "  --vverbose	: Very verbose output\n");

	printf("Start operation options\n"
	       "  --param=<key>=<value> : Per-target tuning override, repeatable\n"
	       "                  (e.g. --param=reclaim_cache_free_hwm=0).\n"
	       "                  The override is applied at ctr; a reload or\n"
	       "                  restart reverts to the module default.\n");

	printf("Check/repair operation options\n"
	       "  --force-set=<0|1> : Select a set for check/repair. Requires two\n"
	       "                  valid superblocks with equal generations.\n"
	       "                  Without it repair refuses a differing tie.\n");

	printf("Format operation options\n"
	       "  --force	: Force overwrite of existing content\n"
	       "  --label=<str> : Set the target label name to <str>\n"
	       "  --seq=<num>	: Number of sequential zones reserved\n"
	       "                  for reclaim. The minimum is 1 and the\n"
	       "                  default is %d\n"
	       "  --reserve=<pct> : Percentage of the regular device held back\n"
	       "                  from the exposed capacity, so that a smaller\n"
	       "                  replacement device can still be recovered\n"
	       "                  onto. 0-50, default %d\n"
	       "  --zone-size=<MiB> : Zone size of a non-zoned secondary device\n"
	       "                  (an ordinary HDD), a power of two. Default %d\n"
	       "                  MiB. Recorded in the metadata, so later\n"
	       "                  operations pick it up from disk automatically\n",
	       DMR_NR_RESERVED_SEQ, DMR_RESERVE_PCT,
	       DMR_ZONE_SIZE_MB_DEFAULT);

	printf("Relabel operation options\n"
	       "  --label=<str> : Set the target new label name to <str>\n");

	printf("Dump operation options\n"
	       "  --dump-map	 : Print the full chunk mapping table and the\n"
	       "                   zone->chunk reverse table\n"
	       "  --dump-zones	 : Print the full zone table (default: only\n"
	       "                   non-free zones plus a summary)\n"
	       "  --dump-bitmap=<id> : Print one zone's validity bitmap\n"
	       "                   block by block\n"
	       "  --json	 : Print the dump as JSON\n");

	printf("Status operation options\n"
	       "  -w		 : Also report the live write pointers of the\n"
	       "                   backing devices (best effort, races with\n"
	       "                   concurrent writes)\n"
	       "  -H, --heat     : Also report the per-chunk heat table\n"
	       "  --legacy       : Print the old status text layout\n"
	       "  --json	 : Print the status as JSON\n");

	printf("Recovery operation options\n"
	       "  --dry-run	: Report what would be done, write nothing.\n"
	       "                  Always run this first: once the recovered\n"
	       "                  target is started, unreferenced zones of the\n"
	       "                  zoned device may be reused and their\n"
	       "                  original contents lost for good\n"
	       "  --force	: Confirm overwriting the replacement device\n"
	       "  --allow-missing-tertiary : Proceed even though the tertiary\n"
	       "                  super block of the zoned device is corrupt.\n"
	       "                  The target identity can then not be\n"
	       "                  cross-checked, so make sure the device paths\n"
	       "                  are correct. The tertiary super block is\n"
	       "                  rebuilt in place (its block 0 only)\n"
	       "  --backup-tertiary=<file> : Save the original tertiary super\n"
	       "                  block to <file> before rebuilding it\n");

	printf("Recovery is only safe under a checksumming upper layer such as\n"
	       "ZFS: data migrated to the zoned device is recovered with an\n"
	       "over-approximated validity bitmap, and chunks that still had a\n"
	       "write buffer on the lost device read stale content.\n");
}

void print_dev_info(struct dmr_block_dev *bdev)
{
	printf("%s: %llu 512-byte sectors (%llu GiB)\n",
	       bdev->path, bdev->capacity,
	       (bdev->capacity << 9) / (1024ULL * 1024ULL * 1024ULL));
	if (bdev->type == DMR_TYPE_REGULAR)
		printf("  Regular block device\n");
	else
		printf("  Host-%s device\n",
		       (bdev->type == DMR_TYPE_ZONED_HM) ? "managed" : "aware");
	printf("  %u zones, offset %llu\n", bdev->nr_zones, bdev->block_offset);
}

/*
 * Main function.
 */
int main(int argc, char **argv)
{
	struct dmr_dev *dev;
	int i, ret, log_level = 0, optnum;
	enum dmr_op op;

	/* Parse operation */
	if (argc < 2) {
		dmradm_usage();
		return 1;
	}

	/*
	 * Operations are dispatched from argv[1]. The bare-word form is the
	 * default scheme (start / stop / status / format / ...); the "--"
	 * prefixed spelling (--start / --stop / ...) remains accepted as a
	 * compatibility alias, so both "dmradm status <dev>" and
	 * "dmradm --status <dev>" work. Normalize by stripping a leading
	 * "--" before matching so both spellings hit the same branch.
	 * "--help" / "--version" keep their short forms -h / -v; bare
	 * "help" / "version" are also accepted.
	 */
	if (strcmp(argv[1], "--help") == 0 ||
	    strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "help") == 0) {
		printf("dmradm allows formatting, checking and repairing\n"
		       "a zoned block device for use with the dm-rtier\n"
		       "device mapper.\n");
		dmradm_usage();
		return 0;
	}

	if (strcmp(argv[1], "--version") == 0 ||
	    strcmp(argv[1], "-v") == 0 ||
	    strcmp(argv[1], "version") == 0) {
		printf("%s\n", PACKAGE_VERSION);
		return 0;
	}

	{
		/* Operation name, "--" prefix stripped. */
		const char *opname = argv[1];

		if (opname[0] == '-' && opname[1] == '-')
			opname += 2;

		if (strcmp(opname, "format") == 0) {
			op = DMR_OP_FORMAT;
		} else if (strcmp(opname, "check") == 0) {
			op = DMR_OP_CHECK;
		} else if (strcmp(opname, "repair") == 0) {
			op = DMR_OP_REPAIR;
		} else if (strcmp(opname, "relabel") == 0) {
			op = DMR_OP_RELABEL;
		} else if (strcmp(opname, "start") == 0) {
			op = DMR_OP_START;
		} else if (strcmp(opname, "stop") == 0) {
			op = DMR_OP_STOP;
		} else if (strcmp(opname, "recover-from-smr") == 0) {
			op = DMR_OP_RECOVER;
		} else if (strcmp(opname, "dump-ckpt") == 0) {
			op = DMR_OP_DUMP;
		} else if (strcmp(opname, "dump") == 0) {
			op = DMR_OP_DUMP_META;
		} else if (strcmp(opname, "status") == 0) {
			op = DMR_OP_STATUS;
		} else {
			fprintf(stderr,
				"Unknown operation \"%s\"\n",
				argv[1]);
			return 1;
		}
	}

	if (argc < 3) {
		dmradm_usage();
		return 1;
	}

	/* Initialize */
	dev = malloc(sizeof(struct dmr_dev));
	if (!dev) {
		fprintf(stderr, "Cannot allocate device memory\n");
		return 1;
	}
	memset(dev, 0, sizeof(struct dmr_dev));
	dev->force_set = -1;
	dev->nr_reserved_seq = DMR_NR_RESERVED_SEQ;
	dev->sb_version = DMR_META_VER;
	dev->reserve_pct = DMR_RESERVE_PCT;

	/* Get device paths */
	optnum = 2;
	for (i = optnum; i < argc; i++) {
		if (argv[i][0] == '-')
			break;
		optnum++;
	}
	dev->nr_bdev = optnum - 2;
	if (op == DMR_OP_DUMP) {
		if (dev->nr_bdev != 1) {
			fprintf(stderr,
				"--dump-ckpt requires exactly 1 device "
				"(the capacity device)\n");
			return 1;
		}
	} else if (op == DMR_OP_START || op == DMR_OP_STOP ||
		   op == DMR_OP_STATUS) {
		if (dev->nr_bdev != 1 && dev->nr_bdev != 2) {
			fprintf(stderr,
				"dm-rtier %s requires 1 or 2 devices "
				"(cache device + capacity device)\n",
				op == DMR_OP_START ? "start" :
				op == DMR_OP_STOP ? "stop" : "status");
			return 1;
		}
	} else if (dev->nr_bdev != 2) {
		fprintf(stderr,
			"dm-rtier requires exactly 2 devices "
			"(cache device + capacity device)\n");
		return 1;
	}

	dev->bdev = malloc(sizeof(struct dmr_block_dev) * dev->nr_bdev);
	if (!dev->bdev) {
		fprintf(stderr, "Cannot allocate device memory\n");
		return 1;
	}
	memset(dev->bdev, 0, sizeof(struct dmr_block_dev) * dev->nr_bdev);
	for (i = 0; i < dev->nr_bdev; i++) {
		dev->bdev[i].path = realpath(argv[i + 2], NULL);
		if (!dev->bdev[i].path) {
			if (errno == ENOENT)
				fprintf(stderr,
					"%s: Device not found\n",
					argv[i + 2]);
			else
				fprintf(stderr,
					"Get device %s real path failed\n",
					argv[i + 2]);
			return 1;
		}
	}

	/* Parse arguments */
	for (i = optnum; i < argc; i++) {

		if (strcmp(argv[i], "--verbose") == 0) {

			dev->flags |= DMR_VERBOSE;
			log_level = 1;

		} else if (strcmp(argv[i], "--vverbose") == 0) {

			dev->flags |= DMR_VERBOSE | DMR_VVERBOSE;
			log_level = 2;

		} else if (strncmp(argv[i], "--seq=", 6) == 0) {

			if (op != DMR_OP_FORMAT) {
				fprintf(stderr,
					"--seq option is valid only with the "
					"format operation\n");
				return 1;
			}

			dev->nr_reserved_seq = atoi(argv[i] + 6);
			if (dev->nr_reserved_seq <= 0) {
				fprintf(stderr,
					"Invalid number of sequential zones\n");
				return 1;
			}

		} else if (strncmp(argv[i], "--reserve=", 10) == 0) {

			if (op != DMR_OP_FORMAT) {
				fprintf(stderr,
					"--reserve option is valid only with the "
					"format operation\n");
				return 1;
			}

			/*
			 * reserve_pct is unsigned: a negative value would
			 * wrap to a huge percentage and, after the headroom
			 * clamp in dmr_format(), silently shrink the chunk
			 * count (--reserve=-1 used to produce a 1-chunk
			 * layout). Validate the signed parse first.
			 */
			{
				int rp = atoi(argv[i] + 10);

				if (rp < 0 || rp > 50) {
					fprintf(stderr,
						"Invalid reserve percentage "
						"(max 50)\n");
					return 1;
				}
				dev->reserve_pct = rp;
			}

		} else if (strncmp(argv[i], "--zone-size=", 12) == 0) {

			if (op != DMR_OP_FORMAT && op != DMR_OP_RECOVER) {
				fprintf(stderr,
					"--zone-size option is valid only with the "
					"format and recover-from-smr operations\n");
				return 1;
			}

			{
				unsigned int mb = atoi(argv[i] + 12);

				/*
				 * The zone geometry derives its shift/mask from
				 * this value, so anything but a power of two
				 * MiB (>= 1) is a hard error rather than a
				 * rounding.
				 */
				if (!mb || (mb & (mb - 1))) {
					fprintf(stderr,
						"Invalid zone size %u MiB "
						"(a power of two is required)\n",
						mb);
					return 1;
				}
				dev->zone_size_mb = mb;
				dev->zone_size_given = true;
			}

		} else if (strncmp(argv[i], "--label=", 8) == 0) {
			const char *label = argv[i] + 8;
			unsigned int label_size = strlen(label);

			if (op != DMR_OP_FORMAT && op != DMR_OP_RELABEL) {
				fprintf(stderr,
					"--label option is valid only with the "
					"format operation\n");
				return 1;
			}
			/*
			 * Strip a matched pair of surrounding quotes (the
			 * user wrapped the label in quotes that reached
			 * the command line literally, e.g.
			 * --label="'a b'"). Only strip when the closing
			 * quote is actually present: a lone leading quote
			 * (--label="'abcd" reaches argv as 'abcd) used to
			 * be peeled by an unconditional label_size -= 2,
			 * silently dropping the last character ('abcd
			 * became abc on disk). An unmatched quote is kept
			 * literally instead.
			 */
			if ((label[0] == '\'' || label[0] == '\"') &&
			    label_size >= 2 &&
			    label[label_size - 1] == label[0]) {
				label++;
				label_size -= 2;
			}
			if (label_size > DMR_LABEL_LEN - 1) {
				fprintf(stderr,
					"Label too long (max %d characters)\n",
					DMR_LABEL_LEN - 1);
				return 1;
			}
			if (op == DMR_OP_FORMAT)
				memcpy(dev->label, label, label_size);
			else
				memcpy(dev->new_label, label, label_size);

		} else if (strcmp(argv[i], "--force") == 0) {

			if (op != DMR_OP_FORMAT && op != DMR_OP_RECOVER) {
				fprintf(stderr,
					"--force option is valid only with the "
					"format or recover-from-smr operations\n");
				return 1;
			}

			dev->flags |= DMR_OVERWRITE;

		} else if (strncmp(argv[i], "--force-set=", 12) == 0) {

			char *end;
			long s;

			if (op != DMR_OP_CHECK && op != DMR_OP_REPAIR) {
				fprintf(stderr,
					"--force-set option is valid only with "
					"the check or repair operations\n");
				return 1;
			}
			/*
			 * Strict: exactly "0" or "1". atoi() would accept
			 * "abc" as 0 and "1x" as 1, silently choosing a set
			 * on a torn pair - the very guess the option exists
			 * to make explicit.
			 */
			s = strtol(argv[i] + 12, &end, 10);
			if (end == argv[i] + 12 || *end != '\0' ||
			    (s != 0 && s != 1)) {
				fprintf(stderr,
					"--force-set must be 0 or 1\n");
				return 1;
			}
			dev->force_set = (int)s;

		} else if (strcmp(argv[i], "--dry-run") == 0) {

			if (op != DMR_OP_RECOVER) {
				fprintf(stderr,
					"--dry-run option is valid only with the "
					"recover-from-smr operation\n");
				return 1;
			}

			dev->flags |= DMR_DRY_RUN;

		} else if (strcmp(argv[i], "--allow-missing-tertiary") == 0) {

			if (op != DMR_OP_RECOVER) {
				fprintf(stderr,
					"--allow-missing-tertiary option is valid "
					"only with the recover-from-smr "
					"operation\n");
				return 1;
			}

			dev->flags |= DMR_ALLOW_MISSING_TERTIARY;

		} else if (strncmp(argv[i], "--backup-tertiary=", 18) == 0) {

			if (op != DMR_OP_RECOVER) {
				fprintf(stderr,
					"--backup-tertiary option is valid only "
					"with the recover-from-smr operation\n");
				return 1;
			}

			dev->backup_tertiary = strdup(argv[i] + 18);
			if (!dev->backup_tertiary) {
				fprintf(stderr, "Cannot allocate memory\n");
				return 1;
			}

		} else if (strcmp(argv[i], "--dump-map") == 0) {

			if (op != DMR_OP_DUMP_META) {
				fprintf(stderr,
					"--dump-map option is valid only "
					"with the dump operation\n");
				return 1;
			}
			dev->flags |= DMR_DUMP_MAP;

		} else if (strcmp(argv[i], "--dump-zones") == 0) {

			if (op != DMR_OP_DUMP_META) {
				fprintf(stderr,
					"--dump-zones option is valid only "
					"with the dump operation\n");
				return 1;
			}
			dev->flags |= DMR_DUMP_ZONES;

		} else if (strncmp(argv[i], "--dump-bitmap=", 14) == 0) {

			if (op != DMR_OP_DUMP_META) {
				fprintf(stderr,
					"--dump-bitmap option is valid only "
					"with the dump operation\n");
				return 1;
			}
			dev->dump_bitmap_id = atoi(argv[i] + 14);
			dev->dump_bitmap_set = true;

		} else if (strcmp(argv[i], "--json") == 0) {

			if (op != DMR_OP_DUMP_META && op != DMR_OP_STATUS) {
				fprintf(stderr,
					"--json option is valid only with "
					"the dump and status operations\n");
				return 1;
			}
			dev->flags |= DMR_JSON;

		} else if (strcmp(argv[i], "--legacy") == 0) {

			if (op != DMR_OP_STATUS) {
				fprintf(stderr,
					"--legacy option is valid only with the "
					"status operation\n");
				return 1;
			}
			dev->flags |= DMR_STATUS_LEGACY;

		} else if (strcmp(argv[i], "-w") == 0) {

			if (op != DMR_OP_STATUS) {
				fprintf(stderr,
					"-w option is valid only with the "
					"status operation\n");
				return 1;
			}
			dev->flags |= DMR_STATUS_WP;

		} else if (strcmp(argv[i], "--heat") == 0 ||
			   strcmp(argv[i], "-H") == 0) {

			if (op != DMR_OP_STATUS) {
				fprintf(stderr,
					"--heat option is valid only with the "
					"status operation\n");
				return 1;
			}
			dev->flags |= DMR_STATUS_HEAT;

		} else if (strncmp(argv[i], "--param=", 8) == 0) {

			/* Per-target ctr table override:
			 * --param=<key>=<value>, repeatable, start only. */
			const char *kv = argv[i] + 8;

			if (op != DMR_OP_START) {
				fprintf(stderr,
					"--param option is valid only with "
					"the start operation\n");
				return 1;
			}
			if (!strchr(kv, '=')) {
				fprintf(stderr,
					"--param requires key=value\n");
				return 1;
			}
			/*
			 * zone_size_mb is not a runtime tunable: it is derived from
			 * the recorded metadata (or --zone-size at format time) and
			 * injected into the table by the tool itself. Accepting it
			 * here would put the key in the table twice and leave the
			 * contradiction to be reported only by the kernel's dmesg.
			 */
			if (!strncmp(kv, "zone_size_mb=", 13)) {
				fprintf(stderr,
					"--param zone_size_mb is not accepted: the zone "
					"size comes from the metadata (or --zone-size at "
					"format time)\n");
				return 1;
			}
			if (dev->nr_ctr_params >= DMR_MAX_CTR_PARAMS) {
				fprintf(stderr,
					"Too many --param options (max %d)\n",
					DMR_MAX_CTR_PARAMS);
				return 1;
			}
			strncpy(dev->ctr_params[dev->nr_ctr_params], kv,
				DMR_CTR_PARAM_LEN - 1);
			dev->ctr_params[dev->nr_ctr_params][DMR_CTR_PARAM_LEN - 1] = '\0';
			dev->nr_ctr_params++;

		} else if (argv[i][0] != '-') {

			/*
			 * Device paths must precede every option (the
			 * positional scan above counts only the leading
			 * run). A path after an option used to be dropped
			 * silently - refusing it turns a typo into an
			 * error instead of operating on the wrong device
			 * set.
			 */
			fprintf(stderr,
				"Unexpected argument \"%s\" (device paths "
				"must precede options)\n", argv[i]);
			return 1;

		} else {

			fprintf(stderr,
				"Unknown option \"%s\"\n",
				argv[i]);
			return 1;

		}

	}

	/* Load module if not present */
	ret = dmr_load_module(modname, log_level);
	if (ret)
		return 1;

	/* Check device-mapper target version */
	if (dmr_init_dm(log_level) < 0)
		return 1;

	if (op == DMR_OP_STOP || op == DMR_OP_STATUS) {
		char holder[PATH_MAX];
		bool is_dm;

		/* 用户既可给底层设备（SSD/SMR，其 sysfs holders 列出 DM 设备），
		 * 也可直接给 DM 设备本身（/dev/mapper/dmr-*）：后者名字即目标，
		 * 跳过 holders 反查（DM 设备 hold 别人、自己不持有任何东西，
		 * holders 目录为空）。target 类型仍由 dmr_status()/dmr_stop()
		 * 内的 dmr_check_dm_target() 验证。 */
		is_dm = dmr_bdev_is_dm(basename(dev->bdev[0].path));
		if (is_dm) {
			/* -w（写指针视图）需要底层设备读 zone 报告，DM 设备
			 * 上是无意义的组合。 */
			if (op == DMR_OP_STATUS &&
			    (dev->flags & DMR_STATUS_WP)) {
				fprintf(stderr,
					"-w requires a backing device "
					"(SSD/SMR), not a dm device\n");
				return 1;
			}
			dev->bdev[0].name = basename(dev->bdev[0].path);
			snprintf(holder, sizeof(holder), "%s",
				 dev->bdev[0].name);
		} else {
			if (dmr_get_bdev_holder(&dev->bdev[0], holder) < 0)
				return 1;
			if (!strlen(holder)) {
				fprintf(stderr, "%s: no dm-rtier device found\n",
					dev->bdev[0].name);
				return 1;
			}
		}
		if (op == DMR_OP_STOP)
			return dmr_stop(dev, holder);
		return dmr_status(dev, holder);
	}

	/*
	 * --dump-ckpt operates on a single read-only secondary device. It
	 * may be non-zoned (an ordinary HDD): the recovery checkpoint lives
	 * in its zone 0, and being able to read it is the whole point of
	 * the operation when the cache device is gone - so the geometry
	 * comes from the metadata (the super block at local block 0, and
	 * ultimately the checkpoint super block itself, which records the
	 * zone size), never from --zone-size.
	 */
	if (op == DMR_OP_DUMP) {
		struct dmr_sb_probe probe;

		ret = dmr_open_bdev(&dev->bdev[0], op, dev->flags);
		if (ret)
			return 1;
		if (dmr_bdev_is_zoned(&dev->bdev[0])) {
			dev->zone_nr_sectors = dev->bdev[0].zone_nr_sectors;
			dev->zone_nr_blocks = dev->bdev[0].zone_nr_blocks;
			dev->zone_size_src = DMR_ZONE_SZ_HW;
		} else if (dmr_probe_sb(&dev->bdev[0], &probe) != 0) {
			/*
			 * No usable super block: let dmr_dump_ckpt() report the
			 * state in its degraded form. The zone geometry is then
			 * taken from the checkpoint super block if one is valid.
			 */
			dev->zone_nr_blocks = 0;
			dev->zone_nr_sectors = 0;
			dev->zone_size_src = DMR_ZONE_SZ_SB;
		} else if (!probe.is_tertiary) {
			fprintf(stderr,
				"%s: primary super block found: this is the cache device, "
				"not the capacity device carrying the checkpoint\n",
				dev->bdev[0].name);
			dmr_close_bdev(&dev->bdev[0]);
			return 1;
		} else if (probe.zone_nr_blocks) {
			dev->zone_nr_blocks = probe.zone_nr_blocks;
			dev->zone_nr_sectors = dmr_blk2sect(probe.zone_nr_blocks);
			dev->zone_size_src = DMR_ZONE_SZ_SB;
			dmr_set_bdev_zone_size(&dev->bdev[0], dev->zone_nr_sectors);
		}
		dev->capacity = dev->bdev[0].capacity;
		dev->bdev[0].block_offset = 0;
		print_dev_info(&dev->bdev[0]);
		ret = dmr_dump_ckpt(dev);
		dmr_close_bdev(&dev->bdev[0]);
		free(dev->bdev);
		free(dev);
		return ret;
	}

	/*
	 * Single-device --start: auto-pair the partner. The given device's
	 * role decides the search direction, and the target UUID stored in
	 * both superblocks is the match key (see dmr_find_partner()).
	 */
	if (op == DMR_OP_START && dev->nr_bdev == 1) {
		char *given_name = basename(dev->bdev[0].path);
		int given_zoned = dmr_bdev_name_is_zoned(given_name);
		bool given_tertiary = false;
		char **matches = NULL;
		unsigned int nr = 0, i;
		char *given_path, *partner_path;

		if (given_zoned < 0) {
			fprintf(stderr, "%s: cannot determine device type\n",
				dev->bdev[0].path);
			return 1;
		}

		if (dmr_find_partner(dev->bdev[0].path, given_zoned,
				     &matches, &nr, &given_tertiary) < 0) {
			fprintf(stderr, "Failed to scan block devices\n");
			return 1;
		}

		if (nr == 0) {
			fprintf(stderr,
				"%s: no partner device found "
				"(is this a dm-rtier device?)\n",
				dev->bdev[0].path);
			return 1;
		}
		if (nr > 1) {
			fprintf(stderr,
				"%s: multiple partner devices match "
				"(ambiguous), specify both devices:\n",
				dev->bdev[0].path);
			for (i = 0; i < nr; i++)
				fprintf(stderr, "  %s\n", matches[i]);
			for (i = 0; i < nr; i++)
				free(matches[i]);
			free(matches);
			return 1;
		}

		/* Unique match: rebuild the device array in canonical order
		 * [SSD, SMR]. The path strings are kept; only the array is
		 * replaced (paths are freed with the process, as before). */
		given_path = dev->bdev[0].path;
		partner_path = matches[0];
		free(dev->bdev);
		dev->bdev = malloc(2 * sizeof(struct dmr_block_dev));
		if (!dev->bdev) {
			fprintf(stderr, "Cannot allocate device memory\n");
			return 1;
		}
		memset(dev->bdev, 0, 2 * sizeof(struct dmr_block_dev));
		if (given_zoned) {
			dev->bdev[0].path = partner_path;	/* cache */
			dev->bdev[1].path = given_path;		/* capacity */
		} else if (!dmr_bdev_name_is_zoned(basename(partner_path))) {
			/*
			 * Both devices are non-zoned: dmr_find_partner() already
			 * probed the given device once and handed its role back, so
			 * the pair is assembled without reading that block again.
			 */
			if (given_tertiary) {
				dev->bdev[0].path = partner_path;	/* cache */
				dev->bdev[1].path = given_path;		/* capacity */
			} else {
				dev->bdev[0].path = given_path;		/* cache */
				dev->bdev[1].path = partner_path;	/* capacity */
			}
		} else {
			dev->bdev[0].path = given_path;		/* cache */
			dev->bdev[1].path = partner_path;	/* capacity */
		}
		dev->nr_bdev = 2;
		free(matches);
	}

	/* Open the device */
	ret = dmr_open_bdev(&dev->bdev[0], op,
			    dev->flags | DMR_METADATA_BDEV);
	if (ret)
		return 1;

	if (dmr_bdev_is_zoned(&dev->bdev[0])) {
		fprintf(stderr,
			"%s: Not a regular block device\n",
			dev->bdev[0].name);
		dmr_close_bdev(&dev->bdev[0]);
		return 1;
	}
	dev->capacity = dev->bdev[0].capacity;

	for (i = 1; i < dev->nr_bdev; i++) {
		struct dmr_block_dev *bdev = &dev->bdev[i];

		if (dmr_open_bdev(bdev, op, dev->flags) < 0)
			return 1;

		dev->capacity += bdev->capacity;

		if (dmr_bdev_is_zoned(bdev)) {
			/* The hardware zone size is the authority. */
			dev->zone_nr_sectors = bdev->zone_nr_sectors;
			dev->zone_nr_blocks = bdev->zone_nr_blocks;
			dev->zone_size_src = DMR_ZONE_SZ_HW;
		} else {
			/*
			 * Non-zoned secondary device (an ordinary HDD): it
			 * has no hardware zone size, so take it from the
			 * metadata (the super block at local block 0 - both
			 * the primary and the tertiary copy live there, so
			 * this read needs no geometry), else from
			 * --zone-size, else the default. A format may
			 * deliberately change the geometry, so there an
			 * explicit --zone-size wins over the on-disk value.
			 */
			struct dmr_sb_probe probe;
			size_t zns = 0;

			if (op == DMR_OP_FORMAT) {
				/*
				 * format is destructive and self-contained: it never
				 * reads the metadata it is about to overwrite, so the
				 * zone size comes from --zone-size or the built-in
				 * default only. Every *other* operation reads the
				 * recorded value back (see tools/README).
				 */
				if (dev->zone_size_given) {
					zns = (size_t)dev->zone_size_mb << 11;
					dev->zone_size_src = DMR_ZONE_SZ_OPTION;
				} else {
					zns = (size_t)DMR_ZONE_SIZE_MB_DEFAULT << 11;
					dev->zone_size_src = DMR_ZONE_SZ_DEFAULT;
					printf("%s: using the default zone size %d MiB "
					       "(--zone-size overrides it)\n",
					       bdev->name, DMR_ZONE_SIZE_MB_DEFAULT);
				}
			} else if (dmr_probe_sb(bdev, &probe) == 0) {
				/*
				 * Probe once: the result decides both the device
				 * order diagnostic and the zone size (a second read
				 * could fail transiently and silently change the
				 * decision).
				 */
				if (!probe.is_tertiary && dev->nr_bdev == 2) {
					/*
					 * This device carries a primary super block:
					 * it is the first (cache) device, so the two
					 * paths were given in the wrong order.
					 */
					fprintf(stderr,
						"%s: primary super block found on the secondary "
						"device: give the devices as "
						"<cache device> <capacity device>\n",
						bdev->name);
					ret = 1;
					goto out_close;
				}
				if (!probe.zone_nr_blocks) {
					fprintf(stderr,
						"%s: the metadata does not record a zone "
						"size and the device has no zones: "
						"reformat with --zone-size\n",
						bdev->name);
					ret = 1;
					goto out_close;
				}
				zns = dmr_blk2sect(probe.zone_nr_blocks);
				dev->zone_size_src = DMR_ZONE_SZ_SB;
				if (dev->zone_size_given &&
				    (size_t)dev->zone_size_mb << 11 != zns) {
					fprintf(stderr,
						"%s: --zone-size=%u MiB does not match the "
						"recorded zone size %zu MiB\n",
						bdev->name, dev->zone_size_mb,
						zns >> 11);
					ret = 1;
					goto out_close;
				}
			} else if (dev->zone_size_given) {
				zns = (size_t)dev->zone_size_mb << 11;
				dev->zone_size_src = DMR_ZONE_SZ_OPTION;
			} else {
				fprintf(stderr,
					"%s: cannot determine the zone size of a "
					"non-zoned device (no valid super block); "
					"reformat with --zone-size\n",
					bdev->name);
				ret = 1;
				goto out_close;
			}

			if (dmr_set_bdev_zone_size(bdev, zns) < 0) {
				ret = 1;
				goto out_close;
			}
			dev->zone_nr_sectors = bdev->zone_nr_sectors;
			dev->zone_nr_blocks = bdev->zone_nr_blocks;
		}

		if (dev->zone_nr_sectors &&
		    dev->zone_nr_sectors != bdev->zone_nr_sectors) {
			fprintf(stderr,
				"%s: zone_nr_sectors mismatch (%zu/%zu)\n",
				bdev->name,
				dev->zone_nr_sectors,
				bdev->zone_nr_sectors);
			ret = 1;
			goto out_close;
		}
		dev->zone_nr_sectors = bdev->zone_nr_sectors;
		dev->zone_nr_blocks = bdev->zone_nr_blocks;
	}

	{
		__u64 block_offset = 0;

		/*
		 * Global block addressing: the zoned (SMR) device comes first
		 * (block offset 0) and the regular (SSD) device after it. This
		 * keeps SMR data zone ids stable (0..nr_zoned_zones-1) so that
		 * enlarging the SSD never shifts them.
		 */
		for (i = 1; i < dev->nr_bdev; i++) {
			dev->bdev[i].block_offset = block_offset;
			block_offset +=
				dev->bdev[i].nr_zones * dev->zone_nr_blocks;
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

	/*
	 * The quantized global space: each device occupies nr_zones ×
	 * zone_nr_sectors, so a runt zone leaves a gap between the real SMR end
	 * and the SSD offset. The raw capacity sum is smaller by that gap and
	 * is only meaningful for display.
	 */
	dev->global_sectors = 0;
	for (i = 0; i < dev->nr_bdev; i++)
		dev->global_sectors +=
			(__u64)dev->bdev[i].nr_zones * dev->zone_nr_sectors;

	/*
	 * The dump prints its own §1 geometry section; the generic device
	 * info lines would just duplicate it.
	 */
	if (op != DMR_OP_DUMP_META) {
		/*
		 * dev->nr_zones is normally populated by
		 * dmr_get_dev_zones() after the op dispatch; the display
		 * line needs it now, so sum the per-device counts (the
		 * same value dmr_get_dev_zones() recomputes) instead of
		 * printing a stale 0.
		 */
		dev->nr_zones = 0;
		for (i = 0; i < dev->nr_bdev; i++)
			dev->nr_zones += dev->bdev[i].nr_zones;

		for (i = 0; i < dev->nr_bdev; i++)
			print_dev_info(&dev->bdev[i]);

		printf("  %u zones of %zu 512-byte sectors (%zu MiB)\n",
		       dev->nr_zones,
		       dev->zone_nr_sectors,
		       (dev->zone_nr_sectors << 9) / (1024 * 1024));
		for (i = 0; i < dev->nr_bdev; i++) {
			if (dev->bdev[i].runt_sectors) {
				printf("  1 runt zone of %llu 512-byte "
				       "sectors (%llu MiB) on %s\n",
				       (unsigned long long)
				       dev->bdev[i].runt_sectors,
				       (unsigned long long)
				       ((dev->bdev[i].runt_sectors << 9) /
					(1024 * 1024)),
				       dev->bdev[i].name);
			}
		}
		printf("  %zu 4KB data blocks per zone\n",
		       dev->zone_nr_blocks);
	}

	if (dmr_get_dev_zones(dev) < 0)
		return 1;

	switch (op) {

	case DMR_OP_FORMAT:
		ret = dmr_format(dev);
		break;

	case DMR_OP_CHECK:
		ret = dmr_check(dev);
		break;

	case DMR_OP_REPAIR:
		ret = dmr_repair(dev);
		break;

	case DMR_OP_RELABEL:
		ret = dmr_relabel(dev);
		break;

	case DMR_OP_START:
		ret = dmr_start(dev);
		break;

	case DMR_OP_RECOVER:
		ret = dmr_recover(dev);
		break;

	case DMR_OP_DUMP_META:
		ret = dmr_dump(dev);
		break;

	default:

		fprintf(stderr, "Unknown operation\n");
		ret = 1;
		break;

	}

	free(dev->zones);
	dev->zones = NULL;

out_close:
	for (i = 0; i < dev->nr_bdev; i++)
		dmr_close_bdev(&dev->bdev[i]);
	free(dev->bdev);
	free(dev);
	return ret;
}

