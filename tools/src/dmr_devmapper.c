// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2020, SUSE Linux. All rights reserved.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Authors: Hannes Reinecke (hare@suse.com)
 */
#include "dmr.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <assert.h>
#include <libkmod.h>
#include <asm/byteorder.h>

#include <libdevmapper.h>

int dmr_load_module(const char *modname, int log_level)
{
	struct kmod_ctx *ctx = kmod_new(NULL, NULL);
	struct kmod_list *modlist = NULL, *itr;
	int state, ret;

	if (!ctx)
		return -ENOMEM;
	kmod_load_resources(ctx);
	ret = kmod_module_new_from_lookup(ctx, modname, &modlist);
	if (ret < 0) {
		(void)kmod_unref(ctx);
		return ret;
	}
	if (!modlist) {
		fprintf(stderr, "Module '%s' not present\n", modname);
		(void)kmod_unref(ctx);
		return -ENOENT;
	}
	kmod_list_foreach(itr, modlist) {
		struct kmod_module *mod = NULL;

		mod = kmod_module_get_module(itr);
		if (!mod)
			continue;
		state = kmod_module_get_initstate(mod);
		if (state == KMOD_MODULE_BUILTIN) {
			if (log_level)
				printf("Module '%s' built-in\n", modname);
			(void)kmod_module_unref(mod);
			continue;
		}
		if (state == KMOD_MODULE_LIVE) {
			if (log_level)
				printf("Module '%s' already loaded\n", modname);
			(void)kmod_module_unref(mod);
			continue;
		}
		ret = kmod_module_probe_insert_module(mod,
			KMOD_PROBE_APPLY_BLACKLIST, NULL, NULL, NULL, NULL);
		if (ret) {
			if (ret == KMOD_PROBE_APPLY_BLACKLIST) {
				fprintf(stderr,
					"Module '%s' is blacklisted\n",
					modname);
				ret = -ENXIO;
			} else {
				fprintf(stderr,
					"Module '%s' not loaded, error %d\n",
					modname, ret);
			}
		} else if (log_level)
			printf("Module '%s' loaded\n", modname);
		(void)kmod_module_unref(mod);
		if (ret)
			break;
	}
	kmod_module_unref_list(modlist);
	(void)kmod_unref(ctx);
	return ret;
}

int dmr_init_dm(int log_level)
{
	struct dm_task *dmt;
	struct dm_versions *tgt, *last_tgt;
	int ret = -ENXIO;

	dm_log_with_errno_init(NULL);

	if (log_level > 1)
		dm_log_init_verbose(log_level - 1);

	if (!(dmt = dm_task_create(DM_DEVICE_LIST_VERSIONS)))
		return -ENOMEM;

	dm_task_no_open_count(dmt);

	if (!dm_task_run(dmt)) {
		fprintf(stderr, "Failed to communicated with device-mapper\n");
		return -ENODEV;
	}

	tgt = dm_task_get_versions(dmt);
	do {
		last_tgt = tgt;
		if (!strncmp("rtier", tgt->name, 5)) {
			if (log_level)
				printf("Found dm-rtier version %d.%d.%d\n",
				       tgt->version[0], tgt->version[1],
				       tgt->version[2]);
			ret = 0;
		}
		tgt = (void *) tgt + tgt->next;
	} while (last_tgt != tgt);

	dm_task_destroy(dmt);
	if (ret < 0)
		fprintf(stderr, "dm-rtier target not supported\n");

	return ret;
}

