#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Recovery geometry: --reserve headroom, recovering onto a differently sized
# replacement device, and rejection of a semantically invalid checkpoint.
#
# Recovering onto a same-sized device hides a whole class of bugs: the bitmap
# size depends on the *total* zone count, so a recovery that copied the old
# nr_bitmap_blocks instead of recomputing it would silently write past the
# bitmap area. These cases therefore exercise a larger, a slightly smaller and
# a far too small replacement device.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "recover geometry"

if ! is_root; then
	skip "geometry tests" "requires root"; print_summary "recover geometry"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "geometry tests" "dmradm not built"; print_summary "recover geometry"; exit 0
fi
if ! have_zloop; then
	skip "geometry tests" "zloop unavailable"; print_summary "recover geometry"; exit 0
fi

DM="${DM_PREFIX}geo"
DATA_MB=64
DATA_IMG="$SCRATCH_DIR/geo-data.bin"
READ_IMG="$SCRATCH_DIR/geo-read.bin"

dmesg_mark

cache_free() {
	dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'
}


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }

# ---------------------------------------------------------------------------
# --reserve: capacity headroom is recorded and survives check/repair
# ---------------------------------------------------------------------------

# The default of 3% truncates to zero on test-sized devices, so use a large
# percentage to actually exercise the headroom.
CACHE=$(loop_create geo-cache 512M) || { fail "create cache device"; exit 1; }

assert_true "format without headroom" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" --reserve=0
CHUNKS_FULL=$("$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1; \
	dmsetup table "$DM" | awk '{print $2}')
track_dm "$DM"
assert_true "stop the un-reserved target" dmr_stop "$CACHE" "$ZDEV"
CREATED_DM=()

assert_true "format with 25% headroom" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" --reserve=25
assert_true "check accepts a device formatted with headroom" \
	"$DMRADM" --check "$CACHE" "$ZDEV"
assert_true "repair accepts a device formatted with headroom" \
	"$DMRADM" --repair "$CACHE" "$ZDEV"
assert_true "relabel accepts a device formatted with headroom" \
	"$DMRADM" --relabel "$CACHE" "$ZDEV" --label="$DM"

assert_true "start the reserved target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
# The tiering gate (reclaim_cache_free_hwm, default 20) would stop the
# idle reclaim this suite relies on: pin the legacy behaviour (0 = gate
# disabled); common_cleanup restores it on exit.
set_target_param "$DM" reclaim_cache_free_hwm 0
CHUNKS_RESERVED=$(dmsetup table "$DM" | awk '{print $2}')
assert_true "headroom reduces the exposed capacity ($CHUNKS_FULL -> $CHUNKS_RESERVED)" \
	[ "${CHUNKS_RESERVED:-0}" -lt "${CHUNKS_FULL:-0}" ]

# The table length must match what the kernel exposes, not a recomputed
# maximum: a mismatch means --start built the table from the wrong value.
assert_eq "the table length matches the target size" "$CHUNKS_RESERVED" \
	"$(dmsetup status "$DM" | awk '{print $2}')"

# ---------------------------------------------------------------------------
# Write and migrate a payload
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM=$(sha256sum "$DATA_IMG" | awk '{print $1}')
dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" conv=fsync \
	status=none
reclaim_settle "$DM"
assert_true "checkpoint the payload" dmsetup message "$DM" 0 ckpt
assert_true "stop the reserved target" dmr_stop "$CACHE" "$ZDEV"
CREATED_DM=()

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1)
MAPPED=$(printf '%s' "$out" | grep -oP 'chunks: \d+ \(mapped \K\d+')
MIN_MIB=$(printf '%s' "$out" | grep -oP 'minimum replacement SSD: ~\d+ zones \(\K\d+')
NR_MAP_BLOCKS=$(printf '%s' "$out" | grep -oP 'nr_map_blocks \K\d+')
NR_SHADOW_BLOCKS=$(printf '%s' "$out" | grep -oP 'nr_shadow_blocks \K\d+')
assert_true "the payload was mirrored (mapped ${MAPPED:-0})" \
	[ "${MAPPED:-0}" -ge 1 ]
assert_true "dump-ckpt reports a minimum replacement capacity" \
	[ -n "$MIN_MIB" ]
# The estimate is deliberately conservative (it must never understate), so it
# may land on the original size; it must at least not exceed it.
assert_true "the minimum replacement capacity does not exceed the original" \
	[ "${MIN_MIB:-99999}" -le 512 ]

# Keep a pristine copy of the zoned device's checkpoint area so that the
# destructive sub-cases below can be replayed from the same starting point.
# slot shape: SB + map mirror + shadow mirror + CRC blocks.
CKPT_BLOCKS=$((1 + 2 * (1 + NR_MAP_BLOCKS + NR_SHADOW_BLOCKS +
			(NR_MAP_BLOCKS + NR_SHADOW_BLOCKS + 1023) / 1024)))
