#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# dmradm --dump / --status: read-only metadata dump and live target status.
#
# The dump is deliberately not a check: damaged metadata must still produce
# a report (annotated INVALID, exit 0), only a device with no rtier metadata
# at all fails. This suite cross-validates the dump against independent
# sources (sb_field, blkzone report, sysfs, dmsetup status), injects damage
# and verifies the lenient behaviour, and checks the three-piece invariant
# (clean error, no kernel oops, module refcount back to 0) on every error
# path that touches the kernel module.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "debug dump and status"

if ! is_root; then
	skip "debug dump and status" "requires root"; print_summary "debug dump and status"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "debug dump and status" "dmradm not built"; print_summary "debug dump and status"; exit 0
fi
if ! have_zloop; then
	skip "debug dump and status" "zloop unavailable"; print_summary "debug dump and status"; exit 0
fi

DM="${DM_PREFIX}dmp23"

dmesg_mark

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Fresh zoned + regular pair. Segments destroy the devices in between
# (cleanup_tracked), so each segment creates its own pair first.
new_pair() {
	ZDEV=$(zloop_create 0 2048 64 4) || return 1
	CACHE=$(loop_create dmp23-cache 512M) || return 1

	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	ZONE_BLOCKS=$((ZONE_SECTORS / 8))
	SMR_ZONES=$(( $(blockdev --getsz "$ZDEV") / ZONE_SECTORS ))
	SSD_OFFSET=$((SMR_ZONES * ZONE_BLOCKS))
}

# The dump §5 row for one zone id.
dump_zone_row() {
	local out="$1" id="$2"
	printf '%s\n' "$out" | awk -v id="$id" '$1 == id { print; exit }'
}

# Column value of a dump §5 row, by header name.
dump_zone_col() {
	local row="$1" col="$2"
	case "$col" in
	id) echo "$row" | awk '{print $1}' ;;
	dev) echo "$row" | awk '{print $2}' ;;
	type) echo "$row" | awk '{print $3}' ;;
	cond) echo "$row" | awk '{print $4}' ;;
	wp_block) echo "$row" | awk '{print $6}' ;;
	runt) echo "$row" | awk '{print $12}' ;;
	usable) echo "$row" | awk '{print $13}' ;;
	role) echo "$row" | awk '{print $14}' ;;
	weight) echo "$row" | awk '{print $17}' ;;
	*) return 1 ;;
	esac
}

# blkzone zcond number and write pointer (hex) for one zone of the zoned device.
blkzone_zcond() { blkzone report -o "$(($1 * ZONE_SECTORS))" -l 1 "$ZDEV" 2>/dev/null | grep -oP 'zcond:\s*\K[0-9]+'; }
# blkzone prints the write pointer relative to the zone start.
blkzone_wptr()  { blkzone report -o "$(($1 * ZONE_SECTORS))" -l 1 "$ZDEV" 2>/dev/null | grep -oP 'wptr \K0x[0-9a-f]+'; }

# ---------------------------------------------------------------------------
# 1. Healthy device: cross-validate the dump against independent sources
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }

out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" 2>&1); rc=$?
assert_eq "format succeeds" "0" "$rc"

# tier_enable now defaults to 1; this suite asserts "fresh never-enabled
# target" semantics (no shadow segment, unconditional shadow-obs counting),
# so pin the master switch back off for the whole run. set_module_param
# records the previous value and restores it on exit. The pin must come
# BEFORE --start: the ctr copies the module defaults, so setting the sysfs
# value after the target exists does not reach it (the pin was a no-op
# where it used to sit, and the suite only passed because its assertions
# do not depend on the switch).
set_module_param /sys/module/dm_rtier/parameters/tier_enable 0

# Write enough data to fill the cache and force reclaim migration to the SMR,
# so that the dump has mapped chunks on sequential zones with a write pointer.
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"
wait_for 10 "dmsetup status $DM"
dd if=/dev/urandom of="/dev/mapper/$DM" bs=1M count=700 status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
for i in $(seq 1 120); do
	free=$(dmsetup status "$DM" | grep -oP '\d+(?=/\d+ cache)' || echo 0)
	[ "$free" -gt 1 ] && break
	sleep 0.5
done
sync
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map --dump-zones 2>&1); rc=$?
assert_eq "dump on a healthy device succeeds" "0" "$rc"

# Super block fields vs sb_field readers.
assert_eq "dump primary sb_block matches the on-disk value" "$(sb_sb_block "$CACHE")" \
	"$(printf '%s\n' "$dump" | awk '$1=="primary"{f=1} f&&/^    sb_block:/{print $2; exit}')"
assert_eq "dump primary gen matches the on-disk value" "$(sb_gen "$CACHE")" \
	"$(printf '%s\n' "$dump" | awk '$1=="primary"{f=1} f&&/^    gen:/{print $2; exit}')"
assert_eq "dump primary features matches the on-disk value" "$(sb_features "$CACHE")" \
	"$(printf '%s\n' "$dump" | awk '$1=="primary"{f=1} f&&/^    features:/{print $2; exit}' | sed 's/0x//')"
assert_contains "dump primary label matches the on-disk value" "$dump" \
	"label: \"$(sb_label "$CACHE")\""
assert_eq "dump tertiary carries the checkpoint bit" "1" \
	"$(printf '%s\n' "$dump" | awk '$1=="tertiary"{f=1} f&&/^    features:/{print $2; exit}' | sed 's/0x//')"

# Geometry invariants.
assert_contains "dump prints the zone id boundary" "$dump" \
	"zone id boundary (nr_zoned_zones): $SMR_ZONES"
assert_eq "dump primary is at the SSD offset" "$SSD_OFFSET" \
	"$(printf '%s\n' "$dump" | awk '$1=="primary"{f=1} f&&/^    sb_block:/{print $2; exit}')"

# Zone table vs blkzone report.
assert_eq "zone 0 condition matches blkzone (Not-write-pointer)" "Not-write-pointer" \
	"$(dump_zone_col "$(dump_zone_row "$dump" 0)" cond)"
