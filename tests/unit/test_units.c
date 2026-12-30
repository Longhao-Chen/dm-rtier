// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Unit tests for the dm-rtier userspace helpers.
 *
 * These exercise the pure-logic parts of tools/src (bit manipulation, block
 * and sector conversions, zone classification, multi-device address mapping,
 * CRC) without needing root privileges or a zoned block device.
 *
 * The write pointer normalisation helper dmr_zone_wp_block() gets particular
 * attention: computing it naively as "wp - start" is what caused the heap
 * buffer overflow documented in
 * docs/upstream-issue-check-segfault.md, so the sentinel and clamping
 * behaviour is pinned down here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdbool.h>
#include <stddef.h>
#include <asm/byteorder.h>

#include "dmr.h"
#include "dmr_internal.h"
#include "dm-rtier-discard-cap.h"
#include "dm-rtier-reclaim-hwm.h"
#include "dm-rtier-tier-ghost.h"
#include "dm-rtier-tier-heat.h"
#include "dm-rtier-tier-shadow.h"
#include "dm-rtier-lru-throttle.h"
#include "dm-rtier-migrate-dir.h"
#include "dm-rtier-pathb.h"
#include "dm-rtier-qos.h"
#include "dm-rtier-meta-gen.h"
#include "dm-rtier-trace.h"

/* Two repetitions of the same 32 counts: a synthetic 64-value
 * heat-hist (the parser only cares about the count). */
#define HEAT_HIST_32 " 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 " \
		     "17 18 19 20 21 22 23 24 25 26 27 28 29 30 31 32"
#define HEAT_HIST_64 HEAT_HIST_32 HEAT_HIST_32

static int tests_run;
static int tests_failed;