CKPT_SAVE="$SCRATCH_DIR/geo-ckpt.bin"
dd if="$ZDEV" of="$CKPT_SAVE" bs=4096 count="$CKPT_BLOCKS" \
	iflag=direct status=none
restore_ckpt() {
	dd if="$CKPT_SAVE" of="$ZDEV" bs=4096 count="$CKPT_BLOCKS" \
		oflag=direct conv=notrunc,fsync status=none
}

losetup -d "$CACHE"
rm -f "$SCRATCH_DIR/geo-cache.img"
CACHE=""

# ---------------------------------------------------------------------------
# Recover onto a *larger* replacement device
# ---------------------------------------------------------------------------

# recover_into <name> <size> -- recovers and verifies the payload
recover_into() {
	local name="$1" size="$2" dev out rc

	dev=$(loop_create "$name" "$size") || return 1
	out=$("$DMRADM" --recover-from-smr "$dev" "$ZDEV" --force 2>&1); rc=$?
	if [ "$rc" -ne 0 ]; then
		printf '%s\n' "$out" >&2
		return 1
	fi
	if ! "$DMRADM" --check "$dev" "$ZDEV" >/dev/null 2>&1; then
		"$DMRADM" --check "$dev" "$ZDEV" >&2
		return 1
	fi
	"$DMRADM" --start "$dev" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" \
		status=none
	local got
	got=$(sha256sum "$READ_IMG" | awk '{print $1}')
	dmr_stop "$dev" "$ZDEV"
	CREATED_DM=()
	losetup -d "$dev" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/$name.img" "$READ_IMG"
	[ "$got" = "$SUM" ]
}

assert_true "recover onto a larger (1 GiB) replacement device" \
	recover_into geo-big 1024M
restore_ckpt