assert_eq "zone 0 write pointer block is 0" "0" \
	"$(dump_zone_col "$(dump_zone_row "$dump" 0)" wp_block)"
assert_eq "zone 0 role is tertiary+ckpt" "tertiary+ckpt" \
	"$(dump_zone_col "$(dump_zone_row "$dump" 0)" role)"

# An empty sequential zone: wp block 0 and blkzone agrees.
empty_zone=$(printf '%s\n' "$dump" | awk '$3=="seq-req" && $14=="free" { print $1; exit }')
if [ -n "$empty_zone" ]; then
	assert_eq "empty seq zone wp_block is 0" "0" \
		"$(dump_zone_col "$(dump_zone_row "$dump" "$empty_zone")" wp_block)"
	assert_eq "empty seq zone condition matches blkzone" "Empty" \
		"$(dump_zone_col "$(dump_zone_row "$dump" "$empty_zone")" cond)"
	assert_eq "empty seq zone zcond matches blkzone" "1" \
		"$(blkzone_zcond "$empty_zone")"
else
	log_warn "no empty sequential zone found; wp cross-check is weaker"
fi

# A mapped SMR data zone: wp > 0, matching blkzone, with a non-zero weight.
smr_zone=$(printf '%s\n' "$dump" | awk '$3=="seq-req" && $14=="data" { print $1; exit }')
if [ -n "$smr_zone" ]; then
	row=$(dump_zone_row "$dump" "$smr_zone")
	wp_block=$(dump_zone_col "$row" wp_block)
	assert_true "a mapped SMR data zone has a non-zero write pointer" \
		[ "$wp_block" -gt 0 ]
	zcond=$(blkzone_zcond "$smr_zone")
	if [ "$wp_block" -eq "$ZONE_BLOCKS" ]; then
		# a full zone: blkzone reports the sentinel, zcond 14(fu)
		assert_eq "the full data zone condition matches blkzone" "14" "$zcond"
	else
		wptr=$(blkzone_wptr "$smr_zone")
		blk_wp_block=$(( wptr / 8 ))
		assert_eq "the data zone wp matches blkzone" "$blk_wp_block" "$wp_block"
	fi
	weight=$(dump_zone_col "$row" weight)
	assert_true "the mapped data zone has a non-zero weight" \
		[ "$weight" -gt 0 ]
else
	log_warn "no mapped SMR data zone found; wp/weight cross-check is weaker"
fi

# Chunk mapping table vs the on-disk map entries.
chunk_line=$(printf '%s\n' "$dump" | awk '$1=="chunk" && $2=="0:" { print; exit }')
if [ -n "$chunk_line" ]; then
	dzone=$(echo "$chunk_line" | awk '{print $4}')
	bzone=$(echo "$chunk_line" | awk '{print $6}')
	assert_eq "chunk 0 dzone matches the on-disk map entry" \
		"$(sb_field "$CACHE" 1 0 4)" "$dzone"
	assert_eq "chunk 0 bzone matches the on-disk map entry" \
		"$(sb_field "$CACHE" 1 4 4)" "$bzone"
fi

# sysfs and module parameters vs cat.
assert_contains "dump §7 reports the zoned queue value" "$dump" \
	"queue/zoned              host-managed"
assert_true "dump §7 reports the chunk sectors" \
	grep -qP "queue/chunk_sectors\s+$ZONE_SECTORS" <<< "$dump"
assert_contains "dump §7 reports the module parameter" "$dump" \
	"ckpt_disable=$(cat /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null)"
assert_contains "dump §7 reports the discard batch count" "$dump" \
	"discard_batch_count=$(cat /sys/module/dm_rtier/parameters/discard_batch_count 2>/dev/null)"
assert_contains "dump §7 reports the tier hwm parameter" "$dump" \
	"reclaim_cache_free_hwm=$(cat /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 2>/dev/null)"
assert_contains "dump §7 reports the shadow switch parameter" "$dump" \
	"tier_shadow=$(cat /sys/module/dm_rtier/parameters/tier_shadow 2>/dev/null)"
assert_contains "dump §7 reports the shadow pressure parameter" "$dump" \
	"tier_shadow_pressure=$(cat /sys/module/dm_rtier/parameters/tier_shadow_pressure 2>/dev/null)"

# JSON output, validated with jq when present.
if have_cmd jq; then
	json=$("$DMRADM" --dump "$CACHE" "$ZDEV" --json 2>/dev/null)
	assert_eq "json is valid" "0" \
		"$(printf '%s' "$json" | jq -e . >/dev/null 2>&1; echo $?)"
	assert_eq "json zone id boundary" "$SMR_ZONES" \
		"$(printf '%s' "$json" | jq '.section1.zone_id_boundary_nr_zoned_zones')"
	assert_eq "json primary gen" "$(sb_gen "$CACHE")" \
		"$(printf '%s' "$json" | jq '.section2.primary.gen')"
	assert_eq "json active set" '"primary"' \
		"$(printf '%s' "$json" | jq '.section2.comparison.active')"
	assert_eq "json zone 0 role" '"tertiary+ckpt"' \
		"$(printf '%s' "$json" | jq '.section5.zones[0].role')"
	assert_eq "json has no warnings on a healthy device" "0" \
		"$(printf '%s' "$json" | jq '.warnings | length')"
	# Unmapped chunks are null in JSON (audit O-1): they used to be encoded
	# as 0, which reads as "mapped to zone 0" (the tertiary/checkpoint zone).
	assert_true "json encodes unmapped chunks as null" \
		[ "$(printf '%s' "$json" | jq '[.section4.chunks[] | select(.[0] == null)] | length > 0')" = "true" ]
	assert_eq "no json chunk claims zone 0" "0" \
		"$(printf '%s' "$json" | jq '[.section4.chunks[] | select(.[0] == 0 or .[1] == 0)] | length')"
else
	skip "json cross-validation" "jq unavailable"
fi