static void report(const char *name, bool pass, const char *fmt, ...)
{
	tests_run++;
	if (pass) {
		printf("  PASS %s\n", name);
		return;
	}
	tests_failed++;
	printf("  FAIL %s", name);
	if (fmt && *fmt) {
		va_list ap;
		printf(" -- ");
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
	printf("\n");
}

#define CHECK(name, cond) \
	report((name), (cond), "%s", #cond)

#define CHECK_U64(name, expect, actual)					\
	do {								\
		unsigned long long _e = (unsigned long long)(expect);	\
		unsigned long long _a = (unsigned long long)(actual);	\
		report((name), _e == _a,				\
		       "expected %llu, got %llu", _e, _a);		\
	} while (0)

static void test_trace_abi(void)
{
	CHECK_U64("trace file header is 64 bytes",
		  DMRT_FILE_HDR_SIZE, sizeof(struct dmrt_file_hdr));
	CHECK_U64("trace record header is 40 bytes",
		  DMRT_REC_HDR_SIZE, sizeof(struct dmrt_rec_hdr));
	CHECK_U64("dispatch body is 16 bytes",
		  DMRT_DISPATCH_BODY_SIZE, sizeof(struct dmrt_dispatch_body));
	CHECK_U64("promote body is 42 bytes",
		  DMRT_PROMOTE_BODY_SIZE, sizeof(struct dmrt_promote_body));
	CHECK_U64("reclaim body is 38 bytes",
		  DMRT_RECLAIM_BODY_SIZE, sizeof(struct dmrt_reclaim_body));
	CHECK_U64("dispatch record size", 56,
		  dmrt_record_size(DMRT_EV_DISPATCH));
	CHECK_U64("promote record size", 82,
		  dmrt_record_size(DMRT_EV_PROMOTE));
	CHECK_U64("reclaim record size", 78,
		  dmrt_record_size(DMRT_EV_RECLAIM));
	CHECK("unknown body size is zero",
	      dmrt_body_size(0) == 0 && dmrt_body_size(99) == 0);
	CHECK_U64("file magic", 0x54524d44U, DMRT_FILE_MAGIC);
	CHECK_U64("file schema version", 1U, DMRT_FILE_SCHEMA_VERSION);
}



/* ------------------------------------------------------------------ */
/* Bitmap helpers                                                      */
/* ------------------------------------------------------------------ */

static void test_bitmap(void)
{
	__u8 bm[16];
	unsigned int i;
	bool all_clear = true, roundtrip = true;

	printf("bitmap helpers\n");

	memset(bm, 0, sizeof(bm));
	for (i = 0; i < sizeof(bm) * 8; i++) {
		if (dmr_test_bit(bm, i))
			all_clear = false;
	}
	CHECK("zeroed bitmap reads back clear", all_clear);

	/* Set every bit one at a time and make sure only that bit changes. */
	for (i = 0; i < sizeof(bm) * 8; i++) {
		unsigned int j;

		memset(bm, 0, sizeof(bm));
		dmr_set_bit(bm, i);
		if (!dmr_test_bit(bm, i))
			roundtrip = false;
		for (j = 0; j < sizeof(bm) * 8; j++) {
			if (j != i && dmr_test_bit(bm, j))
				roundtrip = false;
		}
		dmr_clear_bit(bm, i);
		if (dmr_test_bit(bm, i))
			roundtrip = false;
	}
	CHECK("set/test/clear affect exactly one bit", roundtrip);

	/* Bit ordering must be little-endian within each byte, because the
	 * bitmap is shared with the kernel module on disk. */
	memset(bm, 0, sizeof(bm));
	dmr_set_bit(bm, 0);
	CHECK_U64("bit 0 sets byte0 lsb", 0x01, bm[0]);
	memset(bm, 0, sizeof(bm));
	dmr_set_bit(bm, 7);
	CHECK_U64("bit 7 sets byte0 msb", 0x80, bm[0]);
	memset(bm, 0, sizeof(bm));
	dmr_set_bit(bm, 8);
	CHECK_U64("bit 8 sets byte1 lsb", 0x01, bm[1]);
	CHECK_U64("bit 8 leaves byte0 clear", 0x00, bm[0]);

	/* Clearing an already-clear bit and setting twice must be idempotent. */
	memset(bm, 0, sizeof(bm));
	dmr_set_bit(bm, 42);
	dmr_set_bit(bm, 42);
	CHECK("double set is idempotent", dmr_test_bit(bm, 42));
	dmr_clear_bit(bm, 42);
	dmr_clear_bit(bm, 42);
	CHECK("double clear is idempotent", !dmr_test_bit(bm, 42));
}

/* ------------------------------------------------------------------ */
/* Block/sector conversions                                            */
/* ------------------------------------------------------------------ */

static void test_conversions(void)
{
	printf("block/sector conversions\n");

	CHECK_U64("block size is 4KiB", 4096, DMR_BLOCK_SIZE);
	CHECK_U64("block is 8 x 512b sectors", 8, DMR_BLOCK_SECTORS);

	CHECK_U64("blk2sect(0)", 0, dmr_blk2sect(0));
	CHECK_U64("blk2sect(1)", 8, dmr_blk2sect(1));
	CHECK_U64("blk2sect(1024)", 8192, dmr_blk2sect(1024));

	CHECK_U64("sect2blk(0)", 0, dmr_sect2blk(0));
	CHECK_U64("sect2blk(8)", 1, dmr_sect2blk(8));
	CHECK_U64("sect2blk(15) truncates", 1, dmr_sect2blk(15));
	CHECK_U64("sect2blk(8192)", 1024, dmr_sect2blk(8192));

	/* Round trip over a range of values. */
	bool rt = true;
	for (__u64 b = 0; b < 100000; b += 997) {
		if (dmr_sect2blk(dmr_blk2sect(b)) != b)
			rt = false;
	}
	CHECK("sect2blk(blk2sect(b)) == b", rt);

	/* Must not overflow for large 64-bit device capacities (e.g. 32 TiB). */
	__u64 big_blocks = (32ULL << 40) / DMR_BLOCK_SIZE;
	CHECK_U64("blk2sect handles 32TiB", (32ULL << 40) / 512,
		  dmr_blk2sect(big_blocks));

	CHECK_U64("DIV_ROUND_UP exact", 4, DIV_ROUND_UP(8, 2));
	CHECK_U64("DIV_ROUND_UP rounds up", 5, DIV_ROUND_UP(9, 2));
	CHECK_U64("DIV_ROUND_UP of zero", 0, DIV_ROUND_UP(0, 2));
}

/* ------------------------------------------------------------------ */
/* Superblock magic                                                    */
/* ------------------------------------------------------------------ */

static void test_magic(void)
{
	printf("superblock magic\n");

	/*
	 * dm-rtier deliberately uses a different magic from dm-zoned so the
	 * two targets reject each other's metadata. Pin both the value and
	 * the fact that it is NOT the dm-zoned one.
	 */
	CHECK_U64("DMR_MAGIC is 'RTIR'", 0x52544952u, DMR_MAGIC);
	CHECK("DMR_MAGIC differs from dm-zoned 'DZBD'",
	      DMR_MAGIC != 0x445a4244u);
	CHECK_U64("metadata version is 1", 1, DMR_META_VER);
	CHECK_U64("DMR_CKPT_MAGIC is 'RTCK'", 0x5254434bu, DMR_CKPT_MAGIC);
	CHECK("checkpoint magic differs from the superblock magic",
	      DMR_CKPT_MAGIC != DMR_MAGIC);
}

/* ------------------------------------------------------------------ */
/* Zone classification                                                 */
/* ------------------------------------------------------------------ */

static struct blk_zone mkzone(__u64 start, __u64 len, __u64 wp,
			      __u8 type, __u8 cond)
{
	struct blk_zone z;

	memset(&z, 0, sizeof(z));
	z.start = start;
	z.len = len;
	z.wp = wp;
	z.type = type;
	z.cond = cond;
	return z;
}

static void test_zone_predicates(void)
{
	struct blk_zone conv, seq, seqpref, unknown;
	struct dmr_dev dev_single, dev_multi;

	printf("zone classification\n");

	conv    = mkzone(0, 1024, 0, BLK_ZONE_TYPE_CONVENTIONAL,
			 BLK_ZONE_COND_NOT_WP);
	seq     = mkzone(0, 1024, 0, BLK_ZONE_TYPE_SEQWRITE_REQ,
			 BLK_ZONE_COND_EMPTY);
	seqpref = mkzone(0, 1024, 0, BLK_ZONE_TYPE_SEQWRITE_PREF,
			 BLK_ZONE_COND_EMPTY);
	unknown = mkzone(0, 1024, (__u64)-1, BLK_ZONE_TYPE_UNKNOWN,
			 BLK_ZONE_COND_NOT_WP);

	CHECK("conventional zone is conv", dmr_zone_conv(&conv));
	CHECK("conventional zone is not seq req", !dmr_zone_seq_req(&conv));
	CHECK("seq req zone is seq req", dmr_zone_seq_req(&seq));
	CHECK("seq pref zone is seq pref", dmr_zone_seq_pref(&seqpref));
	CHECK("conv counts as random", dmr_zone_rnd(&conv));
	CHECK("seq pref counts as random", dmr_zone_rnd(&seqpref));
	CHECK("seq req is not random", !dmr_zone_rnd(&seq));
	CHECK("unknown zone is unknown", dmr_zone_unknown(&unknown));

	/*
	 * Software sequential zones: a conventional zone other than zone 0
	 * is part of the sequential pool (RTIER_SEQ_SOFT) but random-writable;
	 * zone 0 stays conventional (rnd). dmr_zone_is_soft_seq /
	 * dmr_zone_is_any_seq / dmr_zone_is_hw_seq mirror the kernel's
	 * rtier_is_seq_soft / rtier_is_any_seq / rtier_is_seq.
	 */
	memset(&dev_multi, 0, sizeof(dev_multi));
	dev_multi.nr_bdev = 2;
	dev_multi.zone_nr_sectors = 1024;

	/* zone 0 (start 0): conventional -> rnd, NOT soft seq. */
	CHECK("zone 0 conv is not soft seq",
	      !dmr_zone_is_soft_seq(&dev_multi, &conv));
	CHECK("zone 0 conv is not any-seq",
	      !dmr_zone_is_any_seq(&dev_multi, &conv));
	/* zone 1 (start 1024): conventional -> soft seq, any-seq, NOT hw seq. */
	CHECK("zone 1 conv is soft seq",
	      dmr_zone_is_soft_seq(&dev_multi,
				   &(struct blk_zone){ .start = 1024,
						       .type = BLK_ZONE_TYPE_CONVENTIONAL }));
	CHECK("zone 1 conv is any-seq",
	      dmr_zone_is_any_seq(&dev_multi,
				  &(struct blk_zone){ .start = 1024,
						      .type = BLK_ZONE_TYPE_CONVENTIONAL }));
	CHECK("zone 1 conv is not hw seq",
	      !dmr_zone_is_hw_seq(&dev_multi,
				  &(struct blk_zone){ .start = 1024,
						      .type = BLK_ZONE_TYPE_CONVENTIONAL }));
	CHECK("seq req is any-seq", dmr_zone_is_any_seq(&dev_multi, &seq));
	CHECK("seq req is hw seq", dmr_zone_is_hw_seq(&dev_multi, &seq));
	CHECK("seq pref is any-seq", dmr_zone_is_any_seq(&dev_multi, &seqpref));
	CHECK("seq pref is hw seq", dmr_zone_is_hw_seq(&dev_multi, &seqpref));

	CHECK("empty cond detected", dmr_zone_empty(&seq));
	CHECK("full cond detected",
	      dmr_zone_full(&(struct blk_zone){ .cond = BLK_ZONE_COND_FULL }));
	CHECK("empty is not full", !dmr_zone_full(&seq));

	/*
	 * dmr_zone_is_cache() depends on the target layout: with several
	 * devices the cache zones are the emulated ones on the regular
	 * device (reported as "unknown"), otherwise random zones are used.
	 */
	memset(&dev_single, 0, sizeof(dev_single));
	dev_single.nr_bdev = 1;
	memset(&dev_multi, 0, sizeof(dev_multi));
	dev_multi.nr_bdev = 2;

	CHECK("single-device: conv zone is cache",
	      dmr_zone_is_cache(&dev_single, &conv));
	CHECK("single-device: seq zone is not cache",
	      !dmr_zone_is_cache(&dev_single, &seq));
	CHECK("multi-device: unknown zone is cache",
	      dmr_zone_is_cache(&dev_multi, &unknown));
	CHECK("multi-device: conv zone is not cache",
	      !dmr_zone_is_cache(&dev_multi, &conv));

	CHECK_U64("zone accessors: start", 4096,
		  dmr_zone_sector(&(struct blk_zone){ .start = 4096 }));
	CHECK_U64("zone accessors: length", 1024, dmr_zone_length(&conv));
}

/* ------------------------------------------------------------------ */
/* Write pointer normalisation (regression: heap overflow)             */
/* ------------------------------------------------------------------ */

static void test_wp_block(void)
{
	struct dmr_dev dev;
	struct blk_zone z;
	const __u64 zone_sectors = 131072;	/* 64 MiB zones */
	const size_t zone_blocks = 16384;

	printf("write pointer normalisation\n");

	memset(&dev, 0, sizeof(dev));
	dev.nr_bdev = 1;
	dev.zone_nr_sectors = zone_sectors;
	dev.zone_nr_blocks = zone_blocks;

	/* Empty zone: wp at the start of the zone. */
	z = mkzone(zone_sectors, zone_sectors, zone_sectors,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_EMPTY);
	CHECK_U64("empty zone -> 0 blocks", 0, dmr_zone_wp_block(&dev, &z));

	/* Partially written zone: 100 blocks in. */
	z = mkzone(zone_sectors, zone_sectors,
		   zone_sectors + dmr_blk2sect(100),
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_IMP_OPEN);
	CHECK_U64("open zone -> written blocks", 100,
		  dmr_zone_wp_block(&dev, &z));

	/*
	 * Full zone. The kernel reports ULLONG_MAX as the write pointer for
	 * zones that have none, so "wp - start" would produce a huge value.
	 * A full zone is entirely written, so the answer is the zone size.
	 */
	z = mkzone(zone_sectors, zone_sectors, (__u64)-1,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_FULL);
	CHECK_U64("full zone -> zone_nr_blocks", zone_blocks,
		  dmr_zone_wp_block(&dev, &z));

	/* Read-only and offline zones also report an invalid wp. */
	z = mkzone(zone_sectors, zone_sectors, (__u64)-1,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_READONLY);
	CHECK_U64("read-only zone -> 0", 0, dmr_zone_wp_block(&dev, &z));

	z = mkzone(zone_sectors, zone_sectors, (__u64)-1,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_OFFLINE);
	CHECK_U64("offline zone -> 0", 0, dmr_zone_wp_block(&dev, &z));

	/* Conventional zones have no write pointer either. */
	z = mkzone(0, zone_sectors, (__u64)-1, BLK_ZONE_TYPE_CONVENTIONAL,
		   BLK_ZONE_COND_NOT_WP);
	CHECK_U64("conventional zone -> 0", 0, dmr_zone_wp_block(&dev, &z));

	/* A write pointer below the zone start is nonsense; must not wrap. */
	z = mkzone(zone_sectors * 2, zone_sectors, zone_sectors,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_IMP_OPEN);
	CHECK_U64("wp before zone start -> 0", 0,
		  dmr_zone_wp_block(&dev, &z));

	/* A wp past the end of the zone must be clamped, never over-run. */
	z = mkzone(zone_sectors, zone_sectors,
		   zone_sectors + dmr_blk2sect(zone_blocks * 4),
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_IMP_OPEN);
	CHECK_U64("wp past zone end is clamped", zone_blocks,
		  dmr_zone_wp_block(&dev, &z));

	/*
	 * The exact case that crashed: a full zone at a non-zero offset with
	 * the ULLONG_MAX sentinel. Before the fix this produced 4294852607,
	 * which was then used to index a 4096 byte bitmap.
	 */
	z = mkzone(0xe0000, zone_sectors, 0xffffffffffffffffULL,
		   BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_FULL);
	CHECK("regression: full zone result is within bitmap bounds",
	      dmr_zone_wp_block(&dev, &z) <= zone_blocks);
	CHECK_U64("regression: full zone at offset -> zone_nr_blocks",
		  zone_blocks, dmr_zone_wp_block(&dev, &z));

	/* Every zone condition must yield an in-bounds result. */
	bool in_bounds = true;
	__u8 conds[] = {
		BLK_ZONE_COND_NOT_WP, BLK_ZONE_COND_EMPTY,
		BLK_ZONE_COND_IMP_OPEN, BLK_ZONE_COND_EXP_OPEN,
		BLK_ZONE_COND_CLOSED, BLK_ZONE_COND_READONLY,
		BLK_ZONE_COND_FULL, BLK_ZONE_COND_OFFLINE,
	};
	for (size_t i = 0; i < sizeof(conds) / sizeof(conds[0]); i++) {
		__u64 wps[] = { 0, zone_sectors, (__u64)-1,
				zone_sectors + 7, 0xffffffffffff0000ULL };

		for (size_t j = 0; j < sizeof(wps) / sizeof(wps[0]); j++) {
			z = mkzone(zone_sectors, zone_sectors, wps[j],
				   BLK_ZONE_TYPE_SEQWRITE_REQ, conds[i]);
			if (dmr_zone_wp_block(&dev, &z) > zone_blocks)
				in_bounds = false;
		}
	}
	CHECK("all cond/wp combinations stay in bounds", in_bounds);
}

/* ------------------------------------------------------------------ */
/* Multi-device address mapping                                        */
/* ------------------------------------------------------------------ */

static void test_addr_mapping(void)
{
	struct dmr_block_dev bdev[2];
	struct dmr_dev dev;
	struct dmr_block_dev *found;
	__u64 out;

	printf("multi-device address mapping\n");

	memset(bdev, 0, sizeof(bdev));
	memset(&dev, 0, sizeof(dev));

	/*
	 * Zoned (SMR) device first in the global address space (block offset 0),
	 * regular (SSD) device after it. The device array is still ordered
	 * regular-first, so the mapping functions must pick the device with the
	 * largest block_offset <= the address, not the first array hit.
	 */
	bdev[0].type = DMR_TYPE_REGULAR;
	bdev[0].block_offset = 8;		/* 8 blocks == 64 sectors */
	bdev[0].capacity = 1048576;		/* 512 MiB in sectors */
	bdev[1].type = DMR_TYPE_ZONED_HM;
	bdev[1].block_offset = 0;
	bdev[1].capacity = 4194304;

	dev.bdev = bdev;
	dev.nr_bdev = 2;
	dev.zone_nr_blocks = 16384;
	dev.zone_nr_sectors = 131072;

	found = dmr_sector_to_bdev(&dev, 0, &out);
	CHECK("sector 0 maps to the zoned device", found == &bdev[1]);
	CHECK_U64("sector 0 offset within device", 0, out);

	found = dmr_sector_to_bdev(&dev, 32, &out);
	CHECK("sector before boundary maps to the zoned device",
	      found == &bdev[1]);
	CHECK_U64("offset preserved below boundary", 32, out);

	/* block_offset 8 blocks == 64 sectors is where the SSD starts. */
	found = dmr_sector_to_bdev(&dev, 64, &out);
	CHECK("sector at boundary maps to the regular device", found == &bdev[0]);
	CHECK_U64("offset rebased at boundary", 0, out);

	found = dmr_sector_to_bdev(&dev, 128, &out);
	CHECK("sector past boundary maps to the regular device",
	      found == &bdev[0]);
	CHECK_U64("offset rebased past boundary", 64, out);

	found = dmr_block_to_bdev(&dev, 0, &out);
	CHECK("block 0 maps to the zoned device", found == &bdev[1]);
	CHECK_U64("block 0 offset", 0, out);

	found = dmr_block_to_bdev(&dev, 7, &out);
	CHECK("block just below boundary maps to the zoned device",
	      found == &bdev[1]);
	CHECK_U64("block 7 offset", 7, out);

	found = dmr_block_to_bdev(&dev, 8, &out);
	CHECK("block 8 maps to the regular device", found == &bdev[0]);
	CHECK_U64("block 8 rebased", 0, out);

	CHECK_U64("block_zone_id block 0", 0, dmr_block_zone_id(&dev, 0));
	CHECK_U64("block_zone_id last block of zone 0", 0,
		  dmr_block_zone_id(&dev, 16383));
	CHECK_U64("block_zone_id first block of zone 1", 1,
		  dmr_block_zone_id(&dev, 16384));

	/* Single-device layout: everything resolves to device 0. */
	{
		struct dmr_block_dev one_bdev;
		struct dmr_dev one;

		memset(&one_bdev, 0, sizeof(one_bdev));
		memset(&one, 0, sizeof(one));
		one_bdev.block_offset = 0;
		one.bdev = &one_bdev;
		one.nr_bdev = 1;
		found = dmr_sector_to_bdev(&one, 999999, &out);
		CHECK("single device resolves any sector", found == &one_bdev);
		CHECK_U64("single device offset is identity", 999999, out);
	}
}

/* ------------------------------------------------------------------ */
/* Runt zone classification and quantized address mapping              */
/* ------------------------------------------------------------------ */

static void test_runt_zones(void)
{
	struct dmr_block_dev bdev[2];
	struct dmr_dev dev;
	struct blk_zone full_seq, runt_seq, ssd_runt, ro, offline, conv;
	struct blk_zone zz;
	const __u64 zone_sectors = 131072;	/* 64 MiB zones */
	const size_t zone_blocks = 16384;

	printf("runt zone classification\n");

	memset(bdev, 0, sizeof(bdev));
	memset(&dev, 0, sizeof(dev));

	/*
	 * SMR (zoned) first in the global space: 200 MiB, so 4 zones with the
	 * last one a runt (8 MiB). The SSD follows at block offset
	 * 4 * zone_nr_blocks and is 300 MiB, so its last (emulated) zone is
	 * also a runt. This is the layout runt support must handle.
	 */
	bdev[1].type = DMR_TYPE_ZONED_HM;
	bdev[1].block_offset = 0;
	bdev[1].capacity = 409600;		/* 200 MiB in sectors */
	bdev[1].nr_zones = 4;
	bdev[1].runt_sectors = 16384;		/* 8 MiB */

	bdev[0].type = DMR_TYPE_REGULAR;
	bdev[0].block_offset = 4 * zone_blocks;	/* 65536 blocks */
	bdev[0].capacity = 614400;		/* 300 MiB in sectors */
	bdev[0].nr_zones = 5;
	bdev[0].runt_sectors = 90112;

	dev.bdev = bdev;
	dev.nr_bdev = 2;
	dev.zone_nr_sectors = zone_sectors;
	dev.zone_nr_blocks = zone_blocks;

	/* Full-size sequential zone on the SMR. */
	full_seq = mkzone(2 * zone_sectors, zone_sectors, 2 * zone_sectors,
			  BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_EMPTY);
	CHECK("full zone is not runt", !dmr_zone_is_runt(&dev, &full_seq));
	CHECK("full zone is usable", dmr_zone_is_usable(&dev, &full_seq));

	/* SMR runt zone: short and EMPTY (the real null_blk shape). */
	runt_seq = mkzone(3 * zone_sectors, 16384, 3 * zone_sectors,
			  BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_EMPTY);
	CHECK("short last zone is runt", dmr_zone_is_runt(&dev, &runt_seq));
	CHECK("SMR runt zone is not usable", !dmr_zone_is_usable(&dev, &runt_seq));

	/* The SSD's emulated runt still counts as usable. */
	ssd_runt = mkzone(8 * zone_sectors, 90112, (__u64)-1,
			  BLK_ZONE_TYPE_UNKNOWN, BLK_ZONE_COND_NOT_WP);
	CHECK("SSD runt is detected as runt", dmr_zone_is_runt(&dev, &ssd_runt));
	CHECK("SSD runt still counts as usable", dmr_zone_is_usable(&dev, &ssd_runt));

	/* Read-only and offline zones are never usable. */
	ro = mkzone(zone_sectors, zone_sectors, (__u64)-1,
		    BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_READONLY);
	offline = mkzone(zone_sectors, zone_sectors, (__u64)-1,
			 BLK_ZONE_TYPE_SEQWRITE_REQ, BLK_ZONE_COND_OFFLINE);
	CHECK("read-only zone is not usable", !dmr_zone_is_usable(&dev, &ro));
	CHECK("offline zone is not usable", !dmr_zone_is_usable(&dev, &offline));

	CHECK("healthy zone health is OK",
	      dmr_zone_health(&full_seq) == DMR_ZONE_HEALTH_OK);
	CHECK("read-only zone health is a warning",
	      dmr_zone_health(&ro) == DMR_ZONE_HEALTH_READONLY);
	CHECK("offline zone health is an error",
	      dmr_zone_health(&offline) == DMR_ZONE_HEALTH_OFFLINE);
	/* Conventional full-size zone is usable. */
	conv = mkzone(0, zone_sectors, (__u64)-1, BLK_ZONE_TYPE_CONVENTIONAL,
		      BLK_ZONE_COND_NOT_WP);
	CHECK("conventional zone is not runt", !dmr_zone_is_runt(&dev, &conv));
	CHECK("conventional zone is usable", dmr_zone_is_usable(&dev, &conv));

	/* The runt still occupies a whole zone slot in the address space. */
	{
		struct dmr_block_dev *found;
		__u64 out, total = 0;
		unsigned int z;
		int i;

		for (z = 0; z < 4; z++) {
			memset(&zz, 0, sizeof(zz));
			zz.start = z * zone_sectors;
			CHECK_U64("SMR zone id equals its local index", z,
				  dmr_zone_id(&dev, &zz));
		}

		/* A sector in the gap between the real SMR end and the SSD
		 * offset still resolves to the zoned device (never NULL). */
		found = dmr_sector_to_bdev(&dev, 3 * zone_sectors + 16384 + 10000,
					   &out);
		CHECK("a gap sector resolves to the zoned device",
		      found == &bdev[1]);
		found = dmr_sector_to_bdev(&dev, 4 * zone_sectors, &out);
		CHECK("the SSD offset resolves to the SSD", found == &bdev[0]);
		CHECK_U64("the SSD offset rebases to local 0", 0, out);

		/* Quantized invariant: Σ nr_zones × zone_nr_blocks is exactly
		 * bdev[0].block_offset + bdev[0].nr_zones × zone_nr_blocks. */
		for (i = 0; i < dev.nr_bdev; i++)
			total += (__u64)dev.bdev[i].nr_zones * dev.zone_nr_blocks;
		CHECK_U64("the quantized space covers both devices",
			  bdev[0].block_offset +
			  (__u64)bdev[0].nr_zones * dev.zone_nr_blocks, total);
		CHECK_U64("the SSD offset is zone aligned", 0,
			  bdev[0].block_offset % dev.zone_nr_blocks);
	}
}

/* ------------------------------------------------------------------ */
/* CRC                                                                 */
/* ------------------------------------------------------------------ */

static void test_crc(void)
{
	__u8 buf[64];
	__u32 a, b;

	printf("crc32\n");

	memset(buf, 0, sizeof(buf));
	a = dmr_crc32(0, buf, sizeof(buf));
	b = dmr_crc32(0, buf, sizeof(buf));
	CHECK("crc is deterministic", a == b);

	buf[0] = 1;
	b = dmr_crc32(0, buf, sizeof(buf));
	CHECK("crc changes with content", a != b);

	/* Single bit flip anywhere must change the result. */
	bool sensitive = true;
	for (unsigned int bit = 0; bit < sizeof(buf) * 8; bit++) {
		memset(buf, 0, sizeof(buf));
		__u32 base = dmr_crc32(0, buf, sizeof(buf));
		dmr_set_bit(buf, bit);
		if (dmr_crc32(0, buf, sizeof(buf)) == base)
			sensitive = false;
	}
	CHECK("crc detects every single-bit flip", sensitive);

	/* Length must matter, and the seed must be honoured. */
	memset(buf, 0xa5, sizeof(buf));
	CHECK("crc depends on length",
	      dmr_crc32(0, buf, 32) != dmr_crc32(0, buf, 64));
	CHECK("crc depends on seed",
	      dmr_crc32(0, buf, 64) != dmr_crc32(1, buf, 64));

	/* Zero length must return the seed unchanged. */
	CHECK_U64("crc of empty buffer returns seed", 0x1234u,
		  dmr_crc32(0x1234u, buf, 0));
}

static void test_reclaim_hwm(void)
{
	printf("reclaim cache free hwm gate\n");

	/*
	 * rtier_reclaim_hwm_norm() / rtier_reclaim_gated() come from
	 * dm-rtier-reclaim-hwm.h, which is the exact code the kernel
	 * module runs (both reclaim decision points and the tier status
	 * getter), so these tests exercise the real gate arithmetic
	 * without root.
	 */
	CHECK_U64("norm passes values up to 100 through", 1,
		  rtier_reclaim_hwm_norm(1));
	CHECK_U64("norm passes 30 through", 30,
		  rtier_reclaim_hwm_norm(30));
	CHECK_U64("norm passes 60 through", 60,
		  rtier_reclaim_hwm_norm(60));
	CHECK_U64("norm passes 100 through", 100,
		  rtier_reclaim_hwm_norm(100));
	CHECK_U64("norm clamps 101 to 100", 100,
		  rtier_reclaim_hwm_norm(101));
	CHECK_U64("norm clamps a huge value to 100", 100,
		  rtier_reclaim_hwm_norm(0xffffffffU));

	/* hwm == 0: gate disabled, never blocks - not even at 0% free. */
	CHECK("hwm 0 never gates at 0% free",
	      !rtier_reclaim_gated(0, 0));
	CHECK("hwm 0 never gates at 30% free",
	      !rtier_reclaim_gated(0, 30));
	CHECK("hwm 0 never gates at 100% free",
	      !rtier_reclaim_gated(0, 100));

	/* p_unmap == hwm is gated (the boundary belongs to the gate). */
	CHECK("p_unmap == hwm gates", rtier_reclaim_gated(60, 60));
	CHECK("p_unmap > hwm gates", rtier_reclaim_gated(60, 83));
	CHECK("p_unmap < hwm does not gate", !rtier_reclaim_gated(60, 59));

	/* The documented value table: 1 / 30 / 60 / 100. */
	CHECK("hwm 1 gates at 1% free", rtier_reclaim_gated(1, 1));
	CHECK("hwm 1 does not gate at 0% free",
	      !rtier_reclaim_gated(1, 0));
	CHECK("hwm 30 does not gate at 29% free",
	      !rtier_reclaim_gated(30, 29));
	CHECK("hwm 30 gates at 30% free", rtier_reclaim_gated(30, 30));
	CHECK("hwm 100 gates at 100% free",
	      rtier_reclaim_gated(100, 100));
	CHECK("hwm 100 does not gate at 99% free",
	      !rtier_reclaim_gated(100, 99));

	/* >100 behaves exactly like 100 (clamped, not rejected). */
	CHECK("hwm 101 gates like 100 at 100%",
	      rtier_reclaim_gated(101, 100));
	CHECK("hwm 101 does not gate at 99%",
	      !rtier_reclaim_gated(101, 99));

	/*
	 * The reclaim work heartbeat period (reclaim_heartbeat,
	 * seconds) is clamped to [1, 3600] by rtier_reclaim_heartbeat_norm()
	 * in the same shared header the kernel runs. 0 must clamp to 1
	 * (delay-0 requeue would hot-spin a kworker) and anything above an
	 * hour clamps to 3600.
	 */
	CHECK_U64("heartbeat norm clamps 0 to 1", 1,
		  rtier_reclaim_heartbeat_norm(0));
	CHECK_U64("heartbeat norm passes 1 through", 1,
		  rtier_reclaim_heartbeat_norm(1));
	CHECK_U64("heartbeat norm passes 10 through", 10,
		  rtier_reclaim_heartbeat_norm(10));
	CHECK_U64("heartbeat norm passes 3600 through", 3600,
		  rtier_reclaim_heartbeat_norm(3600));
	CHECK_U64("heartbeat norm clamps 3601 to 3600", 3600,
		  rtier_reclaim_heartbeat_norm(3601));
	CHECK_U64("heartbeat norm clamps huge to 3600", 3600,
		  rtier_reclaim_heartbeat_norm(0xffffffffU));
}

static void test_migrate_dir(void)
{
	printf("migration direction\n");

	/*
	 * rtier_migrate_free_pct() / rtier_migrate_direction() come from
	 * dm-rtier-migrate-dir.h, the exact code the kernel's unified
	 * migration decision runs - both the fast event-driven reclaim
	 * and the slow periodic promote/swap time scales consult it.
	 */
	CHECK_U64("free pct: 0 cache is 0", 0,
		  rtier_migrate_free_pct(3, 0));
	CHECK_U64("free pct: single free zone clamps to 0", 0,
		  rtier_migrate_free_pct(1, 10));
	CHECK_U64("free pct: 0 unmap clamps to 0", 0,
		  rtier_migrate_free_pct(0, 10));
	CHECK_U64("free pct: 5/10 is 50", 50,
		  rtier_migrate_free_pct(5, 10));
	CHECK_U64("free pct: 7/10 is 70", 70,
		  rtier_migrate_free_pct(7, 10));
	CHECK_U64("free pct: full is 100", 100,
		  rtier_migrate_free_pct(10, 10));
	/*
	 * The product must be computed in 64 bits: with a 32-bit multiply
	 * 42949673 * 100 wraps to 4 and the percentage becomes 0. A crafted
	 * on-disk zone size can reach such zone counts.
	 */
	CHECK_U64("free pct: no 32-bit overflow (42949673/100000000)",
		  42, rtier_migrate_free_pct(42949673, 100000000));
	CHECK_U64("free pct: no 32-bit overflow, half free",
		  50, rtier_migrate_free_pct(20000000, 40000000));

	/* reclaim gate off (hwm == 0): always evict, regardless of marks. */
	CHECK("gate off evicts at 0% free",
	      rtier_migrate_direction(0, 0, 70, true) == RTIER_MIGRATE_EVICT);
	CHECK("gate off evicts at 100% free",
	      rtier_migrate_direction(100, 0, 70, true) == RTIER_MIGRATE_EVICT);

	/* free below the reclaim floor -> evict. */
	CHECK("below floor evicts (50 < 60)",
	      rtier_migrate_direction(50, 60, 70, false) == RTIER_MIGRATE_EVICT);
	CHECK("floor-1 evicts (59 < 60)",
	      rtier_migrate_direction(59, 60, 70, false) == RTIER_MIGRATE_EVICT);

	/* free at/above the promote mark -> promote. */
	CHECK("at promote mark promotes (70 >= 70)",
	      rtier_migrate_direction(70, 60, 70, false) == RTIER_MIGRATE_PROMOTE);
	CHECK("above promote mark promotes (90 >= 70)",
	      rtier_migrate_direction(90, 60, 70, false) == RTIER_MIGRATE_PROMOTE);

	/* in-band (floor <= free < promote mark) -> none (swap, phase 2). */
	CHECK("at floor is in-band (60 == 60)",
	      rtier_migrate_direction(60, 60, 70, false) == RTIER_MIGRATE_NONE);
	CHECK("mid-band is in-band (65)",
	      rtier_migrate_direction(65, 60, 70, false) == RTIER_MIGRATE_NONE);
	CHECK("promote mark-1 is in-band (69)",
	      rtier_migrate_direction(69, 60, 70, false) == RTIER_MIGRATE_NONE);

	/* Emergency mode (phase 3): emergency_hwm == 0 disables it. */
	CHECK("emergency 0 disables",
	      !rtier_migrate_emergency(5, 0));
	CHECK("free below the emergency mark is emergency",
	      rtier_migrate_emergency(9, 10));
	CHECK("free at the emergency mark is not emergency",
	      !rtier_migrate_emergency(10, 10));
	CHECK("free above the emergency mark is not emergency",
	      !rtier_migrate_emergency(20, 10));

	/* >100 hwm normalization (2.2: the direction must clamp, matching
	 * the documented ">100 = 100" semantics of the old gates). */
	CHECK_U64("norm passes 60 through", 60, rtier_migrate_hwm_norm(60));
	CHECK_U64("norm passes 100 through", 100, rtier_migrate_hwm_norm(100));
	CHECK_U64("norm clamps 150 to 100", 100, rtier_migrate_hwm_norm(150));
	CHECK_U64("norm keeps 0 (gate-off sentinel)", 0,
		  rtier_migrate_hwm_norm(0));

	/* reclaim_hwm = 150 behaves like 100: free 99 evicts, free 100
	 * does not (promote if >= promote mark). */
	CHECK("reclaim 150 evicts at free 99 (norm 100)",
	      rtier_migrate_direction(99, 150, 70, false) == RTIER_MIGRATE_EVICT);
	CHECK("reclaim 150 does not evict at free 100",
	      rtier_migrate_direction(100, 150, 70, false) != RTIER_MIGRATE_EVICT);

	/* promote_hwm = 150 behaves like 100: free 90 in-band, free 100
	 * promotes. */
	CHECK("promote 150 keeps free 90 in-band (norm 100)",
	      rtier_migrate_direction(90, 20, 150, false) == RTIER_MIGRATE_NONE);
	CHECK("promote 150 promotes at free 100",
	      rtier_migrate_direction(100, 20, 150, false) == RTIER_MIGRATE_PROMOTE);

	/* Swap veto: strict inequality, tie is not worth it.
	 * margin == 0 reproduces the plain "hot > victim"; a non-zero
	 * margin requires the difference to exceed it strictly. */
	CHECK("swap worth margin 0: hot > victim",
	      rtier_migrate_swap_worth(50, 10, 0));
	CHECK("swap worth margin 0: hot == victim is not worth",
	      !rtier_migrate_swap_worth(50, 50, 0));
	CHECK("swap worth margin 0: hot < victim is not worth",
	      !rtier_migrate_swap_worth(10, 50, 0));
	CHECK("swap worth margin 10: diff 40 passes",
	      rtier_migrate_swap_worth(50, 10, 10));
	CHECK("swap worth margin 40: diff 40 is not worth (strict)",
	      !rtier_migrate_swap_worth(50, 10, 40));
	CHECK("swap worth margin 41: diff 40 is not worth",
	      !rtier_migrate_swap_worth(50, 10, 41));
	CHECK("swap worth margin 65535: never worth (disables swap)",
	      !rtier_migrate_swap_worth(65535, 0, 65535));
	CHECK("swap margin norm clamps above 65535",
	      rtier_migrate_swap_margin_norm(70000) == 65535);
	CHECK("swap margin norm passes through 0..65535",
	      rtier_migrate_swap_margin_norm(42) == 42);
}

static void test_status_tier_parse(void)
{
	char buf[256], *tok, *save = NULL;
	struct dmr_status_tier t;
	int rc;

	printf("status tier segment parsing\n");

	/*
	 * dmr_status_parse_tier() comes from dmr_dumpfmt.c, linked into
	 * this binary, so these tests run the exact token parser used by
	 * dmradm --status. The tokenizer state is primed exactly like
	 * the live parser does: one strtok_r() call consumed the "tier"
	 * token, the rest belongs to the segment. The parser hands the
	 * next unconsumed token back through tok.
	 */
#define TIER_SEG(txt)							\
	do {								\
		strcpy(buf, txt);					\
		save = NULL;						\
		tok = strtok_r(buf, " ", &save);			\
		memset(&t, 0, sizeof(t));				\
	} while (0)

	/* Well-formed segments. */
	TIER_SEG("tier hwm 60 free 83 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("gated yes segment parses", rc == 0);
	CHECK_U64("hwm value", 60, t.hwm);
	CHECK_U64("free value", 83, t.free_pct);
	CHECK("gated flag yes", t.gated == true);
	CHECK("no extension on an old kernel", t.weights_seen == false);
	CHECK("hand-back is NULL at end", tok == NULL);

	TIER_SEG("tier hwm 0 free 0 gated no");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("gated no segment parses", rc == 0);
	CHECK_U64("hwm 0 value", 0, t.hwm);
	CHECK("gated flag no", t.gated == false);

	TIER_SEG("tier hwm 100 free 100 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("hwm 100 segment parses", rc == 0);
	CHECK_U64("hwm 100 value", 100, t.hwm);

	/* Byte-accounting extension (newer kernel). */
	TIER_SEG("tier hwm 60 free 83 gated yes cache-weight 100 "
		 "bzone-weight 50 cache-free 1000");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("extension segment parses", rc == 0);
	CHECK("extension seen flag", t.weights_seen == true);
	CHECK_U64("cache-weight value", 100, t.cache_weight);
	CHECK_U64("bzone-weight value", 50, t.bzone_weight);
	CHECK_U64("cache-free value", 1000, t.cache_free);

	/* Preceding segment: the parser must start from the "tier"
	 * token no matter what came before (weight-sum in the real
	 * string). */
	TIER_SEG("weight-sum 12345 tier hwm 60 free 83 gated yes");
	(void)strtok_r(NULL, " ", &save);	/* 12345 */
	tok = strtok_r(NULL, " ", &save);	/* tier */
	(void)tok;
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("tier after weight-sum parses", rc == 0);
	CHECK_U64("hwm after weight-sum", 60, t.hwm);

	/* Hand-back: the next segment token survives the parse. */
	TIER_SEG("tier hwm 60 free 83 gated yes cache-weight 1 "
		 "bzone-weight 2 cache-free 3 promote scans 0");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("extension before promote parses", rc == 0);
	CHECK("hand-back is the promote token",
	      tok && strcmp(tok, "promote") == 0);

	/* Truncated segments: tokens run out -> absent (rc 1). */
	TIER_SEG("tier");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK_U64("bare tier token is absent, not an error", 1, rc);

	TIER_SEG("tier hwm 60");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK_U64("missing free fields are absent", 1, rc);

	TIER_SEG("tier hwm 60 free 83 gated");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK_U64("missing gated value is absent", 1, rc);

	TIER_SEG("tier hwm 60 free 83 gated yes cache-weight 1");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK_U64("truncated extension is absent", 1, rc);

	/* Malformed segments: hard parse errors (rc -1). */
	TIER_SEG("tier hmw 60 free 83 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("typo in hwm keyword fails", rc == -1);

	TIER_SEG("tier hwm sixty free 83 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("non-numeric hwm fails", rc == -1);

	TIER_SEG("tier hwm 60 free x83 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("non-numeric free fails", rc == -1);

	TIER_SEG("tier hwm 60 free 83 gated maybe");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("unknown gated value fails", rc == -1);

	TIER_SEG("tier hwm 60 gated yes");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("missing free keyword fails", rc == -1);

	TIER_SEG("tier hwm 60 free 83 gated yes cache-weight 1 "
		 "bz-weight 2 cache-free 3");
	rc = dmr_status_parse_tier(&save, &tok, &t);
	CHECK("typo in extension label fails", rc == -1);

#undef TIER_SEG
}

static void test_status_promote_parse(void)
{
	char buf[768], *save = NULL, *tok = NULL;
	struct dmr_status_promote p;
	int rc;

	printf("status promote segment parsing\n");

#define PROMO_SEG(txt)							\
	do {								\
		strcpy(buf, txt);					\
		save = NULL;						\
		(void)strtok_r(buf, " ", &save);			\
		memset(&p, 0, sizeof(p));				\
	} while (0)

	/* Old kernel format: base fields only, no extension. */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("old-format promote parses", rc == 0);
	CHECK_U64("scans value", 1, p.scans);
	CHECK_U64("moved value", 2, p.moved);
	CHECK_U64("ghost value", 3, p.ghost);
	CHECK_U64("submits value", 4, p.submits);
	CHECK_U64("retries value", 5, p.retries);
	CHECK_U64("aborts value", 6, p.aborts);
	CHECK_U64("cooldowns value", 7, p.cooldowns);
	CHECK_U64("gated value", 8, p.gated);
	CHECK_U64("alloc_fail value", 9, p.alloc_fail);
	CHECK_U64("heat-sum value", 10, p.heat_sum);
	CHECK("eff-ghost on", p.eff_ghost == true);
	CHECK("eff-heat off", p.eff_heat == false);
	CHECK("eff-gate open", p.gate_open == true);
	CHECK("degraded no", p.degraded == false);
	CHECK("no extension on an old kernel", p.ext_seen == false);

	/* Old-format promote followed by shadow-obs: the parser must hand
	 * the next segment token back so the caller finds shadow-obs
	 * (regression: the old parser consumed the segment header in its
	 * extension peek, so the caller advanced past "reads" and every
	 * following segment was silently dropped). */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "shadow-obs reads 5 writes 6 discards 7");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("old-format promote hands the next token back", rc == 0);
	CHECK("the next token is shadow-obs", tok != NULL &&
	      strcmp(tok, "shadow-obs") == 0);
	{
		struct dmr_status_shadow_obs o;

		memset(&o, 0, sizeof(o));
		rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
		CHECK("shadow-obs parses after old-format promote", rc == 0);
		CHECK_U64("shadow-obs reads", 5, o.reads);
		CHECK_U64("shadow-obs writes", 6, o.writes);
		CHECK_U64("shadow-obs discards", 7, o.discards);
	}

	/* New kernel format: full append-only tail. */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("new-format promote parses", rc == 0);
	CHECK("extension seen flag", p.ext_seen == true);
	CHECK_U64("queued value", 1, p.queued);
	CHECK_U64("resident value", 2, p.resident);
	CHECK_U64("gave-up value", 3, p.gave_up);
	CHECK_U64("promote-err value", 4, p.promote_err);
	CHECK_U64("ghost-drops value", 5, p.ghost_drops);
	CHECK_U64("drained value", 6, p.drained);
	CHECK_U64("gated-scan value", 7, p.gated_scan);
	CHECK("suspended yes", p.suspended == true);

	/* Observability-gap extension: batch-enq-fail +
	 * ghost-hit-promoting/cooldown, inserted between suspended and
	 * heat-hist (append-only tail). */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "batch-enq-fail 11 ghost-hit-promoting 12 "
		  "ghost-hit-cooldown 13");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("observability-extension promote parses", rc == 0);
	CHECK("observability extension seen flag", p.enq_ext_seen == true);
	CHECK_U64("batch-enq-fail value", 11, p.batch_enq_fail);
	CHECK_U64("ghost-hit-promoting value", 12, p.ghost_hit_promoting);
	CHECK_U64("ghost-hit-cooldown value", 13, p.ghost_hit_cooldown);

	/* New counters chained before heat-hist: the heat extension must
	 * still parse and hand the next segment back. */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "batch-enq-fail 11 ghost-hit-promoting 12 "
		  "ghost-hit-cooldown 13 "
		  "heat-hist" HEAT_HIST_64 " "
		  "heat-top 3:99 shadow-obs reads 0 writes 0 discards 0");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("observability+heat promote parses", rc == 0);
	CHECK("heat extension follows observability extension",
	      p.heat_ext_seen == true);
	CHECK_U64("chained heat-hist[63]", 32, p.heat_hist[63]);
	CHECK("chained hand-back is shadow-obs", tok &&
	      strcmp(tok, "shadow-obs") == 0);

	/* Truncated new counter -> absent (rc 1). */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "batch-enq-fail 11 ghost-hit-promoting");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK_U64("truncated observability extension is absent", 1, rc);

	/* Malformed new-counter label -> hard error (rc -1). */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "batch-enq-fail 11 ghost-hit-promoting 12 "
		  "ghost-hit-cool 13");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("unknown observability label fails", rc == -1);

	/* Heat extension: heat-hist (64 values) + heat-top pairs,
	 * followed by the shadow-obs segment (hand-back). */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "heat-hist" HEAT_HIST_64 " "
		  "heat-top 3:99 7:55 shadow-obs reads 0 writes 0 discards 0");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("heat-extension promote parses", rc == 0);
	CHECK("heat extension seen flag", p.heat_ext_seen == true);
	CHECK_U64("heat-hist[0]", 1, p.heat_hist[0]);
	CHECK_U64("heat-hist[63]", 32, p.heat_hist[63]);
	CHECK_U64("heat-top count", 2, p.heat_top_nr);
	CHECK_U64("heat-top[0] chunk", 3, p.heat_top[0].chunk);
	CHECK_U64("heat-top[0] heat", 99, p.heat_top[0].heat);
	CHECK_U64("heat-top[1] chunk", 7, p.heat_top[1].chunk);
	CHECK_U64("heat-top[1] heat", 55, p.heat_top[1].heat);
	CHECK("heat hand-back is the next segment token", tok &&
	      strcmp(tok, "shadow-obs") == 0);

	/* 16-pair boundary: the loop must consume the
	 * terminator token after filling all 16 slots, so the next segment
	 * survives instead of being silently dropped. */
	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended yes "
		  "heat-hist" HEAT_HIST_64 " "
		  "heat-top 0:1 1:2 2:3 3:4 4:5 5:6 6:7 7:8 "
		  "8:9 9:10 10:11 11:12 12:13 13:14 14:15 15:16 "
		  "shadow-obs reads 0 writes 0 discards 0");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("16-pair heat-top parses", rc == 0);
	CHECK_U64("16-pair heat-top count", 16, p.heat_top_nr);
	CHECK_U64("16-pair heat-top[15] chunk", 15, p.heat_top[15].chunk);
	CHECK_U64("16-pair heat-top[15] heat", 16, p.heat_top[15].heat);
	CHECK("16-pair hand-back is the next segment token", tok &&
	      strcmp(tok, "shadow-obs") == 0);

	/* Truncated: tokens run out -> absent (rc 1). */
	PROMO_SEG("promote scans 1 moved 2");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK_U64("truncated base is absent", 1, rc);

	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK_U64("truncated extension is absent", 1, rc);

	/* Malformed: hard parse errors (rc -1). */
	PROMO_SEG("promote scans x moved 2 ghost 3");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("non-numeric counter fails", rc == -1);

	PROMO_SEG("promote scans 1 moved 2 ghost 3 submits 4 retries 5 "
		  "aborts 6 cooldowns 7 gated 8 alloc_fail 9 heat-sum 10 "
		  "eff-ghost on eff-heat off eff-gate open degraded no "
		  "queued 1 resident 2 gave-up 3 promote-err 4 "
		  "ghost-drops 5 drained 6 gated-scan 7 suspended maybe");
	rc = dmr_status_parse_promote(&save, &tok, &p);
	CHECK("unknown suspended value fails", rc == -1);

#undef PROMO_SEG
}

