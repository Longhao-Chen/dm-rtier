#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Global zone-id layout guard rails: SMR first, SSD after it.
#
# The global zone-id space puts the zoned device first (ids 0..nr_zoned_zones-1)
# and the regular device after it. Nothing on disk records the boundary as such:
# it is recomputed on both sides from the SMR zone count, so a divergence
# silently shifts every id. This suite asserts the invariants explicitly:
#
#   1. layout    : tool and kernel agree on the SMR zone count, the SMR sits at
#                  offset 0 and the SSD at nr_zoned_zones (blocks: x
#                  zone_nr_blocks); the primary super block records that same
#                  non-zero block, the tertiary one stays at SMR block 0.
#   2. bitmaps   : "--check" skips the bitmap of the tertiary zone (the first
#                  zone of the *zoned* device) and of no other zone. Both
#                  directions are asserted with injected dirty bits, because
#                  either mistake is silent - the bitmaps involved are empty in
#                  a healthy target, so a wrong skip changes nothing visible.
#   3. runt      : a zoned device whose capacity is not a multiple of the zone
#                  size is accepted: the runt occupies a whole global zone id
#                  but is never usable or allocatable. zloop always rounds down,
#                  so this needs null_blk.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "zone id layout"

if ! is_root; then
	skip "zone id layout" "requires root"; print_summary "zone id layout"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "zone id layout" "dmradm not built"; print_summary "zone id layout"; exit 0
fi
if ! have_zloop; then
	skip "zone id layout" "zloop unavailable"; print_summary "zone id layout"; exit 0
fi

DM="${DM_PREFIX}lay"

dmesg_mark

# Zone count and block offset reported by dmradm for one backing device.
tool_zones()  { awk -v d="$2:" '$1 == d { f = 1; next } f && /zones, offset/ { print $1; exit }' <<< "$1"; }
tool_offset() { awk -v d="$2:" '$1 == d { f = 1; next } f && /zones, offset/ { print $NF; exit }' <<< "$1"; }

# Zone count and zone-id offset reported by the kernel for one backing device.
kern_zones()  { dmesg_since | grep -oP "\($1\):\s+\K\d+(?= zones of)" | tail -1; }
kern_offset() { dmesg_since | grep -oP "\($1\):\s+\d+ zones of \d+ 512-byte logical sectors \(offset \K\d+" | tail -1; }

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zloop device"; print_summary "zone id layout"; exit 1; }
CACHE=$(loop_create lay-cache 256M) || { fail "create cache device"; print_summary "zone id layout"; exit 1; }

ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
ZONE_BLOCKS=$((ZONE_SECTORS / 8))
SMR_SECTORS=$(blockdev --getsz "$ZDEV")
SMR_ZONES=$((SMR_SECTORS / ZONE_SECTORS))
SSD_OFFSET=$((SMR_ZONES * ZONE_BLOCKS))

# ---------------------------------------------------------------------------
# 1. The two sides must agree on the SMR zone count and on the offsets
# ---------------------------------------------------------------------------

# bdev_nr_zones() is what the kernel uses for the boundary; the tool derives it
# from the capacity and the zone size. sysfs exposes the kernel's own count.
assert_eq "the SMR capacity is zone aligned" "0" \
	"$((SMR_SECTORS % ZONE_SECTORS))"
assert_eq "sysfs nr_zones matches capacity / zone size" "$SMR_ZONES" \
	"$(cat "/sys/block/$(basename "$ZDEV")/queue/nr_zones")"

out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" 2>&1); rc=$?
assert_eq "format succeeds" "0" "$rc"
assert_eq "the tool agrees with the kernel on the SMR zone count" \
	"$SMR_ZONES" "$(tool_zones "$out" "$ZDEV")"
assert_eq "the SMR is first in the global block space" "0" \
	"$(tool_offset "$out" "$ZDEV")"
