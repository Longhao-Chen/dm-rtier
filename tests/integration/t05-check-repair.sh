#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# dmradm --check / --repair tests, including the regression test for the heap
# buffer overflow that crashed on devices containing full sequential zones.
#
# See docs/upstream-issue-check-segfault.md.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "check and repair"

if ! is_root; then
	skip "check tests" "requires root"; print_summary "check and repair"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "check tests" "dmradm not built"; print_summary "check and repair"; exit 0
fi
if ! have_zloop; then
	skip "check tests" "zloop unavailable"; print_summary "check and repair"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t5-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-check"

# The secondary superblock lives one metadata zone further in than the primary.
# With a small cache device the metadata set fits in a single 64 MiB zone, so
# the secondary superblock is at block 16384.
SECONDARY_OFF=$((16384 * 4096))

# ---------------------------------------------------------------------------
# Check on a freshly formatted device
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}chk" >/dev/null 2>&1

out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check passes on a fresh device" "0" "$rc"
assert_contains "check locates the primary metadata set" "$out" "Primary metadata set"
assert_contains "check locates the secondary metadata set" "$out" "Secondary metadata set"
assert_contains "check validates the chunk mapping" "$out" "Checking data chunk mapping"
assert_contains "check validates the zone bitmaps" "$out" "Checking zone bitmaps"
assert_contains "check cross-validates both metadata sets" "$out" \
	"Validating secondary metadata set against primary metadata set"
assert_contains "check reports no errors" "$out" "No error detected"

# Repair on a healthy device must be a no-op that still succeeds.
out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "repair succeeds on a healthy device" "0" "$rc"
assert_contains "repair finds no bitmap errors" "$out" "No error"

# ---------------------------------------------------------------------------
# Regression: full sequential zones
#
# The kernel reports wp == ULLONG_MAX for a full zone. Computing the written
# block count as "wp - start" overflowed and produced a loop bound of
# ~4.29e9 over a 4096 byte bitmap, so --check died with SIGSEGV (exit 139).
# ---------------------------------------------------------------------------

if ! modprobe dm-rtier 2>/dev/null || ! rtier_target_registered; then
	skip "full zone regression" "rtier target not available"
elif ! have_cmd blkzone; then
	# The regression is only meaningful when the precondition (full zones)
	# can be verified; without blkzone it cannot, and the repository policy
	# is that a missing dependency is a SKIP, not a failure.
	skip "full zone regression" "blkzone unavailable to verify the precondition"