static void test_status_shadow_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_shadow_obs o;
	struct dmr_status_shadow s;
	int rc;

	printf("status shadow segment parsing\n");

#define SHADOW_SEG(txt)							\
	do {								\
		strcpy(buf, txt);					\
		save = NULL;						\
		tok = strtok_r(buf, " ", &save);			\
		memset(&o, 0, sizeof(o));				\
		memset(&s, 0, sizeof(s));				\
	} while (0)

	/* Well-formed shadow-obs (with smr-reads/smr-writes). */
	SHADOW_SEG("shadow-obs reads 1 writes 2 discards 3 "
		   "smr-reads 4 smr-writes 5");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK("shadow-obs parses", rc == 0);
	CHECK_U64("obs reads value", 1, o.reads);
	CHECK_U64("obs writes value", 2, o.writes);
	CHECK_U64("obs discards value", 3, o.discards);
	CHECK_U64("smr reads value", 4, o.smr_reads);
	CHECK_U64("smr writes value", 5, o.smr_writes);
	CHECK("miss denominator is available in the new format", o.misses_seen);
	CHECK("shadow-obs hand-back is NULL at end", tok == NULL);

	/* Old-format shadow-obs (no smr tokens): still parses. */
	SHADOW_SEG("shadow-obs reads 1 writes 2 discards 3");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK("old-format shadow-obs parses", rc == 0);
	CHECK_U64("old-format smr reads stays 0", 0, o.smr_reads);
	CHECK_U64("old-format smr writes stays 0", 0, o.smr_writes);
	CHECK("old-format miss denominator is unavailable", !o.misses_seen);
	CHECK("old-format hand-back is NULL at end", tok == NULL);

	/* shadow-obs followed by the shadow segment: the hand-back must
	 * preserve the "shadow" token. */
	SHADOW_SEG("shadow-obs reads 1 writes 2 discards 3 "
		   "smr-reads 4 smr-writes 5 shadow held 4 "
		   "evictions 5 invals 6 reaped 7 eff on");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK("shadow-obs before shadow parses", rc == 0);
	CHECK_U64("smr reads before shadow", 4, o.smr_reads);
	CHECK_U64("smr writes before shadow", 5, o.smr_writes);
	CHECK("hand-back is the shadow token",
	      tok && strcmp(tok, "shadow") == 0);
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK("shadow segment after shadow-obs parses", rc == 0);
	CHECK_U64("held value", 4, s.held);
	CHECK_U64("evictions value", 5, s.evictions);
	CHECK_U64("invals value", 6, s.invals);
	CHECK_U64("reaped value", 7, s.reaped);
	CHECK("eff on", s.eff == true);

	/* eff off. */
	SHADOW_SEG("shadow held 0 evictions 0 invals 0 reaped 0 eff off");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK("shadow eff off parses", rc == 0);
	CHECK("eff off", s.eff == false);

	/* Truncated segments: absent (rc 1). */
	SHADOW_SEG("shadow-obs");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK_U64("bare shadow-obs token is absent", 1, rc);

	SHADOW_SEG("shadow-obs reads 1");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK_U64("truncated shadow-obs is absent", 1, rc);

	SHADOW_SEG("shadow held 4 evictions 5");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK_U64("truncated shadow is absent", 1, rc);

	/* Malformed: hard parse errors (rc -1). */
	SHADOW_SEG("shadow-obs read 1 writes 2 discards 3");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK("typo in obs label fails", rc == -1);

	SHADOW_SEG("shadow-obs reads x writes 2 discards 3");
	rc = dmr_status_parse_shadow_obs(&save, &tok, &o);
	CHECK("non-numeric obs value fails", rc == -1);

	SHADOW_SEG("shadow held 4 evictions 5 invals 6 reaped 7 eff maybe");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK("unknown eff value fails", rc == -1);

	SHADOW_SEG("shadow held 4 evictions 5 invals 6 reaped 7");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK_U64("missing eff field is absent", 1, rc);

	/* The shadow segment must hand the next token back so the
	 * bio-path segment after it is still found. */
	SHADOW_SEG("shadow held 4 evictions 5 invals 6 reaped 7 eff on "
		   "bio-path fast 1 slow 2 defer 3 defer-write 4 "
		   "inline_us 5");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK("shadow before bio-path parses", rc == 0);
	CHECK("hand-back is the bio-path token",
	      tok && strcmp(tok, "bio-path") == 0);

	/* The optional poisoned tail must also hand back bio-path. */
	SHADOW_SEG("shadow held 4 evictions 5 invals 6 reaped 7 eff on "
		   "poisoned 2 bio-path fast 1 slow 2 defer 3 "
		   "defer-write 4 inline_us 5");
	rc = dmr_status_parse_shadow(&save, &tok, &s);
	CHECK("shadow with poisoned tail parses", rc == 0);
	CHECK_U64("poisoned value", 2, s.poisoned);
	CHECK("poisoned hand-back is bio-path",
	      tok && strcmp(tok, "bio-path") == 0);