assert_eq "the SSD follows the SMR" "$SSD_OFFSET" \
	"$(tool_offset "$out" "$CACHE")"

# The primary super block is the first block of the SSD, which is no longer
# global block 0. Its recorded sb_block is checked against the zone id by both
# rtier_check_sb() and dmr_check_sb(), so this is the value that makes a zone
# count divergence a clean mount refusal instead of a silent shift.
assert_eq "the primary super block records the SSD block offset" "$SSD_OFFSET" \
	"$(sb_sb_block "$CACHE")"
assert_eq "the tertiary super block records SMR block 0" "0" \
	"$(sb_sb_block "$ZDEV")"
assert_eq "the tertiary super block carries the checkpoint bit" "1" \
	"$(( $(sb_features "$ZDEV") & 1 ))"

NR_META_BLOCKS=$(sb_nr_meta_blocks "$CACHE")
NR_MAP_BLOCKS=$(sb_nr_map_blocks "$CACHE")
NR_SHADOW_BLOCKS=$(sb_nr_shadow_blocks "$CACHE")
NR_BITMAP_BLOCKS=$(sb_nr_bitmap_blocks "$CACHE")
NR_META_ZONES=$(( (NR_META_BLOCKS + ZONE_BLOCKS - 1) / ZONE_BLOCKS ))
ZBB=$((ZONE_BLOCKS >> 15))
[ "$ZBB" -gt 0 ] || ZBB=1

# One bitmap exists per global zone, so the bitmap area covers both devices.
assert_eq "the bitmap area covers every global zone" \
	"$(( (SMR_ZONES + $(tool_zones "$out" "$CACHE")) * ZBB ))" \
	"$NR_BITMAP_BLOCKS"

# The metadata set must hold SB + map + shadow table + bitmaps.
assert_eq "the metadata block count matches the layout" \
	"$((1 + NR_MAP_BLOCKS + NR_SHADOW_BLOCKS + NR_BITMAP_BLOCKS))" \
	"$NR_META_BLOCKS"

# The secondary set is nr_meta_zones further into the SSD.
assert_eq "the secondary super block records its own global block" \
	"$((SSD_OFFSET + NR_META_ZONES * ZONE_BLOCKS))" \
	"$(sb_sb_block "$CACHE" "$((NR_META_ZONES * ZONE_BLOCKS))")"

# Now let the kernel recompute the same layout.
assert_true "the target starts" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
assert_eq "the kernel agrees on the SMR zone count" "$SMR_ZONES" \
	"$(kern_zones "$(basename "$ZDEV")")"
assert_eq "the kernel puts the SMR at zone id 0" "0" \
	"$(kern_offset "$(basename "$ZDEV")")"
assert_eq "the kernel puts the SSD after the SMR" "$SMR_ZONES" \
	"$(kern_offset "$(basename "$CACHE")")"
assert_true "the target stops" "$DMRADM" --stop "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# 2. The bitmap check skips exactly the tertiary zone
# ---------------------------------------------------------------------------
#
# Bitmap block of a global zone, device-local on the SSD:
#   set * nr_meta_zones * zone_nr_blocks + 1 + nr_map_blocks
#     + nr_shadow_blocks + zone_id * zbb
# Metadata blocks carry no per-block checksum, so a raw write is enough.

bitmap_block() { # <set> <global zone id>
	echo $(( $1 * NR_META_ZONES * ZONE_BLOCKS + 1 + NR_MAP_BLOCKS + \
		NR_SHADOW_BLOCKS + $2 * ZBB ))
}

# Mark blocks 0..7 of a zone valid in one metadata set.
dirty_bitmap() { # <set> <global zone id>
	{ printf '\377'; head -c 4095 /dev/zero; } | \
		dd of="$CACHE" bs=4096 seek="$(bitmap_block "$1" "$2")" count=1 \
			conv=notrunc oflag=direct status=none
}

assert_true "reformat for the bitmap checks" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"