int dmr_create_dm(struct dmr_dev *dev)
{
	int ret = -EINVAL;
	struct dm_task *dmt;
	uint32_t cookie = 0;
	__u64 capacity = dev->nr_chunks * dev->zone_nr_sectors;
	__u16 udev_flags = DM_UDEV_DISABLE_LIBRARY_FALLBACK;
	char params[4096];

	if (!(dmt = dm_task_create(DM_DEVICE_CREATE)))
		return -ENOMEM;

	if (!dm_task_set_name (dmt, dev->label))
		goto out;

	{
		unsigned int i;
		unsigned len = 0;
		int n;

		for (i = 0; i < (unsigned int)dev->nr_bdev; i++) {
			n = snprintf(params + len, sizeof(params) - len,
				     "%s ", dev->bdev[i].path);
			if (n < 0 || (size_t)(len + n) >= sizeof(params))
				goto out_overflow;
			len += n;
		}
		/*
		 * The zone size of a non-zoned secondary device is injected
		 * explicitly, NOT through the ctr_params slots: those are
		 * shared with the user's --param options (capped at
		 * DMR_MAX_CTR_PARAMS), so injecting there would make the
		 * geometry dependent on how many tuning parameters the user
		 * passed - a full 15 would silently drop it and the kernel
		 * would fall back to its default, i.e. a wrong geometry with
		 * no diagnostic. The kernel cross-checks this value against
		 * the super block, so a mismatch is a clean load error.
		 */
		if (dev->zone_size_src != DMR_ZONE_SZ_HW && dev->zone_nr_blocks) {
			n = snprintf(params + len, sizeof(params) - len,
				     "zone_size_mb=%zu ",
				     dev->zone_nr_sectors >> 11);
			if (n < 0 || (size_t)(len + n) >= sizeof(params))
				goto out_overflow;
			len += n;
		}
		/* Per-target ctr key=value overrides. */
		for (i = 0; i < dev->nr_ctr_params; i++) {
			n = snprintf(params + len, sizeof(params) - len,
				     "%s ", dev->ctr_params[i]);
			if (n < 0 || (size_t)(len + n) >= sizeof(params))
				goto out_overflow;
			len += n;
		}
		if (0) {
out_overflow:
			/*
			 * Truncating the table would silently drop trailing
			 * key=value overrides (including the zone size
			 * above), so refuse instead.
			 */
			fprintf(stderr,
				"%s: table parameters do not fit (%zu bytes)\n",
				dev->label, sizeof(params));
			goto out;
		}
	}

	if (!dm_task_add_target(dmt, 0, capacity, "rtier", params))
		goto out;

	if (dev->flags & DMR_VERBOSE)
		printf("%s: table 0 %llu rtier %s\n", dev->label,
		       capacity, params);

	{
		char prefixed_uuid[UUID_STR_LEN + 4];

		sprintf(prefixed_uuid, "dmr-");
		uuid_unparse(dev->uuid, prefixed_uuid + 4);
		if (!dm_task_set_uuid(dmt, prefixed_uuid))
			goto out;
	}
	dm_task_skip_lockfs(dmt);
	dm_task_no_flush(dmt);
	dm_task_no_open_count(dmt);

	if (dm_task_set_cookie(dmt, &cookie, udev_flags)) {
		if (dm_task_run (dmt)) {
			dm_udev_wait(cookie);
			ret = 0;
		}
	}

out:
	dm_task_destroy(dmt);

	return ret;
}

int dmr_check_dm_target(struct dmr_dev *dev, char *dm_dev)
{
	int ret = -EINVAL;
	struct dm_task *dmt;
	uint64_t start, length;
	char *target_type, *params;

	if (!(dmt = dm_task_create(DM_DEVICE_TABLE)))
		return -ENOMEM;

	if (!dm_task_set_name(dmt, dm_dev)) {
		ret = -ENOMEM;
		goto out;
	}

	dm_task_no_open_count(dmt);

	if (!dm_task_run(dmt)) {
		ret = -EINVAL;
		goto out;
	}
	dm_get_next_target(dmt, NULL, &start, &length, &target_type, &params);
	if (strlen(target_type) == 5 &&
	    !strncmp(target_type, "rtier", 5)) {
		/*
		 * A DM device name can be up to 128 characters while
		 * dev->label is DMR_LABEL_LEN bytes: bound the copy so a
		 * long device name cannot overflow the label.
		 */
		strncpy(dev->label, dm_task_get_name(dmt), DMR_LABEL_LEN - 1);
		dev->label[DMR_LABEL_LEN - 1] = '\0';
		ret = 0;
	}
out:
	dm_task_destroy(dmt);

	return ret;
}