#undef SHADOW_SEG
}

static void test_status_biopath_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_biopath b;
	int rc;

	printf("status bio-path segment parsing\n");

#define BIOPATH_SEG(txt)						\
	do {								\
		strcpy(buf, txt);					\
		save = NULL;						\
		tok = strtok_r(buf, " ", &save);			\
		memset(&b, 0, sizeof(b));				\
	} while (0)

	/* Well-formed segment. */
	BIOPATH_SEG("bio-path fast 1 slow 2 defer 3 defer-write 4 "
		    "inline_us 5");
	rc = dmr_status_parse_biopath(&save, &tok, &b);
	CHECK("bio-path parses", rc == 0);
	CHECK_U64("fast value", 1, b.fast);
	CHECK_U64("slow value", 2, b.slow);
	CHECK_U64("defer value", 3, b.defer);
	CHECK_U64("defer-write value", 4, b.defer_write);
	CHECK_U64("inline_us value", 5, b.inline_us);
	CHECK("bio-path hand-back is NULL at end", tok == NULL);

	/* Truncated segment: absent. */
	BIOPATH_SEG("bio-path fast 1 slow 2");
	rc = dmr_status_parse_biopath(&save, &tok, &b);
	CHECK_U64("truncated bio-path is absent", 1, rc);

	/* Malformed labels and values. */
	BIOPATH_SEG("bio-path fast 1 slw 2 defer 3 defer-write 4 "
		    "inline_us 5");
	rc = dmr_status_parse_biopath(&save, &tok, &b);
	CHECK("typo in bio-path label fails", rc == -1);

	BIOPATH_SEG("bio-path fast x slow 2 defer 3 defer-write 4 "
		    "inline_us 5");
	rc = dmr_status_parse_biopath(&save, &tok, &b);
	CHECK("non-numeric bio-path value fails", rc == -1);

#undef BIOPATH_SEG
}

static void test_status_cwwork_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_cwwork c;
	int rc;

	printf("status cw-work segment parsing\n");

#define CWWORK_SEG(txt)						\
	do {							\
		strcpy(buf, txt);				\
		save = NULL;					\
		tok = strtok_r(buf, " ", &save);		\
		memset(&c, 0, sizeof(c));			\
	} while (0)

	/* Well-formed segment. */
	CWWORK_SEG("cw-work create 1 reuse 2 collide 3 destroy 4");
	rc = dmr_status_parse_cwwork(&save, &tok, &c);
	CHECK("cw-work parses", rc == 0);
	CHECK_U64("create value", 1, c.create);
	CHECK_U64("reuse value", 2, c.reuse);
	CHECK_U64("collide value", 3, c.collide);
	CHECK_U64("destroy value", 4, c.destroy);
	CHECK("cw-work hand-back is NULL at end", tok == NULL);

	/* Truncated segment: absent. */
	CWWORK_SEG("cw-work create 1 reuse 2");
	rc = dmr_status_parse_cwwork(&save, &tok, &c);
	CHECK_U64("truncated cw-work is absent", 1, rc);

	/* Malformed labels and values. */
	CWWORK_SEG("cw-work crete 1 reuse 2 collide 3 destroy 4");
	rc = dmr_status_parse_cwwork(&save, &tok, &c);
	CHECK("typo in cw-work label fails", rc == -1);

	CWWORK_SEG("cw-work create x reuse 2 collide 3 destroy 4");
	rc = dmr_status_parse_cwwork(&save, &tok, &c);
	CHECK("non-numeric cw-work value fails", rc == -1);

	/* The bio-path segment must hand the cw-work token back. */
	{
		struct dmr_status_biopath b;

		CWWORK_SEG("bio-path fast 1 slow 2 defer 3 defer-write 4 "
			   "inline_us 5 cw-work create 1 reuse 2 "
			   "collide 3 destroy 4");
		rc = dmr_status_parse_biopath(&save, &tok, &b);
		CHECK("bio-path before cw-work parses", rc == 0);
		CHECK("biopath hand-back is cw-work",
		      tok && strcmp(tok, "cw-work") == 0);
	}

#undef CWWORK_SEG
}

static void test_status_pathb_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_pathb p;
	int rc;

	printf("status pathb segment parsing\n");

#define PATHB_SEG(txt)						\
	do {							\
		strcpy(buf, txt);				\
		save = NULL;					\
		tok = strtok_r(buf, " ", &save);		\
		memset(&p, 0, sizeof(p));			\
	} while (0)

	/* Well-formed segment. */
	PATHB_SEG("pathb readers-hi 7 writers-hi 2");
	rc = dmr_status_parse_pathb(&save, &tok, &p);
	CHECK("pathb parses", rc == 0);
	CHECK_U64("readers-hi value", 7, p.readers_peak);
	CHECK_U64("writers-hi value", 2, p.writers_peak);
	CHECK("pathb hand-back is NULL at end", tok == NULL);

	/* Truncated segment: absent. */
	PATHB_SEG("pathb readers-hi 7");
	rc = dmr_status_parse_pathb(&save, &tok, &p);
	CHECK_U64("truncated pathb is absent", 1, rc);

	/* Malformed labels and values. */
	PATHB_SEG("pathb readers 7 writers-hi 2");
	rc = dmr_status_parse_pathb(&save, &tok, &p);
	CHECK("typo in pathb label fails", rc == -1);

	PATHB_SEG("pathb readers-hi x writers-hi 2");
	rc = dmr_status_parse_pathb(&save, &tok, &p);
	CHECK("non-numeric pathb value fails", rc == -1);

	/* The cw-work segment must hand the pathb token back. */
	{
		struct dmr_status_cwwork c;

		PATHB_SEG("cw-work create 1 reuse 2 collide 3 destroy 4 "
			  "pathb readers-hi 7 writers-hi 2");
		rc = dmr_status_parse_cwwork(&save, &tok, &c);
		CHECK("cw-work before pathb parses", rc == 0);
		CHECK("cwwork hand-back is pathb",
		      tok && strcmp(tok, "pathb") == 0);
	}

#undef PATHB_SEG
}

static void test_status_params_parse(void)
{
	char buf[1024], *save = NULL, *tok;
	struct dmr_status_params p;
	int rc;

	printf("status param segment parsing\n");

#define PARAM_SEG(txt)						\
	do {							\
		strcpy(buf, txt);				\
		save = NULL;					\
		tok = strtok_r(buf, " ", &save);		\
		memset(&p, 0, sizeof(p));			\
	} while (0)

	/* Well-formed segment (all 19 key/value pairs). */
	PARAM_SEG("param tier_enable 1 tier_promote_ghost 1 "
		  "tier_promote_heat 1 tier_shadow 1 tier_shadow_pressure 10 "
		  "tier_promote_free_hwm 30 tier_promote_heat_min 8 "
		  "migrate_batch 8 tier_heat_age_period 600 "
		  "reclaim_cache_free_hwm 20 reclaim_heartbeat 10 "
		  "migrate_emergency_free_hwm 10 "
		  "discard_batch_count 64 ckpt_disable 0 "
		  "ckpt_interval_ms 60000 lru_throttle_hz 1000 "
		  "flush_period 10 copy_throttle 90 swap_heat_margin 0");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK("param segment parses", rc == 0);
	CHECK("tier_enable value", p.tier_enable == 1);
	CHECK("tier_promote_ghost value", p.tier_promote_ghost == 1);
	CHECK("tier_promote_heat value", p.tier_promote_heat == 1);
	CHECK("tier_shadow value", p.tier_shadow == 1);
	CHECK("tier_shadow_pressure value", p.tier_shadow_pressure == 10);
	CHECK("tier_promote_free_hwm value", p.tier_promote_free_hwm == 30);
	CHECK("tier_promote_heat_min value", p.tier_promote_heat_min == 8);
	CHECK("migrate_batch value", p.migrate_batch == 8);
	CHECK("tier_heat_age_period value", p.tier_heat_age_period == 600);
	CHECK("reclaim_cache_free_hwm value", p.reclaim_cache_free_hwm == 20);
	CHECK("reclaim_heartbeat value", p.reclaim_heartbeat == 10);
	CHECK("migrate_emergency_free_hwm value",
	      p.migrate_emergency_free_hwm == 10);
	CHECK("discard_batch_count value", p.discard_batch_count == 64);
	CHECK("ckpt_disable value", p.ckpt_disable == 0);
	CHECK("ckpt_interval_ms value", p.ckpt_interval_ms == 60000);
	CHECK("lru_throttle_hz value", p.lru_throttle_hz == 1000);
	CHECK("flush_period value", p.flush_period == 10);
	CHECK("copy_throttle value", p.copy_throttle == 90);
	CHECK("swap_heat_margin value", p.swap_heat_margin == 0);
	CHECK("param hand-back is NULL at end", tok == NULL);

	/* Old-kernel segment (no swap_heat_margin tail) followed by the
	 * qos segment: the parse must succeed (rc 0) and hand the "qos"
	 * label back so the caller continues parsing. */
	PARAM_SEG("param tier_enable 1 tier_promote_ghost 1 "
		  "tier_promote_heat 1 tier_shadow 1 tier_shadow_pressure 10 "
		  "tier_promote_free_hwm 30 tier_promote_heat_min 8 "
		  "migrate_batch 8 tier_heat_age_period 600 "
		  "reclaim_cache_free_hwm 20 reclaim_heartbeat 10 "
		  "migrate_emergency_free_hwm 10 "
		  "discard_batch_count 64 ckpt_disable 0 "
		  "ckpt_interval_ms 60000 lru_throttle_hz 1000 "
		  "flush_period 10 copy_throttle 90 "
		  "qos reclaim0 class 0 throttle 90 jobs 0");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK("old-kernel param segment (no swap tail) parses", rc == 0);
	CHECK("the qos label is handed back", tok != NULL &&
	      strcmp(tok, "qos") == 0);

	/* Truncated segment: tokens run out -> absent (rc 1). */
	PARAM_SEG("param tier_enable 1");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK_U64("truncated param segment is absent", 1, rc);

	PARAM_SEG("param");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK_U64("bare param token is absent", 1, rc);

	/* Malformed label -> error (rc -1). */
	PARAM_SEG("param tier_enable 1 tier_promote_ghost 1 "
		  "tier_promote_heate 1 tier_shadow 1");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK("typo in param label fails", rc == -1);

	/* Non-numeric value -> error (rc -1). */
	PARAM_SEG("param tier_enable x tier_promote_ghost 1");
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK("non-numeric param value fails", rc == -1);

	/* Hand-back: a following token survives the parse. */
	PARAM_SEG("migrate promoted 0 swapped 0 param tier_enable 1 "
		  "tier_promote_ghost 1 tier_promote_heat 1 tier_shadow 1 "
		  "tier_shadow_pressure 10 tier_promote_free_hwm 30 "
		  "tier_promote_heat_min 8 migrate_batch 8 "
		  "tier_heat_age_period 600 reclaim_cache_free_hwm 20 "
		  "reclaim_heartbeat 10 migrate_emergency_free_hwm 10 "
		  "discard_batch_count 64 "
		  "ckpt_disable 0 ckpt_interval_ms 60000 lru_throttle_hz 1000 "
		  "flush_period 10 copy_throttle 90 swap_heat_margin 0");
	tok = strtok_r(NULL, " ", &save);	/* promoted */
	(void)tok;
	tok = strtok_r(NULL, " ", &save);	/* 0 */
	(void)tok;
	tok = strtok_r(NULL, " ", &save);	/* swapped */
	(void)tok;
	tok = strtok_r(NULL, " ", &save);	/* 0 */
	(void)tok;
	tok = strtok_r(NULL, " ", &save);	/* param */
	(void)tok;
	rc = dmr_status_parse_params(&save, &tok, &p);
	CHECK("param after migrate parses", rc == 0);
	CHECK("tier_enable after migrate", p.tier_enable == 1);

#undef PARAM_SEG
}

static void test_status_qos_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_qos q;
	int rc;

	printf("status qos segment parsing\n");

#define QOS_SEG(txt)						\
	do {							\
		strcpy(buf, txt);				\
		save = NULL;					\
		tok = strtok_r(buf, " ", &save);		\
		memset(&q, 0, sizeof(q));			\
	} while (0)

	/* Well-formed segment (3 entries x class/throttle/jobs). */
	QOS_SEG("qos reclaim0 class 1 throttle 90 jobs 0 "
		"reclaim1 class 3 throttle 100 jobs 1 "
		"promote class 2 throttle 90 jobs 0");
	rc = dmr_status_parse_qos(&save, &tok, &q);
	CHECK("qos segment parses", rc == 0);
	CHECK("reclaim0 class", q.reclaim[0].qos_class == 1);
	CHECK("reclaim0 throttle", q.reclaim[0].throttle == 90);
	CHECK("reclaim0 jobs", q.reclaim[0].num_io_jobs == 0);
	CHECK("reclaim1 class (emergency)", q.reclaim[1].qos_class == 3);
	CHECK("reclaim1 throttle", q.reclaim[1].throttle == 100);
	CHECK("reclaim1 jobs", q.reclaim[1].num_io_jobs == 1);
	CHECK("promote class", q.promote.qos_class == 2);
	CHECK("promote throttle", q.promote.throttle == 90);
	CHECK("promote jobs", q.promote.num_io_jobs == 0);
	CHECK("qos hand-back is NULL at end", tok == NULL);

	/* Truncated segment -> absent (rc 1). */
	QOS_SEG("qos reclaim0 class 1 throttle 90 jobs 0");
	rc = dmr_status_parse_qos(&save, &tok, &q);
	CHECK_U64("truncated qos segment is absent", 1, rc);

	QOS_SEG("qos");
	rc = dmr_status_parse_qos(&save, &tok, &q);
	CHECK_U64("bare qos token is absent", 1, rc);

	/* Malformed label -> error (rc -1). */
	QOS_SEG("qos reclaim9 class 1 throttle 90 jobs 0 "
		"reclaim1 class 3 throttle 100 jobs 1 "
		"promote class 2 throttle 90 jobs 0");
	rc = dmr_status_parse_qos(&save, &tok, &q);
	CHECK("bad entry label fails", rc == -1);

	/* Non-numeric value -> error (rc -1). */
	QOS_SEG("qos reclaim0 class x throttle 90 jobs 0 "
		"reclaim1 class 3 throttle 100 jobs 1 "
		"promote class 2 throttle 90 jobs 0");
	rc = dmr_status_parse_qos(&save, &tok, &q);
	CHECK("non-numeric qos value fails", rc == -1);