# Verbose mode must not change what is checked or written. The "usable cache
# zones" figure printed by --format/--check used to be computed by decrementing
# dev->nr_cache_zones in place, which (a) made the secondary super block check
# compare nr_reserved_seq against a too small value and report a bogus error,
# and (b) mirrored the decremented count into the format-time checkpoint.
assert_true "check is clean in verbose mode" \
	"$DMRADM" --check "$CACHE" "$ZDEV" --verbose
assert_true "verbose format succeeds" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" --verbose
assert_eq "verbose format records the plain SSD zone count in the checkpoint" \
	"$(tool_zones "$out" "$CACHE")" \
	"$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_cache_zones: \K\d+')"
assert_eq "verbose format records the SMR zone count in the checkpoint" \
	"$SMR_ZONES" \
	"$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_zoned_zones: \K\d+')"

# a) The tertiary zone is the first zone of the *zoned* device: global id 0.
#    Its bitmap is never maintained, so dirty bits there must not be reported.
dirty_bitmap 0 0
dirty_bitmap 1 0
out=$("$DMRADM" --check "$CACHE" "$ZDEV" --verbose 2>&1); rc=$?
assert_eq "check ignores the tertiary zone bitmap" "0" "$rc"
assert_not_contains "no zone is reported as dirty-but-unmapped" "$out" \
	"unmapped zone but"

# b) The first zone of the *regular* device must not be skipped: it is a normal
#    metadata zone. If the skip condition were keyed on the regular device (or
#    on a non-zero block_offset) this injection would go unnoticed.
assert_true "reformat before the second injection" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
dirty_bitmap 0 "$SMR_ZONES"
out=$("$DMRADM" --check "$CACHE" "$ZDEV" --verbose 2>&1); rc=$?
assert_ne "check flags a dirty bitmap on the first SSD zone" "0" "$rc"
assert_contains "check names the offending zone" "$out" \
	"Zone $SMR_ZONES: unmapped zone but"
assert_true "repair fixes the injected bitmap" \
	"$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=0
assert_true "check is clean after the repair" \
	"$DMRADM" --check "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# 3. A runt zone on the SMR is accepted (quantized global space)
# ---------------------------------------------------------------------------
#
# A shorter last zone is supported: it occupies a whole global zone id and a
# bitmap slot but is never usable nor allocatable, matching the kernel. The
# gap it leaves between the real SMR end and the SSD offset is never
# addressed.