int dmr_deactivate_dm(char *dm_dev)
{
	unsigned int attempt;
	int err;

	/*
	 * A device that just finished I/O can be transiently busy: the
	 * kernel returns -EBUSY from __dm_destroy() while the table is
	 * still being torn down or held. dmsetup's --retry exists for
	 * exactly this; without it a single remove right after writes
	 * fails spuriously (a ~1s window, seen on a loaded host: first
	 * try ~38% failure, retry after ~1s ~100% success). Retry EBUSY
	 * with a short backoff for a bounded few seconds, then report
	 * the last error.
	 */
	for (attempt = 0; attempt < 30; attempt++) {
		struct dm_task *dmt;
		uint32_t cookie = 0;
		__u16 udev_flags = DM_UDEV_DISABLE_LIBRARY_FALLBACK;

		if (!(dmt = dm_task_create(DM_DEVICE_REMOVE)))
			return -ENOMEM;

		if (!dm_task_set_name(dmt, dm_dev)) {
			dm_task_destroy(dmt);
			return -EINVAL;
		}

		dm_task_no_open_count(dmt);

		if (dm_task_set_cookie(dmt, &cookie, udev_flags) &&
		    dm_task_run(dmt)) {
			dm_udev_wait(cookie);
			dm_task_destroy(dmt);
			return 0;
		}
		err = dm_task_get_errno(dmt);
		dm_task_destroy(dmt);
		if (err != EBUSY)
			return err ? -err : -EINVAL;
		usleep(100 * 1000);
	}

	return -EBUSY;
}

/*
 * Load the contents of a super block
 */
static int dmr_load_sb(struct dmr_dev *dev)
{
	struct dm_rtier_super *sb;
	unsigned char *buf;
	__u32 stored_crc, calculated_crc;
	int ret;

	buf = malloc(DMR_BLOCK_SIZE);
	if (!buf)
		return -ENOMEM;

	sb = (struct dm_rtier_super *)buf;
	ret = dmr_read_block(dev, dev->sb_block, buf);
	if (ret != 0) {
		ret = -EIO;
		goto out;
	}

	/* Check magic */
	if (__le32_to_cpu(sb->magic) != DMR_MAGIC) {
		fprintf(stderr,
			"%s: invalid magic (expected 0x%08x read 0x%08x)\n",
			dev->bdev[0].name, DMR_MAGIC, __le32_to_cpu(sb->magic));
		ret = -EINVAL;
		goto out;
	}

	/* Check CRC */
	stored_crc = __le32_to_cpu(sb->crc);
	sb->crc = 0;
	/*
	 * The generation is the CRC seed and must be converted from its
	 * on-disk __le64 form before being truncated to the u32 seed
	 * (dmr_crc32() takes __u32): the raw bytes' low 32 bits are the
	 * value's HIGH 32 bits on big-endian hosts, which made --start
	 * reject metadata that --check accepted. Same conversion as the
	 * kernel (dm-rtier-load.c) and every other reader.
	 */
	calculated_crc = dmr_crc32(__le64_to_cpu(sb->gen), buf, DMR_BLOCK_SIZE);
	if (calculated_crc != stored_crc) {
		fprintf(stderr,
			"%s: invalid crc (expected 0x%08x, read 0x%08x)\n",
			dev->bdev[0].name, calculated_crc, stored_crc);
		ret = -EINVAL;
		goto out;
	}

	/* Check metadata version */
	dev->sb_version = __le32_to_cpu(sb->version);
	if (dev->sb_version != DMR_META_VER) {
		fprintf(stderr,
			"%s: invalid metadata version %u\n",
			dev->bdev[0].name, dev->sb_version);
		ret = -EINVAL;
		goto out;
	}

	if (uuid_is_null(sb->dmr_uuid)) {
		fprintf(stderr, "%s: DM-Rtier UUID is null\n",
			dev->bdev[0].name);
		ret = -EINVAL;
		goto out;
	}
	uuid_copy(dev->uuid, sb->dmr_uuid);
	strncpy(dev->label, (const char *)sb->dmr_label,
		DMR_LABEL_LEN);
	dev->label[DMR_LABEL_LEN - 1] = '\0';

	/*
	 * Geometry self-consistency (the same checks dmr_check_sb() and the
	 * kernel's rtier_check_sb() apply): reject a CRC-valid super block
	 * whose block counts or reserved-zone count contradict nr_chunks,
	 * rather than build a table the kernel then refuses.
	 */
	{
		unsigned int nr_chunks = __le32_to_cpu(sb->nr_chunks);
		unsigned int map = DIV_ROUND_UP(nr_chunks, DMR_MAP_ENTRIES);
		unsigned int shadow = DIV_ROUND_UP(nr_chunks,
						  DMR_SHADOW_ENTRIES);

		if (__le32_to_cpu(sb->nr_map_blocks) != map ||
		    __le32_to_cpu(sb->nr_shadow_blocks) != shadow) {
			fprintf(stderr,
				"%s: superblock map/shadow block count "
				"mismatch (map %u/%u, shadow %u/%u)\n",
				dev->bdev[0].name,
				__le32_to_cpu(sb->nr_map_blocks), map,
				__le32_to_cpu(sb->nr_shadow_blocks), shadow);
			ret = -EINVAL;
			goto out;
		}
		if (!__le32_to_cpu(sb->nr_reserved_seq)) {
			fprintf(stderr,
				"%s: superblock has no reserved sequential zones\n",
				dev->bdev[0].name);
			ret = -EINVAL;
			goto out;
		}
	}

	/*
	 * The target length must reflect the number of chunks recorded in the
	 * super block, not the maximum that dmr_locate_metadata() computed:
	 * --reserve (and recovery onto a larger SSD) can leave sb->nr_chunks
	 * below the maximum, and dmr_create_dm() builds the table length from
	 * dev->nr_chunks.
	 */
	dev->nr_chunks = __le32_to_cpu(sb->nr_chunks);
	dev->nr_map_blocks = DIV_ROUND_UP(dev->nr_chunks, DMR_MAP_ENTRIES);
	dev->nr_shadow_blocks = DIV_ROUND_UP(dev->nr_chunks,
					     DMR_SHADOW_ENTRIES);
	dev->map_block = dev->sb_block + 1;
	dev->bitmap_block = dev->map_block + dev->nr_map_blocks +
		dev->nr_shadow_blocks;

	/* OK */
	if (dev->flags & DMR_VERBOSE)
		printf("%s: loaded superblock (version %d, generation %llu)\n",
		       dev->bdev[0].name, __le32_to_cpu(sb->version),
		       __le64_to_cpu(sb->gen));

out:
	free(sb);
	return ret;
}