#undef QOS_SEG
}

static void test_set_bdev_zone_size(void)
{
	struct dmr_block_dev bdev;

	printf("explicit zone size validation\n");

	memset(&bdev, 0, sizeof(bdev));
	bdev.path = (char *)"/dev/test";
	bdev.capacity = 4194304;

	CHECK("64 MiB zone size accepted",
	      dmr_set_bdev_zone_size(&bdev, 131072) == 0);
	CHECK_U64("zone count from 64 MiB zones", 32, bdev.nr_zones);
	CHECK_U64("zone blocks from 64 MiB zones", 16384, bdev.zone_nr_blocks);
	CHECK_U64("no runt on an aligned device", 0, bdev.runt_sectors);

	/* 8000 sectors is 8-sector aligned but not a power of two: the kernel
	 * derives a shift/mask from it, so it must be refused (a corrupt
	 * super block recording 1000 blocks lands here). */
	memset(&bdev, 0, sizeof(bdev));
	bdev.path = (char *)"/dev/test";
	bdev.capacity = 4194304;
	CHECK("non-power-of-two zone size refused",
	      dmr_set_bdev_zone_size(&bdev, 8000) != 0);
	CHECK_U64("refused zone size leaves the geometry unset", 0,
		   bdev.zone_nr_sectors);

	CHECK("zero zone size refused",
	      dmr_set_bdev_zone_size(&bdev, 0) != 0);
	CHECK("misaligned zone size refused",
	      dmr_set_bdev_zone_size(&bdev, 131073) != 0);

	/* A device smaller than one zone is refused, not rounded. */
	memset(&bdev, 0, sizeof(bdev));
	bdev.path = (char *)"/dev/test";
	bdev.capacity = 1000;
	CHECK("device smaller than one zone refused",
	      dmr_set_bdev_zone_size(&bdev, 131072) != 0);
}

static void test_status_geometry_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_geometry g;
	int rc;

	printf("status geometry segment parsing\n");

#define GEO_SEG(txt)						\
	do {							\
		strcpy(buf, txt);				\
		save = NULL;					\
		tok = strtok_r(buf, " ", &save);		\
		memset(&g, 0, sizeof(g));			\
	} while (0)

	/* Well-formed: the HDD case (geometry seeded from the super block). */
	GEO_SEG("geometry zone-blocks 16384 zone-mb 64 src sb secondary regular");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK("geometry segment parses", rc == 0);
	CHECK_U64("geometry zone blocks", 16384, g.zone_nr_blocks);
	CHECK_U64("geometry zone MiB", 64, g.zone_mb);
	CHECK("geometry source", strcmp(g.src, "sb") == 0);
	CHECK("geometry secondary class", strcmp(g.secondary, "regular") == 0);
	CHECK("geometry hand-back is NULL at end", tok == NULL);

	/* The zoned case: hardware geometry. */
	GEO_SEG("geometry zone-blocks 16384 zone-mb 64 src zoned-hw secondary zoned");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK("zoned geometry parses", rc == 0);
	CHECK("zoned geometry source", strcmp(g.src, "zoned-hw") == 0);
	CHECK("zoned secondary class", strcmp(g.secondary, "zoned") == 0);

	/* Truncated -> absent (rc 1), never a partially filled struct. */
	GEO_SEG("geometry zone-blocks 16384");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK_U64("truncated geometry segment is absent", 1, rc);

	GEO_SEG("geometry");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK_U64("bare geometry token is absent", 1, rc);

	/* Malformed label -> error (rc -1). */
	GEO_SEG("geometry zone-bytes 16384 zone-mb 64 src sb secondary regular");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK("bad geometry label fails", rc == -1);

	/* Non-numeric value -> error (rc -1). */
	GEO_SEG("geometry zone-blocks x zone-mb 64 src sb secondary regular");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK("non-numeric geometry value fails", rc == -1);

	/*
	 * An oversized source name must be rejected rather than truncated
	 * into a different (but plausible-looking) source.
	 */
	GEO_SEG("geometry zone-blocks 16384 zone-mb 64 src "
		"a-very-long-source-name secondary regular");
	rc = dmr_status_parse_geometry(&save, &tok, &g);
	CHECK("oversized geometry source name fails", rc == -1);

#undef GEO_SEG
}

static void test_status_migrate_parse(void)
{
	char buf[512], *save = NULL, *tok;
	struct dmr_status_migrate m;
	int rc;

	printf("status migrate segment parsing\n");

#define MIGRATE_SEG(txt)						\
	do {								\
		strcpy(buf, txt);					\
		save = NULL;						\
		tok = strtok_r(buf, " ", &save);			\
		memset(&m, 0, sizeof(m));				\
	} while (0)

	/* Well-formed (with ssd-read/write-sectors). */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 vetoed 5 ssd-read-sectors 6 "
		    "ssd-write-sectors 7 emergency yes");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("migrate parses", rc == 0);
	CHECK_U64("promoted value", 1, m.promoted);
	CHECK_U64("swapped value", 2, m.swapped);
	CHECK_U64("cooldown-skip value", 3, m.cooldown_skip);
	CHECK_U64("no-candidate value", 4, m.no_candidate);
	CHECK_U64("vetoed value", 5, m.vetoed);
	CHECK_U64("ssd-read-sectors value", 6, m.ssd_read_sectors);
	CHECK_U64("ssd-write-sectors value", 7, m.ssd_write_sectors);
	CHECK("emergency yes", m.emergency == true);
	CHECK("migrate hand-back is NULL at end", tok == NULL);

	/* Swap observability tokens (append-only between
	 * vetoed and ssd-read-sectors). */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 vetoed 5 swap-attempt 6 "
		    "swap-enq-fail 7 swap-enq-cache 8 swap-enq-reclaim 9 "
		    "swap-enq-queued 10 swap-enq-full 11 swap-enq-other 12 "
		    "ssd-read-sectors 13 ssd-write-sectors 14 emergency yes");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("migrate with swap tokens parses", rc == 0);
	CHECK_U64("swap-attempt value", 6, m.swap_attempts);
	CHECK_U64("swap-enq-fail value", 7, m.swap_enq_fail);
	CHECK_U64("swap-enq-cache value", 8, m.swap_enq_fail_cache);
	CHECK_U64("swap-enq-reclaim value", 9, m.swap_enq_fail_reclaim);
	CHECK_U64("swap-enq-queued value", 10, m.swap_enq_fail_queued);
	CHECK_U64("swap-enq-full value", 11, m.swap_enq_fail_full);
	CHECK_U64("swap-enq-other value", 12, m.swap_enq_fail_other);
	CHECK_U64("ssd-read-sectors value", 13, m.ssd_read_sectors);
	CHECK_U64("ssd-write-sectors value", 14, m.ssd_write_sectors);

	/* Old format (vetoed + emergency, no ssd tokens). */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 vetoed 5 emergency no");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("migrate without ssd tokens parses", rc == 0);
	CHECK_U64("no-ssd ssd-read stays 0", 0, m.ssd_read_sectors);
	CHECK_U64("no-ssd ssd-write stays 0", 0, m.ssd_write_sectors);
	CHECK("emergency no", m.emergency == false);

	/* Older format (no vetoed, no ssd): emergency straight after
	 * no-candidate. */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 emergency no");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("migrate without vetoed parses", rc == 0);
	CHECK_U64("no-vetoed vetoed stays 0", 0, m.vetoed);

	/* Malformed ssd-write-sectors label -> error (rc -1). */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 vetoed 5 ssd-read-sectors 6 "
		    "ssd-write 7 emergency yes");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("bad ssd-write-sectors label fails", rc == -1);

	/* Non-numeric ssd-read-sectors -> error (rc -1). */
	MIGRATE_SEG("migrate promoted 1 swapped 2 cooldown-skip 3 "
		    "no-candidate 4 vetoed 5 ssd-read-sectors x "
		    "ssd-write-sectors 7 emergency yes");
	rc = dmr_status_parse_migrate(&save, &tok, &m);
	CHECK("non-numeric ssd-read-sectors fails", rc == -1);

#undef MIGRATE_SEG
}

static void test_pathb_primitives(void)
{
	atomic_t r, w;

	printf("pathb reader/writer primitives\n");

	/*
	 * The primitives come from dm-rtier-pathb.h, the exact code the
	 * kernel runs (with the userspace atomic_t shim): these exercise
	 * the real double-check sequence without root. The concurrent
	 * race the re-check closes (a writer arriving between the W read
	 * and the R increment) is not deterministically constructible in
	 * a single thread - that is the t29 write-read discriminator's
	 * job  - so here we pin the sequential
	 * contract and the writer-role predicate.
	 */

	/* op_is_writer: the single writer-role predicate (three states). */
	CHECK("WRITE is a writer", rtier_chunk_op_is_writer(REQ_OP_WRITE));
	CHECK("DISCARD is a writer", rtier_chunk_op_is_writer(REQ_OP_DISCARD));
	CHECK("WRITE_ZEROES is a writer",
	      rtier_chunk_op_is_writer(REQ_OP_WRITE_ZEROES));
	CHECK("READ is not a writer", !rtier_chunk_op_is_writer(REQ_OP_READ));
	CHECK("bogus op is not a writer",
	      !rtier_chunk_op_is_writer(0xffffffffu));

	/* read_acquire with no writer pending: takes a reader reference. */
	r.counter = 0; w.counter = 0;
	CHECK("acquire with no writer succeeds", rtier_chunk_read_acquire(&r, &w));
	CHECK("reader count incremented to 1", r.counter == 1);

	/* read_acquire with a writer pending: fails, R untouched (the
	 * first W read already rejected it, the R++ never ran). */
	r.counter = 0; w.counter = 1;
	CHECK("acquire with writer pending fails",
	      !rtier_chunk_read_acquire(&r, &w));
	CHECK("failed acquire leaves R at 0", r.counter == 0);

	/* read_release: dec-to-zero reports the last reader. */
	r.counter = 1;
	CHECK("release of last reader reports last",
	      rtier_chunk_read_release(&r));
	CHECK("release of last reader zeroed", r.counter == 0);

	r.counter = 2;
	CHECK("release of non-last reader reports not-last",
	      !rtier_chunk_read_release(&r));
	CHECK("release of non-last reader decremented", r.counter == 1);
}

static void test_lru_throttle(void)
{
	unsigned long now = 1000;

	printf("LRU throttle shared arithmetic\n");

	/*
	 * The function under test comes from dm-rtier-lru-throttle.h,
	 * which is the exact code the kernel module runs: these tests
	 * exercise the real arithmetic without root.
	 */
	/* 0 disables the throttle: never skip. */
	CHECK("hwm 0 never throttles at window edge", 
	      rtier_lru_throttled(now, now, 0) == 0);
	CHECK("hwm 0 never throttles far inside",
	      rtier_lru_throttled(now - 5, now, 0) == 0);

	/* Fresh zone (last_lru == 0): rotate once to arm the window. */
	CHECK("fresh zone not throttled",
	      rtier_lru_throttled(0, now, 250) == 0);

	/* Inside the window: skip. At the edge: rotate. */
	CHECK("same jiffies inside window",
	      rtier_lru_throttled(now, now, 250) == 1);
	CHECK("one tick inside window",
	      rtier_lru_throttled(now - 1, now, 250) == 1);
	CHECK("window boundary rotates",
	      rtier_lru_throttled(now - 250, now, 250) == 0);
	CHECK("past the window rotates",
	      rtier_lru_throttled(now - 251, now, 250) == 0);

	/* Wrap-around of the unsigned long jiffies domain: last_lru
	 * just below ULONG_MAX, now wrapped just above 0 (elapsed =
	 * 151 ticks at now == 50, 261 at now == 160). */
	CHECK("wrap inside window throttles",
	      rtier_lru_throttled(ULONG_MAX - 100, 50, 250) == 1);
	CHECK("wrap inside window throttles (near)",
	      rtier_lru_throttled(ULONG_MAX - 100, 30, 250) == 1);
	CHECK("wrap past window rotates",
	      rtier_lru_throttled(ULONG_MAX - 100, 160, 250) == 0);

	/* Bogus future timestamp is treated as expired (rotate once,
	 * which re-arms the window on a sane base). */
	CHECK("future last_lru rotates",
	      rtier_lru_throttled(now + 100, now, 250) == 0);
}

static void test_shadow_shared(void)
{
	unsigned int shadow[8];

	printf("shadow shared arithmetic\n");

	/*
	 * The functions under test come from dm-rtier-tier-shadow.h,
	 * which is the exact code the kernel module runs: these tests
	 * exercise the real arithmetic without root.
	 */
	CHECK_U64("shadow block formula: 0 chunks", 0,
		  rtier_shadow_nr_blocks(0));
	CHECK_U64("shadow block formula: 1 chunk", 1,
		  rtier_shadow_nr_blocks(1));
	CHECK_U64("shadow block formula: 1024 chunks", 1,
		  rtier_shadow_nr_blocks(1024));
	CHECK_U64("shadow block formula: 1025 chunks", 2,
		  rtier_shadow_nr_blocks(1025));

	CHECK_U64("chunk 0 maps to block 0 entry 0", 0,
		  rtier_shadow_block_index(0));
	CHECK_U64("chunk 1023 maps to block 0", 0,
		  rtier_shadow_block_index(1023));
	CHECK_U64("chunk 1024 maps to block 1", 1,
		  rtier_shadow_block_index(1024));
	CHECK_U64("chunk 1023 entry index", 1023,
		  rtier_shadow_entry_index(1023));
	CHECK_U64("chunk 1024 entry index", 0,
		  rtier_shadow_entry_index(1024));

	/* Effective switch truth table (two-level AND). */
	CHECK("eff requires the master switch",
	      !rtier_shadow_eff(false, true, false, true));
	CHECK("eff requires the shadow switch",
	      !rtier_shadow_eff(true, false, false, true));
	CHECK("eff is off when degraded",
	      !rtier_shadow_eff(true, true, true, true));
	CHECK("eff is off without a cache",
	      !rtier_shadow_eff(true, true, false, false));
	CHECK("eff on with everything on",
	      rtier_shadow_eff(true, true, false, true));

	/* Pressure reaper trigger arithmetic. */
	CHECK("pressure 0 disables the reaper",
	      !rtier_shadow_pressure_reap(0, 100, 0));
	CHECK("pressure with zero seq zones never reaps",
	      !rtier_shadow_pressure_reap(0, 0, 10));
	CHECK("exactly 10% unmap does not reap at pressure 10 (strict <)",
	      rtier_shadow_pressure_reap(1, 10, 10) == false);
	CHECK("9% unmap reaps at pressure 10",
	      rtier_shadow_pressure_reap(9, 100, 10));
	CHECK("exactly the mark does not reap",
	      !rtier_shadow_pressure_reap(10, 100, 10));
	CHECK("above the mark does not reap",
	      !rtier_shadow_pressure_reap(11, 100, 10));
	CHECK("pressure >100 clamps to 100",
	      rtier_shadow_pressure_norm(250) == 100);
	CHECK("unmap above total never reaps (underflow guard)",
	      !rtier_shadow_pressure_reap(120, 100, 10));

	/* Normalization acceptance predicate (five conditions). */
	CHECK("valid shadow accepted",
	      rtier_shadow_norm_valid(true, true, true, 1, 7, 7, UINT_MAX));
	CHECK("unmapped anchor accepted",
	      rtier_shadow_norm_valid(true, true, true, 1, UINT_MAX, 7, UINT_MAX));
	CHECK("seq dzone rejected (promotion crash)",
	      !rtier_shadow_norm_valid(false, true, true, 1, 7, 7, UINT_MAX));
	CHECK("rnd shadow zone rejected",
	      !rtier_shadow_norm_valid(true, false, true, 1, 7, 7, UINT_MAX));
	CHECK("zero-weight shadow rejected (write invalidation crash)",
	      !rtier_shadow_norm_valid(true, true, true, 0, 7, 7, UINT_MAX));
	CHECK("foreign chunk anchor rejected",
	      !rtier_shadow_norm_valid(true, true, true, 1, 9, 7, UINT_MAX));
	CHECK("read-only/offline shadow zone rejected (downgraded)",
	      !rtier_shadow_norm_valid(true, true, false, 1, 7, 7, UINT_MAX));

	/* Array helpers: sentinel discipline, all-zero array must not
	 * read as "zone 0 shadows". */
	memset(shadow, 0xff, sizeof(shadow));
	CHECK_U64("empty table reads as unmapped", RTIER_SHADOW_UNMAPPED,
		  rtier_shadow_get(shadow, 0));
	rtier_shadow_put(shadow, 0, 42);
	CHECK_U64("put/get roundtrip", 42, rtier_shadow_get(shadow, 0));
	CHECK_U64("other chunks stay unmapped", RTIER_SHADOW_UNMAPPED,
		  rtier_shadow_get(shadow, 1));
	rtier_shadow_put(shadow, 0, RTIER_SHADOW_UNMAPPED);
	CHECK_U64("put back to sentinel", RTIER_SHADOW_UNMAPPED,
		  rtier_shadow_get(shadow, 0));
}