else
	# Pin the gate off BEFORE --start: the ctr copies the module defaults,
	# so a pin after the target exists does not reach it. The regression
	# needs the data to migrate into the sequential zones, which only
	# happens while the gate is open (0 = 恒回收). Without this pin the
	# 250 MiB stay in the 512 MiB cache, no zone ever becomes full and the
	# regression below silently tests nothing.
	set_module_param /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 0

	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
	DM="${DM_PREFIX}chk"
	track_dm "$DM"

	if mkfs_mount "/dev/mapper/$DM" "$MNT"; then
		# Write enough to fill several sequential zones.
		dd if=/dev/urandom of="$MNT/fill.bin" bs=1M count=250 status=none
		sync
		umount "$MNT" || fail "umount before the full-zone precondition check"
	fi
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
	CREATED_DM=()

	# The regression only triggers on full zones (wp == ULLONG_MAX), so
	# assert the precondition instead of warning about it: a warning here
	# let the check/repair assertions below pass for the wrong reason.
	full=$(blkzone report "$ZDEV" 2>/dev/null | grep -c 'zcond:14(fu)' || true)
	assert_true "the device now has full sequential zones ($full)" \
		[ "$full" -gt 0 ]

	out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_eq "check survives full sequential zones" "0" "$rc"
	assert_ne "check did not die from a signal" "139" "$rc"
	assert_contains "check still reports no errors" "$out" "No error detected"
	assert_contains "check counted mapped zones" "$out" "mapped zone"

	out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_eq "repair survives full sequential zones" "0" "$rc"
	assert_ne "repair did not die from a signal" "139" "$rc"

	# -------------------------------------------------------------------
	# Write pointer guard: map a chunk onto a sequential zone, write
	# 100 blocks to that zone directly (advancing its write pointer),
	# and set one bitmap bit past the write pointer. --repair must then
	# report a "valid after zone wp block" error whose write pointer is
	# a sane in-zone value rather than the huge number the ULLONG_MAX
	# sentinel used to produce (the heap overflow this suite guards
	# against).
	# -------------------------------------------------------------------

	if have_cmd python3; then
		"$DMRADM" --format "$CACHE" "$ZDEV" --force \
			--label="${DM_PREFIX}chk" >/dev/null 2>&1
		# Zone 5 is a sequential data zone on both zloop geometries
		# used here (it is unmapped on a freshly formatted device).
		wpinfo=$(python3 - "$CACHE" "$ZDEV" <<'PY'
import os, struct, sys

BLK = 4096
ZONE = 5
WP_BLOCKS = 100

dev, zdev = sys.argv[1], sys.argv[2]
fd = os.open(dev, os.O_RDWR)
try:
    # Map chunk 0 onto the sequential data zone (bzone unmapped).
    # The mapping table carries no checksum of its own, only the
    # super block does, so this needs no CRC fixup.
    map_blk = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<II', map_blk, 0, ZONE, 0xffffffff)
    assert os.pwrite(fd, bytes(map_blk), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
) && dd if=/dev/urandom of="$ZDEV" bs=4096 \
	seek=$((5 * 16384)) count=100 conv=notrunc status=none

		if [ $? -eq 0 ]; then
			ok "wrote past the guard zone write pointer"
			# One valid bit past the write pointer (block 102
			# vs wp 100), in the zone bitmap of the primary
			# metadata set.
			python3 - "$CACHE" <<'PY'
import os, struct, sys

BLK = 4096
ZONE = 5
BIT = 102

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    sb = os.pread(fd, BLK, 0)
    nr_map_blocks = struct.unpack_from('<I', sb, 36)[0]
    # nr_shadow_blocks sits at offset 120 of the super block.
    nr_shadow_blocks = struct.unpack_from('<I', sb, 120)[0]
    bm_blk = 1 + nr_map_blocks + nr_shadow_blocks + ZONE
    bmp = bytearray(os.pread(fd, BLK, bm_blk * BLK))
    bmp[BIT >> 3] |= 1 << (BIT & 7)
    assert os.pwrite(fd, bytes(bmp), bm_blk * BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
			out=$("$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=0 2>&1); rc=$?
			assert_eq "repair detects the bit past the write pointer" \
				"0" "$rc"
			assert_contains "repair reports the write pointer" "$out" \
				"wp block"
			bad=$(printf '%s' "$out" | grep -o 'wp block [0-9]*' \
				| awk '{ if ($3 > 16384) print }' | head -1)
			assert_eq "reported write pointers are within the zone" \
				"" "$bad"
			assert_true "check is clean after the repair" \
				"$DMRADM" --check "$CACHE" "$ZDEV"
		else
			skip "write pointer guard" \
				"map patch or sequential write failed"
		fi
	else
		skip "write pointer guard" "python3 unavailable"
	fi
fi

# ---------------------------------------------------------------------------
# Regression: --check on an out-of-range data zone id
#
# The mapping table has no checksum of its own. A corrupt entry with
# dzone_id >= nr_zones and an unmapped buffer used to make --check read
# &dev->zones[dzone_id] out of bounds and die with SIGSEGV (exit 139)
# before printing any diagnosis - a corrupt device could never be
# diagnosed. Check mode must report the invalid zone and keep scanning.
# ---------------------------------------------------------------------------

if have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys

BLK = 4096

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Chunk 0: data zone id far beyond nr_zones, buffer unmapped.
    # First map block sits right after the super block (no CRC).
    map_blk = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<II', map_blk, 0, 0x80000000, 0xffffffff)
    assert os.pwrite(fd, bytes(map_blk), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check did not crash on the invalid data zone" "139" "$rc"
		assert_ne "check detects the invalid data zone" "0" "$rc"
		assert_contains "check reports the invalid data zone" "$out" \
			"invalid data zone 2147483648"
		assert_contains "check keeps scanning past the bad chunk" "$out" \
			"Checking zone bitmaps"
		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=0 2>&1); rc=$?
		assert_eq "repair fixes the invalid data zone mapping" "0" "$rc"
		assert_true "check is clean after the repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
	else
		skip "invalid data zone regression" "map patch failed"
	fi
else
	skip "invalid data zone regression" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Regression: a torn equal-generation pair must not be repaired by silently
# picking a set. Inject into the PRIMARY set only (equal generation, the two
# sets differ), then require --repair WITHOUT --force-set to refuse and leave
# the secondary (intact) copy untouched; --force-set=1 keeps the chosen set.
# ---------------------------------------------------------------------------
if have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys

BLK = 4096
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Chunk 0: data zone id far beyond nr_zones (structural error), in the
    # PRIMARY set's map only.
    mb = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<II', mb, 0, 0x80000000, 0xffffffff)
    assert os.pwrite(fd, bytes(mb), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		sec_map_blk=$((SECONDARY_OFF / 4096 + 1))
		sec_before=$(dd if="$CACHE" bs=4096 skip="$sec_map_blk" \
			count=1 status=none | sha256sum | awk '{print $1}')

		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "repair of a torn equal-generation pair is refused" "0" "$rc"
		assert_contains "the refusal names the torn-pair reason" "$out" \
			"Equal-generation metadata sets differ"

		sec_after=$(dd if="$CACHE" bs=4096 skip="$sec_map_blk" \
			count=1 status=none | sha256sum | awk '{print $1}')
		assert_eq "the intact copy was not overwritten by the refused repair" \
			"$sec_before" "$sec_after"

		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=1 2>&1); rc=$?
		assert_eq "repair --force-set=1 succeeds" "0" "$rc"
		assert_true "check is clean after the explicit-set repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
	else
		skip "torn-pair repair refusal" "map patch failed"
	fi
else
	skip "torn-pair repair refusal" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# An invalid SB's unset generation must not tie with a valid generation 0.
# First use a clean repair to get gen 1 / gen 0, then damage only gen 1's CRC
# so its on-disk geometry remains plausible. Both operations must refuse the
# forced selection before touching chunk maps or the capacity disk.
# ---------------------------------------------------------------------------
if have_cmd python3; then
	assert_true "format for force-set validity guards" \
		"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}chk"
	assert_true "clean repair makes generations differ" \
		"$DMRADM" --repair "$CACHE" "$ZDEV"
	out=$("$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=1 2>&1); rc=$?
	assert_ne "repair rejects forcing a valid but different generation" "0" "$rc"
	assert_contains "repair explains the force-set generation requirement" "$out" \
		"--force-set requires two valid superblocks with equal generations"

	python3 - "$CACHE" "$SECONDARY_OFF" <<'PY'
import os, struct, sys

BLK = 4096
with open(sys.argv[1], 'r+b', buffering=0) as dev:
    primary = bytearray(os.pread(dev.fileno(), BLK, 0))
    secondary = os.pread(dev.fileno(), BLK, int(sys.argv[2]))
    assert len(primary) == len(secondary) == BLK
    assert (struct.unpack_from('<Q', primary, 8)[0],
            struct.unpack_from('<Q', secondary, 8)[0]) == (1, 0)
    primary[44] ^= 1  # Corrupt only the CRC; preserve all layout fields.
    assert os.pwrite(dev.fileno(), primary, 0) == BLK
    os.fsync(dev.fileno())
PY
	rc=$?
	assert_eq "constructed a CRC-invalid gen 1 and intact gen 0" "0" "$rc"
	if [ "$rc" -eq 0 ]; then
		# Independently verify the old zero map offset could not be written.
		tertiary_before=$(dd if="$ZDEV" bs=4096 count=8 status=none | sha256sum)
		for op in --check --repair; do
			out=$("$DMRADM" "$op" "$CACHE" "$ZDEV" --force-set=0 2>&1); rc=$?
			assert_ne "$op rejects an invalid SB against a valid gen 0" "0" "$rc"
			assert_contains "$op names the force-set precondition" "$out" \
				"--force-set requires two valid superblocks with equal generations"
			assert_not_contains "$op did not enter map validation" "$out" \
				"Checking data chunk mapping"
		done
		tertiary_after=$(dd if="$ZDEV" bs=4096 count=8 status=none | sha256sum)
		assert_eq "refused repair preserves the capacity metadata" \
			"$tertiary_before" "$tertiary_after"
		assert_true "ordinary repair still accepts the sole valid set" \
			"$DMRADM" --repair "$CACHE" "$ZDEV"
	fi
else
	skip "force-set validity guards" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Start with only checkpoint slot 0 valid. Ordering is independently observable:
# replacing invalid slot 1 before touching slot 0 must give slot 1 the first
# generation (1) and slot 0 the second (2), not the reverse.
# ---------------------------------------------------------------------------
if have_cmd python3; then
	assert_true "format for checkpoint repair ordering" \
		"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}chk"
	slot1=$(python3 - "$CACHE" "$ZDEV" <<'PY'
import os, struct, sys

BLK = 4096
with open(sys.argv[1], 'rb', buffering=0) as cache:
    sb = cache.read(BLK)
maps = struct.unpack_from('<I', sb, 36)[0]
shadows = struct.unpack_from('<I', sb, 120)[0]
crc_blocks = ((maps + shadows) * 4 + BLK - 1) // BLK
slot1 = 2 + maps + shadows + crc_blocks
with open(sys.argv[2], 'r+b', buffering=0) as capacity:
    fd = capacity.fileno()
    a = os.pread(fd, BLK, BLK)
    b = bytearray(os.pread(fd, BLK, slot1 * BLK))
    assert len(a) == len(b) == BLK and any(a[:4]) and a[:4] == b[:4]
    assert struct.unpack_from('<Q', a, 8)[0] == struct.unpack_from('<Q', b, 8)[0] == 0
    b[16] ^= 1  # Invalidate slot 1's SB CRC, leave slot 0 unchanged.
    assert os.pwrite(fd, b, slot1 * BLK) == BLK
    os.fsync(fd)
print(slot1)
PY
)
	rc=$?
	assert_eq "invalidated only checkpoint slot 1" "0" "$rc"
	if [ "$rc" -eq 0 ]; then
		assert_true "repair restores both checkpoint slots" \
			"$DMRADM" --repair "$CACHE" "$ZDEV"
		gens=$(python3 - "$ZDEV" "$slot1" <<'PY'
import os, struct, sys

with open(sys.argv[1], 'rb', buffering=0) as capacity:
    fd = capacity.fileno()
    print(*(struct.unpack('<Q', os.pread(fd, 8, n * 4096 + 8))[0]
            for n in (1, int(sys.argv[2]))))
PY
)
		assert_eq "invalid checkpoint slot was committed first" "2 1" "$gens"
		assert_true "refreshed checkpoint passes full CRC validation" \
			"$DMRADM" --dump-ckpt "$ZDEV"
	fi
else
	skip "checkpoint repair ordering" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Regression: shrunk nr_bitmap_blocks in every super block
#
# The tool checks nr_bitmap_blocks against the geometry-derived count
# (nr_zones x per-zone bitmap blocks) but the kernel loader used to accept
# a shrunk value (only map/shadow counts had exact checks) and echoed it
# back on every flush/checkpoint write. Patch all three super block copies
# (primary and secondary on the cache device, tertiary on the zoned device)
# with a valid CRC and require both --check and --start to refuse them.
# ---------------------------------------------------------------------------

if have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" "$ZDEV" <<'PY'
import os, sys

CRCPOLY = 0xedb88320

def crc32(seed, data):
    c = seed
    for b in data:
        c ^= b
        for _ in range(8):
            c = (c >> 1) ^ (CRCPOLY if c & 1 else 0)
    return c & 0xffffffff

def patch_sb(dev, blk):
    fd = os.open(dev, os.O_RDWR)
    try:
        off = blk * 4096
        sb = bytearray(os.pread(fd, 4096, off))
        cur = int.from_bytes(sb[40:44], 'little')
        assert cur > 1, cur
        sb[40:44] = (cur - 1).to_bytes(4, 'little')
        seed = int.from_bytes(sb[8:12], 'little')    # gen low 32 bits
        sb[44:48] = b'\x00\x00\x00\x00'
        sb[44:48] = crc32(seed, bytes(sb)).to_bytes(4, 'little')
        assert os.pwrite(fd, bytes(sb), off) == 4096
        os.fsync(fd)
    finally:
        os.close(fd)

cache, zdev = sys.argv[1], sys.argv[2]
patch_sb(cache, 0)       # primary super block (cache local block 0)
patch_sb(cache, 16384)   # secondary super block (one metadata zone in)
patch_sb(zdev, 0)        # tertiary super block (zoned local block 0)
print("patched 3 super blocks")
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check did not crash on the shrunk bitmap count" "139" "$rc"
		assert_ne "check detects the shrunk bitmap count" "0" "$rc"
		assert_contains "check reports the shrunk bitmap count" "$out" \
			"invalid number of zone bitmap blocks"
		out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "start refuses the shrunk bitmap count" "0" "$rc"
	else
		skip "bitmap count regression" "super block patch failed"
	fi
else
	skip "bitmap count regression" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Regression: chunk mapped onto the tertiary metadata zone / empty seq zone
# (kernel loader + tool check structural map rules)
#
# The kernel loader used to accept any zone id the map named (no role or
# reuse checks); the tool did not reject the tertiary metadata zone and
# counted a mapped-empty-seq mapping as healthy while printing an error.
# A chunk mapped to zoned zone 0 (tertiary SB + checkpoint area) must be
# refused by --check and by --start; a mapped empty seq-required zone must
# be an error in check mode.
# ---------------------------------------------------------------------------

if have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	# Chunk 0 -> zoned zone 0 (tertiary metadata zone).
	python3 - "$CACHE" <<'PY'
import os, struct, sys
BLK = 4096
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    mb = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<II', mb, 0, 0, 0xffffffff)
    assert os.pwrite(fd, bytes(mb), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check rejects a chunk on the tertiary zone" "0" "$rc"
		assert_contains "check names the tertiary metadata zone" "$out" \
			"tertiary metadata zone"
		out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "start refuses a chunk on the tertiary zone" "0" "$rc"
	else
		skip "tertiary zone mapping regression" "map patch failed"
	fi

	# Chunk 0 -> an empty hardware sequential zone (no data ever written):
	# check mode must count the mapped-empty-seq mapping as an error.
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys
BLK = 4096
ZONE = 5
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    mb = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<II', mb, 0, ZONE, 0xffffffff)
    assert os.pwrite(fd, bytes(mb), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check flags a mapped empty seq zone" "0" "$rc"
		assert_contains "check names the empty seq zone mapping" "$out" \
			"empty seq req zone"
		# repair must converge it back to unmapped and heal the check.
		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" --force-set=0 2>&1); rc=$?
		assert_eq "repair clears the empty seq zone mapping" "0" "$rc"
		assert_true "check is clean after the repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
	else
		skip "empty seq zone mapping regression" "map patch failed"
	fi
else
	skip "map structure regression" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Regression: unmapped data zone with a buffer zone set
#
# A kernel writer never emits this pair: a buffer zone is only mapped on
# top of an existing data zone (rtier_get_chunk_buffer), so the state is
# pure map corruption (the mapping table has no checksum). The kernel
# loader's structural map validation used to miss it - the referenced
# cache zone then loaded as free, was reallocated to another chunk, and
# left two map entries pointing at one zone (a mount-time refusal only
# after silent data loss). The tool reported it; the kernel did not.
# Both must reject it, and repair must heal it. Zone 39 is a data cache
# zone on the suite geometry (32 SMR zones, then metadata + data cache
# zones on the 512M loop); the map has no CRC, so no checksum fixup is
# needed after patching the entry.
# ---------------------------------------------------------------------------

if have_cmd python3 &&
   modprobe dm-rtier 2>/dev/null && rtier_target_registered; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys
BLK = 4096
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Chunk 0: data zone unmapped, buffer zone 39 set. Patch both
    # metadata sets (primary map block 1, secondary map block 16385).
    for blk in (1, 16385):
        mb = bytearray(os.pread(fd, BLK, blk * BLK))
        struct.pack_into('<II', mb, 0, 0xffffffff, 39)
        assert os.pwrite(fd, bytes(mb), blk * BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check rejects an unmapped chunk with a buffer zone" "0" "$rc"
		assert_contains "check names the buffer zone mapping" "$out" \
			"unmapped but buffer zone"
		dmesg_mark
		out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "start refuses an unmapped chunk with a buffer zone" "0" "$rc"
		assert_contains "the kernel names the buffer zone mapping" \
			"$(dmesg_since)" "unmapped but buffer zone"
		assert_no_kernel_oops "no oops on the refused corrupt map"
		assert_true "module refcount is back to 0" wait_module_refcnt dm_rtier 0
		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_eq "repair clears the stale buffer zone mapping" "0" "$rc"
		assert_true "check is clean after the repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
		assert_true "start accepts the device after the repair" \
			"$DMRADM" --start "$CACHE" "$ZDEV"
		"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
		CREATED_DM=()
	else
		skip "unmapped-with-buffer regression" "map patch failed"
	fi
	else
		skip "unmapped-with-buffer regression" \
			"python3 unavailable or rtier target not available"
	fi

# ---------------------------------------------------------------------------
# Regression: cache data zone with a buffer zone set
#
# A cache data zone writes random/direct and never owns a buffer: the
# buffered path is only for unaligned writes to a hardware sequential
# zone. Both tools must reject this map corruption and repair must clear
# the stale buffer zone. Zones 38 and 39 are data cache zones on the
# suite geometry; the map has no CRC, so no checksum fixup is needed.
# ---------------------------------------------------------------------------

if have_cmd python3 &&
   modprobe dm-rtier 2>/dev/null && rtier_target_registered; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force \
		--label="${DM_PREFIX}chk" >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys
BLK = 4096
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Chunk 0: cache data zone 38 with cache buffer zone 39. Patch both
    # metadata sets (primary map block 1, secondary map block 16385).
    for blk in (1, 16385):
        mb = bytearray(os.pread(fd, BLK, blk * BLK))
        struct.pack_into('<II', mb, 0, 38, 39)
        assert os.pwrite(fd, bytes(mb), blk * BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	rc=$?
	if [ $rc -eq 0 ]; then
		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check rejects a cache data zone with a buffer" "0" "$rc"
		assert_contains "check names the cache data/buffer pair" "$out" \
			"mapped to cache zone"
		dmesg_mark
		out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "start refuses a cache data zone with a buffer" "0" "$rc"
		assert_contains "the kernel names the cache data/buffer pair" \
			"$(dmesg_since)" "cache data zone"
		assert_no_kernel_oops "no oops on the refused cache+buffer map"
		assert_true "module refcount is back to 0" wait_module_refcnt dm_rtier 0
		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_eq "repair clears the stale buffer on the cache data zone" "0" "$rc"
		assert_true "check is clean after the cache+buffer repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
		assert_true "start accepts the device after the cache+buffer repair" \
			"$DMRADM" --start "$CACHE" "$ZDEV"
		"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
		CREATED_DM=()
	else
		skip "cache-with-buffer regression" "map patch failed"
	fi
	else
		skip "cache-with-buffer regression" \
			"python3 unavailable or rtier target not available"
fi

# Trailing positional arguments after an option must be refused (they used
# to be dropped silently).
out=$("$DMRADM" --check "$CACHE" "$ZDEV" --verbose strayarg 2>&1); rc=$?
assert_ne "a stray positional argument is refused" "0" "$rc"
assert_contains "the stray argument error names it" "$out" "strayarg"

# ---------------------------------------------------------------------------
# Corrupted metadata
# ---------------------------------------------------------------------------

# Damage the primary superblock only. The secondary copy must let check and
# repair recover, which is the entire reason two sets exist.
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}chk" >/dev/null 2>&1
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 conv=notrunc,fsync status=none

out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
if [ $rc -ne 0 ]; then
	ok "check reports damaged primary metadata"
else
	# Recovering silently is also acceptable as long as it is reported.
	assert_contains "check notices the damaged superblock" "$out" "uper block"
fi
assert_ne "check did not crash on damaged metadata" "139" "$rc"

out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "repair did not crash on damaged metadata" "139" "$rc"
if [ $rc -eq 0 ]; then
	ok "repair recovers from a damaged primary superblock"
	assert_true "check passes after repair" "$DMRADM" --check "$CACHE" "$ZDEV"
else
	# A repair failure here is the suite's most important signal
	# (one valid set must always recover the other): it must FAIL,
	# never degrade into a skip.
	fail "repair recovers from a damaged primary superblock" \
		"repair returned $rc on this corruption pattern"
fi

# ---------------------------------------------------------------------------
# Fully destroyed metadata
# ---------------------------------------------------------------------------

# Both metadata sets must be destroyed for this to be a real "no metadata"
# case: the primary superblock is at the start of the cache device and the
# secondary superblock is one metadata zone further in (block 16384 for a
# 64 MiB zone). The cache device is a regular block device, so these random
# writes are allowed.
dd if=/dev/zero of="$CACHE" bs=4096 count=64 conv=notrunc,fsync status=none
dd if=/dev/zero of="$CACHE" bs=4096 count=1 seek=16384 conv=notrunc,fsync status=none

out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "check fails on a wiped device" "0" "$rc"
assert_ne "check did not crash on a wiped device" "139" "$rc"
assert_contains "check reports that no superblock was found" \
	"$out" "uper block not found"
assert_contains "check reports the magic mismatch" "$out" "invalid magic"

# Repair cannot invent metadata, but it must fail gracefully.
out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "repair fails on a wiped device" "0" "$rc"
assert_ne "repair did not crash on a wiped device" "139" "$rc"

# The device must still be recoverable by a fresh format.
assert_true "format restores a wiped device" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force
assert_true "check passes after reformatting" "$DMRADM" --check "$CACHE" "$ZDEV"

print_summary "check and repair"