# ---------------------------------------------------------------------------
# Shadow residue must appear in the role summary (audit O-2): an unmapped
# sequential zone whose on-disk bitmap is still non-zero is classified
# DMR_DUMP_ROLE_SHADOW_RESIDUE, but both summaries used to skip it (arrays
# sized FREE+1, `role > FREE` continue), so the zone count and the capacity
# totals silently dropped it. Craft one: clear a chunk's dzone entry in the
# on-disk map while the zone bitmap stays non-zero.
# ---------------------------------------------------------------------------

res_chunk=""
res_zone=""
nr_chunks_dump=$(sb_field "$CACHE" 0 32 4)
for c in $(seq 0 $(( nr_chunks_dump - 1 ))); do
	# On-disk map entry: 8 bytes (dzone, bzone), 512 entries per 4KB block,
	# the map starting at block 1 (after the primary super block).
	blk=$(( 1 + c / 512 ))
	off=$(( (c % 512) * 8 ))
	d=$(sb_field "$CACHE" "$blk" "$off" 4)
	b=$(sb_field "$CACHE" "$blk" "$(( off + 4 ))" 4)
	# A sequential zone of the zoned device (ids below the boundary); cache
	# zones live at/above it and classify as "cache", not as residue.
	if [ "$d" != "4294967295" ] && [ "$d" -lt "$SMR_ZONES" ] && \
	   [ "$b" = "4294967295" ]; then
		res_chunk=$c; res_zone=$d; break
	fi
done

if [ -n "$res_chunk" ]; then
	python3 - "$CACHE" "$res_chunk" <<'PY'
import os, struct, sys

BLK = 4096
ENTRIES = 512
dev, chunk = sys.argv[1], int(sys.argv[2])
off = (1 + chunk // ENTRIES) * BLK + (chunk % ENTRIES) * 8
fd = os.open(dev, os.O_RDWR)
try:
    assert struct.unpack('<I', os.pread(fd, 4, off))[0] != 0xffffffff
    os.pwrite(fd, struct.pack('<I', 0xffffffff), off)
    os.fsync(fd)
finally:
    os.close(fd)
PY
	out=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1)
	assert_contains "the residue zone is classified as shadow-residue" \
		"$out" "shadow-residue"
	# The *summary* line (not just the zone table) must carry it.
	# Match the summary row format ("role  zones | capacity | valid"), not
	# the section6 occupancy row (same role name, no pipes).
	assert_ne "the human role summary lists shadow-residue" "" \
		"$(printf '%s\n' "$out" | grep -E '^    shadow-residue +[0-9]+ \|' | head -1)"
	json_res=$("$DMRADM" --dump "$CACHE" "$ZDEV" --json 2>/dev/null)
	if have_cmd jq; then
		assert_eq "the JSON role summary carries shadow-residue" "1" \
			"$(printf '%s' "$json_res" | jq '[.section6.role_summary[] | select(.role == "shadow-residue")] | length')"
		assert_eq "the role summary accounts for every zone" \
			"$(printf '%s' "$json_res" | jq '.section5.zones | length')" \
			"$(printf '%s' "$json_res" | jq '[.section6.role_summary[].zones] | add')"
	else
		skip "residue JSON cross-check" "jq unavailable"
	fi
else
	skip "shadow residue classification" "no seq-mapped chunk found"
fi


# --dump-bitmap for a mapped zone and for the tertiary zone.
if [ -n "$smr_zone" ]; then
	assert_contains "dump-bitmap of a data zone reports its weight" \
		"$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-bitmap="$smr_zone" 2>&1)" \
		"valid blocks:"
fi
assert_contains "dump-bitmap of the tertiary zone is skipped as meaningless" \
	"$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-bitmap=0 2>&1)" \
	"no data bitmap for this zone"

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Two-set divergence: corrupt one map block of the secondary set
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1

gen_before=$(sb_gen "$CACHE")

dd if=/dev/urandom of="$CACHE" bs=4096 count=1 seek=$((ZONE_BLOCKS + 1)) \
	conv=notrunc,fsync status=none

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>&1); rc=$?
assert_eq "dump on a diverged device still succeeds" "0" "$rc"
total=$(printf '%s\n' "$dump" | awk '/^  chunks: total/{print $3; exit}' | tr -d ',')
assert_contains "the block-level diff is reported" "$dump" \
	"block-level: 1 block(s) differ"
assert_contains "the mapping diff is reported" "$dump" \
	"mapping: $total chunk(s) differ"
assert_contains "the diff is explicitly not repaired" "$dump" \
	"reported only, NOT repaired"

# Dump must never write: the generation and the divergence must survive.
assert_eq "the generation is untouched by the dump" "$gen_before" "$(sb_gen "$CACHE")"
dump2=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1)
assert_contains "the divergence survives a second dump" "$dump2" \
	"block-level: 1 block(s) differ"

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Error injection matrix: dump must annotate and continue, never crash
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1

# 3a. Garbage in a secondary-set map block (SB itself stays valid).
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 seek=$((ZONE_BLOCKS + 1)) \
	conv=notrunc,fsync status=none
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map --dump-zones 2>&1); rc=$?
assert_eq "bad map block: dump still succeeds" "0" "$rc"
assert_contains "bad map block: divergence reported" "$dump" "block-level: 1 block"
"$DMRADM" --repair "$CACHE" "$ZDEV" >/dev/null 2>&1

# 3b. Garbage in a secondary-set bitmap block (bitmap of zone 5).
BPB=$(( (ZONE_BLOCKS >> 15) || 1 ))
BITMAP_LOCAL=$((1 + $(sb_nr_map_blocks "$CACHE") + \
	$(sb_nr_shadow_blocks "$CACHE") + 5 * BPB))
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 \
	seek=$((ZONE_BLOCKS + BITMAP_LOCAL)) conv=notrunc,fsync status=none
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "bad bitmap block: dump still succeeds" "0" "$rc"
assert_contains "bad bitmap block: divergence reported" "$dump" \
	"bitmaps: 1 zone(s) differ"
"$DMRADM" --repair "$CACHE" "$ZDEV" >/dev/null 2>&1

# 3c. Secondary super block CRC error (magic and version intact).
dd if="$CACHE" bs=4096 skip="$ZONE_BLOCKS" count=1 iflag=direct \
	of="$SCRATCH_DIR/dmp23-sb.bin" 2>/dev/null
