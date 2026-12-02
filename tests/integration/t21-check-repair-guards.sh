#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Regression tests for the check/repair guards added on top of upstream:
#
# - dmr_check_sb() rejects super blocks that the kernel's rtier_check_sb()
#   rejects (e.g. nr_reserved_seq == 0), so that "--check clean" never lies
#   about mountability.
# - dmr_repair_sync_meta() drives the sync from the chosen source set's own
#   layout and refuses to overwrite a destination set whose super block
#   claims a different layout (upstream used the geometry of whichever set
#   was checked last, which could redirect the super block write into the
#   middle of the source metadata area).
# - Chunk-to-zone conflicts are detected in a single pass over the mapping
#   table (upstream rescanned the whole table per chunk, O(nr_chunks^2)) and
#   repair unmaps the later chunk of a conflicting pair.
#
# Super block field offsets are the cumulative end offsets from
# struct dm_rtier_super in tools/src/dmr.h: gen at 8, nr_reserved_seq at 28,
# nr_chunks at 32, nr_map_blocks at 36, crc at 44, headroom_zones at 116.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "check and repair guards"

if ! is_root; then
	skip "check and repair guards" "requires root"; print_summary "check and repair guards"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "check and repair guards" "dmradm not built"; print_summary "check and repair guards"; exit 0
fi
if ! have_zloop; then
	skip "check and repair guards" "zloop unavailable"; print_summary "check and repair guards"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t21-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-guards"

# The secondary superblock lives one metadata zone further in than the
# primary, i.e. at block 16384 of the cache device (64 MiB zones).
SECONDARY_OFF=$((16384 * 4096))

# Patch one __le32 field of a super block and fix up its CRC, so that the
# patched field itself is what gets validated, not the checksum.
sb_patch() {
	python3 - "$1" "$2" "$3" "$4" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
offset = int(sys.argv[2])
field = int(sys.argv[3])
value = int(sys.argv[4])
fd = os.open(dev, os.O_RDWR)
try:
    sb = bytearray(os.pread(fd, BLK, offset))
    struct.pack_into('<I', sb, field, value)
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    assert os.pwrite(fd, bytes(sb), offset) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}grd" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# Kernel parity: an SB with nr_reserved_seq == 0 mounts nowhere (the kernel
# rejects it), so --check must not call the device clean.
# ---------------------------------------------------------------------------

if have_cmd python3 && sb_patch "$CACHE" "$SECONDARY_OFF" 28 0; then
	out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_ne "check rejects a zero reserved-zone count" "0" "$rc"
	assert_contains "check reports the reserved-zone problem" "$out" \
		"reserved sequential zones"

	out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_eq "repair recovers the secondary set from the primary" "0" "$rc"
	assert_true "check passes after the repair" "$DMRADM" --check "$CACHE" "$ZDEV"
else
	skip "reserved-zone parity check" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Layout mismatch: patch nr_chunks of the secondary super block (adjusting
# the headroom so the SB stays internally consistent and CRC-valid). The two
# sets now claim different layouts: repair must refuse to sync instead of
# writing the secondary super block into the middle of the primary metadata
# area, and the good primary set must remain untouched.
# ---------------------------------------------------------------------------

if have_cmd python3; then
	chunks=$(sb_field "$CACHE" $((SECONDARY_OFF / 4096)) 32 4)
	headroom=$(sb_field "$CACHE" $((SECONDARY_OFF / 4096)) 116 4)
	sb_patch "$CACHE" "$SECONDARY_OFF" 32 "$((chunks - 1))" &&
	sb_patch "$CACHE" "$SECONDARY_OFF" 116 "$((headroom + 1))" || \
		fail "patch the secondary layout"

	out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_ne "repair refuses to sync differing layouts" "0" "$rc"
	assert_contains "repair states the refusal" "$out" "layouts differ"
	assert_true "check still passes: the good set was not overwritten" \
		"$DMRADM" --check "$CACHE" "$ZDEV"
else
	skip "layout mismatch refusal" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Duplicate data zone: two chunks mapped to the same zone must be found by
# --check (single pass over the mapping table) and repaired by unmapping the
# later chunk of the conflicting pair.
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}grd" >/dev/null 2>&1

if ! modprobe dm-rtier 2>/dev/null || ! rtier_target_registered; then
	skip "duplicate data zone" "rtier target not available"
elif have_cmd python3; then
	dmesg_mark
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
	DM="${DM_PREFIX}grd"
	track_dm "$DM"

	# The mkfs is a prerequisite for the injection (it needs at
	# least two distinct mapped chunks): a failure here is a real
	# regression and must never degrade into a downstream skip.
	if ! mkfs_mount "/dev/mapper/$DM" "$MNT"; then
		fail "mkfs and mount the guard target"
	else
		# Enough data to map several chunks onto sequential zones.
		dd if=/dev/urandom of="$MNT/fill.bin" bs=1M count=250 status=none
		sync
		umount "$MNT"
	fi
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
	CREATED_DM=()

	inject=$(python3 - "$CACHE" <<'PY'
import os, struct, sys

BLK = 4096
ENTRIES = BLK // 8
UNMAPPED = 0xffffffff

fd = os.open(sys.argv[1], os.O_RDWR)
try:
    sb = os.pread(fd, BLK, 0)
    nr_map_blocks = struct.unpack_from('<I', sb, 36)[0]
    mapped = []
    for b in range(nr_map_blocks):
        block = bytearray(os.pread(fd, BLK, (b + 1) * BLK))
        for i in range(ENTRIES):
            dzone = struct.unpack_from('<I', block, i * 8)[0]
            if dzone != UNMAPPED:
                mapped.append((b * ENTRIES + i, dzone))
    if len(mapped) < 2 or mapped[0][1] == mapped[1][1]:
        print("no two distinct mapped chunks found")
        sys.exit(1)
    chunk_b = mapped[1][0]
    dzone_a = mapped[0][1]
    b = chunk_b // ENTRIES
    block = bytearray(os.pread(fd, BLK, (b + 1) * BLK))
    struct.pack_into('<I', block, (chunk_b % ENTRIES) * 8, dzone_a)
    assert os.pwrite(fd, bytes(block), (b + 1) * BLK) == BLK
    os.fsync(fd)
    print("duplicated dzone %u from chunk %u onto chunk %u" %
          (dzone_a, mapped[0][0], chunk_b))
finally:
    os.close(fd)
PY
) 2>&1

	if [ $? -eq 0 ]; then
		ok "$inject"

		out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "check reports the duplicate data zone" "0" "$rc"
		assert_contains "check names the conflict" "$out" "used by chunk"

		out=$("$DMRADM" --repair "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_eq "repair unmaps the later conflicting chunk" "0" "$rc"

		assert_true "check passes after the repair" \
			"$DMRADM" --check "$CACHE" "$ZDEV"
	else
		skip "duplicate data zone" "$inject"
	fi
else
	skip "duplicate data zone" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Three-piece invariant: the guard targets above came and went cleanly.
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the check/repair guards did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "check and repair guards"