# Positive control for the "a refused recovery writes no super block"
# assertions below: the needle must be the *on-disk* byte order (RITR).
# With "RTIR" those assertions were vacuously true (RTIR never appears on
# disk), so a refusal path that did write a super block went unnoticed.
# The control runs at the top level: an assertion inside recover_into()
# would run in the assert_true() subshell and never reach the counters.
POS_DEV=$(loop_create geo-pos 1024M) || \
	{ fail "create the positive-control device"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$POS_DEV" "$ZDEV" --force 2>&1); rc=$?
assert_eq "positive control: the recovery succeeds" "0" "$rc"
assert_eq "positive control: the recovered super block carries RITR" \
	"RITR" "$(sb_magic_ascii "$POS_DEV")"
losetup -d "$POS_DEV"; rm -f "$SCRATCH_DIR/geo-pos.img"
restore_ckpt

# ---------------------------------------------------------------------------
# Recover onto a *smaller* replacement device, still within the headroom
# ---------------------------------------------------------------------------

# 25% headroom on an 8-zone device is 2 zones, so a device one zone (64 MiB)
# smaller than the original must still be recoverable onto.
SMALL_MIB=$((512 - 64))
assert_true "recover onto a smaller (${SMALL_MIB} MiB) replacement device" \
	recover_into geo-small "${SMALL_MIB}M"
restore_ckpt

# ---------------------------------------------------------------------------
# A replacement device below the minimum must be refused deterministically
# ---------------------------------------------------------------------------

TINY=$(loop_create geo-tiny 128M) || { fail "create tiny device"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$TINY" "$ZDEV" --force 2>&1); rc=$?
assert_ne "recover refuses a replacement device that is too small" "0" "$rc"
assert_contains "the refusal states the minimum capacity" "$out" \
	"too small"
assert_not_contains "a refused recovery writes no super block" \
	"$(sb_magic_ascii "$TINY")" "RITR"
losetup -d "$TINY"; rm -f "$SCRATCH_DIR/geo-tiny.img"
restore_ckpt

# ---------------------------------------------------------------------------
# Semantically invalid checkpoint: two chunks mapped to the same data zone
# ---------------------------------------------------------------------------
#
# The kernel does not check the mapping table for duplicates: two chunks
# referencing one zone would add the same dm_zone to a list twice and corrupt
# it. The recovery tool must therefore reject such a checkpoint before writing
# anything, even though its CRCs are perfectly valid.

inject_duplicate_dzone() {
	python3 - "$ZDEV" "$NR_MAP_BLOCKS" "$NR_SHADOW_BLOCKS" <<'PY'
import mmap, os, struct, sys, zlib

BLK = 4096
CRCPOLY_INIT = 0xffffffff

def crc32_le(seed, data):
    # Linux crc32_le(): reflected polynomial, no pre/post inversion.
    return zlib.crc32(data, seed ^ CRCPOLY_INIT) ^ CRCPOLY_INIT

dev, nr_map_blocks, nr_shadow_blocks = \
    sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
nr_crc_blocks = ((nr_map_blocks + nr_shadow_blocks) * 4 + BLK - 1) // BLK
slot_blocks = 1 + nr_map_blocks + nr_shadow_blocks + nr_crc_blocks
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
try:
    # O_DIRECT needs page-aligned buffers; mmap gives us one.
    aligned = mmap.mmap(-1, BLK)

    def rd(blk):
        n = os.preadv(fd, [aligned], blk * BLK)
        assert n == BLK, n
        return bytearray(aligned[:BLK])

    def wr(blk, data):
        assert len(data) == BLK
        aligned[:BLK] = bytes(data)
        assert os.pwritev(fd, [aligned], blk * BLK) == BLK

    # Pick the slot with the highest generation; that is the one recovery uses.
    slots = {0: 1, 1: 1 + slot_blocks}
    best, best_gen = None, -1
    for slot, sb_blk in slots.items():
        sb = rd(sb_blk)
        if sb[0:4] != b'RTCK'[::-1] and struct.unpack_from('<I', sb, 0)[0] != 0x5254434b:
            continue
        gen = struct.unpack_from('<Q', sb, 8)[0]
        if gen > best_gen:
            best, best_gen = slot, gen
    if best is None:
        sys.exit("no valid checkpoint slot found")

    sb_blk = slots[best]
    sb = rd(sb_blk)
    nr_chunks = struct.unpack_from('<I', sb, 20)[0]

    # Find a mapped chunk and duplicate its data zone onto another chunk.
    maps = [rd(sb_blk + 1 + i) for i in range(nr_map_blocks)]
    src = dst = None
    for c in range(nr_chunks):
        blk, idx = divmod(c, 512)
        dzone = struct.unpack_from('<I', maps[blk], idx * 8)[0]
        if dzone != 0xffffffff and src is None:
            src = (c, dzone)
        elif dzone == 0xffffffff and src is not None:
            dst = c
            break
    if src is None or dst is None:
        sys.exit("no suitable chunk pair found")

    blk, idx = divmod(dst, 512)
    struct.pack_into('<II', maps[blk], idx * 8, src[1], 0xffffffff)

    # Recompute the per-block CRC array (its own blocks) and the
    # whole-block SB CRC, and bump the generation so this slot is definitely
    # the one selected.
    gen = best_gen + 10
    struct.pack_into('<Q', sb, 8, gen)
    crc = bytearray(nr_crc_blocks * BLK)
    for i, m in enumerate(maps):
        struct.pack_into('<I', crc, 4 * i, crc32_le(0, bytes(m)))
    for i in range(nr_shadow_blocks):
        sm = rd(sb_blk + 1 + nr_map_blocks + i)
        struct.pack_into('<I', crc, 4 * (nr_map_blocks + i),
                         crc32_le(0, bytes(sm)))
    struct.pack_into('<I', sb, 16, 0)
    struct.pack_into('<I', sb, 16, crc32_le(gen, bytes(sb)))

    for i, m in enumerate(maps):
        wr(sb_blk + 1 + i, m)
    for i in range(nr_crc_blocks):
        wr(sb_blk + 1 + nr_map_blocks + nr_shadow_blocks + i,
           crc[i * BLK:(i + 1) * BLK])
    os.fsync(fd)
    wr(sb_blk, sb)
    os.fsync(fd)
    print("duplicated zone %u of chunk %u onto chunk %u (slot %u, gen %u)"
          % (src[1], src[0], dst, best, gen))
finally:
    os.close(fd)
PY
}

if have_cmd python3; then
	if out=$(inject_duplicate_dzone 2>&1); then
		ok "injected a duplicate data zone into the checkpoint"
		DUP=$(loop_create geo-dup 512M) || { fail "create device for the duplicate case"; exit 1; }
		out=$("$DMRADM" --recover-from-smr "$DUP" "$ZDEV" --force 2>&1); rc=$?
		assert_ne "recover refuses a checkpoint with a duplicate data zone" \
			"0" "$rc"
		assert_contains "the refusal names the duplicate zone" "$out" \
			"duplicate data zone"
		assert_not_contains "a refused recovery writes no super block" \
			"$(sb_magic_ascii "$DUP")" "RITR"
		losetup -d "$DUP"; rm -f "$SCRATCH_DIR/geo-dup.img"
	else
		skip "duplicate data zone rejection" "injection failed: $out"
	fi
	restore_ckpt
else
	skip "duplicate data zone rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the geometry tests"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "recover geometry"
