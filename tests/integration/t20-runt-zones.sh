#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Runt (shorter last) zone support.
#
# A zoned device whose capacity is not a multiple of the zone size has a runt
# zone. It occupies a whole global zone id and a bitmap slot but is never
# usable nor allocatable, matching the kernel. t19 pins the layout, the usable
# count and the mount-time consistency; this suite covers the behaviours that
# need a real, written target: the runt is never allocated, a map entry that
# points at it is a structural error, and recovery treats it as unusable.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "runt zones"

if ! is_root; then
	skip "runt zone tests" "requires root"; print_summary "runt zones"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "runt zone tests" "dmradm not built"; print_summary "runt zones"; exit 0
fi
# null_blk is needed only by the sections that need a runt on the zoned
# device; the SSD-runt section at the end runs on zloop alone. Gate per
# section instead of skipping the whole suite.
if have_nullblk; then
	HAVE_NB=yes
else
	HAVE_NB=no
fi

DM="${DM_PREFIX}runtz"

dmesg_mark

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

# Replicate recover_min_ssd_zones() from dmr_recover.c so the test can pin the
# exact minimum-replacement hint without trusting the tool's own arithmetic.
# args: nr_chunks nr_reserved_seq nr_zoned_zones runt(0|1)
expected_min_zones() {
	local nr_chunks="$1" nr_reserved="$2" smr_zones="$3" runt="$4"
	local zbb=$(( ZONE_BLOCKS >> 15 )); [ "$zbb" -gt 0 ] || zbb=1
	local nr_map_blocks=$(( (nr_chunks + 511) / 512 ))
	local nr_shadow_blocks=$(( (nr_chunks + 1023) / 1024 ))
	local smr_usable=$(( smr_zones > 1 ? smr_zones - 1 : 0 ))
	if [ "$runt" -ne 0 ] && [ "$smr_usable" -gt 0 ]; then
		smr_usable=$(( smr_usable - 1 ))
	fi
	local min_ssd=0 pass
	for pass in 1 2 3 4; do
		local total=$(( smr_zones + min_ssd ))
		local nr_bitmap_blocks=$(( total * zbb ))
		local nr_meta_blocks=$(( 1 + nr_map_blocks + nr_shadow_blocks +
					nr_bitmap_blocks ))
		local nr_meta_zones=$(( (nr_meta_blocks + ZONE_BLOCKS - 1) / ZONE_BLOCKS ))
		local data_overflow=0 next
		if [ $(( nr_chunks + nr_reserved )) -gt "$smr_usable" ]; then
			data_overflow=$(( nr_chunks + nr_reserved - smr_usable ))
		fi
		next=$(( 2 * nr_meta_zones + data_overflow ))
		if [ "$next" -le "$min_ssd" ]; then
			break
		fi
		min_ssd=$next
	done
	echo $(( min_ssd + 1 ))
}

# ---------------------------------------------------------------------------
# The runt zone is never allocated, and the target capacity excludes it
# ---------------------------------------------------------------------------

if [ "$HAVE_NB" = yes ]; then
RUNT=$(nullblk_create "${DM_PREFIX}runt" 200 64 1) || \
	{ fail "create runt null_blk device"; print_summary "runt zones"; exit 1; }
SSD=$(loop_create runtz-cache 512M) || \
	{ fail "create cache device"; print_summary "runt zones"; exit 1; }

runt_zones=$(cat "/sys/block/$(basename "$RUNT")/queue/nr_zones")
ZONE_SECTORS=$(cat "/sys/block/$(basename "$RUNT")/queue/chunk_sectors")
ZONE_BLOCKS=$((ZONE_SECTORS / 8))

assert_true "format the runt target" \
	"$DMRADM" --format "$SSD" "$RUNT" --force --label="$DM" --reserve=0