/* ------------------------------------------------------------------ */
/* On-disk structure layout                                            */
/* ------------------------------------------------------------------ */

static void test_discard_cap(void)
{
	printf("discard batch cap\n");

	/*
	 * rtier_discard_cap_calc() comes from dm-rtier-discard-cap.h,
	 * which is the exact code the kernel module runs, so these tests
	 * exercise the real arithmetic without root. Sector sizes: 16 MiB
	 * = 32768, 64 MiB = 131072, 128 MiB = 262144, 4 GiB = 8388608.
	 */
	CHECK_U64("default constants: count 64, bytes 4 GiB",
		  RTIER_DISCARD_BATCH_COUNT, 64);
	CHECK_U64("byte cap constant", RTIER_DISCARD_BATCH_SECTORS,
		  8388608ULL);

	/* Count side binds: bytes allow >= count zones. */
	CHECK_U64("16MiB zones: count side binds (64 < 256)", 64,
		  rtier_discard_cap_calc(64, 32768));
	CHECK_U64("64MiB zones: exact tie (64 == 64)", 64,
		  rtier_discard_cap_calc(64, 131072));
	CHECK_U64("4MiB zones: count side binds", 64,
		  rtier_discard_cap_calc(64, 8192));

	/* Byte side binds: fewer than count zones fit in 4 GiB. */
	CHECK_U64("128MiB zones: byte side binds (32 < 64)", 32,
		  rtier_discard_cap_calc(64, 262144));
	CHECK_U64("1GiB zones: byte side binds (4 < 64)", 4,
		  rtier_discard_cap_calc(64, 2097152));

	/* Degenerate cases. */
	CHECK_U64("batch_count 0 degrades to 1", 1,
		  rtier_discard_cap_calc(0, 32768));
	CHECK_U64("batch_count 1 stays 1", 1,
		  rtier_discard_cap_calc(1, 32768));
	CHECK_U64("zone larger than 4 GiB degrades to 1", 1,
		  rtier_discard_cap_calc(64, 16777216));
	CHECK_U64("batch_count 0 and zone > 4 GiB degrade to 1", 1,
		  rtier_discard_cap_calc(0, 16777216));
	CHECK_U64("zero zone size degrades to 1 (no SIGFPE)", 1,
		  rtier_discard_cap_calc(64, 0));

	/* Runtime-lowered caps (tests set the module parameter). */
	CHECK_U64("lowered cap 8 with 16MiB zones", 8,
		  rtier_discard_cap_calc(8, 32768));
	CHECK_U64("lowered cap 4 with 128MiB zones stays 4", 4,
		  rtier_discard_cap_calc(4, 262144));
}

static void test_layout(void)
{
	printf("on-disk structure layout\n");

	/*
	 * These structures are shared with the kernel module, so their size
	 * and packing must not drift. The kernel side of these offsets is
	 * pinned by static_assert() in dm-rtier-internal.h.
	 */
	CHECK("superblock fits in a block",
	      sizeof(struct dm_rtier_super) <= DMR_BLOCK_SIZE);
	CHECK_U64("superblock is exactly 512 bytes", 512,
		  sizeof(struct dm_rtier_super));
	CHECK_U64("features offset", 112,
		  offsetof(struct dm_rtier_super, features));
	CHECK_U64("headroom_zones offset", 116,
		  offsetof(struct dm_rtier_super, headroom_zones));
	CHECK_U64("nr_shadow_blocks offset", 120,
		  offsetof(struct dm_rtier_super, nr_shadow_blocks));
	/* Second source of truth for this offset: the kernel pins the same
	 * value with a static_assert. A mismatch means the two declarations
	 * drifted, and every device formatted by the other side becomes
	 * unreadable. */
	CHECK_U64("zone_nr_blocks offset", 124,
		  offsetof(struct dm_rtier_super, zone_nr_blocks));
	CHECK_U64("map entry is 8 bytes", 8, sizeof(struct dm_rtier_map));
	CHECK_U64("map entries per block", DMR_BLOCK_SIZE / 8,
		  DMR_MAP_ENTRIES);
	CHECK_U64("label length", 32, DMR_LABEL_LEN);
	CHECK_U64("uuid length", 16, DMR_UUID_LEN);

	/* Recovery checkpoint super block must mirror the kernel copy. */
	CHECK_U64("checkpoint superblock is 512 bytes", 512,
		  sizeof(struct dm_rtier_ckpt_super));
	CHECK_U64("checkpoint nr_shadow_blocks offset", 100,
		  offsetof(struct dm_rtier_ckpt_super, nr_shadow_blocks));
	CHECK_U64("checkpoint timestamp offset", 504,
		  offsetof(struct dm_rtier_ckpt_super, timestamp));

	/*
	 * checkpoint slot layout arithmetic: the per-block CRC array
	 * block count formula (mirrors the kernel's
	 * rtier_ckpt_nr_crc_blocks() - keep them in sync, t09 pins the
	 * textual equivalence) and the safety bound. The bound is the
	 * tertiary zone capacity only: the 1024-mirror-block paging
	 * boundary is handled by the per-page CRC addressing in the
	 * kernel, not by a cap.
	 */
	CHECK_U64("crc blocks: 0 mirror blocks", 0,
		  dmr_ckpt_nr_crc_blocks(0, 0));
	CHECK_U64("crc blocks: 1024 mirror blocks fit one page", 1,
		  dmr_ckpt_nr_crc_blocks(1024, 0));
	CHECK_U64("crc blocks: 1025 mirror blocks span two pages", 2,
		  dmr_ckpt_nr_crc_blocks(1025, 0));
	CHECK_U64("crc blocks: map + shadow count together", 2,
		  dmr_ckpt_nr_crc_blocks(512, 513));
	CHECK_U64("crc blocks: 8180 mirror blocks", 8,
		  dmr_ckpt_nr_crc_blocks(8180, 0));

	/* 64 MiB zone = 16384 blocks: the slot must fit the zone. */
	CHECK("1024-mirror slot fits a 64 MiB zone",
	      dmr_ckpt_map_blocks_valid(1024, 0, 16384));
	CHECK("1025-mirror slot fits a 64 MiB zone",
	      dmr_ckpt_map_blocks_valid(1025, 0, 16384));
	/* Both slots plus the tertiary SB must fit: 8182 mirror blocks
	 * need 8 CRC blocks per slot (1 + 2*(8182+1+8) = 16383 <=
	 * 16384); 8183 also needs 8 CRC blocks (1 + 2*(8183+1+8) =
	 * 16385 > 16384) - the zone capacity is the bound. */
	CHECK("the zone capacity is the bound (8182 fits)",
	      dmr_ckpt_map_blocks_valid(8182, 0, 16384));
	CHECK("the zone capacity is the bound (8183 rejected)",
	      !dmr_ckpt_map_blocks_valid(8183, 0, 16384));
	CHECK("zero map blocks rejected",
	      !dmr_ckpt_map_blocks_valid(0, 0, 16384));
	CHECK("zero zone size means no capacity check",
	      dmr_ckpt_map_blocks_valid(4, 1, 0));
}

/*
 * A two-device fixture for the zone role classifier: the zoned device
 * first in the global id space (4 zones), the regular device after it
 * (6 zones, last one a runt). Mirrors the layout assumptions of the
 * real dmr_get_dev_zones() walk.
 */
static struct blk_zone role_zones[10];
static struct dmr_block_dev role_bdev[2];
static struct dmr_dev role_dev;
static struct dmr_dump_geo role_geo;
static struct dmr_dump_map_view role_view;
static __u32 role_dzone[2], role_bzone[2];

static void role_fixture_init(void)
{
	unsigned int i;

	memset(role_zones, 0, sizeof(role_zones));
	memset(role_bdev, 0, sizeof(role_bdev));
	memset(&role_dev, 0, sizeof(role_dev));

	for (i = 0; i < 10; i++) {
		struct blk_zone *z = &role_zones[i];

		z->start = (__u64)i * 131072;
		z->len = 131072;
		z->wp = (__u64)-1;
		z->cond = BLK_ZONE_COND_NOT_WP;
	}

	/* zoned device: zone 0 tertiary, zone 1 seq data, zone 2
	 * read-only, zone 3 offline */
	role_zones[0].type = BLK_ZONE_TYPE_CONVENTIONAL;
	role_zones[1].type = BLK_ZONE_TYPE_SEQWRITE_REQ;
	role_zones[1].cond = BLK_ZONE_COND_EMPTY;
	role_zones[1].wp = role_zones[1].start;
	role_zones[2].type = BLK_ZONE_TYPE_SEQWRITE_REQ;
	role_zones[2].cond = BLK_ZONE_COND_READONLY;
	role_zones[3].type = BLK_ZONE_TYPE_SEQWRITE_REQ;
	role_zones[3].cond = BLK_ZONE_COND_OFFLINE;

	/* regular device: zones 4..9, zone 9 is a runt */
	role_zones[9].len = 65536;

	role_bdev[0].type = DMR_TYPE_REGULAR;
	role_bdev[0].block_offset = 4 * 16384;
	role_bdev[1].type = DMR_TYPE_ZONED_HM;
	role_bdev[1].block_offset = 0;

	role_dev.bdev = role_bdev;
	role_dev.nr_bdev = 2;
	role_dev.zones = role_zones;
	role_dev.nr_zones = 10;
	role_dev.zone_nr_sectors = 131072;
	role_dev.zone_nr_blocks = 16384;

	memset(&role_geo, 0, sizeof(role_geo));
	role_geo.valid = true;
	role_geo.sb_block = 4 * 16384;
	role_geo.nr_meta_zones = 1;

	/* chunk 0: dzone 6 (SSD), chunk 1: dzone 1 (seq) + bzone 7 */
	role_dzone[0] = 6;
	role_dzone[1] = 1;
	role_bzone[0] = DMR_MAP_UNMAPPED;
	role_bzone[1] = 7;

	memset(&role_view, 0, sizeof(role_view));
	role_view.valid = true;
	role_view.nr_chunks = 2;
	role_view.dzone_id = role_dzone;
	role_view.bzone_id = role_bzone;
}

static void test_dump_role(void)
{
	enum dmr_dump_role role;

	printf("dump zone role classification\n");

	role_fixture_init();

	role = dmr_dump_zone_role(&role_dev, &role_zones[0], &role_geo,
				  &role_view);
	CHECK("zoned zone 0 is tertiary+ckpt",
	      role == DMR_DUMP_ROLE_TERTIARY_CKPT);

	role = dmr_dump_zone_role(&role_dev, &role_zones[1], &role_geo,
				  &role_view);
	CHECK("seq zone mapped as a chunk dzone is data",
	      role == DMR_DUMP_ROLE_DATA);

	role = dmr_dump_zone_role(&role_dev, &role_zones[2], &role_geo,
				  &role_view);
	CHECK("read-only condition wins", role == DMR_DUMP_ROLE_READONLY);

	role = dmr_dump_zone_role(&role_dev, &role_zones[3], &role_geo,
				  &role_view);
	CHECK("offline condition wins", role == DMR_DUMP_ROLE_OFFLINE);

	role = dmr_dump_zone_role(&role_dev, &role_zones[4], &role_geo,
				  &role_view);
	CHECK("first metadata zone is meta-set0",
	      role == DMR_DUMP_ROLE_META_SET0);

	role = dmr_dump_zone_role(&role_dev, &role_zones[5], &role_geo,
				  &role_view);
	CHECK("second metadata zone is meta-set1",
	      role == DMR_DUMP_ROLE_META_SET1);

	role = dmr_dump_zone_role(&role_dev, &role_zones[6], &role_geo,
				  &role_view);
	CHECK("SSD zone mapped as a chunk dzone is data",
	      role == DMR_DUMP_ROLE_DATA);

	role = dmr_dump_zone_role(&role_dev, &role_zones[7], &role_geo,
				  &role_view);
	CHECK("zone used as a write buffer is buffer",
	      role == DMR_DUMP_ROLE_BUFFER);

	role = dmr_dump_zone_role(&role_dev, &role_zones[8], &role_geo,
				  &role_view);
	CHECK("unmapped SSD zone is cache (free cache)",
	      role == DMR_DUMP_ROLE_CACHE);

	role = dmr_dump_zone_role(&role_dev, &role_zones[9], &role_geo,
				  &role_view);
	CHECK("SSD runt zone is classified runt",
	      role == DMR_DUMP_ROLE_RUNT);

	/* Without a usable layout, the metadata roles must degrade to
	 * the cache fallback rather than misclassify. */
	{
		struct dmr_dump_geo no_geo;

		memset(&no_geo, 0, sizeof(no_geo));
		role = dmr_dump_zone_role(&role_dev, &role_zones[4],
					  &no_geo, &role_view);
		CHECK("invalid layout degrades meta zone to cache",
		      role == DMR_DUMP_ROLE_CACHE);
	}

	/* Without a map, unmapped seq zones fall back to free. */
	{
		struct dmr_dump_map_view no_view;

		memset(&no_view, 0, sizeof(no_view));
		role = dmr_dump_zone_role(&role_dev, &role_zones[1],
					  &role_geo, &no_view);
		CHECK("unmapped seq zone without a map is free",
		      role == DMR_DUMP_ROLE_FREE);
		role = dmr_dump_zone_role(&role_dev, &role_zones[6],
					  &role_geo, &no_view);
		CHECK("unmapped SSD zone without a map is cache",
		      role == DMR_DUMP_ROLE_CACHE);
	}

	CHECK("role name meta-set0",
	      strcmp(dmr_dump_role_name(DMR_DUMP_ROLE_META_SET0),
		     "meta-set0") == 0);
	CHECK("role name tertiary+ckpt",
	      strcmp(dmr_dump_role_name(DMR_DUMP_ROLE_TERTIARY_CKPT),
		     "tertiary+ckpt") == 0);
	CHECK("role name free",
	      strcmp(dmr_dump_role_name(DMR_DUMP_ROLE_FREE),
		     "free") == 0);
	CHECK("role name buffer",
	      strcmp(dmr_dump_role_name(DMR_DUMP_ROLE_BUFFER),
		     "buffer") == 0);
	CHECK("unknown role name",
	      strcmp(dmr_dump_role_name((enum dmr_dump_role)999),
		     "unknown") == 0);
}

static void test_dump_json_escape(void)
{
	char buf[64];
	int need;

	printf("dump JSON string escaping\n");

	need = dmr_dump_json_escape("plain", buf, sizeof(buf));
	CHECK_U64("plain string passes through", 5, need);
	CHECK("plain string unchanged", strcmp(buf, "plain") == 0);

	need = dmr_dump_json_escape("a\"b", buf, sizeof(buf));
	CHECK_U64("quote escaped length", 4, need);
	CHECK("quote escaped", strcmp(buf, "a\\\"b") == 0);

	need = dmr_dump_json_escape("a\\b", buf, sizeof(buf));
	CHECK_U64("backslash escaped length", 4, need);
	CHECK("backslash escaped", strcmp(buf, "a\\\\b") == 0);

	need = dmr_dump_json_escape("a\nb", buf, sizeof(buf));
	CHECK_U64("newline escaped length", 4, need);
	CHECK("newline escaped", strcmp(buf, "a\\nb") == 0);

	need = dmr_dump_json_escape("\x01", buf, sizeof(buf));
	CHECK_U64("control char escaped length", 6, need);
	CHECK("control char escaped", strcmp(buf, "\\u0001") == 0);

	need = dmr_dump_json_escape("\x1f\x01", buf, sizeof(buf));
	CHECK_U64("two control chars escaped length", 12, need);
	CHECK("two control chars escaped", strcmp(buf, "\\u001f\\u0001") == 0);

	/* Truncation must not write past the buffer. */
	memset(buf, 0xff, sizeof(buf));
	need = dmr_dump_json_escape("abcdef", buf, 3);
	CHECK_U64("truncated escape still reports full length", 6, need);
	CHECK("truncated buffer is NUL terminated",
	      buf[0] == 'a' && buf[1] == 'b' && buf[2] == '\0');

	/* A zero-size buffer must not be written at all. */
	need = dmr_dump_json_escape("x", NULL, 0);
	CHECK_U64("zero-size buffer reports full length", 1, need);
}

static void test_fmt_bytes(void)
{
	char buf[32];

	printf("status byte formatting (dmr_fmt_bytes)\n");

	CHECK("below 1 KiB stays integer bytes",
	      strcmp(dmr_fmt_bytes(0, buf, sizeof(buf)), "0 B") == 0);
	CHECK("1023 B stays integer bytes",
	      strcmp(dmr_fmt_bytes(1023, buf, sizeof(buf)), "1023 B") == 0);
	CHECK("1 KiB scales to K with 3 decimals",
	      strcmp(dmr_fmt_bytes(1024, buf, sizeof(buf)), "1.000K") == 0);
	CHECK("1.5 KiB scales to K",
	      strcmp(dmr_fmt_bytes(1536, buf, sizeof(buf)), "1.500K") == 0);
	CHECK("1 MiB scales to M",
	      strcmp(dmr_fmt_bytes(1024ULL * 1024, buf, sizeof(buf)),
		     "1.000M") == 0);
	CHECK("153930473472 B scales to G",
	      strcmp(dmr_fmt_bytes(153930473472ULL, buf, sizeof(buf)),
		     "143.359G") == 0);
	CHECK("1 TiB scales to T",
	      strcmp(dmr_fmt_bytes(1024ULL * 1024 * 1024 * 1024, buf,
				   sizeof(buf)),
		     "1.000T") == 0);
	CHECK("u64 max saturates at E scale",
	      strcmp(dmr_fmt_bytes(~0ULL, buf, sizeof(buf)),
		     "16.000E") == 0);
}