int dmr_start(struct dmr_dev *dev)
{
	/* Calculate metadata location */
	if (dmr_locate_metadata(dev, 0) < 0) {
		fprintf(stderr,
			"Failed to locate metadata\n");
		return -1;
	}

	/* Check primary super block */
	if (dev->flags & DMR_VERBOSE)
		printf("Primary metadata set at block %llu (zone %u)\n",
		       dev->sb_block, dmr_zone_id(dev, dev->sb_zone));

	if (dmr_load_sb(dev) < 0) {
		fprintf(stderr,
			"Failed to load metadata\n");
		return -1;
	}

	/* Generate dm name */
	dmr_get_label(dev, dev->label, true);

	{
		char dmr_uuid[UUID_STR_LEN];

		uuid_unparse(dev->uuid, dmr_uuid);
		printf("%s: starting %s, metadata ver. %u, uuid %s\n",
		       dev->bdev[0].name, dev->label,
		       dev->sb_version, dmr_uuid);
	}

	if (dmr_create_dm(dev)) {
		fprintf(stderr,
			"Failed to start %s\n", dev->label);
		return -1;
	}

	return 0;
}

int dmr_stop(struct dmr_dev *dev, char *dm_name)
{
	int ret, log_level = 0;
	char dm_dev[PATH_MAX];

	dm_log_with_errno_init(NULL);

	if (dev->flags & DMR_VVERBOSE)
		log_level++;
	dm_log_init_verbose(log_level);

	sprintf(dm_dev, "/dev/%s", dm_name);
	ret = dmr_check_dm_target(dev, dm_dev);
	if (ret < 0) {
		fprintf(stderr,
			"%s: dm device %s is not a rtier target device\n",
			dev->bdev[0].name, dm_name);
		return ret;
	}

	printf("%s: stopping %s\n",
	       dev->bdev[0].name, dev->label);

	ret = dmr_deactivate_dm(dm_dev);
	if (ret < 0) {
		fprintf(stderr,
			"%s: could not deactivate %s\n",
			dev->bdev[0].name, dev->label);
		return ret;
	}

	return 0;
}
