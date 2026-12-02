#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Non-zoned secondary device ("ordinary HDD") as the capacity tier.
#
# The whole data path is shared with the SMR software-sequential zones
# (RTIER_SEQ_SOFT, see t33): a non-zoned secondary device's zones are
# emulated into that same class, so what this suite guards is the device
# bring-up and the geometry, which is where every silent failure lives:
#   1. the zone size has no hardware source, so it is seeded from the
#      super block at the device's local block 0 (and recorded on format);
#   2. a wrong or missing zone size is a clean refusal, never a silently
#      different geometry;
#   3. the emulated zones are counted usable exactly as the kernel counts
#      them (the runt of a non-zoned device IS counted, unlike an SMR's);
#   4. legacy metadata (zone_nr_blocks == 0, the field used to be
#      reserved padding) still loads on a zoned layout.
#
# Geometry: 512 MiB cache + 2048 MiB HDD, 64 MiB zones.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "HDD capacity tier"

if ! is_root; then
	skip "HDD capacity tier" "requires root"; print_summary "HDD capacity tier"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "HDD capacity tier" "dmradm not built"; print_summary "HDD capacity tier"; exit 0
fi
if ! have_nullblk; then
	skip "HDD capacity tier" "null_blk unavailable"; print_summary "HDD capacity tier"; exit 0
fi

DM="dmrthdd"
dmesg_mark

# The module refcount this suite must return to: the host may already hold
# references (other targets, a previous suite), so assert *relative* to
# the baseline instead of assuming a pristine module.
RC_BASE=$(module_refcnt dm_rtier)

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }

wait_promo() {
	local dm="$1" field="$2" goal="$3" i
	for i in $(seq 1 90); do
		[ "$(promote_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

wait_shadow() {
	local dm="$1" field="$2" goal="$3" i
	for i in $(seq 1 90); do
		[ "$(shadow_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

seq_free()  { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ sequential)' ; }
status_tok() {
	# status_tok <dm> <token> -- value of the token in STATUSTYPE_INFO
	dmsetup status "$1" 2>/dev/null | tr ' ' '\n' | \
		awk -v t="$2" 'p { print; exit } $0 == t { p = 1 }'
}

# nullblk_create <name> <size_mb> <zone_mb> <conv> [discard] [zoned=0]
CACHE=$(nullblk_create dmrtc1 512 64 0 1 0) ||
	{ fail "create the cache device"; exit 1; }
HDD=$(nullblk_create dmrth1 2048 64 0 1 0) ||
	{ fail "create the HDD device"; exit 1; }
ASMR=$(nullblk_create dmrts1 2048 64 2 1 1) ||
	{ fail "create the SMR device"; exit 1; }

# ---------------------------------------------------------------------------
# 1. Format records the zone size; start reads it back with no option.
# ---------------------------------------------------------------------------

assert_true "format with an explicit zone size" \
	"$DMRADM" format "$CACHE" "$HDD" --force --label="$DM" --seq=1 --zone-size=64

# The field lands at byte offset 124 of both super block copies (the
# primary at local block 0 of the cache device).
znb_cache=$(sb_field "$CACHE" 0 124 4)
assert_eq "the cache device's super block records 64 MiB in blocks" \
	"16384" "$znb_cache"
znb_hdd=$(sb_field "$HDD" 0 124 4)
assert_eq "the tertiary super block records the same zone size" \
	"16384" "$znb_hdd"

assert_true "start needs no --zone-size (the metadata carries it)" \
	"$DMRADM" start "$CACHE" "$HDD"
track_dm "$DM"

# The effective geometry is attested in the status geometry segment: it is
# the only window onto it, because a wrong zone size makes the loader read
# an unrelated block and fail there.
assert_eq "status attests the effective zone size" "64" \
	"$(status_tok "$DM" zone-mb)"
assert_eq "status names the geometry source" "sb" \
	"$(status_tok "$DM" src)"
assert_eq "status names the secondary device class" "regular" \
	"$(status_tok "$DM" secondary)"

# The same geometry must reach the *parsed* --status output (human and
# JSON from one source), not just the raw kernel string: the segment is
# appended after "qos", and a parser that stopped before it would leave
# the effective geometry invisible to every monitoring consumer.
st_h=$("$DMRADM" status "$CACHE" "$HDD" --legacy 2>/dev/null)
assert_contains "the parsed status reports the geometry" "$st_h" \
	"geometry: 16384 blocks/zone (64 MiB), source sb, capacity device regular"
st_j=$("$DMRADM" status "$CACHE" "$HDD" --json 2>/dev/null)
assert_contains "the JSON status carries the same geometry" "$st_j" \
	"\"geometry\": {\"zone_nr_blocks\": 16384"
# The grouped default report names the capacity role from that same parsed
# geometry, so an HDD layout must not be labelled as an SMR tier.
st_g=$("$DMRADM" status "$CACHE" "$HDD" 2>/dev/null)
assert_contains "grouped status names the HDD capacity tier" "$st_g" \
	"HDD capacity"
# --dump prints the *recorded* value, --status the effective one: the two
# are independent truth sources and must agree.
dmp=$("$DMRADM" dump "$CACHE" "$HDD" 2>/dev/null)
assert_contains "dump prints the recorded zone size" "$dmp" \
	"zone_nr_blocks: 16384"
assert_contains "the kernel echoes the injected zone size" \
	"$(dmsetup table "$DM")" "zone_size_mb=64"

# ---------------------------------------------------------------------------
# 2. Every HDD zone is in the sequential pool (software sequential), and
#    random writes go direct (no buffer zone on the cache side).
# ---------------------------------------------------------------------------

# 2048 MiB / 64 MiB = 32 zones, minus zone 0 (tertiary + checkpoint) and
# one reserved for reclaim: 30 sequential, all free.
assert_contains "the HDD's zones are all sequential" \
	"$(dmsetup status "$DM")" "30/30 sequential"

PAY="$SCRATCH_DIR/hdd-data.bin"
dd if=/dev/urandom of="$PAY" bs=1M count=64 status=none
dd if="$PAY" of="/dev/mapper/$DM" bs=1M count=64 conv=fsync status=none
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hdd-read.bin" bs=1M count=64 status=none
assert_eq "write/read round trip" \
	"$(sha256sum "$PAY" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/hdd-read.bin" | awk '{print $1}')"

# The payload starts in the cache (writes always allocate cache zones).
cache_a=$(cache_free "$DM")
OVW="$SCRATCH_DIR/hdd-ovw.bin"
dd if=/dev/urandom of="$OVW" bs=4K count=1 status=none
dd if="$OVW" of="/dev/mapper/$DM" bs=4K count=1 seek=8192 \
	conv=fsync status=none
assert_eq "an overwrite in the cache allocates no buffer zone" "$cache_a" \
	"$(cache_free "$DM")"

# ---------------------------------------------------------------------------
# 3. Reclaim migrates the chunk to the HDD; a random overwrite ON the HDD
#    still goes direct (a software sequential zone never buffers).
# ---------------------------------------------------------------------------

set_target_param "$DM" reclaim_cache_free_hwm 0

for i in $(seq 1 60); do
	[ "$(seq_free "$DM")" -lt 30 ] 2>/dev/null && break
	sleep 1
done
assert_eq "reclaim migrated the chunk onto the HDD" "29" "$(seq_free "$DM")"


# Read back through the HDD copy, then overwrite in the middle of it: a
# hardware sequential zone would need a buffer zone here.
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hdd-hddread.bin" bs=1M count=64 \
	status=none
# The assertion must carry cmp's exit status: an earlier version ran
# `cmp` and then asserted the literal string "true", so this - the only
# end-to-end guard for a reclaimed chunk - could never fail.
# The expected image is the payload *with the 4K overwrite applied*:
# comparing against the pristine payload is wrong (the chunk
# legitimately differs at 32 MiB). This assertion used to be a
# tautology (`cmp` ran, then `assert_true ... "true"`), which hid
# exactly this mistake once it became real.
cp "$PAY" "$SCRATCH_DIR/hdd-expect.bin"
dd if="$OVW" of="$SCRATCH_DIR/hdd-expect.bin" bs=4K count=1 seek=8192 \
	conv=notrunc status=none
assert_true "the migrated payload reads back byte for byte" \
	cmp -s "$SCRATCH_DIR/hdd-expect.bin" "$SCRATCH_DIR/hdd-hddread.bin"

cache_b=$(cache_free "$DM")
dd if="$OVW" of="/dev/mapper/$DM" bs=4K count=1 seek=8192 \
	conv=fsync status=none
assert_eq "an overwrite on the HDD goes direct (no buffer zone)" "$cache_b" \
	"$(cache_free "$DM")"

dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hdd-ovw-read.bin" bs=4K count=1 \
	skip=8192 status=none
assert_eq "the HDD-side overwrite is visible (not a no-op)" \
	"$(sha256sum "$OVW" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/hdd-ovw-read.bin" | awk '{print $1}')"

# ---------------------------------------------------------------------------
# 4. Discard invalidates the HDD chunk (it must reach the bitmap, not the
#    write pointer: the wp stays 0 for a software sequential zone).
# ---------------------------------------------------------------------------

# Write a deterministic 4 MiB pattern into chunk 0, prove it is really
# there, discard it and require zeros. Two deliberate properties:
#   * NO zero-write fallback: an earlier version ran
#     `blkdiscard ... || dd if=/dev/zero ...`, so a failed discard wrote the
#     zeros itself and the assertion could never fail;
#   * the pre-discard read is asserted, so the zero check cannot pass for the
#     wrong reason (e.g. writing to a different region).
# The discard must invalidate the blocks through the bitmap: a software
# sequential zone has no write pointer to rewind, so a discard that only
# touched a wp would be a silent no-op and this test must go red.
if have_cmd blkdiscard && \
	[ "$(cat "/sys/block/$(basename $(readlink -f /dev/mapper/$DM))/queue/discard_max_bytes" 2>/dev/null || echo 0)" != "0" ]; then
	DISC_PAY="$SCRATCH_DIR/hdd-discard.bin"
	dd if=/dev/urandom of="$DISC_PAY" bs=4K count=1024 status=none
	dd if="$DISC_PAY" of="/dev/mapper/$DM" bs=4K count=1024 conv=fsync \
		status=none
	sync
	dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hdd-discard-pre.bin" bs=4K \
		count=1024 status=none
	assert_true "the pre-discard pattern is really on the HDD chunk" \
		cmp -s "$DISC_PAY" "$SCRATCH_DIR/hdd-discard-pre.bin"
	blkdiscard -o 0 -l 4194304 "/dev/mapper/$DM" >/dev/null 2>&1 || true
	sync
	dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hdd-discard-read.bin" bs=4K \
		count=1024 status=none
	DISC_ZERO=$(head -c 4194304 /dev/zero | sha256sum | awk '{print $1}')
	assert_eq "the discarded HDD chunk reads back zeros" "$DISC_ZERO" \
		"$(sha256sum "$SCRATCH_DIR/hdd-discard-read.bin" | \
		   awk '{print $1}')"
else
	skip "discard invalidates the HDD chunk" \
		"blkdiscard or device discard support unavailable"
fi

# ---------------------------------------------------------------------------
# 5. A zone size that contradicts the metadata is a clean refusal.
# ---------------------------------------------------------------------------

"$DMRADM" stop "$CACHE" "$HDD" >/dev/null 2>&1
# The offline dump reads the on-disk mapping table, and the kernel
# persists metadata on teardown (there is no flush message), so the
# migrated chunk is asserted here, with the target stopped, instead of
# racing a periodic flush while it is live. Zone 0 is the tertiary/
# checkpoint zone and zone 1 is reserved, so the first reclaimed chunk
# must land on zone >= 2.
map=$("$DMRADM" dump "$CACHE" "$HDD" --dump-map 2>/dev/null)
dzone0=$(printf '%s\n' "$map" | awk '$1=="chunk" && $2=="0:" {print $4}')
assert_true "the chunk landed on an HDD data zone (not zone 0/1)" \
	[ "$dzone0" -ge 2 ]
rc_before=$(module_refcnt dm_rtier)
SZ=$(dmsetup status 2>/dev/null | grep -oP '^\S+ \\K\d+' | head -1)
SZ=${SZ:-3932160}

# A raw table carrying a contradicting zone size: the super block at the
# device local block 0 says 64 MiB, the parameter says 32, so the load
# must fail the cross-check instead of quietly using another geometry.
assert_false "raw load with a contradicting zone size is refused" \
	dmsetup create dmrthdbad <<< "0 $SZ rtier $CACHE $HDD zone_size_mb=32"
track_dm dmrthdbad
assert_no_kernel_oops "no oops on the geometry refusal"

# A contradicting zone size on the tool side is refused while resolving
# the geometry, before any table is built.
assert_false "a mismatching --zone-size is refused at open time" \
	"$DMRADM" check "$CACHE" "$HDD" --zone-size=32

assert_true "the devices are still usable after the refusal" \
	"$DMRADM" start "$CACHE" "$HDD"
"$DMRADM" stop "$CACHE" "$HDD" >/dev/null 2>&1
assert_true "the module refcount returned to its previous value" \
	wait_module_refcnt dm_rtier "$rc_before"

# ---------------------------------------------------------------------------
# 6. Wrong device order is diagnosed, not silently accepted.
# ---------------------------------------------------------------------------

out=$("$DMRADM" start "$HDD" "$CACHE" 2>&1)
assert_contains "a reversed device order is named as such" "$out" \
	"primary super block found on the secondary device"

# ---------------------------------------------------------------------------
# 7. dump-ckpt works on the HDD alone (the SSD-loss scenario).
# ---------------------------------------------------------------------------

ck=$("$DMRADM" dump-ckpt "$HDD" 2>&1)
assert_contains "dump-ckpt accepts the non-zoned capacity device" "$ck" \
	"Checkpoint: valid"
assert_contains "dump-ckpt reports the recorded zone size" "$ck" \
	"zone_nr_blocks: 16384"
assert_contains "dump-ckpt names the non-zoned device class" "$ck" \
	"Regular block device"
# The minimum replacement cache device is derived with the zone size seeded
# from the checkpoint: a zero geometry there is an integer divide-by-zero.
assert_contains "dump-ckpt computes the minimum device size" "$ck" \
	"minimum replacement SSD"

assert_no_kernel_oops "HDD capacity tier"

# ---------------------------------------------------------------------------
# 8. Legacy metadata (zone_nr_blocks == 0) still loads on a zoned layout.
#
# The field used to be reserved padding, so every device formatted before
# it existed carries 0 at byte offset 124. A zoned capacity device takes
# its zone size from the hardware, so tolerating the 0 there is what keeps
# those devices usable - refusing it would lock out existing installations.
# Every other section of this suite formats a fresh device, so only a
# surgery test like this one can catch that regression.
# ---------------------------------------------------------------------------

# patch_sb_field <dev> <byte-offset-in-sb> <value>: overwrite one little
# endian __le32 field in the super block at local block 0 and at the
# secondary copy one metadata zone in, fixing each CRC. Offsets are BYTES
# inside the 4K super block (see tools/src/dmr.h).
patch_sb_field() {
	python3 - "$1" "$2" "$3" "$(( 16384 * 4096 ))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, field, value, secondary = (sys.argv[1], int(sys.argv[2]),
                                int(sys.argv[3]), int(sys.argv[4]))
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, field, value)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

# break_sb_crc <dev> <byte-offset-of-the-super-block>: flip one byte of the
# stored CRC so the super block is reported invalid.
break_sb_crc() {
	printf 'X' | dd of="$1" bs=1 seek=$(( $2 + 44 )) conv=notrunc status=none
}

zero_znb() {
	# <dev> <secondary_block>: patch the recorded zone size to 0 in the
	# super block at local block 0 and at the given block, fixing each CRC.
	# The offsets below are BYTES: pass blocks and multiply here, or the
	# patch lands inside the bitmap area instead (the first version of this
	# helper passed 16384 straight through and corrupted bitmap block 4 -
	# invisible only because a fresh device is all zero).
	python3 - "$1" "$(( $2 * 4096 ))" <<'PY'
import os, struct, sys, zlib

BLK = 4096
dev, secondary = sys.argv[1], int(sys.argv[2])

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 124, 0)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

if have_cmd python3; then
	# A zoned capacity device: the 0 must be read as "formatted before the
	# field existed" and the geometry taken from the hardware.
	assert_true "format the SMR layout" \
		"$DMRADM" format "$CACHE" "$ASMR" --force --label="${DM}smr" --seq=1
	zero_znb "$CACHE" 16384
	assert_true "zoned: the check tolerates a legacy zone size" \
		"$DMRADM" check "$CACHE" "$ASMR"
	assert_true "zoned: a legacy zone size still loads in the kernel" \
		"$DMRADM" start "$CACHE" "$ASMR"
	track_dm "${DM}smr"
	assert_eq "zoned: the geometry falls back to the hardware" "zoned-hw" \
		"$(status_tok "${DM}smr" src)"
	# Self-healing: the next super block write persists the backfilled
	# value. That write only happens when the mapping changed, so dirty
	# the map first and then wait out a flush period (flush_period = 10 s).
	dd if=/dev/zero of="/dev/mapper/${DM}smr" bs=4K count=1 conv=fsync 		status=none 2>/dev/null
	bf=0
	for i in $(seq 1 40); do
		bf=$(sb_field "$CACHE" 0 124 4)
		[ "$bf" = "16384" ] && break
		sleep 1
	done
	assert_eq "zoned: a super block write backfills the field" "16384" "$bf"
	"$DMRADM" stop "$CACHE" "$ASMR" >/dev/null 2>&1

	# A non-zoned capacity device: a 0 there means the format never
	# recorded a geometry and there is no hardware zone size to fall back
	# on, so it must be refused rather than guessed.
	assert_true "format the HDD layout again" \
		"$DMRADM" format "$CACHE" "$HDD" --force --label="$DM" --seq=1 \
		--zone-size=64
	zero_znb "$CACHE" 16384
	assert_false "HDD: metadata without a zone size is refused" \
		"$DMRADM" check "$CACHE" "$HDD"
	assert_no_kernel_oops "no oops on the legacy-geometry refusal"
	# Release anything this suite still holds, then sample: DM removal
	# releases the module asynchronously, so wait instead of sampling once
	# (a real leak still shows up as a timeout).
	cleanup_tracked
	assert_true "the module refcount returns to zero" \
		wait_module_refcnt dm_rtier "$RC_BASE"
else
	skip "legacy zone size surgery" "python3 unavailable"
fi

assert_no_kernel_oops "HDD capacity tier"

# ---------------------------------------------------------------------------
# 9. status -w on the HDD layout, and the seed gate on the zoned side.
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_W=$(nullblk_create dmrtw1 512 64 0 1 0) || { fail "create wp cache"; exit 1; }
HDD_W=$(nullblk_create dmrtw2 2048 64 0 1 0) || { fail "create wp HDD"; exit 1; }
DMW="${DM_PREFIX}w"

assert_true "format for the wp view" \
	"$DMRADM" format "$CACHE_W" "$HDD_W" --force --label="$DMW" --seq=1 --zone-size=64
assert_true "start for the wp view" "$DMRADM" start "$CACHE_W" "$HDD_W"
track_dm "$DMW"

st_w=$("$DMRADM" status "$CACHE_W" "$HDD_W" -w 2>&1); rc=$?
assert_eq "status -w succeeds on the HDD layout" "0" "$rc"
# Every HDD zone is a wp-less conventional (software sequential) zone: "-"
# for wp_sector and 0 for wp_block is the honest expression of "no hardware
# write pointer", which is exactly why refusing the view was wrong.
assert_eq "the HDD rows are wp-less conventional zones" "conv Not-write-pointer - 0" \
	"$(printf '%s\n' "$st_w" | awk '$1 ~ /^[0-9]+$/ && $2=="dmrtw2" {print $3, $4, $5, $6}' | sort -u)"
assert_eq "the HDD rows use the configured zone size" "131072 131072" \
	"$(printf '%s\n' "$st_w" | awk '$1 ~ /^[0-9]+$/ && $2=="dmrtw2" {print $7, $8}' | sort -u)"
assert_eq "the view lists every HDD zone" "32" \
	"$(printf '%s\n' "$st_w" | awk '$1 ~ /^[0-9]+$/ && $2=="dmrtw2"' | wc -l)"
assert_no_kernel_oops "status -w on the HDD layout"

# The zoned side must keep seeding its geometry from sysfs, with no block
# read: patch the zoned device's tertiary super block to a *different*
# recorded zone size and assert the view still reports the hardware value.
# An unconditional probe would print the patched (wrong) 32 MiB instead.
"$DMRADM" stop "$CACHE_W" "$HDD_W" >/dev/null 2>&1
sleep 1
Z_W=$(nullblk_create dmrtw3 2048 64 2 1 1) || { fail "create wp zoned"; exit 1; }
assert_true "format for the zoned wp view" \
	"$DMRADM" format "$CACHE_W" "$Z_W" --force --label="${DMW}z" --seq=1
# status -w only exists for a live target, so start the pair first and
# patch the recorded zone size afterwards (the kernel read its geometry
# at load; the patch only affects what an offline probe would find).
assert_true "start the zoned wp view target" "$DMRADM" start "$CACHE_W" "$Z_W"
track_dm "${DMW}z"
python3 - "$Z_W" <<'PY'
import os, struct, sys, zlib
BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

fd = os.open(sys.argv[1], os.O_RDWR)
try:
    sb = bytearray(os.pread(fd, BLK, 0))
    struct.pack_into('<I', sb, 124, 8192)     # 32 MiB, deliberately wrong
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    assert os.pwrite(fd, bytes(sb), 0) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
st_z=$("$DMRADM" status "$CACHE_W" "$Z_W" -w 2>&1); rc=$?
assert_eq "status -w still succeeds on the zoned layout" "0" "$rc"
assert_eq "the zoned seed ignores the recorded field (sysfs wins)" "131072 131072" \
	"$(printf '%s\n' "$st_z" | awk -v d="$(basename "$Z_W")" '$1 ~ /^[0-9]+$/ && $2==d {print $7, $8}' | sort -u)"

"$DMRADM" stop "$CACHE_W" "$HDD_W" >/dev/null 2>&1
"$DMRADM" stop "$CACHE_W" "$Z_W" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 10. Runt zone on a non-zoned capacity device: counted usable (unlike an
#     SMR runt) but never allocatable, and both sides must agree or the
#     kernel rejects the layout at load.
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_R=$(nullblk_create dmrtr1 512 64 0 1 0) || { fail "create runt cache"; exit 1; }
# 2000 MiB is not a multiple of 64 MiB: the last zone is 16 MiB (a runt).
HDD_R=$(nullblk_create dmrtr2 2000 64 0 1 0) || { fail "create runt HDD"; exit 1; }
DMR2="${DM_PREFIX}r"

assert_true "format a layout with a capacity-device runt" \
	"$DMRADM" format "$CACHE_R" "$HDD_R" --force --label="$DMR2" --seq=1 \
	--zone-size=64
# The tool counts the runt as usable (32 zones: 31 full + 1 short).
runt_json=$("$DMRADM" dump "$CACHE_R" "$HDD_R" --json 2>/dev/null)
assert_contains "the runt zone is marked as a runt" "$runt_json" '"runt":true'
assert_contains "the runt zone still counts as usable" "$runt_json" \
	'"runt":true,"usable":true'
# The kernel must accept the same accounting (a mismatch is a load error).
assert_true "start accepts the runt layout" \
	"$DMRADM" start "$CACHE_R" "$HDD_R"
track_dm "$DMR2"
"$DMRADM" stop "$CACHE_R" "$HDD_R" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 11. Promotion and shadow on the HDD (the software sequential zone must be
#     promotable with its data intact, and become the shadow on eviction).
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_P=$(nullblk_create dmrtpr1 512 64 0 1 0) || { fail "create promote cache"; exit 1; }
HDD_P=$(nullblk_create dmrtpr2 2048 64 0 1 0) || { fail "create promote HDD"; exit 1; }
DMP="${DM_PREFIX}p"

assert_true "format the HDD promote target" \
	"$DMRADM" format "$CACHE_P" "$HDD_P" --force --label="$DMP" --seq=1 --zone-size=64
assert_true "start the HDD promote target" "$DMRADM" start "$CACHE_P" "$HDD_P"
track_dm "$DMP"

set_target_param "$DMP" reclaim_cache_free_hwm 0
set_target_param "$DMP" tier_promote_ghost 1
set_target_param "$DMP" tier_promote_heat 0

P_PAY="$SCRATCH_DIR/hdd-promote.bin"
dd if=/dev/urandom of="$P_PAY" bs=1M count=64 status=none
P_SUM=$(sha256sum "$P_PAY" | awk '{print $1}')
dd if="$P_PAY" of="/dev/mapper/$DMP" bs=1M count=64 seek=128 conv=fsync status=none
dd if="/dev/mapper/$DMP" of=/dev/null bs=1M count=64 skip=128 status=none
for _i in $(seq 1 60); do
	[ "$(cache_free "$DMP")" -ge "$(cache_total "$DMP")" ] 2>/dev/null && break
	sleep 1
done
assert_eq "the chunk was migrated onto the HDD" "$(cache_total "$DMP")" \
	"$(cache_free "$DMP")"

set_target_param "$DMP" reclaim_cache_free_hwm 60
dd if="/dev/mapper/$DMP" of=/dev/null bs=4K count=1 skip=$((2 * 16384)) status=none
assert_true "the promotion moved the HDD chunk back to the cache" \
	wait_promo "$DMP" moved 1
assert_true "the HDD zone became the shadow" wait_shadow "$DMP" held 1
dd if="/dev/mapper/$DMP" of="$SCRATCH_DIR/hdd-promote-read.bin" bs=1M count=64 \
	skip=128 status=none
assert_eq "the promoted HDD chunk survives byte for byte" "$P_SUM" \
	"$(sha256sum "$SCRATCH_DIR/hdd-promote-read.bin" | awk '{print $1}')"
"$DMRADM" stop "$CACHE_P" "$HDD_P" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 12. recover-from-smr from the HDD checkpoint (the SSD-loss scenario end
#     to end: the checkpoint carries the zone size, so no --zone-size).
# ---------------------------------------------------------------------------

NEW_CACHE=$(nullblk_create dmrtrc 512 64 0 1 0) || { fail "create replacement cache"; exit 1; }
out=$("$DMRADM" recover-from-smr "$NEW_CACHE" "$HDD_P" --dry-run 2>&1); rc=$?
assert_eq "HDD recovery dry-run succeeds" "0" "$rc"
assert_contains "HDD recovery dry-run writes nothing" "$out" "Dry run: nothing written"
out=$("$DMRADM" recover-from-smr "$NEW_CACHE" "$HDD_P" --force 2>&1); rc=$?
assert_eq "HDD recovery succeeds" "0" "$rc"
assert_contains "HDD recovery writes the metadata sets" "$out" \
	"Writing primary metadata set"
assert_true "the recovered HDD pair passes check" \
	"$DMRADM" check "$NEW_CACHE" "$HDD_P"
assert_true "the recovered HDD pair starts" \
	"$DMRADM" start "$NEW_CACHE" "$HDD_P"
"$DMRADM" stop "$NEW_CACHE" "$HDD_P" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 12b. The rebuilt tertiary must record the zone size. A missing tertiary on
#      a NON-ZONED capacity device is rebuilt by recover_write_tertiary(),
#      and the kernel cross-checks zone_nr_blocks on every copy including
#      the tertiary (dm-rtier-load.c) because a non-zoned device has no
#      hardware zone size to fall back on. Leaving the field zero made the
#      recovered metadata unloadable (-EINVAL) - exactly the
#      --allow-missing-tertiary use case. Regression for P1-3.
# ---------------------------------------------------------------------------

CACHE_T=$(nullblk_create dmrtt1 512 64 0 1 0) || { fail "create tertiary-test cache"; exit 1; }
HDD_T=$(nullblk_create dmrtt2 2048 64 0 1 0) || { fail "create tertiary-test HDD"; exit 1; }
DMT="${DM_PREFIX}t"
assert_true "format the missing-tertiary target" \
	"$DMRADM" format "$CACHE_T" "$HDD_T" --force --label="$DMT" --seq=1 --zone-size=64
assert_true "start the missing-tertiary target" "$DMRADM" start "$CACHE_T" "$HDD_T"
track_dm "$DMT"
T_PAY="$SCRATCH_DIR/tertiary-test.bin"
dd if=/dev/urandom of="$T_PAY" bs=1M count=8 status=none
dd if="$T_PAY" of="/dev/mapper/$DMT" bs=1M count=8 seek=128 \
	conv=fsync status=none
# The payload must be HDD-resident before the stop: a cache-resident chunk is
# dropped with the lost SSD by design (the checkpoint mirrors the SMR side).
set_target_param "$DMT" reclaim_cache_free_hwm 0
dmsetup message "$DMT" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 60); do
	[ "$(cache_free "$DMT")" -ge "$(cache_total "$DMT")" ] 2>/dev/null && break
	sleep 1
done
assert_eq "the payload chunk is HDD-resident before the stop" \
	"$(cache_total "$DMT")" "$(cache_free "$DMT")"
"$DMRADM" stop "$CACHE_T" "$HDD_T" >/dev/null 2>&1
CREATED_DM=()

# Clobber the tertiary super block (HDD local block 0). The checkpoint slots
# live further into zone 0 and stay intact, so recovery is possible.
dd if=/dev/zero of="$HDD_T" bs=4096 count=1 conv=notrunc status=none

NEW_T=$(nullblk_create dmrtt3 512 64 0 1 0) || { fail "create tertiary-test replacement"; exit 1; }
# The clobbered tertiary is the only zone-size source of a non-zoned
# capacity device, so the operator must supply --zone-size as well.
out=$("$DMRADM" recover-from-smr "$NEW_T" "$HDD_T" --force \
	--zone-size=64 2>&1); rc=$?
assert_ne "recovery without --allow-missing-tertiary is refused" "0" "$rc"
assert_contains "the refusal names the missing-tertiary option" "$out" \
	"--allow-missing-tertiary"
out=$("$DMRADM" recover-from-smr "$NEW_T" "$HDD_T" --force --zone-size=64 \
	--allow-missing-tertiary 2>&1); rc=$?
assert_eq "recovery with --allow-missing-tertiary succeeds" "0" "$rc"
assert_contains "the recovery rebuilds the tertiary super block" "$out" \
	"Rebuilding tertiary super block"
assert_eq "the rebuilt tertiary records the zone size (4K blocks)" "16384" \
	"$(sb_field "$HDD_T" 0 124 4)"
assert_true "the recovered pair passes check" \
	"$DMRADM" check "$NEW_T" "$HDD_T"
rc_before=$(module_refcnt dm_rtier)
dmesg_mark
assert_true "the recovered pair starts (tertiary zone size present)" \
	"$DMRADM" start "$NEW_T" "$HDD_T"
track_dm "$DMT"
dd if="/dev/mapper/$DMT" of="$SCRATCH_DIR/tertiary-test-read.bin" \
	bs=1M count=8 skip=128 status=none
assert_eq "the payload survives the missing-tertiary recovery" \
	"$(sha256sum "$T_PAY" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/tertiary-test-read.bin" | awk '{print $1}')"
assert_no_kernel_oops "the missing-tertiary recovery does not fault the kernel"
"$DMRADM" stop "$NEW_T" "$HDD_T" >/dev/null 2>&1
CREATED_DM=()
assert_true "the refcount returns to its previous value" \
	wait_module_refcnt dm_rtier "$rc_before"

# ---------------------------------------------------------------------------
# 13. Single-device auto-pairing on a non-zoned pair (zoned-ness cannot
#     tell the two members apart; the super block copy each holds does).
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_A=$(nullblk_create dmrta1 512 64 0 1 0) || { fail "create autopair cache"; exit 1; }
HDD_A=$(nullblk_create dmrta2 2048 64 0 1 0) || { fail "create autopair HDD"; exit 1; }
DMA="${DM_PREFIX}a"
assert_true "format the autopair target" \
	"$DMRADM" format "$CACHE_A" "$HDD_A" --force --label="$DMA" --seq=1 --zone-size=64

out=$("$DMRADM" start "$CACHE_A" 2>&1); rc=$?
assert_eq "single cache device auto-pairs with the HDD" "0" "$rc"
track_dm "$DMA"
assert_eq "the cache device is first in the assembled table" \
	"$(cat "/sys/class/block/$(basename "$CACHE_A")/dev")" \
	"$(dmsetup table "$DMA" | awk '{print $4}')"
assert_eq "the capacity device is second in the assembled table" \
	"$(cat "/sys/class/block/$(basename "$HDD_A")/dev")" \
	"$(dmsetup table "$DMA" | awk '{print $5}')"
"$DMRADM" stop "$CACHE_A" "$HDD_A" >/dev/null 2>&1
sleep 1

out=$("$DMRADM" start "$HDD_A" 2>&1); rc=$?
assert_eq "single HDD device auto-pairs with the cache" "0" "$rc"
"$DMRADM" stop "$CACHE_A" "$HDD_A" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 14. Legacy zone size (0) on a NON-ZONED pair: the kernel must refuse a raw
#     table with a clean -EINVAL, no oops and a balanced refcount.
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_L=$(nullblk_create dmrtl1 512 64 0 1 0) || { fail "create legacy cache"; exit 1; }
HDD_L=$(nullblk_create dmrtl2 2048 64 0 1 0) || { fail "create legacy HDD"; exit 1; }
assert_true "format the legacy-refusal pair" \
	"$DMRADM" format "$CACHE_L" "$HDD_L" --force --label="${DM_PREFIX}l" \
	--seq=1 --zone-size=64
zero_znb "$CACHE_L" 16384    # both SB copies, byte offsets (block 0 and one metadata zone in)
rc_before=$(module_refcnt dm_rtier)
dmesg_mark
assert_false "raw load of a non-zoned pair without a recorded zone size is refused" \
	dmsetup create dmrtlegacy <<< \
	"0 3932160 rtier $CACHE_L $HDD_L"
assert_no_kernel_oops "no oops on the legacy-geometry refusal"
assert_contains "the refusal names the geometry contract" "$(dmesg)" \
	"does not record the zone size"
assert_true "the refcount returns to its previous value" \
	wait_module_refcnt dm_rtier "$rc_before"

# ---------------------------------------------------------------------------
# 15. dump-ckpt when the checkpoint does not record a zone size: the minimum
#     replacement capacity is not derivable, so it must fail cleanly rather
#     than divide by zero or print a fabricated count.
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_C=$(nullblk_create dmrtc2 512 64 0 1 0) || { fail "create ckpt cache"; exit 1; }
HDD_C=$(nullblk_create dmrth2 2048 64 0 1 0) || { fail "create ckpt HDD"; exit 1; }
assert_true "format the ckpt-geometry pair" \
	"$DMRADM" format "$CACHE_C" "$HDD_C" --force --label="${DM_PREFIX}c" \
	--seq=1 --zone-size=64
# Zero the zone size in the tertiary super block *and* in both checkpoint
# slots, so nothing can seed the geometry.
python3 - "$HDD_C" <<'PY'
import os, struct, sys, zlib
BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

fd = os.open(sys.argv[1], os.O_RDWR)
try:
    for blk in (0, 1, 5):          # tertiary SB, checkpoint slot A and B
        off = blk * BLK
        b = bytearray(os.pread(fd, BLK, off))
        if blk == 0:
            struct.pack_into('<I', b, 124, 0)   # rtier_super.zone_nr_blocks
            crc_off = 44
        else:
            struct.pack_into('<I', b, 44, 0)    # ckpt_super.zone_nr_blocks
            crc_off = 16
        struct.pack_into('<I', b, crc_off, 0)
        gen = struct.unpack_from('<Q', b, 8)[0]
        struct.pack_into('<I', b, crc_off, crc32_le(gen, bytes(b)))
        assert os.pwrite(fd, bytes(b), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
out=$("$DMRADM" dump-ckpt "$HDD_C" 2>&1); rc=$?
assert_ne "dump-ckpt fails when no zone size is recorded" "0" "$rc"
assert_ne "dump-ckpt does not die from a signal" "136" "$rc"
assert_ne "dump-ckpt does not die from SIGSEGV" "139" "$rc"
assert_contains "dump-ckpt names the missing geometry" "$out" \
	"zone size is unknown"
assert_no_kernel_oops "dump-ckpt with no recorded zone size"

cleanup_tracked

# ---------------------------------------------------------------------------
# 16. Full --param quota plus a NON-default zone size: the injected
#     zone_size_mb= must not compete with the user's 15 parameter slots.
#     (A regression here would silently run the kernel default 64 MiB.)
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_Q=$(nullblk_create dmrtq1 512 64 0 1 0) || { fail "create quota cache"; exit 1; }
HDD_Q=$(nullblk_create dmrtq2 2048 64 0 1 0) || { fail "create quota HDD"; exit 1; }
DMQ="${DM_PREFIX}q"

assert_true "format with a non-default zone size" \
	"$DMRADM" format "$CACHE_Q" "$HDD_Q" --force --label="$DMQ" --seq=1 \
	--zone-size=128
assert_eq "the 128 MiB zone size was recorded" "32768" \
	"$(sb_field "$CACHE_Q" 0 124 4)"

# 15 valid per-target parameters = the full ctr_params quota.
PARAMS=(
	"ckpt_disable=0" "ckpt_interval_ms=60000" "discard_batch_count=64"
	"tier_enable=1" "tier_promote_ghost=1" "tier_promote_heat=1"
	"tier_heat_age_period=60" "migrate_batch=1" "migrate_emergency_free_hwm=10"
	"tier_promote_free_hwm=20" "tier_promote_heat_min=1" "tier_shadow=1"
	"tier_shadow_pressure=100" "reclaim_cache_free_hwm=20" "reclaim_heartbeat=10"
)

out=$("$DMRADM" start "$CACHE_Q" "$HDD_Q" "${PARAMS[@]/#/--param=}" 2>&1); rc=$?
assert_eq "start succeeds with a full --param quota" "0" "$rc"
track_dm "$DMQ"
assert_contains "the injected zone size survives the full quota" \
	"$(dmsetup table "$DMQ")" "zone_size_mb=128"
assert_eq "the kernel runs the non-default zone size" "128" \
	"$(status_tok "$DMQ" zone-mb)"
assert_eq "the kernel took it from the super block, not the default" "sb" \
	"$(status_tok "$DMQ" src)"
# 15 user parameters plus the injected zone size: the injection must not
# consume one of the 15 slots (that is the whole point of the dedicated
# field), so the table carries 16 key=value tokens here.

# ---------------------------------------------------------------------------
# 17. Implementation-audit fixes (I-1/I-2/I-4/I-7/I-11).
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_A2=$(nullblk_create dmrtv1 512 64 0 1 0) || { fail "create cache"; exit 1; }
HDD_A2=$(nullblk_create dmrtv2 2048 64 0 1 0) || { fail "create HDD"; exit 1; }
DMA2="${DM_PREFIX}v"

# I-1: format never reads the disk, and never claims to.
assert_true "format with a 32 MiB zone size" \
	"$DMRADM" format "$CACHE_A2" "$HDD_A2" --force --label="$DMA2" --seq=1 \
	--zone-size=32
assert_eq "the 32 MiB layout is recorded" "8192" \
	"$(sb_field "$CACHE_A2" 0 124 4)"
out=$("$DMRADM" format "$CACHE_A2" "$HDD_A2" --force --label="$DMA2" --seq=1 2>&1)
assert_contains "re-format states the default it uses" "$out" \
	"using the default zone size"
assert_not_contains "re-format does not claim the disk is unformatted" \
	"$out" "no zone size recorded"
assert_eq "re-format applies the default geometry" "16384" \
	"$(sb_field "$CACHE_A2" 0 124 4)"

# I-2: the capacity device's zone 0 is the tertiary/checkpoint zone by
# position, on a non-zoned layout too.
z0_role=$("$DMRADM" dump "$CACHE_A2" "$HDD_A2" --dump-zones 2>/dev/null | \
	awk '$1=="0" {print $14}')
assert_eq "zone 0 of the HDD is the tertiary/checkpoint zone" "tertiary+ckpt" \
	"$z0_role"
assert_true "check skips the tertiary zone's absent bitmap" \
	"$DMRADM" check "$CACHE_A2" "$HDD_A2"

# I-4: the zone size cannot be smuggled through --param.
out=$("$DMRADM" start "$CACHE_A2" "$HDD_A2" --param=zone_size_mb=64 2>&1); rc=$?
assert_ne "--param zone_size_mb is rejected" "0" "$rc"
assert_contains "the rejection explains why" "$out" \
	"zone size comes from the metadata"

# I-7/I-11: a recorded zone size that is not a power of two is refused on
# both sides (the tool treats it as unusable; the kernel refuses the copy).
python3 - "$HDD_A2" <<'PY'
import os, struct, sys, zlib
BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

fd = os.open(sys.argv[1], os.O_RDWR)
try:
    sb = bytearray(os.pread(fd, BLK, 0))
    struct.pack_into('<I', sb, 124, 1000)     # not a power of two
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    assert os.pwrite(fd, bytes(sb), 0) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
assert_false "the tool refuses a non-power-of-two recorded value" \
	"$DMRADM" check "$CACHE_A2" "$HDD_A2"
dmesg_mark
assert_false "the kernel refuses a non-power-of-two tertiary copy" \
	dmsetup create dmrtnp2 <<< "0 3932160 rtier $CACHE_A2 $HDD_A2"
assert_no_kernel_oops "no oops on the non-power-of-two refusal"
assert_true "the refcount returns to its baseline" \
	wait_module_refcnt dm_rtier "$RC_BASE"

# ---------------------------------------------------------------------------
# 18. Repair coverage, and the set-1-only geometry self-heal (N-6/N-7).
# ---------------------------------------------------------------------------

cleanup_tracked
CACHE_R2=$(nullblk_create dmrtu1 512 64 0 1 0) || { fail "create cache"; exit 1; }
HDD_R2=$(nullblk_create dmrtu2 2048 64 0 1 0) || { fail "create HDD"; exit 1; }

assert_true "format for the repair case" \
	"$DMRADM" format "$CACHE_R2" "$HDD_R2" --force --label="${DM_PREFIX}u" \
	--seq=1 --zone-size=64
assert_true "check passes before the damage" \
	"$DMRADM" check "$CACHE_R2" "$HDD_R2"

# Damage the primary super block only: the secondary copy must let repair
# rebuild it (t05 pattern).
dd if=/dev/zero of="$CACHE_R2" bs=4096 count=1 conv=notrunc status=none
assert_false "check detects the damaged primary copy" \
	"$DMRADM" check "$CACHE_R2" "$HDD_R2"
assert_true "repair rebuilds the primary copy" \
	"$DMRADM" repair "$CACHE_R2" "$HDD_R2"
assert_true "check passes after repair" \
	"$DMRADM" check "$CACHE_R2" "$HDD_R2"
assert_true "the repaired pair starts" \
	"$DMRADM" start "$CACHE_R2" "$HDD_R2"
"$DMRADM" stop "$CACHE_R2" "$HDD_R2" >/dev/null 2>&1

# N-7: only the *secondary* copy records a different (but legal) zone size.
# The kernel heals it from set 0 (rtier_recover_mblocks) and starts, while
# the tool reports the inconsistency - both are correct; this asserts the
# self-heal so a future change that starts rejecting it is noticed.
python3 - "$CACHE_R2" <<'PY'
import os, struct, sys, zlib
BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

fd = os.open(sys.argv[1], os.O_RDWR)
try:
    off = 16384 * BLK          # secondary super block (one metadata zone in)
    sb = bytearray(os.pread(fd, BLK, off))
    struct.pack_into('<I', sb, 124, 8192)   # 32 MiB, a legal power of two
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
assert_false "the tool reports the set-1 inconsistency" \
	"$DMRADM" check "$CACHE_R2" "$HDD_R2"
dmesg_mark
assert_true "the kernel heals set 1 from set 0 and starts" \
	dmsetup create dmrtu2self <<< "0 3932160 rtier $CACHE_R2 $HDD_R2"
track_dm dmrtu2self
assert_eq "the healed target runs the set-0 geometry" "64" \
	"$(status_tok dmrtu2self zone-mb)"
assert_no_kernel_oops "no oops on the set-1 self-heal"
"$DMRADM" stop "$CACHE_R2" "$HDD_R2" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 19. A crafted zone size that yields an unbounded zone count is refused
#     cleanly (P2/K-5). The zone size of a non-zoned capacity device comes
#     from the metadata, so a CRC-valid super block claiming 4 KiB zones
#     would otherwise make rtier_init_zones() allocate hundreds of millions
#     of descriptors (a long ctr holding the module reference, or an OOM
#     kill). The tool applies the same bound to --zone-size.
# ---------------------------------------------------------------------------
cleanup_tracked
CACHE_Z=$(nullblk_create dmrtz1 512 64 0 1 0) || { fail "create zone-count cache"; exit 1; }
HDD_Z=$(nullblk_create dmrtz2 8192 64 0 1 0) || { fail "create zone-count HDD"; exit 1; }
assert_true "format the zone-count pair" \
	"$DMRADM" format "$CACHE_Z" "$HDD_Z" --force --label="${DM_PREFIX}z" \
	--seq=1 --zone-size=64
patch_sb_field "$HDD_Z" 124 1
rc_before=$(module_refcnt dm_rtier)
dmesg_mark
assert_false "a crafted 4 KiB zone size is refused" \
	dmsetup create dmrtzraw <<< "0 $(blockdev --getsz "$HDD_Z") rtier $CACHE_Z $HDD_Z"
assert_no_kernel_oops "the zone-count refusal does not fault the kernel"
assert_contains "the refusal names the zone count" "$(dmesg)" "too many zones"
assert_true "the refcount returns to its previous value" \
	wait_module_refcnt dm_rtier "$rc_before"

# Tool side: --zone-size=1 on a 2 TiB capacity device is refused before any
# metadata is written.
HDD_Z2=$(nullblk_create dmrtz3 2097152 64 0 1 0) || { fail "create 2TiB HDD"; exit 1; }
out=$("$DMRADM" format "$CACHE_Z" "$HDD_Z2" --force --label="${DM_PREFIX}z2" \
	--seq=1 --zone-size=1 2>&1); rc=$?
assert_ne "the tool refuses a zone size yielding too many zones" "0" "$rc"
assert_contains "the tool refusal names the supported maximum" "$out" \
	"exceeds the supported maximum"
cleanup_tracked

# ---------------------------------------------------------------------------
# 20. Repair must not copy past the destination set (P2/T-4). dmr_check_sb()
#     and the kernel normalize nr_meta_blocks to 1+map+shadow+bitmap and
#     deliberately tolerate a larger raw field, so sync_meta() must use the
#     normalized value for the destination super block offset and for the
#     block copy. With the raw value a CRC-valid inflated field writes the
#     destination super block one zone further (into the data area) and
#     copies the extra tail blocks over it.
# ---------------------------------------------------------------------------
cleanup_tracked
CACHE_N=$(nullblk_create dmrtn1 512 64 0 1 0) || { fail "create normalize cache"; exit 1; }
HDD_N=$(nullblk_create dmrtn2 2048 64 0 1 0) || { fail "create normalize HDD"; exit 1; }
assert_true "format the repair-normalization pair" \
	"$DMRADM" format "$CACHE_N" "$HDD_N" --force --label="${DM_PREFIX}n" \
	--seq=1 --zone-size=64

# Sentinel at the start of the cache device's zone 2 (the first data zone
# after the two metadata zones).
SENT="REPAIR-SENTINEL-BLOCK"
printf '%-4096s' "$SENT" | dd of="$CACHE_N" bs=4096 count=1 seek=32768 \
	conv=notrunc status=none
assert_contains "the sentinel is in place" \
	"$(dd if="$CACHE_N" bs=4096 count=1 skip=32768 status=none | tr -d '\0')" \
	"$SENT"

# Inflate set 0's nr_meta_blocks by one metadata zone (CRC fixed) and break
# set 1's super block CRC so repair syncs set 0 -> set 1. nr_chunks is
# lowered first: the checker derives nr_meta_zones from the raw field, so
# without headroom the inflated value is rejected instead of reaching
# sync_meta (a recovery onto a larger device leaves exactly this headroom
# in the field).
NORM=$(( 1 + $(sb_nr_map_blocks "$CACHE_N" 0) + \
	  $(sb_nr_shadow_blocks "$CACHE_N" 0) + \
	  $(sb_nr_bitmap_blocks "$CACHE_N" 0) ))
patch_sb_field "$CACHE_N" 32 "$(( $(sb_field "$CACHE_N" 0 32 4) - 2 ))"
patch_sb_field "$CACHE_N" 24 "$(( NORM + 16384 ))"
break_sb_crc "$CACHE_N" "$(( 16384 * 4096 ))"
out=$("$DMRADM" --repair "$CACHE_N" "$HDD_N" 2>&1); rc=$?
assert_eq "repair of the inflated pair succeeds" "0" "$rc"
assert_contains "the data-area sentinel survives the repair" \
	"$(dd if="$CACHE_N" bs=4096 count=1 skip=32768 status=none | tr -d '\0')" \
	"$SENT"
assert_eq "the destination super block sits at the canonical block" "RITR" \
	"$(dd if="$CACHE_N" bs=4096 count=1 skip=16384 status=none | \
	   od -A n -c -N 4 | tr -d ' \n')"
# (The source set keeps its inflated raw field by construction, so a
# follow-up --check still reports the two sets differing; that is not this
# section's subject.)
# ---------------------------------------------------------------------------
# 21. Kernel loader guards (audit T-9). rtier_check_sb() refuses a crafted
#     but CRC-valid super block field by field. The tool refuses the same
#     metadata first, so these branches are only reachable with a raw
#     dmsetup table - the case they exist for (the tool is not in the path).
#     Every case patches BOTH copies: with only one patched the loader
#     recovers the other set and the guard is never exercised (measured).
# ---------------------------------------------------------------------------
cleanup_tracked
CACHE_L=$(nullblk_create dmrtl1 512 64 0 1 0) || { fail "create loader cache"; exit 1; }
HDD_L=$(nullblk_create dmrtl2 2048 64 0 1 0) || { fail "create loader HDD"; exit 1; }

# patch_sb <dev> <both|primary> <op>...
#   op: u32:<byte-off>:<value> | u64:<byte-off>:<value>
#     | zero:<byte-off>:<len>  | fill:<byte-off>:<hex>
#     | nofix:<byte-off>:<hex-mask>  (XOR one byte, do NOT fix the CRC)
#   Offsets are bytes inside the 4K super block (tools/src/dmr.h layout).
#   The CRC of every patched copy is recomputed, so the field itself is
#   what the loader rejects (not the checksum).
patch_sb() {
	python3 - "$@" "$(( 16384 * 4096 ))" <<'PY'
import os, struct, sys, zlib

BLK = 4096


def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff


args = sys.argv[1:]
secondary = int(args[-1])
args = args[:-1]
dev, which, ops = args[0], args[1], args[2:]
offs = {"primary": [0], "both": [0, secondary]}[which]
fd = os.open(dev, os.O_RDWR)
try:
    for off in offs:
        sb = bytearray(os.pread(fd, BLK, off))
        assert len(sb) == BLK
        skip_crc = False
        for op in ops:
            p = op.split(':')
            if p[0] == 'u32':
                struct.pack_into('<I', sb, int(p[1]), int(p[2]))
            elif p[0] == 'u64':
                struct.pack_into('<Q', sb, int(p[1]), int(p[2]))
            elif p[0] == 'zero':
                sb[int(p[1]):int(p[1]) + int(p[2])] = b'\0' * int(p[2])
            elif p[0] == 'fill':
                data = bytes.fromhex(p[2])
                sb[int(p[1]):int(p[1]) + len(data)] = data
            elif p[0] == 'nofix':
                sb[int(p[1])] ^= int(p[2], 16)
                skip_crc = True
            else:
                raise SystemExit('unknown patch op ' + op)
        if not skip_crc:
            struct.pack_into('<I', sb, 44, 0)
            gen = struct.unpack_from('<Q', sb, 8)[0]
            struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

# loader_case <name> <expected message> <refuse|recover> <both|primary> [ops...]
#   Three-piece discipline: the named reason is logged, the load either
#   refuses or recovers, no oops, module refcount unchanged.
loader_case() {
	local name="$1" msg="$2" mode="$3" which="$4"; shift 4
	local rc rc_before

	assert_true "$name: format" "$DMRADM" format "$CACHE_L" "$HDD_L" \
		--force --label="${DM_PREFIX}l" --seq=1 --zone-size=64
	if [ $# -gt 0 ]; then
		patch_sb "$CACHE_L" "$which" "$@" || fail "$name: patch the super block"
	fi
	rc_before=$(module_refcnt dm_rtier)
	dmesg_mark
	dmsetup create dmrtlraw \
		<<< "0 $(blockdev --getsz "$HDD_L") rtier $CACHE_L $HDD_L" \
		>/dev/null 2>&1; rc=$?
	assert_contains "$name: the kernel names the reason" "$(dmesg)" "$msg"
	if [ "$mode" = refuse ]; then
		assert_ne "$name: the load is refused" "0" "$rc"
	else
		assert_eq "$name: the load recovers from the healthy set" "0" "$rc"
	fi
	dmsetup remove dmrtlraw >/dev/null 2>&1 || true
	assert_no_kernel_oops "$name: no kernel oops"
	assert_true "$name: the module refcount is unchanged" \
		wait_module_refcnt dm_rtier "$rc_before"
}

assert_true "the loader pair formats" "$DMRADM" format "$CACHE_L" "$HDD_L" \
	--force --label="${DM_PREFIX}l" --seq=1 --zone-size=64
dmsetup create dmrtlraw \
	<<< "0 $(blockdev --getsz "$HDD_L") rtier $CACHE_L $HDD_L" >/dev/null 2>&1
assert_eq "the baseline pair loads with a raw table" "0" "$?"
dmsetup remove dmrtlraw >/dev/null 2>&1

# 64 MiB zones: 131072 512-byte sectors per zone.
USEABLE=$(( ($(blockdev --getsz "$CACHE_L") + $(blockdev --getsz "$HDD_L")) / 131072 ))

# nofix: the CRC byte is flipped and NOT recomputed, so the checksum itself
# is what the loader rejects (both copies, otherwise it recovers the other).
loader_case "a broken checksum" "Invalid checksum" \
	refuse both nofix:44:ff
loader_case "an unknown metadata version" "Invalid meta version" \
	refuse both u32:4:2
loader_case "a wrong super block position" "Invalid superblock position" \
	refuse both u64:16:0
loader_case "a NULL target uuid" "NULL DM-Rtier uuid" \
	refuse both zero:80:16
loader_case "a NULL device uuid" "NULL device uuid" \
	refuse both zero:96:16
loader_case "a zero reserved-seq count" \
	"Invalid number of reserved sequential zones" refuse both u32:28:0
loader_case "an oversized reserved-seq count" \
	"Invalid number of reserved sequential zones" refuse both \
	u32:28:4294967295
loader_case "a zero metadata block count" "Invalid number of metadata blocks" \
	refuse both u32:24:0
loader_case "a zero map block count" "Invalid number of map blocks" \
	refuse both u32:36:0
loader_case "a zero shadow block count" "Invalid number of shadow blocks" \
	refuse both u32:120:0
loader_case "a zero bitmap block count" "Invalid number of bitmap blocks" \
	refuse both u32:40:0
# nr_meta_blocks=20000 -> nr_meta_zones=2 (64 MiB zones); reserved=useable-3
# then satisfies "reserved < useable - nr_meta_zones" but not
# "2*nr_meta_zones + reserved <= useable" - the wrap-around guard.
loader_case "metadata + reserved zones exceeding the device" \
	"Invalid number of metadata and reserved zones" refuse both \
	u32:24:20000 "u32:28:$(( USEABLE - 3 ))"
# A uuid that differs between the copies: the foreign set is refused (and
# recovered), then the tertiary copy mismatches the patched uuid too, so the
# whole load is refused. The tool would never produce this.
loader_case "a uuid mismatch between the copies" "mismatching DM-Rtier uuid" \
	refuse primary fill:80:00112233445566778899aabbccddeeff
# The recorded zone size disagrees with the running one (the raw table can
# inject a contradicting zone_size_mb, but the ctr rejects that before the
# loader runs - the loader branch needs the on-disk field patched instead).
loader_case "a zone size mismatch" "Zone size mismatch" \
	refuse both u32:124:32

cleanup_tracked

print_summary "HDD capacity tier"