/* ------------------------------------------------------------------ */
/* Promotion ghost table (dm-rtier-tier-ghost.h, kernel's exact code)  */
/* ------------------------------------------------------------------ */

static void test_ghost(void)
{
	static struct rtier_ghost_entry t[RTIER_GHOST_TABLE_SIZE];
	unsigned int s, i;

	printf("promotion ghost table\n");

	memset(t, 0xff, sizeof(t));

	/* Sentinel: an all-0xFF (initialized) table has no entries. */
	s = rtier_ghost_lookup(t, 0);
	CHECK_U64("initialized table misses chunk 0", RTIER_GHOST_TABLE_SIZE, s);

	/* A zeroed table would read as "chunk 0 present" - the reason the
	 * sentinel init exists. */
	memset(t, 0, sizeof(t));
	s = rtier_ghost_lookup(t, 0);
	CHECK_U64("zeroed table reads chunk 0 as present", 0, s);
	memset(t, 0xff, sizeof(t));

	/* Insert / lookup / remove round trip; chunk 0 is legal. */
	s = rtier_ghost_insert(t, 0, 100);
	CHECK("chunk 0 inserts", s != RTIER_GHOST_TABLE_SIZE);
	s = rtier_ghost_lookup(t, 0);
	CHECK("chunk 0 found", s != RTIER_GHOST_TABLE_SIZE);
	CHECK_U64("chunk 0 id", 0, t[s].req.chunk);
	CHECK("chunk 0 removed", rtier_ghost_remove(t, 0));
	s = rtier_ghost_lookup(t, 0);
	CHECK_U64("chunk 0 gone after remove", RTIER_GHOST_TABLE_SIZE, s);

	/* Collision + tombstone (lazy deletion): removing an earlier
	 * slot must not hide a later entry in the same probe window, and
	 * inserts must reuse the tombstone before a fresh empty slot.
	 * Chunks 0, 512 and 1024 all hash to home slot 0 (x & 511). */
	memset(t, 0xff, sizeof(t));
	s = rtier_ghost_insert(t, 0, 100);
	CHECK_U64("collision: chunk 0 at home slot", 0, s);
	s = rtier_ghost_insert(t, 512, 200);
	CHECK_U64("collision: chunk 512 displaced to slot 1", 1, s);
	CHECK("collision: chunk 0 removed", rtier_ghost_remove(t, 0));
	s = rtier_ghost_lookup(t, 512);
	CHECK("collision: chunk 512 still found after 0 removed",
	      s != RTIER_GHOST_TABLE_SIZE);
	CHECK_U64("collision: chunk 512 id", 512, t[s].req.chunk);
	CHECK("collision: chunk 512 removed", rtier_ghost_remove(t, 512));
	s = rtier_ghost_lookup(t, 512);
	CHECK_U64("collision: chunk 512 gone", RTIER_GHOST_TABLE_SIZE, s);
	/* Both slots are now tombstones: a new same-hash chunk reuses
	 * slot 0 (the earliest tombstone), not slot 2 (the empty one). */
	s = rtier_ghost_insert(t, 1024, 300);
	CHECK_U64("collision: tombstone reused", 0, s);
	CHECK_U64("collision: reused entry id", 1024, t[s].req.chunk);
	CHECK("collision: reused entry fresh ts", t[s].ts == 300);

	/* Insert initializes every field to its defined state (the empty
	 * table is 0xFF: cooldown/retries/copy would otherwise start at
	 * ~4.29e9). */
	memset(t, 0xff, sizeof(t));
	s = rtier_ghost_insert(t, 5, 1000);
	CHECK("fresh entry ts", t[s].ts == 1000);
	CHECK("fresh entry has no cooldown", t[s].cooldown_ts == 0);
	CHECK("fresh entry retry_active", t[s].req.retry_active == 0);
	CHECK("fresh entry retry_eintr", t[s].req.retry_eintr == 0);
	CHECK("fresh entry copy_block", t[s].req.copy_block == 0);
	CHECK("fresh entry next_ts", t[s].req.next_ts == 0);
	CHECK("fresh entry target unmapped",
	      t[s].req.target == RTIER_PROMOTE_UNMAPPED);
	CHECK("fresh entry copy_wp", t[s].req.copy_wp == 0);
	CHECK("fresh entry copy_weight", t[s].req.copy_weight == 0);
	CHECK("fresh entry not promoting", !(t[s].flags & RTIER_GHOST_PROMOTING));

	/* Promoting state machine: set -> hits do not re-trigger ->
	 * clear -> hits can re-trigger. */
	s = rtier_ghost_lookup(t, 5);
	t[s].flags |= RTIER_GHOST_PROMOTING;
	s = rtier_ghost_lookup(t, 5);
	CHECK("promoting entry stays present", s != RTIER_GHOST_TABLE_SIZE);
	CHECK("promoting bit readable", (t[s].flags & RTIER_GHOST_PROMOTING) != 0);
	t[s].flags &= ~RTIER_GHOST_PROMOTING;
	CHECK("promoting bit clearable",
	      !(t[s].flags & RTIER_GHOST_PROMOTING));

	/* Insert-refresh: an existing non-promoting entry is refreshed,
	 * not duplicated. */
	rtier_ghost_insert(t, 5, 2000);
	s = rtier_ghost_lookup(t, 5);
	CHECK_U64("refresh keeps ts current", 2000, t[s].ts);

	/* Insert of a promoting entry is a no-op (in-flight request). */
	t[s].flags |= RTIER_GHOST_PROMOTING;
	t[s].req.copy_block = 7;
	rtier_ghost_insert(t, 5, 3000);
	CHECK("promoting entry not refreshed (ts)", t[s].ts == 2000);
	CHECK("promoting entry not refreshed (copy_block)",
	      t[s].req.copy_block == 7);
	t[s].flags = 0;

	/* Cooldown state machine: in-cooldown -> hit skips; expiry ->
	 * hit re-triggers. */
	t[s].cooldown_ts = 5000;
	CHECK("inside cooldown", rtier_ghost_in_cooldown(&t[s], 4000));
	CHECK("cooldown expired", !rtier_ghost_in_cooldown(&t[s], 5000));

	/* Expiry: ts + ttl in the past. */
	t[s].ts = 1000;
	CHECK("not expired before ttl", !rtier_ghost_expired(&t[s], 1999, 1000));
	CHECK("expired at ttl boundary", rtier_ghost_expired(&t[s], 2000, 1000));

	/* TTL floor: max(60, 2 x period) seconds. */
	CHECK_U64("ttl period 1 s floors at 60", 60, rtier_ghost_ttl_secs(1));
	CHECK_U64("ttl period 30 s floors at 60", 60, rtier_ghost_ttl_secs(30));
	CHECK_U64("ttl period 600 s doubles", 1200, rtier_ghost_ttl_secs(600));

	/* Retry double counter: independent quotas. */
	memset(t, 0xff, sizeof(t));
	s = rtier_ghost_insert(t, 9, 0);
	/* (E,A,E,A,E,A) alternation: each kind burns only its own quota. */
	t[s].req.retry_eintr++;
	t[s].req.retry_active++;
	t[s].req.retry_eintr++;
	t[s].req.retry_active++;
	t[s].req.retry_eintr++;
	t[s].req.retry_active++;
	CHECK("eintr quota independent after alternation",
	      t[s].req.retry_eintr == 3);
	CHECK("active quota independent after alternation",
	      t[s].req.retry_active == 3);
	CHECK("eintr exhausted at its own cap",
	      t[s].req.retry_eintr >= RTIER_GHOST_EINTR_RETRIES);
	CHECK("active far from its own cap",
	      t[s].req.retry_active < RTIER_GHOST_ACTIVE_RETRIES);

	/* Probe window: entries outside the 8-slot window are invisible
	 * to lookup and insert eviction. Fill a whole window. */
	memset(t, 0xff, sizeof(t));
	for (i = 0; i < RTIER_GHOST_PROBE_LIMIT; i++)
		rtier_ghost_insert(t, i, 1000 + i);
	s = rtier_ghost_lookup(t, 0);
	CHECK("window entry found", s != RTIER_GHOST_TABLE_SIZE);
	/* The window is full: an insert hashing into it must evict the
	 * oldest non-promoting entry, never touch a promoting one. */
	t[s].flags |= RTIER_GHOST_PROMOTING;	/* slot 0 promoting */
	s = rtier_ghost_insert(t, 1024, 2000);
	CHECK("insert evicts inside the full window",
	      s != RTIER_GHOST_TABLE_SIZE);
	CHECK("promoting entry survived the eviction",
	      rtier_ghost_lookup(t, 0) != RTIER_GHOST_TABLE_SIZE);
	CHECK("promoting bit survived the eviction",
	      (t[rtier_ghost_lookup(t, 0)].flags & RTIER_GHOST_PROMOTING) != 0);
	CHECK("the oldest entry was evicted",
	      rtier_ghost_lookup(t, 1) == RTIER_GHOST_TABLE_SIZE);
	CHECK("the inserted chunk is present",
	      rtier_ghost_lookup(t, 1024) != RTIER_GHOST_TABLE_SIZE);
	/* All-promoting window: the insert is dropped. */
	for (i = 0; i < RTIER_GHOST_PROBE_LIMIT; i++) {
		if (t[i].req.chunk != RTIER_PROMOTE_UNMAPPED)
			t[i].flags |= RTIER_GHOST_PROMOTING;
	}
	s = rtier_ghost_insert(t, 2048, 3000);
	CHECK("all-promoting window drops the insert",
	      s == RTIER_GHOST_TABLE_SIZE);
	CHECK("dropped chunk not present",
	      rtier_ghost_lookup(t, 2048) == RTIER_GHOST_TABLE_SIZE);

	/* Time wrap: comparisons are wrap-safe across the unsigned long
	 * boundary. */
	CHECK("wrap: past is before now",
	      rtier_tier_time_before((unsigned long)-10, 10));
	CHECK("wrap: now is after past",
	      rtier_tier_time_after_eq(10, (unsigned long)-10));
	CHECK("wrap: deadline due across the wrap",
	      rtier_tier_time_before_eq((unsigned long)-10, 10));
	CHECK("wrap: not yet due", !rtier_tier_time_before_eq(20, 10));

	/* Queue pick (shared with the kernel worker): the empty 0xFF
	 * table must not produce a due request - a bare promoting-bit
	 * test would read every empty slot as promoting (its flags are
	 * 0xFFFFFFFF). */
	memset(t, 0xff, sizeof(t));
	s = rtier_ghost_next_due(t, 100);
	CHECK("empty 0xFF table has no due request",
	      s == RTIER_GHOST_TABLE_SIZE);
	s = rtier_ghost_insert(t, 3, 100);
	t[s].flags |= RTIER_GHOST_PROMOTING;
	t[s].req.next_ts = 100;	/* due at now == 100 */
	s = rtier_ghost_next_due(t, 100);
	CHECK("due promoting entry picked", s != RTIER_GHOST_TABLE_SIZE);
	CHECK_U64("due promoting entry id", 3, t[s].req.chunk);
	s = rtier_ghost_next_due(t, 99);
	CHECK("not-yet-due entry skipped",
	      s == RTIER_GHOST_TABLE_SIZE);

	/* Backoff head: a backing-off head is skipped, the due request
	 * behind it is picked (N1). */
	{
		struct rtier_ghost_entry *e0 = &t[rtier_ghost_lookup(t, 3)];
		unsigned int s1;

		e0->req.next_ts = 1000;	/* backing off */
		s1 = rtier_ghost_insert(t, 77, 100);
		t[s1].flags |= RTIER_GHOST_PROMOTING;
		t[s1].req.next_ts = 0;	/* due */
		s = rtier_ghost_next_due(t, 500);
		CHECK("due request behind the backoff head picked",
		      s != RTIER_GHOST_TABLE_SIZE);
		CHECK_U64("picked the due request, not the head", 77,
			  t[s].req.chunk);
	}

	/* Min-next-ts scan: empty 0xFF table -> false; queued -> the
	 * wrap-safe minimum. */
	{
		unsigned long min_ts = 0;
		struct rtier_promote_req cands2[4];

		memset(cands2, 0xff, sizeof(cands2));
		memset(t, 0xff, sizeof(t));
		CHECK("empty queue has no min deadline",
		      !rtier_promote_queue_min_next_ts(cands2, 4, t,
						       &min_ts));
		cands2[0].chunk = 12;
		cands2[0].next_ts = 300;
		cands2[1].chunk = 13;
		cands2[1].next_ts = (unsigned long)-10;	/* wrapped */
		CHECK("queued candidates have a min deadline",
		      rtier_promote_queue_min_next_ts(cands2, 4, t,
						      &min_ts));
		CHECK("wrap-safe minimum picked",
		      rtier_tier_time_before_eq(min_ts, (unsigned long)-10) &&
		      rtier_tier_time_before_eq((unsigned long)-10, min_ts));
	}
}

/* ------------------------------------------------------------------ */
/* Promotion heat map arithmetic (dm-rtier-tier-heat.h, kernel's code) */
/* ------------------------------------------------------------------ */

