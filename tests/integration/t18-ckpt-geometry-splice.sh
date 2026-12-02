#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Checkpoint slot geometry consistency.
#
# The recovery tool must select one complete checkpoint slot and never mix two
# slots whose geometry differs. With the zoned device placed first in the
# global zone-id space, SMR data zone ids are stable (0..nr_zoned_zones-1) and
# no longer shift when the SSD is resized, so the dzone-id boundary is
# nr_zoned_zones. Two guards are verified:
#
#   * whole-slot fallback : a higher-generation slot with a damaged map block
#                           must be dropped as a whole and the intact slot used
#                           instead - never a per-block splice of the two.
#   * geometry rejection  : a slot whose nr_zoned_zones does not match the live
#                           SMR must be rejected cleanly (SMR zone count
#                           mismatch), not silently misaddressed.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "ckpt geometry splice"

if ! is_root; then
	skip "ckpt geometry splice" "requires root"; print_summary "ckpt geometry splice"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "ckpt geometry splice" "dmradm not built"; print_summary "ckpt geometry splice"; exit 0
fi
if ! have_zloop; then
	skip "ckpt geometry splice" "zloop unavailable"; print_summary "ckpt geometry splice"; exit 0
fi
if ! have_cmd python3; then
	skip "ckpt geometry splice" "python3 unavailable"; print_summary "ckpt geometry splice"; exit 0
fi

DM="${DM_PREFIX}splice"
DATA_MB=64
DATA_IMG="$SCRATCH_DIR/splice-data.bin"
READ_IMG="$SCRATCH_DIR/splice-read.bin"

dmesg_mark

# The tiering gate (reclaim_cache_free_hwm, default 20) would block the
# idle reclaim the checkpoint flows below rely on: pin the legacy
# behaviour (0 = gate disabled). This must happen at the top level of
# the suite: the flows run through assert_true (a command substitution),
# where a set_module_param restore record would die with the subshell
# while the sysfs write survives - a guaranteed leak into later suites.
modprobe dm-rtier 2>/dev/null || true
set_module_param /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 0

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

# Generation number of the checkpoint slot that --dump-ckpt currently selects.
dump_gen() { "$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | grep -oP 'generation \K\d+'; }

# Generation number stored in a checkpoint slot super block (offset 8).
slot_gen() {
	local block="$1"
	dd if="$ZDEV" bs=4096 skip="$block" count=1 iflag=direct 2>/dev/null | \
		od -A n -j 8 -N 8 -t u8 | tr -d ' '
}

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }

dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM=$(sha256sum "$DATA_IMG" | awk '{print $1}')

# ---------------------------------------------------------------------------
# Mutate slot A of the checkpoint.
#
# Slot A's generation is bumped above slot B's, and, depending on the mode,
# either its first map block is scribbled over (leaving the per-map-block CRC
# stale, so the slot no longer validates) or its nr_zoned_zones is patched to
# a value that no longer matches the live SMR.
# ---------------------------------------------------------------------------

inject_slot_state() {
	local mode="$1"
	python3 - "$ZDEV" "$mode" <<'PY'
import os, struct, sys, zlib, mmap

BLK = 4096
CKPT_MAGIC = 0x5254434b

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, mode = sys.argv[1], sys.argv[2]
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
try:
    aligned = mmap.mmap(-1, BLK)

    def rd(blk):
        n = os.preadv(fd, [aligned], blk * BLK)
        assert n == BLK, n
        return bytearray(aligned[:BLK])

    def wr(blk, data):
        assert len(data) == BLK
        aligned[:BLK] = bytes(data)
        assert os.pwritev(fd, [aligned], blk * BLK) == BLK

    sbA = rd(1)
    assert struct.unpack_from('<I', sbA, 0)[0] == CKPT_MAGIC, "slot A magic"
    nr_map_blocks = struct.unpack_from('<I', sbA, 24)[0]
    genA = struct.unpack_from('<Q', sbA, 8)[0]

    mapsA = [rd(1 + 1 + i) for i in range(nr_map_blocks)]

    # Slot A -> highest generation.
    struct.pack_into('<Q', sbA, 8, genA + 100)

    if mode == "corrupt":
        # Scribble the first map block without updating its per-map-block CRC,
        # so slot A no longer validates as a whole.
        mapsA[0] = bytearray((i * 7 + 3) & 0xff for i in range(BLK))

    if mode == "badzones":
        # nr_zoned_zones is at offset 48 in the checkpoint super block.
        zones = struct.unpack_from('<I', sbA, 48)[0]
        struct.pack_into('<I', sbA, 48, zones + 4)

    # Recompute slot A's SB CRC (the generation changed).
    struct.pack_into('<I', sbA, 16, 0)
    struct.pack_into('<I', sbA, 16, crc32_le(genA + 100, bytes(sbA)))

    # Map blocks first, then the super block (torn-write invariant).
    for i, m in enumerate(mapsA):
        wr(1 + 1 + i, m)
    os.fsync(fd)
    wr(1, sbA)
    os.fsync(fd)

    print("slot A gen %d (mode=%s)" % (genA + 100, mode))
finally:
    os.close(fd)
PY
}