printf '\xff' | dd of="$SCRATCH_DIR/dmp23-sb.bin" bs=1 seek=48 conv=notrunc status=none
dd if="$SCRATCH_DIR/dmp23-sb.bin" of="$CACHE" bs=4096 seek="$ZONE_BLOCKS" \
	count=1 conv=notrunc,fsync status=none
rm -f "$SCRATCH_DIR/dmp23-sb.bin"
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "SB CRC error: dump still succeeds" "0" "$rc"
assert_contains "SB CRC error: the secondary is annotated INVALID" "$dump" \
	"secondary at global block $((SSD_OFFSET + ZONE_BLOCKS)) (zone $((SMR_ZONES + 1))): INVALID (CRC mismatch)"
assert_contains "SB CRC error: the primary is still the active set" "$dump" \
	"active: primary (the other set is INVALID)"
"$DMRADM" --repair "$CACHE" "$ZDEV" >/dev/null 2>&1

# 3d. Oversized nr_map_blocks with a recomputed CRC (valid SB, broken counts).
if have_cmd python3; then
	python3 - "$CACHE" "0" "$((ZONE_BLOCKS * 4096))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    for off in (int(sys.argv[2]), int(sys.argv[3])):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 36, 0x7fffffff)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map --dump-zones \
		--dump-bitmap=0 2>&1); rc=$?
	assert_eq "oversized counts: dump still succeeds" "0" "$rc"
	assert_contains "oversized nr_map_blocks is annotated INVALID" "$dump" \
		"nr_map_blocks: 2147483647 INVALID"
	assert_contains "with no usable layout the map section is skipped" "$dump" \
		"INVALID (no valid super block layout available)"
else
	skip "oversized count injection" "python3 unavailable"
fi

# 3e. Out-of-range nr_chunks with a recomputed CRC (valid SB, counts_ok
# false). The two-set diff must not parse the map with an out-of-range
# count: nr_map_blocks stays small, so the map buffer is allocated and the
# parser would index past it (P2/T-1).
if have_cmd python3; then
	python3 - "$CACHE" "0" "$((ZONE_BLOCKS * 4096))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    for off in (int(sys.argv[2]), int(sys.argv[3])):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 32, 1000)   # nr_chunks > map capacity
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	out=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_eq "out-of-range chunks: dump still succeeds" "0" "$rc"
	assert_contains "out-of-range chunks: the two-set diff is refused" "$out" \
		"out-of-range layout counts"
	assert_contains "out-of-range chunks: the map section is skipped" "$out" \
		"INVALID (no valid super block layout available)"
else
	skip "out-of-range chunk injection" "python3 unavailable"
fi

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Damaged device: primary super block erased, secondary takes over
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1

dd if=/dev/zero of="$CACHE" bs=4096 count=1 conv=notrunc,fsync status=none
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "dump on a damaged device still succeeds (exit 0)" "0" "$rc"
assert_contains "the primary is annotated INVALID" "$dump" \
	"primary at global block $SSD_OFFSET (zone $SMR_ZONES): INVALID (magic mismatch)"
assert_contains "the secondary is marked active" "$dump" \
	"active: secondary (the other set is INVALID)"
assert_contains "the report is still produced end to end" "$dump" "§6 Derived statistics"

cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Blank devices: no metadata at all must fail cleanly
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }

out=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "dump on a blank device fails" "0" "$rc"
assert_ne "dump on a blank device did not crash" "139" "$rc"
assert_contains "dump on a blank device reports the reason" "$out" \
	"no rtier metadata found"

cleanup_tracked

# ---------------------------------------------------------------------------
# 6. Runt zones: SMR runt unusable, SSD runt usable (null_blk)
# ---------------------------------------------------------------------------

if have_nullblk; then
	RUNT=$(nullblk_create "${DM_PREFIX}dmp23runt" 200 64 1) || \
		{ fail "create runt zoned device"; print_summary "debug dump and status"; exit 1; }
	RUNT_SSD=$(loop_create dmp23-runt-ssd 300M)
	"$DMRADM" --format "$RUNT_SSD" "$RUNT" --force --label="${DM_PREFIX}dmp23runt" \
		>/dev/null 2>&1

	dump=$("$DMRADM" --dump "$RUNT_SSD" "$RUNT" --dump-zones 2>&1); rc=$?
	assert_eq "dump on a runt device succeeds" "0" "$rc"
	smr_zones=$(cat "/sys/block/$(basename "$RUNT")/queue/nr_zones")
	runt_id=$((smr_zones - 1))
	runt_row=$(dump_zone_row "$dump" "$runt_id")
	assert_eq "the SMR runt zone is classified runt" "runt" \
		"$(dump_zone_col "$runt_row" role)"
	assert_eq "the SMR runt zone is not usable" "no" \
		"$(dump_zone_col "$runt_row" usable)"
	ssd_sectors=$(blockdev --getsz "$RUNT_SSD")
	ssd_zones=$((ssd_sectors / 131072))
	[ $((ssd_sectors % 131072)) -ne 0 ] && ssd_zones=$((ssd_zones + 1))
	ssd_runt_id=$((smr_zones + ssd_zones - 1))
	ssd_runt_row=$(dump_zone_row "$dump" "$ssd_runt_id")
	assert_eq "the SSD runt zone is classified runt" "runt" \
		"$(dump_zone_col "$ssd_runt_row" role)"
	assert_eq "the SSD runt zone still counts as usable" "yes" \
		"$(dump_zone_col "$ssd_runt_row" usable)"

	cleanup_tracked
else
	skip "runt zone dump" "null_blk unavailable"
fi

# ---------------------------------------------------------------------------
# 7. --status on a live target
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "debug dump and status"; exit 1; }
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"
wait_for 10 "dmsetup status $DM"