# The chunk count must exclude the runt: nr_chunks == usable - 2*meta - reserved.
out=$("$DMRADM" --check "$SSD" "$RUNT" --verbose 2>&1)
usable=$(printf '%s' "$out" | grep -oP '[0-9]+(?= usable zones)')
meta_zones=$(printf '%s' "$out" | grep -oP '[0-9]+(?= zones per meta-data set)')
reserved=$(printf '%s' "$out" | grep -oP '[0-9]+(?= sequential zones reserved)')
nr_chunks=$(sb_field "$SSD" 0 32 4)
assert_eq "nr_chunks excludes the runt" \
	"$((usable - 2 * meta_zones - reserved))" "$nr_chunks"

assert_true "start the runt target" "$DMRADM" --start "$SSD" "$RUNT"
track_dm "$DM"
# The tiering gate (reclaim_cache_free_hwm, default 20) would block the
# idle reclaim this suite relies on: pin the legacy behaviour (0 = gate
# disabled); common_cleanup restores it on exit.
set_target_param "$DM" reclaim_cache_free_hwm 0
MNT="$SCRATCH_DIR/mnt-runtz"
assert_true "mkfs and mount the runt target" \
	mkfs_mount "/dev/mapper/$DM" "$MNT"
assert_true "data survives a round trip on the runt target" \
	io_roundtrip "$MNT" 8

# The runt zone (global id runt_zones-1) must never appear as a data zone in
# the primary map of the given device. The reader prints an entry count
# summary so that a crashed/incomplete python read cannot degrade to an
# empty output and a vacuous assert_not_contains green.
map_has_runt() {
	python3 - "$1" "$((runt_zones - 1))" <<'PY'
import os, struct, sys
BLK = 4096
dev, runt = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDONLY)
try:
    # map block 0 sits right after the primary super block (device-local block 1)
    buf = os.pread(fd, BLK, BLK)
    assert len(buf) == BLK
    for i in range(512):
        dzone = struct.unpack_from('<I', buf, i * 8)[0]
        if dzone == runt:
            print("runt mapped")
            break
    else:
        print("entries checked: 512")
finally:
    os.close(fd)
PY
}
assert_not_contains "the runt zone is never mapped" "$(map_has_runt "$SSD")" \
	"runt mapped"
assert_contains "the runt map reader actually read the table" \
	"$(map_has_runt "$SSD")" "entries checked: 512"

assert_true "unmount the runt target" umount "$MNT"
assert_true "stop the runt target" "$DMRADM" --stop "$SSD" "$RUNT"
CREATED_DM=()

# ---------------------------------------------------------------------------
# A map entry pointing at the runt zone is a structural error
# ---------------------------------------------------------------------------