static void test_tier_heat(void)
{
	static struct rtier_promote_req cands[RTIER_TIER_PROMOTE_QUEUE_MAX];
	struct rtier_heat_topk topk[RTIER_TIER_SCAN_MAXCAND];
	unsigned int i, s;

	printf("promotion heat map arithmetic\n");

	/* Saturated bump: u16 heat saturates at 65535, never wraps. */
	CHECK_U64("heat 0 bumps to 1", 1, rtier_heat_bump(0));
	CHECK_U64("heat 254 bumps to 255", 255, rtier_heat_bump(254));
	CHECK_U64("heat 255 bumps to 256", 256, rtier_heat_bump(255));
	CHECK_U64("heat 65534 bumps to 65535", 65535, rtier_heat_bump(65534));
	CHECK_U64("heat 65535 saturates", 65535, rtier_heat_bump(65535));

	/* Aging halves; candidate thresholding uses the pre-age heat
	 * (max 65535) while the queue/swap keeps the aged value. */
	CHECK_U64("heat 255 ages to 127", 127, rtier_heat_age(255));
	CHECK_U64("heat 65535 ages to 32767", 32767, rtier_heat_age(65535));
	CHECK_U64("heat 1 ages to 0", 0, rtier_heat_age(1));
	CHECK("threshold 65535 passes the maximum pre-age heat",
	      rtier_heat_above_min(65535, 65535));
	CHECK("threshold 65536 rejects the maximum pre-age heat",
	      !rtier_heat_above_min(65535, 65536));

	/* Heat histogram bucket indexing: 64 power-law buckets (m=0.3)
	 * over 0..65535. */
	CHECK_U64("hist bucket 0 is 0", 0, rtier_heat_hist_bucket(0));
	CHECK_U64("hist bucket 1 is 1", 1, rtier_heat_hist_bucket(1));
	CHECK_U64("hist bucket 3 is 1", 1, rtier_heat_hist_bucket(3));
	CHECK_U64("hist bucket 4 is 2", 2, rtier_heat_hist_bucket(4));
	CHECK_U64("hist bucket 7 is 2", 2, rtier_heat_hist_bucket(7));
	CHECK_U64("hist bucket 8 is 3", 3, rtier_heat_hist_bucket(8));
	CHECK_U64("hist bucket 16 is 4", 4, rtier_heat_hist_bucket(16));
	CHECK_U64("hist bucket 27 is 4", 4, rtier_heat_hist_bucket(27));
	CHECK_U64("hist bucket 28 is 5", 5, rtier_heat_hist_bucket(28));
	CHECK_U64("hist bucket 65535 is 63", 63,
		  rtier_heat_hist_bucket(65535));

	/* Display row ranges must be derived from the bucket function,
	 * not just self-consistent with their own hardcoded copy: scan
	 * the whole heat domain and compare each row's first/last heat
	 * with dmr_heat_hist_row_range(). */
	{
		bool rows_ok = true;

		for (i = 0; i < 8; i++) {
			unsigned int lo, hi, h;
			unsigned int first = 0, last = 0;
			bool seen = false;

			dmr_heat_hist_row_range(i, &lo, &hi);
			for (h = 0; h <= 65535; h++) {
				if (rtier_heat_hist_bucket(h) / 8 != i)
					continue;
				if (!seen) {
					first = h;
					seen = true;
				}
				last = h;
			}
			if (!seen || lo != first || hi != last)
				rows_ok = false;
		}
		CHECK("all 8 heat-histogram row ranges match the bucket function",
		      rows_ok);
	}

	/* Top-K slot carries the pre-age heat for the trace events. */
	{
		memset(topk, 0xff, sizeof(topk));
		CHECK("topk full add stores pre-age heat",
		      rtier_heat_topk_add_full(topk, 4, 1, 5, 9));
		CHECK_U64("topk full pre-age heat", 9, topk[0].pre_heat);
	}

	/* The replacement branch of add_full must also refresh pre_heat.
	 * Fill a K=2 table and replace its minimum with a hotter chunk
	 * whose aged/pre-age values differ, so removing the replacement
	 * assignment cannot pass. */
	{
		memset(topk, 0xff, sizeof(topk));
		CHECK("topk full fills slot a",
		      rtier_heat_topk_add_full(topk, 2, 10, 100, 101));
		CHECK("topk full fills slot b",
		      rtier_heat_topk_add_full(topk, 2, 20, 200, 201));
		CHECK("topk full replaces the minimum",
		      rtier_heat_topk_add_full(topk, 2, 30, 300, 301));
		CHECK_U64("replaced slot chunk", 30, topk[0].chunk);
		CHECK_U64("replaced slot aged heat", 300, topk[0].heat);
		CHECK_U64("replaced slot pre-age heat", 301, topk[0].pre_heat);
		CHECK_U64("kept slot pre-age heat", 201, topk[1].pre_heat);
	}

	/* Top-K with min-element replacement. */
	memset(topk, 0xff, sizeof(topk));
	CHECK("topk adds into empty slot", rtier_heat_topk_add(topk, 4, 1, 5));
	CHECK("topk adds a second", rtier_heat_topk_add(topk, 4, 2, 9));
	CHECK("topk adds a third", rtier_heat_topk_add(topk, 4, 3, 3));
	CHECK("topk adds a fourth", rtier_heat_topk_add(topk, 4, 4, 7));
	CHECK("topk drops below the minimum",
	      !rtier_heat_topk_add(topk, 4, 5, 2));
	CHECK("topk replaces the minimum", rtier_heat_topk_add(topk, 4, 6, 6));
	{
		bool has3 = false, has6 = false;

		for (i = 0; i < 4; i++) {
			if (topk[i].chunk == 3)
				has3 = true;
			if (topk[i].chunk == 6)
				has6 = true;
		}
		CHECK("topk replaced the minimum element", !has3 && has6);
	}
	/* K == 0 drops everything. */
	CHECK("topk K=0 drops", !rtier_heat_topk_add(topk, 0, 9, 9));

	/* Candidate queue: add / find / dedup / full behaviour. The
	 * empty queue is the 0xFF sentinel layout (a zeroed slot would
	 * read as "chunk 0 queued"). */
	memset(cands, 0xff, sizeof(cands));
	s = rtier_heat_cand_add(cands, 4, 10);
	CHECK("cand enqueues", s != 4);
	CHECK("cand field init: retry_active", cands[s].retry_active == 0);
	CHECK("cand field init: copy_block", cands[s].copy_block == 0);
	CHECK("cand field init: next_ts", cands[s].next_ts == 0);
	CHECK("cand field init: target unmapped",
	      cands[s].target == RTIER_PROMOTE_UNMAPPED);
	CHECK("cand find hits", rtier_heat_cand_find(cands, 4, 10) == s);
	CHECK("cand find misses", rtier_heat_cand_find(cands, 4, 11) == 4);
	/* A reused slot must not inherit stale state. */
	cands[s].retry_active = 99;
	cands[s].chunk = RTIER_PROMOTE_UNMAPPED;
	s = rtier_heat_cand_add(cands, 4, 20);
	CHECK("cand reuse resets retry_active", cands[s].retry_active == 0);
	/* Queue full: drop, never overwrite. */
	rtier_heat_cand_add(cands, 4, 21);
	rtier_heat_cand_add(cands, 4, 22);
	rtier_heat_cand_add(cands, 4, 23);
	s = rtier_heat_cand_add(cands, 4, 24);
	CHECK("full queue drops the candidate", s == 4);
	CHECK("full queue kept the in-queue request",
	      rtier_heat_cand_find(cands, 4, 20) != 4);

	/* Switch short-circuit: two-level AND truth table. */
	CHECK("switches 0/0 ghost off", !rtier_tier_ghost_eff(0, 0));
	CHECK("switches 0/1 ghost off", !rtier_tier_ghost_eff(0, 1));
	CHECK("switches 1/0 ghost off", !rtier_tier_ghost_eff(1, 0));
	CHECK("switches 1/1 ghost on", rtier_tier_ghost_eff(1, 1));
	CHECK("switches 0/0 heat off", !rtier_tier_heat_eff(0, 0));
	CHECK("switches 0/1 heat off", !rtier_tier_heat_eff(0, 1));
	CHECK("switches 1/0 heat off", !rtier_tier_heat_eff(1, 0));
	CHECK("switches 1/1 heat on", rtier_tier_heat_eff(1, 1));

	/* Parameter normalization. */
	CHECK_U64("age 0 clamps to 1", 1, rtier_tier_age_period_norm(0));
	CHECK_U64("age UINT_MAX clamps to 86400",
		  86400, rtier_tier_age_period_norm(0xffffffffU));
	CHECK_U64("age 600 passes", 600, rtier_tier_age_period_norm(600));
	CHECK_U64("batch 0 clamps to 1", 1, rtier_tier_batch_norm(0));
	CHECK_U64("batch huge clamps to queue max",
		  RTIER_TIER_PROMOTE_QUEUE_MAX,
		  rtier_tier_batch_norm(0xffffffffU));
	CHECK_U64("batch 8 passes", 8, rtier_tier_batch_norm(8));
	CHECK_U64("promote hwm 101 clamps to 100",
		  100, rtier_promote_hwm_norm(101));
	CHECK("promote gate at the mark opens",
	      rtier_promote_free_ok(70, 70));
	CHECK("promote gate below the mark closes",
	      !rtier_promote_free_ok(70, 69));

	/* Headroom: hysteresis truncation and the unsigned underflow
	 * guard. */
	CHECK_U64("headroom free 83 hwm 60 of 6", 1,
		  rtier_promote_headroom(83, 60, 6));
	CHECK_U64("headroom free 60 hwm 60 is 0",
		  0, rtier_promote_headroom(60, 60, 6));
	CHECK_U64("headroom free 40 hwm 60 never wraps",
		  0, rtier_promote_headroom(40, 60, 6));
	CHECK_U64("headroom free 70 hwm 60 of 30", 3,
		  rtier_promote_headroom(70, 60, 30));
	CHECK_U64("headroom free 100 hwm 60 of 6", 2,
		  rtier_promote_headroom(100, 60, 6));

	/* Debug slice isolation: only with a progress pointer. */
	CHECK("slice active with progress", rtier_tier_slice_active(1, true));
	CHECK("slice inert without progress",
	      !rtier_tier_slice_active(1, false));
	CHECK("slice 0 inert", !rtier_tier_slice_active(0, true));

	/* Re-arm delay: a due (or stale due) deadline collapses to 0 -
	 * the unsigned subtraction must never wrap into a huge delay. */
	CHECK_U64("stale due deadline arms 0",
		  0, rtier_promote_rearm_delay(0, 100));
	CHECK_U64("past deadline arms 0",
		  0, rtier_promote_rearm_delay(99, 100));
	CHECK_U64("future deadline arms the difference",
		  5, rtier_promote_rearm_delay(105, 100));
	CHECK_U64("wrap-safe past deadline arms 0",
		  0, rtier_promote_rearm_delay((unsigned long)-10, 10));
}

/* ------------------------------------------------------------------ */

/* Replacement-SSD minimum estimate: dmr_recover_min_ssd_zones() is
 * exercised black-box against an independent replication of its
 * formula (t20/t26 mode) - the integration suites only cross-check
 * the printed value, this pins the function itself. */
static unsigned int min_ssd_expected(unsigned int nr_chunks,
				     unsigned int nr_reserved,
				     unsigned int smr_zones,
				     unsigned int zone_blocks,
				     int runt)
{
	unsigned int zbb = zone_blocks >> 15;
	unsigned int nr_map_blocks = (nr_chunks + 511) / 512;
	unsigned int smr_usable = smr_zones > 1 ? smr_zones - 1 : 0;
	unsigned int min_ssd = 0;
	int pass;

	if (!zbb)
		zbb = 1;
	if (runt && smr_usable > 0)
		smr_usable--;

	for (pass = 0; pass < 4; pass++) {
		unsigned int total = smr_zones + min_ssd;
		unsigned int nr_bitmap_blocks = total * zbb;
		unsigned int nr_meta_blocks =
			1 + nr_map_blocks + (nr_chunks + 1023) / 1024 +
			nr_bitmap_blocks;
		unsigned int nr_meta_zones =
			(nr_meta_blocks + zone_blocks - 1) / zone_blocks;
		unsigned int data_overflow =
			nr_chunks + nr_reserved > smr_usable ?
			nr_chunks + nr_reserved - smr_usable : 0;
		unsigned int next = 2 * nr_meta_zones + data_overflow;

		if (next <= min_ssd)
			break;
		min_ssd = next;
	}

	return min_ssd + 1;
}

static void min_ssd_case(const char *name, unsigned int nr_chunks,
			 unsigned int nr_reserved, unsigned int smr_zones,
			 unsigned int zone_blocks, int runt)
{
	struct dmr_block_dev bdev[2];
	struct dmr_dev dev;
	struct dm_rtier_ckpt_super ckpt;

	memset(bdev, 0, sizeof(bdev));
	memset(&dev, 0, sizeof(dev));
	memset(&ckpt, 0, sizeof(ckpt));
	dev.nr_bdev = 2;
	dev.bdev = bdev;
	dev.zone_nr_blocks = zone_blocks;
	bdev[1].runt_sectors = runt ? 1 : 0;
	ckpt.nr_chunks = __cpu_to_le32(nr_chunks);
	ckpt.nr_reserved_seq = __cpu_to_le32(nr_reserved);
	ckpt.nr_zoned_zones = __cpu_to_le32(smr_zones);

	unsigned int got = 0;
	int rc = dmr_recover_min_ssd_zones(&dev, &ckpt, &got);

	CHECK_U64(name, min_ssd_expected(nr_chunks, nr_reserved, smr_zones,
					 zone_blocks, runt), got);
	CHECK_U64("min-SSD estimate succeeds", 0, rc);
}

static void test_recover_min_ssd(void)
{
	printf("replacement-SSD minimum estimate\n");

	/*
	 * Unknown zone size: the function divides by dev.zone_nr_blocks, so
	 * it must report an error instead of returning a fabricated count
	 * (the entry guard used to return 0, which callers printed as
	 * "~0 zones"; the pre-guard version divided by zero - SIGFPE).
	 */
	{
		struct dmr_block_dev bdev[2];
		struct dmr_dev dev;
		struct dm_rtier_ckpt_super ckpt;
		unsigned int got = 12345;
		int rc;

		memset(bdev, 0, sizeof(bdev));
		memset(&dev, 0, sizeof(dev));
		memset(&ckpt, 0, sizeof(ckpt));
		dev.nr_bdev = 2;
		dev.bdev = bdev;
		dev.zone_nr_blocks = 0;
		ckpt.nr_chunks = __cpu_to_le32(30);
		ckpt.nr_reserved_seq = __cpu_to_le32(1);
		ckpt.nr_zoned_zones = __cpu_to_le32(32);
		rc = dmr_recover_min_ssd_zones(&dev, &ckpt, &got);
		CHECK_U64("unknown zone size is an error", -1, rc);
		CHECK_U64("unknown zone size leaves the out value untouched",
			  12345, got);
	}

	/* t26 §8 geometry: 30 chunks, reserved clamped to 7, 16 SMR
	 * zones -> prints ~9 (the replacement device is 8 zones and
	 * still fits because the printout is advisory). */
	min_ssd_case("t26 geometry (30 chunks, 7 reserved, 16 SMR)", 30, 7,
		     16, 16384, 0);
	/* A large SMR absorbs every chunk: the floor is 2x metadata. */
	min_ssd_case("SMR absorbs everything (floor 2x meta)", 20, 7, 128,
		     16384, 0);
	/* The SMR runt subtracts one usable zone (only when it exists). */
	min_ssd_case("SMR runt subtracts one usable zone", 30, 7, 16, 16384, 1);
	/* Small zones: the bitmap block count per zone is nonzero. */
	min_ssd_case("small zones (4096 blocks)", 30, 7, 16, 4096, 0);
	/* A tiny SMR: every chunk must overflow onto the SSD. */
	min_ssd_case("tiny SMR (all data overflows)", 30, 7, 4, 16384, 0);
}

static void test_meta_gen(void)
{
	unsigned long long g, log, prim;
	unsigned int i;

	printf("metadata set generation arithmetic\n");

	/* Log commits one above the primary, the primary completes two
	 * above its own value: after every flush the sets are exactly one
	 * apart and never tie (whatever the starting parity). */
	g = 10;
	for (i = 0; i < 8; i++) {
		log = rtier_meta_log_gen(g);
		prim = rtier_meta_primary_gen(g);
		CHECK("primary stays one above the log after a flush",
		      prim == log + 1);
		CHECK("staggered generations never tie",
		      log != prim && prim != g);
		g = prim;
	}
	/* The same holds from an odd starting generation. */
	g = 11;
	for (i = 0; i < 8; i++) {
		log = rtier_meta_log_gen(g);
		prim = rtier_meta_primary_gen(g);
		CHECK("staggered generations never tie (odd start)",
		      log != prim && prim != g);
		CHECK("primary stays one above the log after a flush",
		      prim == log + 1);
		g = prim;
	}
	CHECK_U64("log gen of 0", 1, rtier_meta_log_gen(0));
	CHECK_U64("primary gen of 0", 2, rtier_meta_primary_gen(0));

	/* Recovery: one below the intact source, zero source -> zero. */
	CHECK_U64("recover gen one below the source",
		  41, rtier_meta_recover_gen(42));
	CHECK_U64("recover gen of a zero source", 0,
		  rtier_meta_recover_gen(0));
	CHECK_U64("recover gen of a one source", 0,
		  rtier_meta_recover_gen(1));

	/* Loader choice: strictly higher generation wins; an equal pair
	 * loads only when the two sets are byte-identical. */
	CHECK("higher gen0 wins", 0 == rtier_meta_choose(5, 4, true));
	CHECK("higher gen1 wins", 1 == rtier_meta_choose(3, 7, false));
	CHECK("equal identical loads set 0",
	      0 == rtier_meta_choose(9, 9, true));
	CHECK("equal differing sets refuse",
	      -1 == rtier_meta_choose(9, 9, false));
}

static void test_qos(void)
{
	printf("SMR traffic QoS layering\n");

	/*
	 * rtier_qos_ioprio() and rtier_throttle_limited() come from
	 * dm-rtier-qos.h, the exact code the kernel copy paths run, so
	 * these exercise the real class mapping and the real token-bucket
	 * arithmetic without root.
	 */
	CHECK_U64("reclaim maps to IDLE class",
		  IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0),
		  rtier_qos_ioprio(RTIER_QOS_RECLAIM));
	CHECK_U64("promote maps to IDLE class",
		  IOPRIO_PRIO_VALUE(IOPRIO_CLASS_IDLE, 0),
		  rtier_qos_ioprio(RTIER_QOS_PROMOTE));
	CHECK_U64("emergency maps to RT class",
		  IOPRIO_PRIO_VALUE(IOPRIO_CLASS_RT, 0),
		  rtier_qos_ioprio(RTIER_QOS_EMERGENCY));
	CHECK_U64("user maps to BE norm",
		  IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, IOPRIO_NORM),
		  rtier_qos_ioprio(RTIER_QOS_USER));

	/*
	 * Token-bucket decision. throttle is a percent: the I/O time
	 * fraction io_period/total_period must not exceed it. The unit
	 * test also pins the equivalence between the 64-bit form here and
	 * the kcopyd form "io_period - throttle*total_period/100 > 0":
	 * for the boundary values below they always agree.
	 */
	CHECK("50% io exceeds a 40% limit",
	      rtier_throttle_limited(40, 50, 100));
	CHECK("50% io is within a 50% limit",
	      !rtier_throttle_limited(50, 50, 100));
	CHECK("50% io is within a 60% limit",
	      !rtier_throttle_limited(60, 50, 100));
	CHECK("throttle 100 disables the limit even at 100% io",
	      !rtier_throttle_limited(100, 100, 100));
	CHECK("throttle >100 disables the limit",
	      !rtier_throttle_limited(150, 100, 100));
	/* 0% throttle: any nonzero I/O time is over the mark. */
	CHECK("0% throttle blocks any io", rtier_throttle_limited(0, 1, 100));
	CHECK("0% throttle with no io is not limited",
	      !rtier_throttle_limited(0, 0, 100));
	/*
	 * Boundary equivalence: floor(throttle*total/100) is the kcopyd
	 * skew threshold, so io == that floor is NOT limited while
	 * io == floor+1 IS. 40*100/100 = 40: io=40 passes, io=41 limits.
	 */
	CHECK("io == floor(40*100/100)=40 passes",
	      !rtier_throttle_limited(40, 40, 100));
	CHECK("io == floor+1 = 41 limits",
	      rtier_throttle_limited(40, 41, 100));
	/* A non-integer floor: 33*100/100 = 33 exactly, use 33/2. */
	CHECK("io == floor(33*99/100)=32 passes",
	      !rtier_throttle_limited(33, 32, 99));
	CHECK("io == floor+1 = 33 limits",
	      rtier_throttle_limited(33, 33, 99));
	/* 64-bit safety: a huge total_period must not wrap. */
	CHECK("huge periods do not overflow (limited)",
	      rtier_throttle_limited(90, 0x80000000U, 0x80000000U));
	CHECK("huge periods do not overflow (passes)",
	      !rtier_throttle_limited(100, 0x80000000U, 0x80000000U));
}

/* ------------------------------------------------------------------ */

int main(void)
{
	printf("dm-rtier unit tests\n\n");

	test_bitmap();
	test_conversions();
	test_magic();
	test_zone_predicates();
	test_wp_block();
	test_addr_mapping();
	test_runt_zones();
	test_crc();
	test_discard_cap();
	test_reclaim_hwm();
	test_migrate_dir();
	test_layout();
	test_dump_role();
	test_dump_json_escape();
	test_fmt_bytes();
	test_status_tier_parse();
	test_status_promote_parse();
	test_status_shadow_parse();
	test_status_biopath_parse();
	test_status_cwwork_parse();
	test_status_pathb_parse();
	test_status_params_parse();
	test_status_qos_parse();
	test_status_geometry_parse();
	test_set_bdev_zone_size();
	test_status_migrate_parse();
	test_pathb_primitives();
	test_trace_abi();
	test_lru_throttle();
	test_shadow_shared();
	test_ghost();
	test_tier_heat();
	test_recover_min_ssd();
	test_meta_gen();
	test_qos();

	printf("\n%d tests, %d failed\n", tests_run, tests_failed);
	return tests_failed ? 1 : 0;
}