dm_st=$(dmsetup status "$DM")
st=$("$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1); rc=$?
assert_eq "status --legacy on a live target succeeds" "0" "$rc"

# One snapshot on the quiescent target verifies the default report without
# depending on alignment, indentation, or timed worker transitions.
report=$("$DMRADM" status "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "grouped status on a live target succeeds" "0" "$rc"
for heading in CAPACITY TIERING PERSISTENCE 'I/O COUNTERS (cumulative)' \
	       DIAGNOSTICS; do
	assert_true "grouped status has a $heading section" \
		grep -Fxq "$heading" <<< "$report"
done
assert_false "default grouped status omits the parameter table" \
	grep -Eq '^PARAMETERS \(' <<< "$report"
assert_contains "grouped status names the SSD cache" "$report" "SSD cache"
assert_contains "grouped status names the SMR capacity tier" "$report" "SMR capacity"
assert_contains "grouped status retains checkpoint status" "$report" "Checkpoint"
assert_contains "grouped status retains SSD discard counters" "$report" "SSD discard"

# --verbose is the opt-in for the long parameter table (25 entries).
report_verbose=$("$DMRADM" status "$CACHE" "$ZDEV" --verbose 2>&1); rc=$?
assert_eq "grouped status --verbose on a live target succeeds" "0" "$rc"
assert_true "status --verbose has a PARAMETERS section with source" \
	grep -Eq '^PARAMETERS \(effective for this target\)$' <<< "$report_verbose"
assert_contains "status --verbose also reports the flush period" "$report_verbose" "flush_period"

# Legacy fields must agree with the raw dmsetup status string.
assert_eq "status zones match dmsetup" "$(echo "$dm_st" | awk '{print $4}')" \
	"$(printf '%s\n' "$st" | awk '/^  zones: /{print $2; exit}' | tr -d ',')"
assert_eq "status free cache matches dmsetup" \
	"$(echo "$dm_st" | awk '{split($6,a,"/"); print a[1]}')" \
	"$(printf '%s\n' "$st" | awk '/^  zones: /{print $4; exit}' | tr -d ',')"
assert_eq "status cache count matches dmsetup" \
	"$(echo "$dm_st" | awk '{split($6,a,"/"); print a[2]}')" \
	"$(printf '%s\n' "$st" | awk '/^  zones: /{print $8; exit}' | tr -d ',')"
assert_contains "status ckpt gen matches dmsetup" "$st" \
	"ckpt: on, gen $(echo "$dm_st" | grep -oP 'gen \K\d+')"
assert_contains "status discard accounting matches dmsetup" "$st" \
	"discard: $(echo "$dm_st" | grep -oP 'discard \K\S+(?= pending)'), pending $(echo "$dm_st" | grep -oP 'pending \K\d+'), staged $(echo "$dm_st" | grep -oP 'staged \K\d+'), peak $(echo "$dm_st" | grep -oP 'peak \K\d+')"

# Plan B debug extension: structural assertions only (no independent
# source of truth for mblocks/reclaim/weight-sum in /sys).
if printf '%s\n' "$st" | grep -q "^  mblocks:"; then
	m_cached=$(printf '%s\n' "$st" | sed -n 's/^  mblocks: \([0-9]*\) cached.*/\1/p')
	m_dirty=$(printf '%s\n' "$st" | sed -n 's/^  mblocks: [0-9]* cached (dirty \([0-9]*\).*/\1/p')
	m_max=$(printf '%s\n' "$st" | sed -n 's/.*max \([0-9]*\))/\1/p')
	assert_true "mblock dirty count never exceeds the cached count" \
		[ "$m_dirty" -le "$m_cached" ]
	assert_true "mblock cached count never exceeds the high bound" \
		[ "$m_cached" -le "$m_max" ]
	assert_contains "both devices report a reclaim segment" "$st" "reclaim dev0:"
	assert_contains "both devices report a reclaim segment" "$st" "reclaim dev1:"
	w_sum=$(printf '%s\n' "$st" | sed -n 's/^  weight-sum: \([0-9]*\).*/\1/p')
	nr_zones=$(echo "$dm_st" | awk '{print $4}')
	assert_true "weight-sum is within the loose zone-size bound" \
		[ "$w_sum" -le $((nr_zones * ZONE_BLOCKS)) ]
	# The tier segment is a separate segment after weight-sum: the
	# reclaim segments above still parse (both devices), and the tier
	# values are cross-checked against independent sources - the hwm
	# against the sysfs module parameter, the free percentage against
	# the dmsetup free/total accounting, and the gated token against
	# the raw kernel string (this checks the tool's parsing, not the
	# kernel's decision, which is computed from the very same values).
	if printf '%s\n' "$st" | grep -q "^  tier:"; then
		t_hwm=$(printf '%s\n' "$st" | sed -n 's/^  tier: hwm \([0-9]*\),.*/\1/p')
		t_free=$(printf '%s\n' "$st" | sed -n 's/^  tier: hwm [0-9]*, free \([0-9]*\)%.*/\1/p')
		t_gated=$(printf '%s\n' "$st" | sed -n 's/^  tier: hwm [0-9]*, free [0-9]*%, gated \(yes\|no\).*$/\1/p')
		assert_eq "tier hwm matches the sysfs module parameter" \
			"$(cat /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 2>/dev/null)" \
			"$t_hwm"
		free_cache=$(echo "$dm_st" | awk '{split($6,a,"/"); print a[1]}')
		total_cache=$(echo "$dm_st" | awk '{split($6,a,"/"); print a[2]}')
		if [ "${free_cache:-0}" -gt 1 ] 2>/dev/null; then
			assert_eq "tier free matches the dmsetup accounting" \
				"$(( free_cache * 100 / total_cache ))" "$t_free"
		fi
		assert_eq "tier gated matches the raw kernel status" \
			"$(echo "$dm_st" | grep -oP 'gated \K\w+' | head -1)" "$t_gated"
		assert_contains "a quiescent target reports the closed gate" \
			"$dm_st" "tier hwm $t_hwm free 100 gated yes"
		# The append-only byte accounting: the free bytes must equal
		# the dmsetup free-zone accounting (independent source),
		# and a fresh target holds no data (both weights 0). The
		# human tier segment auto-scales bytes to K/M/G/T, so the
		# exact bytes come from the JSON output (same collector).
		tier_json=$("$DMRADM" --status "$CACHE" "$ZDEV" --json \
			2>/dev/null)
		t_cf=$(printf '%s\n' "$tier_json" | \
			jq -r '.tier.cache_free // empty' 2>/dev/null)
		t_cw=$(printf '%s\n' "$tier_json" | \
			jq -r '.tier.cache_weight // empty' 2>/dev/null)
		t_bw=$(printf '%s\n' "$tier_json" | \
			jq -r '.tier.bzone_weight // empty' 2>/dev/null)
		if [ -n "$t_cf" ]; then
			assert_eq "tier cache-free matches the dmsetup accounting" \
				"$(( free_cache * ZONE_BLOCKS * 4096 ))" "$t_cf"
		fi
		if [ -n "$t_cw" ]; then
			assert_eq "a fresh target has no cache data bytes" \
				"0" "$t_cw"
			assert_eq "a fresh target has no buffer bytes" \
				"0" "$t_bw"
		fi
	else
		fail "the loaded module lacks the tier status segment"
	fi
else
	fail "the loaded module lacks the status debug extension"
fi

# ---------------------------------------------------------------------------
# 7b. --status --json: the same values as the human view, structurally
# validated with jq (lenient: absent optional segments are omitted).
# ---------------------------------------------------------------------------

st_json=$("$DMRADM" --status "$CACHE" "$ZDEV" --json 2>/dev/null); rc=$?
assert_eq "status --json on a live target succeeds" "0" "$rc"
if have_cmd jq; then
	assert_eq "status --json is valid JSON" "0" \
		"$(printf '%s' "$st_json" | jq -e . >/dev/null 2>&1; echo $?)"
	st_target=$(printf '%s\n' "$st" | sed -n 's/^target \([^:]*\):.*/\1/p')
	assert_eq "status --json target matches the human target" \
		"\"$st_target\"" \
		"$(printf '%s' "$st_json" | jq '.target')"
	assert_eq "status --json zones.total" "$(echo "$dm_st" | awk '{print $4}')" \
		"$(printf '%s' "$st_json" | jq '.zones.total')"
	assert_eq "status --json zones.free_cache" \
		"$(echo "$dm_st" | awk '{split($6,a,"/"); print a[1]}')" \
		"$(printf '%s' "$st_json" | jq '.zones.free_cache')"
	assert_eq "status --json zones.cache" \
		"$(echo "$dm_st" | awk '{split($6,a,"/"); print a[2]}')" \
		"$(printf '%s' "$st_json" | jq '.zones.cache')"
	assert_eq "status --json module param hwm" \
		"\"$(cat /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 2>/dev/null)\"" \
		"$(printf '%s' "$st_json" | jq '.module_params.reclaim_cache_free_hwm')"
	assert_eq "status --json module param heartbeat" \
		"\"$(cat /sys/module/dm_rtier/parameters/reclaim_heartbeat 2>/dev/null)\"" \
		"$(printf '%s' "$st_json" | jq '.module_params.reclaim_heartbeat')"
	assert_eq "status --json shadow loss rate is within [0,1]" "true" \
		"$(printf '%s' "$st_json" | jq '(.shadow_obs.loss_rate >= 0 and .shadow_obs.loss_rate <= 1)')"
else
	skip "status --json cross-validation" "jq unavailable"
fi

# The human view prints the same computed loss rate (not just the formula).
assert_contains "human status prints the computed shadow loss rate" "$st" \
	"loss rate"

# ---------------------------------------------------------------------------
# 7c. The shadow observation segments
#
# shadow-obs is the unconditional cache hit-rate observation: always
# emitted (like weight-sum) and counting cache-side hits even with
# tiering off. The shadow segment itself only appears once the master
# tiering switch is on (or any shadow state is non-initial): a fresh
# never-enabled target must not emit it.
# ---------------------------------------------------------------------------

assert_contains "shadow-obs is always emitted on a fresh target" "$st" \
	"shadow-obs: reads"
if printf '%s' "$dm_st" | grep -q '\bshadow held\b'; then
	fail "a never-enabled fresh target emits no shadow segment"
else
	ok "a never-enabled fresh target emits no shadow segment"
fi

# Unconditional counting: with tier_enable still 0, a write, a read
# and a discard on cache-resident chunks must all be observed.
o1_reads=$(printf '%s\n' "$st" | sed -n 's/^  shadow-obs: reads \([0-9]*\).*/\1/p')
o1_writes=$(printf '%s\n' "$st" | sed -n 's/^  shadow-obs: .* writes \([0-9]*\).*/\1/p')
o1_discards=$(printf '%s\n' "$st" | sed -n 's/^  shadow-obs: .*discards \([0-9]*\).*/\1/p')
dd if=/dev/urandom of="/dev/mapper/$DM" bs=4096 count=1 status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=4096 count=1 status=none
blkdiscard -o 0 -l 4096 "/dev/mapper/$DM" >/dev/null 2>&1
st_o=$("$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1)
o2_reads=$(printf '%s\n' "$st_o" | sed -n 's/^  shadow-obs: reads \([0-9]*\).*/\1/p')
o2_writes=$(printf '%s\n' "$st_o" | sed -n 's/^  shadow-obs: .* writes \([0-9]*\).*/\1/p')
o2_discards=$(printf '%s\n' "$st_o" | sed -n 's/^  shadow-obs: .*discards \([0-9]*\).*/\1/p')
assert_true "the observation counts a cache write with tiering off" \
	[ "${o2_writes:-0}" -gt "${o1_writes:-0}" ]
assert_true "the observation counts a cache read with tiering off" \
	[ "${o2_reads:-0}" -gt "${o1_reads:-0}" ]
assert_true "the observation counts a cache discard with tiering off" \
	[ "${o2_discards:-0}" -gt "${o1_discards:-0}" ]

# Module parameters vs cat.
assert_contains "status reports the module parameters" "$st" \
	"ckpt_disable=$(cat /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null)"
assert_contains "status reports the tier parameters" "$st" \
	"tier_enable=$(cat /sys/module/dm_rtier/parameters/tier_enable 2>/dev/null)"
assert_contains "status reports the debug copy slice parameter" "$st" \
	"tier_debug_copy_slice=$(cat /sys/module/dm_rtier/parameters/tier_debug_copy_slice 2>/dev/null)"
assert_contains "status reports the shadow switch parameter" "$st" \
	"tier_shadow=$(cat /sys/module/dm_rtier/parameters/tier_shadow 2>/dev/null)"
assert_contains "status reports the shadow pressure parameter" "$st" \
	"tier_shadow_pressure=$(cat /sys/module/dm_rtier/parameters/tier_shadow_pressure 2>/dev/null)"
assert_contains "status reports the reclaim heartbeat parameter" "$st" \
	"reclaim_heartbeat=$(cat /sys/module/dm_rtier/parameters/reclaim_heartbeat 2>/dev/null)"
assert_contains "status reports the flush period parameter" "$st" \
	"flush_period=$(cat /sys/module/dm_rtier/parameters/flush_period 2>/dev/null)"
assert_contains "status reports the copy throttle parameter" "$st" \
	"copy_throttle=$(cat /sys/module/dm_rtier/parameters/copy_throttle 2>/dev/null)"

# ---------------------------------------------------------------------------
# 8. The promote status segment
#
# Appended after the tier segment. A never-enabled target emits
# nothing; with the master switch on, the eff-* tokens are cross-
# checked against the sysfs two-level AND, the eff-gate against the
# reclaim-gate cross check (the one effective state sysfs cannot
# derive), and every counter against the raw kernel string (this
# checks the tool's parsing, not the kernel's counters).
# ---------------------------------------------------------------------------

if printf '%s' "$dm_st" | grep -q '\bpromote scans\b'; then
	fail "a never-enabled target emits no promote segment"
else
	ok "a never-enabled target emits no promote segment"
fi

set_target_param "$DM" tier_enable 1
dm_st2=$(dmsetup status "$DM")
st2=$("$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1); rc=$?
assert_eq "status with the promote segment succeeds" "0" "$rc"
assert_contains "the enabled target emits the promote segment" "$dm_st2" \
	"promote scans"
p_line=$(printf '%s\n' "$st2" | grep "^  promote:")
if [ -n "$p_line" ]; then
	# Per-target: the eff tokens reflect the target's
	# own parameter copies, not sysfs. tier_enable was set to 1 via
	# message above; ghost/heat were frozen at their ctr defaults
	# (both 1), so both two-level ANDs are on.
	assert_eq "eff-ghost is on with the per-target switch on" "on" \
		"$(printf '%s' "$p_line" | grep -oP 'eff-ghost \K\w+')"
	assert_eq "eff-heat is on with the per-target switch on" "on" \
		"$(printf '%s' "$p_line" | grep -oP 'eff-heat \K\w+')"
	assert_eq "eff-gate is open with the reclaim gate on" "open" \
		"$(printf '%s' "$p_line" | grep -oP 'eff-gate \K\w+')"
	raw_promote=$(printf '%s' "$dm_st2" | grep -oP '\bpromote \K.*')
	for f in scans moved ghost submits retries aborts cooldowns gated \
		 alloc_fail heat-sum queued resident gave-up promote-err \
		 ghost-drops drained gated-scan suspended; do
		assert_eq "the tool parses promote $f like the kernel string" \
			"$(printf '%s' "$raw_promote" | grep -oP "(^| )$f \K[^ ]+")" \
			"$(printf '%s' "$p_line" | tr ',' ' ' | \
			  grep -oP "(^| )$f \K[^ ]+")"
	done
else
	fail "the loaded module lacks the promote status segment"
fi

# The unified migration segment appears once tiering is on, in both the
# human view and the JSON view (tier_enable is pinned off earlier, so the
# migrate segment is absent there).
st2_json=$("$DMRADM" --status "$CACHE" "$ZDEV" --json 2>/dev/null); rc=$?
assert_eq "status --json with tiering on succeeds" "0" "$rc"
if have_cmd jq; then
	assert_eq "status --json carries the migrate segment with tiering on" \
		"true" "$(printf '%s' "$st2_json" | jq 'has("migrate")')"
	assert_eq "status --json migrate emergency is a boolean" "true" \
		"$(printf '%s' "$st2_json" | jq '(.migrate.emergency | type) == "boolean"')"
else
	skip "status --json migrate cross-validation" "jq unavailable"
fi

report2=$("$DMRADM" status "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "grouped status with tiering on succeeds" "0" "$rc"
assert_contains "grouped status retains the promotion moved counter" "$report2" "moved"

# eff-gate closed while the reclaim gate is off: the one effective
# state sysfs cannot derive from the parameters alone.
set_target_param "$DM" reclaim_cache_free_hwm 0
dm_st3=$(dmsetup status "$DM")
st3=$("$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1)
assert_eq "eff-gate closes with the reclaim gate off" "closed" \
	"$(printf '%s\n' "$st3" | grep "^  promote:" | grep -oP 'eff-gate \K\w+')"
assert_contains "the raw kernel string agrees on the closed gate" "$dm_st3" \
	"eff-gate closed"
set_target_param "$DM" reclaim_cache_free_hwm 60
dm_st4=$(dmsetup status "$DM")
assert_contains "eff-gate reopens with the reclaim gate restored" "$dm_st4" \
	"eff-gate open"

# The shadow segment appears once the master switch is on, with the
# eff token cross-checked against the sysfs two-level AND and every
# counter against the raw kernel string (this checks the tool's
# parsing, not the kernel's counters). The shadow-obs counters are
# cross-checked the same way.
assert_contains "the enabled target emits the shadow segment" "$dm_st2" \
	"shadow held"
s_line=$(printf '%s\n' "$st2" | grep "^  shadow:")
if [ -n "$s_line" ]; then
	# Per-target: tier_enable was set to 1 via message
	# above and tier_shadow was frozen at its ctr default (1), so the
	# shadow eff two-level AND is on.
	assert_eq "shadow eff is on with the per-target switch on" "on" \
		"$(printf '%s' "$s_line" | grep -oP 'eff \K\w+')"
	raw_shadow=$(printf '%s' "$dm_st2" | grep -oP '\bshadow \K.*')
	for f in held evictions invals reaped; do
		assert_eq "the tool parses shadow $f like the kernel string" \
			"$(printf '%s' "$raw_shadow" | grep -oP "(^| )$f \K[^ ]+")" \
			"$(printf '%s' "$s_line" | tr ',' ' ' | \
			  grep -oP "(^| )$f \K[^ ]+")"
	done
	raw_obs=$(printf '%s' "$dm_st2" | grep -oP 'shadow-obs \K.*')
	o_line=$(printf '%s\n' "$st2" | grep "^  shadow-obs:")
	for f in reads writes discards; do
		assert_eq "the tool parses shadow-obs $f like the kernel string" \
			"$(printf '%s' "$raw_obs" | grep -oP "(^| )$f \K[^ ]+")" \
			"$(printf '%s' "$o_line" | tr ',' ' ' | \
			  grep -oP "(^| )$f \K[^ ]+")"
	done
else
	fail "the loaded module lacks the shadow status segment"
fi
set_target_param "$DM" tier_enable 0

# With the master switch back off and no non-initial shadow state, the
# shadow segment disappears again (shadow-obs stays: it is
# unconditional).
dm_st5=$(dmsetup status "$DM")
if printf '%s' "$dm_st5" | grep -q '\bshadow held\b'; then
	fail "the shadow segment disappears with tiering off and no shadow state"
else
	ok "the shadow segment disappears with tiering off and no shadow state"
fi
assert_contains "shadow-obs survives the switch-off" "$dm_st5" \
	"shadow-obs reads"

# Live wp view vs blkzone (static target: nothing is writing).
st_w=$("$DMRADM" --status "$CACHE" "$ZDEV" -w 2>&1); rc=$?
assert_eq "status -w succeeds on a live target" "0" "$rc"
assert_contains "status -w marks the wp view as best effort" "$st_w" \
	"best effort"
empty_zone=4
blk_wp=$(( $(blkzone_wptr "$empty_zone") / 8 ))
assert_eq "status -w wp matches blkzone for an empty zone" "$blk_wp" \
	"$(printf '%s\n' "$st_w" | awk -v id="$empty_zone" '$1==id {print $6}')"

# Misuse of -w must fail cleanly, not SIGFPE: the wp
# view needs both backing devices with the zoned one second. A single
# given device used to read dev->bdev[1] out of bounds and divide by a
# zero zone size; the reversed order did the same. Both are now refused
# with a message and a non-zero exit.
out=$("$DMRADM" --status "$ZDEV" "$CACHE" -w 2>&1); rc=$?
assert_ne "status -w in reversed order fails cleanly" "0" "$rc"
assert_ne "status -w in reversed order does not SIGFPE" "136" "$rc"
# CONTRACT CHANGE (phase 41): the wp-view seed was generalized for non-zoned
# capacity devices (an ordinary HDD has no chunk_sectors to read), so the seed
# now probes the second device's local block 0 and the *cause* of a reversed
# device order - a primary super block sitting on the second device - is named
# directly. The old wording ("expects the zoned device second") described only
# the symptom and no longer exists in the source; both layouts (zoned here,
# ordinary HDD in t42) assert the new sentence, which is the contract. The
# refusal itself is unchanged: clean message, non-zero exit, no SIGFPE.
assert_contains "status -w in reversed order reports the reason" "$out" \
	"primary super block found on the second device"
out=$("$DMRADM" --status "$CACHE" -w 2>&1); rc=$?
assert_ne "status -w with one device fails cleanly" "0" "$rc"
assert_ne "status -w with one device does not SIGFPE" "136" "$rc"
assert_contains "status -w with one device reports the reason" "$out" \
	"requires the two backing devices"
out=$("$DMRADM" --status "$ZDEV" -w 2>&1); rc=$?
assert_ne "status -w with only the SMR fails cleanly" "0" "$rc"
assert_ne "status -w with only the SMR does not SIGFPE" "136" "$rc"
assert_contains "status -w with only the SMR reports the reason" "$out" \
	"requires the two backing devices"

# A live target: dump must open the busy backing devices and warn.
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "dump on a live target succeeds despite the holders" "0" "$rc"
assert_contains "dump on a live target warns about torn reads" "$dump" \
	"held by DM device"
if have_cmd jq; then
	json=$("$DMRADM" --dump "$CACHE" "$ZDEV" --json 2>/dev/null)
	assert_eq "the JSON carries the online warning" "true" \
		"$(printf '%s' "$json" | jq '.warnings | length > 0' | head -1)"
fi

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()


# No holder: clean error.
out=$("$DMRADM" --status "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "status without a target fails" "0" "$rc"
assert_contains "status without a target reports the reason" "$out" \
	"no dm-rtier device found"

out=$("$DMRADM" --stop "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "stop without a target fails" "0" "$rc"
assert_contains "stop without a target reports the reason" "$out" \
	"no dm-rtier device found"

# A holder that is not an rtier target: rejected, not parsed, and -
# critically - not removed (a stop that deleted a foreign DM device
# would be data-destroying; dm_remove_safe enforces the same rule).
LINEAR_SZ=$(blockdev --getsz "$CACHE")
dmsetup create "${DM_PREFIX}linear23" --table "0 $LINEAR_SZ linear $CACHE 0" >/dev/null 2>&1
track_dm "${DM_PREFIX}linear23"
out=$("$DMRADM" --status "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "status on a foreign DM device fails" "0" "$rc"
assert_contains "status on a foreign DM device reports the reason" "$out" \
	"not a rtier target device"
out=$("$DMRADM" --stop "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "stop on a foreign DM device fails" "0" "$rc"
assert_contains "stop on a foreign DM device reports the reason" "$out" \
	"not a rtier target device"
assert_true "the refused stop leaves the foreign device alive" \
	dmsetup ls --target linear | grep -q "${DM_PREFIX}linear23"
dm_remove_safe "${DM_PREFIX}linear23"
CREATED_DM=()

cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "debug dump and status did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "debug dump and status"