if have_nullblk; then
	RUNT=$(nullblk_create "${DM_PREFIX}runt" 200 64 1)
	if [ -n "${RUNT:-}" ] && [ -b "$RUNT" ]; then
		runt_sectors=$(blockdev --getsz "$RUNT")
		runt_zsectors=$(cat "/sys/block/$(basename "$RUNT")/queue/chunk_sectors")
		runt_zones=$(cat "/sys/block/$(basename "$RUNT")/queue/nr_zones")
		runt_ssd=$(loop_create runtcache 256M)
		RDM="${DM_PREFIX}runt"

		assert_ne "the null_blk device really has a runt zone" "0" \
			"$((runt_sectors % runt_zsectors))"
		assert_eq "the runt device reports the rounded-up zone count" \
			"$(( (runt_sectors + runt_zsectors - 1) / runt_zsectors ))" \
			"$runt_zones"

		RUNT_ZBLOCKS=$((runt_zsectors / 8))

		out=$("$DMRADM" --format "$runt_ssd" "$RUNT" --force --label="$RDM" 2>&1); rc=$?
		assert_eq "format accepts a runt SMR" "0" "$rc"
		assert_eq "the tool reports the runt SMR zone count" \
			"$runt_zones" "$(tool_zones "$out" "$RUNT")"
		assert_eq "the SMR still sits at global offset 0" "0" \
			"$(tool_offset "$out" "$RUNT")"
		assert_eq "the SSD offset follows the quantized SMR space" \
			"$((runt_zones * RUNT_ZBLOCKS))" \
			"$(tool_offset "$out" "$runt_ssd")"
		assert_eq "the primary super block records the SSD offset" \
			"$((runt_zones * RUNT_ZBLOCKS))" \
			"$(sb_sb_block "$runt_ssd")"
		assert_contains "format resets the sequential zones" "$out" \
			"Resetting sequential zones"
		assert_contains "format prints the real runt length" "$out" \
			"1 runt zone of $((runt_sectors % runt_zsectors)) 512-byte sectors"

		# --check --verbose: usable count and the runt-ignore message.
		out=$("$DMRADM" --check "$runt_ssd" "$RUNT" --verbose 2>&1); rc=$?
		assert_eq "check --verbose is clean on a runt SMR" "0" "$rc"
		assert_contains "check --verbose ignores the runt zone" "$out" \
			"Ignoring runt zone $((runt_zones - 1))"
		ssd_zones=$(tool_zones "$out" "$runt_ssd")
		assert_eq "usable zones exclude the runt but keep the SSD" \
			"$((runt_zones - 1 + ssd_zones))" \
			"$(printf '%s' "$out" | grep -oP '[0-9]+(?= usable zones)')"

		# --dump-ckpt works on the runt SMR (single-device read-only path).
		out=$("$DMRADM" --dump-ckpt "$RUNT" 2>&1); rc=$?
		assert_eq "dump-ckpt succeeds on a runt SMR" "0" "$rc"
		assert_contains "dump-ckpt reports the rounded-up zone count" "$out" \
			"nr_zoned_zones: $runt_zones"
		assert_contains "dump-ckpt reports the minimum replacement SSD" "$out" \
			"minimum replacement SSD"

		# Two runt zones at once (runt SMR + runt SSD): the runt printout
		# must be per device, one line each with its own real length.
		R2SSD=$(loop_create runt2cache 300M)
		r2sectors=$(blockdev --getsz "$R2SSD")
		out=$("$DMRADM" --format "$R2SSD" "$RUNT" --force \
			--label="${DM_PREFIX}runt2" 2>&1); rc=$?
		assert_eq "format accepts a runt SMR and runt SSD together" "0" "$rc"
		assert_contains "the SMR runt is printed with its real length" \
			"$out" "1 runt zone of $((runt_sectors % runt_zsectors)) 512-byte sectors ($(( (runt_sectors % runt_zsectors) / 2048 )) MiB) on $(basename "$RUNT")"
		assert_contains "the SSD runt is printed with its real length" \
			"$out" "1 runt zone of $((r2sectors % runt_zsectors)) 512-byte sectors ($(( (r2sectors % runt_zsectors) / 2048 )) MiB) on $(basename "$R2SSD")"
		losetup -d "$R2SSD" >/dev/null 2>&1
		rm -f "$SCRATCH_DIR/runt2cache.img"

		# The runt SMR target starts: the kernel and the tool must agree on
		# the usable-zone count, otherwise rtier_check_sb() rejects the chunk
		# count at mount time ("format silently, start loudly"). Format with
		# --reserve=0 so nr_chunks sits at the kernel's maximum and an
		# over-count (runt wrongly counted as usable) is not absorbed by the
		# headroom.
		assert_true "reformat without headroom for the start check" \
			"$DMRADM" --format "$runt_ssd" "$RUNT" --force \
				--label="$RDM" --reserve=0
		# The mark below clears the ring: check the sections that just
		# ran before wiping the evidence.
		assert_no_kernel_oops "no kernel oops before the runt sections"
		dmesg_mark
		assert_true "the runt target starts" \
			"$DMRADM" --start "$runt_ssd" "$RUNT"
		track_dm "$RDM"
		assert_not_contains "the kernel accepts the chunk count" \
			"$(dmesg_since)" "Invalid number of chunks"
		assert_eq "the target exposes the full zone count" \
			"$((runt_zones + ssd_zones))" \
			"$(dmsetup status "$RDM" | grep -oP 'rtier \K[0-9]+(?= zones)')"
		assert_true "stop the runt target" "$DMRADM" --stop "$runt_ssd" "$RUNT"
		CREATED_DM=()

		# Negative control: bump nr_chunks by one on disk and fix the CRC.
		# The kernel must then reject the mount with "Invalid number of
		# chunks", proving the positive start assertion above is not
		# vacuous. Format with --reserve=0 first so that nr_chunks sits at
		# the kernel's maximum (headroom would otherwise absorb the +1).
		#
		# Both super blocks must be patched: with only the primary
		# bumped, the kernel falls back to the healthy secondary set and
		# recovers (rtier_lookup_secondary_sb() scans the regular
		# device, whose zone count bounds the search since the zone-id
		# reorder moved the metadata there).
		if have_cmd python3; then
			assert_true "reformat without headroom for the negative control" \
				"$DMRADM" --format "$runt_ssd" "$RUNT" --force \
					--label="$RDM" --reserve=0
			# One metadata zone per set on the 256M SSD: the
			# secondary super block is one 64 MiB zone further in.
			SECONDARY_OFF=$((16384 * 4096))
			bump_nr_chunks() {
				python3 - "$runt_ssd" "$SECONDARY_OFF" <<'PY'
import os, struct, sys, zlib
BLK = 4096
def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff
dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        buf = os.pread(fd, BLK, off)
        assert len(buf) == BLK
        gen = struct.unpack_from('<Q', buf, 8)[0]
        chunks = struct.unpack_from('<I', buf, 32)[0]
        b = bytearray(buf)
        struct.pack_into('<I', b, 32, chunks + 1)
        struct.pack_into('<I', b, 44, 0)
        struct.pack_into('<I', b, 44, crc32_le(gen, bytes(b)))
        assert os.pwrite(fd, bytes(b), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
			}
			if bump_nr_chunks; then
				ok "bumped nr_chunks in both super blocks"
				assert_no_kernel_oops \
					"no kernel oops before the over-count control"
				dmesg_mark
				out=$("$DMRADM" --start "$runt_ssd" "$RUNT" 2>&1); rc=$?
				assert_ne "start refuses an over-counted chunk table" "0" "$rc"
				assert_contains "the kernel names the over-count" \
					"$(dmesg_since)" "Invalid number of chunks"
				assert_no_kernel_oops "no oops on the over-counted chunk table"
				assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0
			else
				skip "negative control" "python surgery failed"
			fi
		else
			skip "negative control" "python3 unavailable"
		fi

		# A reformat after writing to the runt device still succeeds: the
		# reset path must use the real (device) length, not the aligned one.
		assert_true "reformat for the reset path check" \
			"$DMRADM" --format "$runt_ssd" "$RUNT" --force --label="$RDM"
		assert_true "start for the write case" \
			"$DMRADM" --start "$runt_ssd" "$RUNT"
		track_dm "$RDM"
		assert_true "write to the runt target" \
			dd if=/dev/urandom of="/dev/mapper/$RDM" bs=1M count=8 conv=fsync status=none
		assert_true "stop after writing" "$DMRADM" --stop "$runt_ssd" "$RUNT"
		CREATED_DM=()
		out=$("$DMRADM" --format "$runt_ssd" "$RUNT" --force --label="$RDM" 2>&1); rc=$?
		assert_eq "format succeeds again after writing the runt device" "0" "$rc"

		losetup -d "$runt_ssd" >/dev/null 2>&1
		rm -f "$SCRATCH_DIR/runtcache.img"
	else
		skip "runt zoned device is accepted" "null_blk device creation failed"
	fi
	nullblk_destroy "${DM_PREFIX}runt"
else
	skip "runt zoned device is accepted" "null_blk unavailable"
fi

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the zone id layout test"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "zone id layout"