# Build a checkpoint on the SMR, then detach the SSD.
build_checkpoint() {
	local cache mapped

	cache=$(loop_create splice-cache 256M) || return 1
	"$DMRADM" --format "$cache" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$cache" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" \
		conv=fsync status=none || return 1
	reclaim_settle "$DM"
	dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
	dmr_stop "$cache" "$ZDEV"
	CREATED_DM=()
	losetup -d "$cache" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/splice-cache.img"

	# The payload must actually have been migrated to the SMR, otherwise a
	# recovery would legitimately lose it and the sha256 check would be
	# meaningless.
	mapped=$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'mapped \K\d+')
	[ "${mapped:-0}" -ge 1 ]
}

# Recover onto a 512 MiB SSD and verify the payload byte for byte.
verify_recovery() {
	local new_cache got

	new_cache=$(loop_create splice-new 512M) || return 1
	"$DMRADM" --recover-from-smr "$new_cache" "$ZDEV" --force \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --check "$new_cache" "$ZDEV" >/dev/null 2>&1 || return 1
	"$DMRADM" --start "$new_cache" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" \
		status=none
	got=$(sha256sum "$READ_IMG" | awk '{print $1}')
	dmr_stop "$new_cache" "$ZDEV"
	CREATED_DM=()
	losetup -d "$new_cache" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/splice-new.img" "$READ_IMG"
	[ "$got" = "$SUM" ]
}

# ---------------------------------------------------------------------------
# Main case: slot A damaged -> whole-slot fallback to slot B
# ---------------------------------------------------------------------------

assert_true "build a checkpoint" build_checkpoint

# The injection bumps slot A's generation above slot B's, so the intact slot
# the recovery must fall back to is slot B, whose generation is unchanged.
NR_MAP_BLOCKS=$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
	grep -oP 'nr_map_blocks \K\d+')
NR_SHADOW_BLOCKS=$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
	grep -oP 'nr_shadow_blocks \K\d+')
# slot B position: 1 (tertiary) + slot A size (1 SB + map + shadow + CRC).
SLOT_B_GEN=$(slot_gen $((2 + NR_MAP_BLOCKS + NR_SHADOW_BLOCKS +
			  (NR_MAP_BLOCKS + NR_SHADOW_BLOCKS + 1023) / 1024)))

assert_true "damage the higher-generation slot A" inject_slot_state corrupt

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1)
assert_contains "the surviving slot is reported valid" "$out" \
	"Checkpoint: valid"
assert_eq "recovery fell back to the intact slot B" "$SLOT_B_GEN" \
	"$(dump_gen)"

assert_true "recover and the payload survives" verify_recovery

# ---------------------------------------------------------------------------
# Geometry rejection: a slot with a mismatched nr_zoned_zones is refused
# ---------------------------------------------------------------------------

assert_true "rebuild a checkpoint" build_checkpoint

assert_true "patch nr_zoned_zones of the higher-generation slot A" \
	inject_slot_state badzones