inject_map_dzone() {
	python3 - "$SSD" "$((runt_zones - 1))" <<'PY'
import os, struct, sys
BLK = 4096
dev, dzone = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    buf = os.pread(fd, BLK, BLK)
    assert len(buf) == BLK
    b = bytearray(buf)
    struct.pack_into('<II', b, 0, dzone, 0xffffffff)
    assert os.pwrite(fd, bytes(b), BLK) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

if have_cmd python3; then
	if inject_map_dzone; then
		ok "injected a runt data zone into the map"
		out=$("$DMRADM" --check "$SSD" "$RUNT" 2>&1); rc=$?
		assert_ne "check flags a chunk mapped to the runt zone" "0" "$rc"
		assert_contains "check names the runt data zone" "$out" \
			"data zone $((runt_zones - 1)) is a runt zone"
		assert_true "repair unmaps the runt data zone" \
			"$DMRADM" --repair "$SSD" "$RUNT"
		assert_true "check is clean after the repair" \
			"$DMRADM" --check "$SSD" "$RUNT"
	else
		skip "map injection" "python surgery failed"
	fi
else
	skip "map injection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Recovery round trip on the runt SMR, and the minimum-replacement hint
# ---------------------------------------------------------------------------

# Build a checkpoint with migrated data on the runt SMR.
DATA_MB=32
DATA_IMG="$SCRATCH_DIR/runtz-data.bin"
READ_IMG="$SCRATCH_DIR/runtz-read.bin"
dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM=$(sha256sum "$DATA_IMG" | awk '{print $1}')

# --seq=1: --reserve is the capacity percentage, NOT the reserved sequential
# zone count. The default --seq (16) would reserve every sequential zone of
# this 200 MiB runt SMR, leaving reclaim no migration target, so the payload
# would never reach the SMR and recovery could not restore it.
assert_true "reformat for the recovery case" \
	"$DMRADM" --format "$SSD" "$RUNT" --force --label="$DM" --reserve=0 --seq=1
assert_true "start for the recovery case" "$DMRADM" --start "$SSD" "$RUNT"
track_dm "$DM"
# Per-target: the previous hwm pin (line 129) died with the
# first target at --stop; this fresh target froze the module-parameter
# default (20), which gates the idle reclaim this recovery case relies on.
assert_true "the recovery target opens the reclaim gate" \
	set_target_param "$DM" reclaim_cache_free_hwm 0
assert_contains "the recovery target reports the gate open" \
	"$(dmsetup status "$DM")" "hwm 0"
cfree0=$(cache_free "$DM")
dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" \
	conv=fsync status=none
reclaim_settle "$DM"

# The payload must reach the SMR before it is checkpointed: recovery rebuilds
# the replacement SSD from the SMR mirror, so a payload still in the cache is
# lost with the failed SSD (this is the hash mismatch the test used to report
# intermittently). reclaim_settle() only waits for the cache FREE count to be
# stable, but while an in-flight demotion copy still maps the source chunk
# that count is stable even though nothing has reached the SMR. Keep kicking
# the message-driven demotion until the cache zone is actually freed, i.e.
# cache_free returns to the value it had before the payload was written.
payload_moved=0
for _ in $(seq 1 180); do
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	sleep 1
	[ "$(cache_free "$DM")" = "$cfree0" ] && { payload_moved=1; break; }
done
if [ "$payload_moved" = 0 ]; then
	echo "t20 recovery: payload still in cache after the wait; status:"
	dmsetup status "$DM"
fi
assert_eq "the payload reached the SMR before checkpointing" "1" "$payload_moved"

assert_true "checkpoint the payload" dmsetup message "$DM" 0 ckpt
assert_true "stop the recovery-case target" dmr_stop "$SSD" "$RUNT"
CREATED_DM=()

# The minimum-replacement hint must account for the runt SMR zone.
dump=$("$DMRADM" --dump-ckpt "$RUNT" 2>&1); rc=$?
assert_eq "dump-ckpt succeeds on the runt SMR" "0" "$rc"
ck_nr_chunks=$(printf '%s' "$dump" | grep -oP 'chunks: \K[0-9]+')
ck_reserved=$(printf '%s' "$dump" | grep -oP 'nr_reserved_seq: \K[0-9]+')
ck_zoned=$(printf '%s' "$dump" | grep -oP 'nr_zoned_zones: \K[0-9]+')
min_zones=$(printf '%s' "$dump" | grep -oP 'minimum replacement SSD: ~\K[0-9]+')
exp=$(expected_min_zones "$ck_nr_chunks" "$ck_reserved" "$ck_zoned" 1)
assert_eq "the minimum-replacement hint accounts for the runt" "$exp" "$min_zones"

# A replacement far below the hint must be refused, naming the runt-adjusted
# minimum. With nr_chunks overridden from the checkpoint, recovery still
# succeeds down to the hard floor of 3 cache zones, so use a 2-zone SSD (the
# same deterministic refusal t11 uses on the aligned path).
SMALL=$(loop_create runtz-small 128M) || \
	{ fail "create undersized replacement"; print_summary "runt zones"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$SMALL" "$RUNT" --force 2>&1); rc=$?
assert_ne "recover refuses an undersized replacement on the runt SMR" "0" "$rc"
assert_contains "the refusal states the minimum capacity" "$out" "too small"
assert_contains "the refusal prints the runt-adjusted minimum" "$out" \
	"at least ~$min_zones zones"
assert_not_contains "a refused recovery writes no super block" \
	"$(sb_magic_ascii "$SMALL")" "RITR"
losetup -d "$SMALL" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/runtz-small.img"

# Lose the SSD and recover onto a replacement; the data must survive.
losetup -d "$SSD" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/runtz-cache.img"
NEW_SSD=$(loop_create runtz-newcache 512M) || \
	{ fail "create replacement device"; print_summary "runt zones"; exit 1; }

out=$("$DMRADM" --recover-from-smr "$NEW_SSD" "$RUNT" --force 2>&1); rc=$?
assert_eq "recover succeeds on the runt SMR" "0" "$rc"
assert_true "check passes after recovery" \
	"$DMRADM" --check "$NEW_SSD" "$RUNT"
assert_true "start the recovered target" "$DMRADM" --start "$NEW_SSD" "$RUNT"
track_dm "$DM"
dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" status=none
got=$(sha256sum "$READ_IMG" | awk '{print $1}')
assert_eq "the migrated data survived recovery on the runt SMR" "$SUM" "$got"
assert_true "stop the recovered target" dmr_stop "$NEW_SSD" "$RUNT"
CREATED_DM=()

# ---------------------------------------------------------------------------
# A checkpoint that maps a chunk to the runt zone: recovery must drop it
# ---------------------------------------------------------------------------

inject_ckpt_runt() {
	python3 - "$RUNT" "$((runt_zones - 1))" <<'PY'
import os, struct, sys, zlib, mmap
BLK = 4096
CKPT_MAGIC = 0x5254434b
def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff
dev, runt = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
try:
    aligned = mmap.mmap(-1, BLK)
    def rd(blk):
        assert os.preadv(fd, [aligned], blk * BLK) == BLK
        return bytearray(aligned[:BLK])
    def wr(blk, data):
        aligned[:BLK] = bytes(data)
        assert os.pwritev(fd, [aligned], blk * BLK) == BLK
    slots = {0: 1, 1: None}
    sbA = rd(1)
    nr_map_blocks = struct.unpack_from('<I', sbA, 24)[0]
    # nr_shadow_blocks sits at offset 100 in the checkpoint SB.
    nr_shadow_blocks = struct.unpack_from('<I', sbA, 100)[0]
    nr_crc_blocks = ((nr_map_blocks + nr_shadow_blocks) * 4 + BLK - 1) // BLK
    slots[1] = 2 + nr_map_blocks + nr_shadow_blocks + nr_crc_blocks
    best, best_gen = None, -1
    for slot, sb_blk in slots.items():
        sb = rd(sb_blk)
        if struct.unpack_from('<I', sb, 0)[0] != CKPT_MAGIC:
            continue
        gen = struct.unpack_from('<Q', sb, 8)[0]
        if gen > best_gen:
            best, best_gen = slot, gen
    if best is None:
        sys.exit("no valid checkpoint slot")
    sb_blk = slots[best]
    sb = rd(sb_blk)
    nr_chunks = struct.unpack_from('<I', sb, 20)[0]
    maps = [rd(sb_blk + 1 + i) for i in range(nr_map_blocks)]
    # Point chunk 0 at the runt zone (it is currently mapped to an SMR zone).
    struct.pack_into('<II', maps[0], 0, runt, 0xffffffff)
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
    print("injected runt zone %u into chunk 0 (slot %u)" % (runt, best))
finally:
    os.close(fd)
PY
}

if have_cmd python3; then
	if out=$(inject_ckpt_runt 2>&1); then
		ok "injected a runt data zone into the checkpoint"
		REC_SSD=$(loop_create runtz-recover 512M) || \
			{ fail "create recovery device"; print_summary "runt zones"; exit 1; }
		out=$("$DMRADM" --recover-from-smr "$REC_SSD" "$RUNT" --force 2>&1); rc=$?
		assert_eq "recovery still succeeds with a runt-mapped chunk" "0" "$rc"
		dropped_offline=$(printf '%s' "$out" | \
			grep -oP '\d+(?= dropped \(zone offline/read-only\))')
		assert_true "recovery counts the runt-mapped chunk as dropped" \
			[ "${dropped_offline:-0}" -ge 1 ]
		assert_not_contains "the recovered map does not reference the runt" \
			"$(map_has_runt "$REC_SSD")" "runt mapped"
		assert_contains "the recovered map reader actually read the table" \
			"$(map_has_runt "$REC_SSD")" "entries checked: 512"
		losetup -d "$REC_SSD" >/dev/null 2>&1
		rm -f "$SCRATCH_DIR/runtz-recover.img"
	else
		skip "checkpoint injection" "python surgery failed: $out"
	fi
else
	skip "checkpoint injection" "python3 unavailable"
fi

losetup -d "$NEW_SSD" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/runtz-newcache.img" "$DATA_IMG" "$READ_IMG"
nullblk_destroy "${DM_PREFIX}runt"
else
skip "runt zone behaviours" "null_blk unavailable"
fi

# ---------------------------------------------------------------------------
# A zoned device with only one full zone plus a runt has no data zone
# ---------------------------------------------------------------------------

TINY=$(nullblk_create "${DM_PREFIX}runt96" 96 64 1)
if [ -n "${TINY:-}" ] && [ -b "$TINY" ]; then
	TSSD=$(loop_create runtz-tiny 256M)
	out=$("$DMRADM" --format "$TSSD" "$TINY" --force 2>&1); rc=$?
	assert_ne "format refuses a single-zone-plus-runt device" "0" "$rc"
	assert_contains "the refusal names the missing data zone" "$out" \
		"Not enough zones for a data chunk"
	losetup -d "$TSSD" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/runtz-tiny.img"
	nullblk_destroy "${DM_PREFIX}runt96"
else
	skip "single-zone-plus-runt rejection" "null_blk device creation failed"
fi

# ---------------------------------------------------------------------------
# A runt zone on the regular (SSD) device keeps working
# ---------------------------------------------------------------------------

if have_zloop; then
	ZDEV=$(zloop_create 0 1024 64 4) || \
		{ skip "SSD runt regression" "zloop unavailable"; print_summary "runt zones"; exit 0; }
	RSSD=$(loop_create runtz-ssd 300M)
	assert_true "format an SSD with a runt zone" \
		"$DMRADM" --format "$RSSD" "$ZDEV" --force --label="${DM_PREFIX}ssdrunt"
	assert_true "check an SSD with a runt zone" \
		"$DMRADM" --check "$RSSD" "$ZDEV"

	# No-runt control: the minimum-replacement hint on an aligned SMR must not
	# be inflated by a runt deduction (the deduction must be conditional).
	dump=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1); rc=$?
	assert_eq "dump-ckpt succeeds on the aligned SMR" "0" "$rc"
	ck_nr_chunks=$(printf '%s' "$dump" | grep -oP 'chunks: \K[0-9]+')
	ck_reserved=$(printf '%s' "$dump" | grep -oP 'nr_reserved_seq: \K[0-9]+')
	ck_zoned=$(printf '%s' "$dump" | grep -oP 'nr_zoned_zones: \K[0-9]+')
	min_zones=$(printf '%s' "$dump" | grep -oP 'minimum replacement SSD: ~\K[0-9]+')
	exp=$(expected_min_zones "$ck_nr_chunks" "$ck_reserved" "$ck_zoned" 0)
	assert_eq "the aligned-SMR hint is not inflated by a runt deduction" \
		"$exp" "$min_zones"

	assert_true "start an SSD with a runt zone" \
		"$DMRADM" --start "$RSSD" "$ZDEV"
	track_dm "${DM_PREFIX}ssdrunt"
	MNT2="$SCRATCH_DIR/mnt-ssdrunt"
	assert_true "mkfs and mount the SSD-runt target" \
		mkfs_mount "/dev/mapper/${DM_PREFIX}ssdrunt" "$MNT2"
	assert_true "data survives a round trip on the SSD-runt target" \
		io_roundtrip "$MNT2" 8
	assert_true "unmount the SSD-runt target" umount "$MNT2"
	assert_true "stop the SSD-runt target" dmr_stop "$RSSD" "$ZDEV"
	CREATED_DM=()
	losetup -d "$RSSD" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/runtz-ssd.img"
else
	skip "SSD runt regression" "zloop unavailable"
fi

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the runt zone tests"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "runt zones"