new_cache=$(loop_create splice-bad 512M) || { fail "create recovery SSD"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$new_cache" "$ZDEV" --force 2>&1); rc=$?
losetup -d "$new_cache" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/splice-bad.img"

assert_ne "recovery rejects a mismatched nr_zoned_zones" "0" "$rc"
assert_contains "recovery reports the zone count mismatch" "$out" \
	"zone count mismatch"

# ---------------------------------------------------------------------------
# Two-set layout divergence: the content check must use the geometry of the
# set it selected, not of the one checked last (P2/T-2). dmr_check_sb()
# rewrites dev->nr_* for every set it checks (primary, then secondary), so
# before the latch the check of the primary used the secondary's chunk count
# and silently skipped the primary's last chunks. The crafted secondary set
# is self-consistent (one extra metadata zone, two fewer chunks) and
# CRC-valid; a wild data zone id is planted in the primary's last chunk.
# ---------------------------------------------------------------------------

div_cache=$(loop_create splice-div 512M) || { fail "create divergent cache"; exit 1; }
"$DMRADM" --format "$div_cache" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || fail "format the divergent pair"
python3 - "$div_cache" "$((16384 * 4096))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    # Secondary set: one extra metadata zone worth of blocks, two fewer
    # chunks (keeps nr_chunks == max - headroom self-consistent).
    sb = bytearray(os.pread(fd, BLK, secondary))
    meta = struct.unpack_from('<I', sb, 24)[0]
    chunks = struct.unpack_from('<I', sb, 32)[0]
    struct.pack_into('<I', sb, 24, meta + 16384)
    struct.pack_into('<I', sb, 32, chunks - 2)
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    os.pwrite(fd, bytes(sb), secondary)
    # Primary set: wild data zone id in the LAST chunk's map entry.
    mb = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<I', mb, (chunks - 1) * 8, 0x7fffffff)
    os.pwrite(fd, bytes(mb), BLK)
    os.fsync(fd)
finally:
    os.close(fd)
PY
out=$("$DMRADM" --check "$div_cache" "$ZDEV" 2>&1); rc=$?
assert_ne "the divergent pair fails the check" "0" "$rc"
assert_contains "the check sees the primary's last chunk" "$out" \
	"invalid data zone"

# The repair path runs the same superblock -> select -> check pipeline, so it
# carries the same last-checked-set hazard: without the latch it validates the
# selected set against the *other* set's chunk count, never sees the primary's
# last chunk, finds no error and then tries to sync one layout over the other.
# With the latch it repairs the selected set in place and refuses to copy it
# onto a set whose layout differs.
out=$("$DMRADM" --repair "$div_cache" "$ZDEV" --force-set=0 2>&1); rc=$?
assert_ne "the repair fails on the layout-diverging sync step" "0" "$rc"
assert_contains "the repair sees the primary's last chunk" "$out" \
	"invalid data zone"
assert_contains "the repair repaired the selected set" "$out" \
	"1 error found and repaired"
assert_contains "the repair refuses to overwrite a diverging layout" "$out" \
	"layouts differ"
out=$("$DMRADM" --check "$div_cache" "$ZDEV" 2>&1)
assert_not_contains "the repaired set no longer reports the invalid zone" \
	"$out" "invalid data zone"

# ---------------------------------------------------------------------------
# Divergent pair + relabel: each super block must be written with its OWN
# set's geometry, and the secondary at the block the check verified (audit
# N-1, third instance of the last-checked-set class). Without the latch the
# primary SB gets the secondary's layout and the secondary is written one
# metadata zone too far in - into the data area.
# ---------------------------------------------------------------------------

"$DMRADM" --format "$div_cache" "$ZDEV" --force --label="$DM" >/dev/null 2>&1 \
	|| fail "re-format the pair for the relabel case"

# Sentinel at cache block 32768 = two metadata zones in. The secondary lives
# at block 16384 (one metadata zone); a write offset computed from the
# secondary's larger extent lands on the sentinel.
SENT2="RELABEL-SENTINEL-BLOCK"
printf '%-4096s' "$SENT2" | dd of="$div_cache" bs=4096 count=1 seek=32768 \
	conv=notrunc status=none

python3 - "$div_cache" "$((16384 * 4096))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    sb = bytearray(os.pread(fd, BLK, secondary))
    meta = struct.unpack_from('<I', sb, 24)[0]
    chunks = struct.unpack_from('<I', sb, 32)[0]
    struct.pack_into('<I', sb, 24, meta + 16384)
    struct.pack_into('<I', sb, 32, chunks - 2)
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    os.pwrite(fd, bytes(sb), secondary)
    os.fsync(fd)
finally:
    os.close(fd)
PY

chunks_primary=$(sb_field "$div_cache" 0 32 4)
out=$("$DMRADM" --relabel "$div_cache" "$ZDEV" --label="${DM_PREFIX}r" 2>&1)
rc=$?
assert_eq "relabel of the divergent pair succeeds" "0" "$rc"
assert_eq "the relabel reached the primary super block" "${DM_PREFIX}r" \
	"$(sb_label "$div_cache")"
assert_eq "the primary keeps its own chunk count after relabel" \
	"$chunks_primary" "$(sb_field "$div_cache" 0 32 4)"
assert_contains "the data-area sentinel survives the relabel" \
	"$(dd if="$div_cache" bs=4096 count=1 skip=32768 status=none | tr -d '\0')" \
	"$SENT2"

losetup -d "$div_cache" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/splice-div.img"

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the geometry splice test"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

rm -f "$DATA_IMG"
print_summary "ckpt geometry splice"
