#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Kernel error path tests.
#
# The constructor must reject bad input by returning an error, not by faulting.
# dm-zoned had a NULL pointer dereference on exactly this path (see
# docs/upstream-issue-dm-zoned-null-deref.md): dmz_lookup_secondary_sb()
# clears sb[1].dev on failure and the caller then dereferenced it. The oops
# happened inside the constructor, so it also leaked the module reference and
# left the module permanently unloadable.
#
# Every test here therefore checks three things: a clean error, no kernel
# fault, and a module reference count that returns to zero.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "kernel error paths"

if ! is_root; then
	skip "error path tests" "requires root"; print_summary "kernel error paths"; exit 0
fi
if ! have_zloop; then
	skip "error path tests" "zloop unavailable"; print_summary "kernel error paths"; exit 0
fi
modprobe dm-rtier 2>/dev/null || true
if ! rtier_target_registered; then
	skip "error path tests" "rtier target not registered"
	print_summary "kernel error paths"; exit 0
fi

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t6-cache 256M) || { fail "create cache device"; exit 1; }
SECONDARY_OFF=$((16384 * 4096))

# try_ctr <name> <dev...> : attempt to build a target, echo the exit status
try_ctr() {
	local name="$1"; shift
	local total=0 sectors d
	for d in "$@"; do
		sectors=$(blockdev --getsz "$d" 2>/dev/null) || { echo 1; return; }
		total=$((total + sectors))
	done
	echo "0 $total rtier $*" | dmsetup create "$name" >/dev/null 2>&1
	local rc=$?
	[ $rc -eq 0 ] && track_dm "$name"
	echo $rc
}

# ---------------------------------------------------------------------------
# Blank device: no metadata at all
# ---------------------------------------------------------------------------

dd if=/dev/zero of="$CACHE" bs=4096 count=64 conv=notrunc,fsync status=none
dd if=/dev/zero of="$ZDEV" bs=4096 count=64 conv=notrunc,fsync status=none

dmesg_mark
rc=$(try_ctr "${DM_PREFIX}blank" "$CACHE" "$ZDEV")
assert_ne "constructor rejects a blank device" "0" "$rc"
assert_no_kernel_oops "blank device does not fault the kernel"
assert_true "no module reference leaked after blank device" wait_module_refcnt dm_rtier 0

log_kernel=$(dmesg_since | grep -i 'rtier' || true)
assert_contains "kernel logs the magic mismatch" "$log_kernel" "Invalid meta magic"
assert_contains "kernel names the expected magic" "$log_kernel" "0x52544952"
# The error report must identify the device rather than print an empty name,
# which is what happened when the NULL device pointer was papered over.
assert_contains "kernel error names the device" "$log_kernel" "$(basename "$CACHE")"

# ---------------------------------------------------------------------------
# Foreign metadata: a valid dm-zoned superblock
# ---------------------------------------------------------------------------

# Rather than requiring dmzadm, synthesise the situation by formatting with
# dm-rtier and patching the magic of both superblocks to the dm-zoned value.
# 0x445a4244 stored little-endian is the byte sequence 44 42 5a 44.
if [ -x "$DMRADM" ]; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	printf '\x44\x42\x5a\x44' | \
		dd of="$CACHE" bs=1 seek=0 count=4 conv=notrunc,fsync status=none
	printf '\x44\x42\x5a\x44' | \
		dd of="$CACHE" bs=1 seek="$SECONDARY_OFF" count=4 \
			conv=notrunc,fsync status=none

	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}foreign" "$CACHE" "$ZDEV")
	assert_ne "constructor rejects dm-zoned metadata" "0" "$rc"
	assert_no_kernel_oops "dm-zoned metadata does not fault the kernel"
	assert_true "no module reference leaked after foreign metadata" wait_module_refcnt dm_rtier 0

	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "kernel reports the foreign magic it read" \
		"$log_kernel" "0x445a4244"
else
	skip "foreign metadata rejection" "dmradm not built"
fi

# ---------------------------------------------------------------------------
# Random garbage
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$CACHE" bs=4096 count=64 conv=notrunc,fsync status=none
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 seek=$((SECONDARY_OFF / 4096)) \
	conv=notrunc,fsync status=none

dmesg_mark
rc=$(try_ctr "${DM_PREFIX}garbage" "$CACHE" "$ZDEV")
assert_ne "constructor rejects random garbage" "0" "$rc"
assert_no_kernel_oops "random garbage does not fault the kernel"
assert_true "no module reference leaked after garbage" wait_module_refcnt dm_rtier 0

# ---------------------------------------------------------------------------
# Malformed table arguments
# ---------------------------------------------------------------------------

dmesg_mark

# No device argument at all.
echo "0 1024 rtier" | dmsetup create "${DM_PREFIX}noargs" >/dev/null 2>&1
rc=$?
assert_ne "constructor rejects a table with no device" "0" "$rc"
[ $rc -eq 0 ] && track_dm "${DM_PREFIX}noargs"

# A non-existent device.
echo "0 1024 rtier /dev/definitely-not-here /dev/zloop0" | \
	dmsetup create "${DM_PREFIX}nodev" >/dev/null 2>&1
rc=$?
assert_ne "constructor rejects a missing device" "0" "$rc"
[ $rc -eq 0 ] && track_dm "${DM_PREFIX}nodev"

# A single device is refused by the constructor (exactly two are required).
rc=$(try_ctr "${DM_PREFIX}onedev" "$ZDEV")
assert_ne "constructor rejects a single device" "0" "$rc"

# A lone regular (non-zoned) device is not a valid target.
REG=$(loop_create err-regular 128M) || REG=""
if [ -n "$REG" ]; then
	rc=$(try_ctr "${DM_PREFIX}regular" "$REG")
	assert_ne "constructor rejects a lone regular device" "0" "$rc"
else
	skip "lone regular device rejection" "could not create loop device"
fi

# Three devices are refused (regular + at most one zoned is supported).
ZDEV2=$(zloop_create 1 1024 64 4) || ZDEV2=""
if [ -n "$ZDEV2" ]; then
	rc=$(try_ctr "${DM_PREFIX}threedev" "$CACHE" "$ZDEV" "$ZDEV2")
	assert_ne "constructor rejects three devices" "0" "$rc"
else
	skip "three device rejection" "could not create a second zloop"
fi

# Two zoned devices are refused (the first must be regular).
if [ -n "$ZDEV2" ]; then
	rc=$(try_ctr "${DM_PREFIX}twozoned" "$ZDEV" "$ZDEV2")
	assert_ne "constructor rejects two zoned devices" "0" "$rc"
fi

assert_no_kernel_oops "malformed tables do not fault the kernel"
assert_true "no module reference leaked after malformed tables" wait_module_refcnt dm_rtier 0

# ---------------------------------------------------------------------------
# Table length is advisory
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ]; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	dmesg_mark
	# The constructor computes the target length from the chunk count and
	# overwrites whatever the table asked for, so an undersized request is
	# accepted and corrected rather than rejected.
	echo "0 1 rtier $CACHE $ZDEV" | dmsetup create "${DM_PREFIX}tiny" >/dev/null 2>&1
	rc=$?
	if [ $rc -eq 0 ]; then
		track_dm "${DM_PREFIX}tiny"
		ok "undersized table length is accepted"
		len=$(dmsetup table "${DM_PREFIX}tiny" | awk '{print $2}')
		[ "$len" -gt 1 ] \
			&& ok "constructor corrects the target length ($len)" \
			|| fail "constructor corrects the target length" "len=$len"
		dm_remove_safe "${DM_PREFIX}tiny"
	else
		fail "undersized table length is accepted" "rc=$rc"
	fi
	assert_no_kernel_oops "undersized table does not fault the kernel"
fi

# ---------------------------------------------------------------------------
# A corrupted primary super block must be recoverable from the secondary,
# even when the zoned device has fewer conventional zones than the regular
# device has emulated zones: the secondary search domain is the regular
# device, and bounding it with the SMR conventional zone count (a purely
# sequential SMR has zero) would either overrun the regular device or stop
# before reaching the real secondary super block.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ]; then
	ZC1=$(zloop_create 2 1024 64 1) || ZC1=""
	C2=$(loop_create t6-cache2 256M) || C2=""
	if [ -n "$ZC1" ] && [ -n "$C2" ]; then
		"$DMRADM" --format "$C2" "$ZC1" --force >/dev/null 2>&1
		# The primary super block is at device-local block 0 of the
		# regular device.
		dd if=/dev/urandom of="$C2" bs=4096 count=1 \
			conv=notrunc,fsync status=none

		dmesg_mark
		rc=$(try_ctr "${DM_PREFIX}seclookup" "$C2" "$ZC1")
		assert_eq "constructor recovers from the secondary super block" "0" "$rc"
		assert_no_kernel_oops "secondary lookup does not fault the kernel"
		[ "$rc" -eq 0 ] && dm_remove_safe "${DM_PREFIX}seclookup"
		assert_true "no module reference leaked after secondary lookup" wait_module_refcnt dm_rtier 0
		assert_true "check still passes after the recovery" \
			"$DMRADM" --check "$C2" "$ZC1"
		losetup -d "$C2" >/dev/null 2>&1
		rm -f "$SCRATCH_DIR/t6-cache2.img"
	else
		skip "secondary superblock lookup" "could not create test devices"
	fi
fi

# ---------------------------------------------------------------------------
# Secondary-SB lookup with a multi-zone metadata set (nr_meta_zones >= 2):
# the secondary super block then sits past the first metadata zone, and the
# lookup must advance the block and zone cursors in lockstep. Small zones
# (1 MiB) make the metadata span multiple zones on a small test device.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ]; then
	ZC4=$(zloop_create 4 256 1 4) || ZC4=""
	C4=$(loop_create t6-cache4 256M) || C4=""
	if [ -n "$ZC4" ] && [ -n "$C4" ]; then
		"$DMRADM" --format "$C4" "$ZC4" --force >/dev/null 2>&1
		# Sanity: the metadata must span more than one 1 MiB zone
		# (256 4 KiB blocks each); otherwise the off-by-one this
		# test guards is not exercised.
		nmeta=$(sb_nr_meta_blocks "$C4")
		assert_true "metadata spans multiple 1 MiB zones" \
			[ "$nmeta" -gt 256 ]
		dd if=/dev/urandom of="$C4" bs=4096 count=1 \
			conv=notrunc,fsync status=none

		dmesg_mark
		rc=$(try_ctr "${DM_PREFIX}bigmeta" "$C4" "$ZC4")
		assert_eq "constructor recovers the secondary SB across meta zones" "0" "$rc"
		assert_no_kernel_oops "multi-zone secondary lookup does not fault the kernel"
		[ "$rc" -eq 0 ] && dm_remove_safe "${DM_PREFIX}bigmeta"
		assert_true "no module reference leaked after multi-zone lookup" wait_module_refcnt dm_rtier 0
		losetup -d "$C4" >/dev/null 2>&1
		rm -f "$SCRATCH_DIR/t6-cache4.img"
	else
		skip "multi-zone secondary superblock lookup" \
			"could not create test devices"
	fi
fi

# ---------------------------------------------------------------------------
# A CRC-valid super block whose mapping table cannot hold the chunk
# mappings (nr_map_blocks < ceil(nr_chunks / 512)) would make
# rtier_load_mapping() write past its block array: the constructor must
# reject it cleanly.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ] && have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	python3 - "$CACHE" "$SECONDARY_OFF" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 36, 0)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}smallmap" "$CACHE" "$ZDEV")
	assert_ne "constructor rejects an undersized mapping table" "0" "$rc"
	assert_no_kernel_oops "an undersized mapping table does not fault the kernel"
	assert_true "no module reference leaked after a small map" wait_module_refcnt dm_rtier 0
	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "kernel reports the map block problem" "$log_kernel" \
		"map blocks"
else
	skip "undersized mapping table rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# A CRC-valid super block whose mapping table is LARGER than needed
# (nr_map_blocks > ceil(nr_chunks / 512)) would leave NULL holes in the
# map block array that rtier_ckpt_copy_map() dereferences unconditionally
# (ctr-context NULL deref). The constructor must reject it with the same
# equality check the tool applies and that nr_shadow_blocks already has.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ] && have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	python3 - "$CACHE" "$SECONDARY_OFF" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        nr_chunks = struct.unpack_from('<I', sb, 32)[0]
        nr_bitmap = struct.unpack_from('<I', sb, 40)[0]
        nr_shadow = struct.unpack_from('<I', sb, 120)[0]
        map_blocks = (nr_chunks + 511) // 512
        # Over-sized: more blocks than the chunk count needs. Keep
        # nr_meta_blocks consistent so the earlier metadata-block count
        # check does not reject first.
        struct.pack_into('<I', sb, 36, map_blocks + 4)
        struct.pack_into('<I', sb, 24,
                         1 + (map_blocks + 4) + nr_shadow + nr_bitmap)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}bigmap" "$CACHE" "$ZDEV")
	assert_ne "constructor rejects an oversized mapping table" "0" "$rc"
	assert_no_kernel_oops "an oversized mapping table does not fault the kernel"
	assert_true "no module reference leaked after an oversized map" wait_module_refcnt dm_rtier 0
	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "kernel reports the map block problem" "$log_kernel" \
		"map blocks"
else
	skip "oversized mapping table rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Non-4K-aligned BIOs are killed in the map function (DM_MAPIO_KILL):
# an unaligned sector offset or length must fail the I/O cleanly
# instead of corrupting the block accounting.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ]; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	rc=$(try_ctr "${DM_PREFIX}align" "$CACHE" "$ZDEV")
	assert_eq "alignment target starts" "0" "$rc"
	if [ "$rc" -eq 0 ]; then
		dmesg_mark
		# Direct I/O: the page cache would otherwise round the
		# unaligned request up to a whole page and the target
		# would never see a misaligned bio.
		dd if=/dev/zero of="/dev/mapper/${DM_PREFIX}align" \
			bs=512 count=1 seek=1 oflag=direct status=none 2>/dev/null
		assert_ne "an unaligned write is rejected" "0" "$?"
		dd if="/dev/mapper/${DM_PREFIX}align" of=/dev/null \
			bs=512 count=1 skip=1 iflag=direct status=none 2>/dev/null
		assert_ne "an unaligned read is rejected" "0" "$?"
		dd if=/dev/zero of="/dev/mapper/${DM_PREFIX}align" \
			bs=4096 count=8 seek=16 conv=fsync status=none 2>/dev/null
		assert_eq "an aligned write still works" "0" "$?"
		dd if="/dev/mapper/${DM_PREFIX}align" of=/dev/null \
			bs=4096 count=8 skip=16 status=none 2>/dev/null
		assert_eq "an aligned read still works" "0" "$?"
		assert_no_kernel_oops "unaligned BIOs do not fault the kernel"
		dm_remove_safe "${DM_PREFIX}align"
		CREATED_DM=()
	fi
fi

# ---------------------------------------------------------------------------
# A mapping entry pointing at a zone id beyond the device zone count
# must be rejected cleanly by rtier_load_mapping() (the same class as
# the undersized map: a bogus id would write wild zone pointers).
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ] && have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys

BLK = 4096
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Map block 0 sits right after the super block. Corrupt the same
    # block in BOTH metadata sets: with equal generations (fresh format)
    # the loader's tie branch only proceeds when the two sets are
    # byte-identical, so a single-set write would be refused there with
    # the tie message instead of reaching the mapping validation below.
    # This suite's geometry is fixed at 64MiB zones (zone_nr_blocks =
    # 16384) with the secondary set one zone after the primary.
    buf = bytearray(os.pread(fd, BLK, BLK))
    struct.pack_into('<I', buf, 0, 0x7ffffffe)
    assert os.pwrite(fd, bytes(buf), BLK) == BLK
    buf = bytearray(os.pread(fd, BLK, BLK * (16384 + 1)))
    struct.pack_into('<I', buf, 0, 0x7ffffffe)
    assert os.pwrite(fd, bytes(buf), BLK * (16384 + 1)) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}badzone" "$CACHE" "$ZDEV")
	assert_ne "constructor rejects a wild data zone id" "0" "$rc"
	assert_no_kernel_oops "a wild data zone id does not fault the kernel"
	assert_true "no module reference leaked after a wild zone id" wait_module_refcnt dm_rtier 0
	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "kernel reports the invalid zone id" "$log_kernel" \
		"invalid data zone ID"
else
	skip "wild data zone id rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# A CRC-valid super block whose 32-byte label field has no NUL byte (a
# foreign writer or crafted metadata) must be rejected cleanly: the loader
# must never run strlen() on the raw disk field - the fortified strlen()
# used to panic inside the constructor on the 33rd byte of the 32-byte
# object (module reference leak, reboot required). Both super blocks are
# patched so the rejection is the label validation, not a set mismatch.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ] && have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	python3 - "$CACHE" "$SECONDARY_OFF" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, secondary = sys.argv[1], int(sys.argv[2])
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        # Label field: 32 bytes right after the checksum (byte 48, as
        # the existing patchers above locate crc at 44). Fill it with
        # 32 non-zero bytes (no NUL) and recompute the super block CRC
        # so the block is otherwise perfectly valid.
        sb[48:80] = b'A' * 32
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}nulllbl" "$CACHE" "$ZDEV")
	assert_ne "constructor rejects a NUL-less label" "0" "$rc"
	assert_no_kernel_oops "a NUL-less label does not fault the kernel"
	assert_true "no module reference leaked after a NUL-less label" wait_module_refcnt dm_rtier 0
	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "kernel reports the NUL-less label" "$log_kernel" \
		"NUL-terminated"
	if "$DMRADM" --check "$CACHE" "$ZDEV" >/dev/null 2>&1; then
		fail "check rejects a NUL-less label"
	else
		ok "check rejects a NUL-less label"
	fi
else
	skip "NUL-less label rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# A relabel that crashed between its super block writes leaves a
# "primary new label / secondary + tertiary old label" state with equal
# generations. The constructor must not strand the target: the set whose
# label differs is healed by the load-time set recovery, and a stale
# tertiary label is tolerated (the uuid binding is authoritative; the
# label is a human-readable name relabel legitimately changes) - the
# target starts and the survivor label wins.
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ] && have_cmd python3; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label=orig >/dev/null 2>&1
	python3 - "$CACHE" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    # Patch only the primary super block (device block 0): simulate a
    # crash after the first of the two set writes of a relabel - the
    # secondary and tertiary still carry the old label.
    sb = bytearray(os.pread(fd, BLK, 0))
    sb[48:80] = b'newname'.ljust(32, b'\0')
    struct.pack_into('<I', sb, 44, 0)
    gen = struct.unpack_from('<Q', sb, 8)[0]
    struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
    assert os.pwrite(fd, bytes(sb), 0) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
	dmesg_mark
	rc=$(try_ctr "${DM_PREFIX}relabelcrash" "$CACHE" "$ZDEV")
	assert_eq "constructor loads after a half-written relabel" "0" "$rc"
	assert_no_kernel_oops "a half-written relabel does not fault the kernel"
	[ "$rc" -eq 0 ] && dm_remove_safe "${DM_PREFIX}relabelcrash"
	assert_true "no module reference leaked after a half-written relabel" wait_module_refcnt dm_rtier 0
	log_kernel=$(dmesg_since | grep -i 'rtier' || true)
	assert_contains "the loader tolerates the stale tertiary label" \
		"$log_kernel" "tolerated"
	# The load-time recovery healed the secondary from the primary,
	# so the survivor label is the new one.
	assert_eq "the half-written relabel converged to the new label" \
		"newname" "$(sb_label "$CACHE")"
else
	skip "half-written relabel loading" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# A tertiary super-block READ failure (the SMR device under a dm-flakey
# with error_reads armed) must be a clean ctor error, not a NULL deref:
# rtier_get_sb() frees and NULLs sb->mblk on the read error, and the ctor
# must not free it a second time (the second free dereferences NULL and
# would oops inside the constructor, leaking the module reference).
# ---------------------------------------------------------------------------

if [ -x "$DMRADM" ]; then
	ZC3=$(zloop_create 3 1024 64 4) || ZC3=""
	C3=$(loop_create t6-cache3 256M) || C3=""
	if [ -n "$ZC3" ] && [ -n "$C3" ]; then
		SMRFLK="${DM_PREFIX}tertflk"
		LSZ=$(blockdev --getsz "$ZC3")
		echo "0 $LSZ flakey $ZC3 0 1 0" | dmsetup create "$SMRFLK" \
			>/dev/null 2>&1 \
			|| { fail "create tertiary flakey stack"; }
		track_dm "$SMRFLK"
		"$DMRADM" --format "$C3" "/dev/mapper/$SMRFLK" --force \
			>/dev/null 2>&1
		# Arm error_reads (always down): the tertiary SB read from
		# the SMR now fails with -EIO at ctor time.
		echo "0 $LSZ flakey $ZC3 0 0 1 1 error_reads" | \
			dmsetup reload "$SMRFLK"
		dmsetup resume "$SMRFLK"
		sleep 1
		dmesg_mark
		rc=$(try_ctr "${DM_PREFIX}tertiary" "$C3" "/dev/mapper/$SMRFLK")
		assert_ne "constructor rejects a tertiary SB read failure" "0" "$rc"
		assert_no_kernel_oops "a tertiary SB read failure does not fault the kernel"
		assert_true "no module reference leaked after a tertiary read error" wait_module_refcnt dm_rtier 0
		log_kernel=$(dmesg_since | grep -i 'rtier' || true)
		assert_contains "kernel names the tertiary read failure" \
			"$log_kernel" "Read tertiary super block failed"
		# Disarm so the tracked flakey removal is clean.
		echo "0 $LSZ flakey $ZC3 0 1 0" | dmsetup reload "$SMRFLK"
		dmsetup resume "$SMRFLK"
	else
		skip "tertiary superblock read failure" \
			"could not create test devices"
	fi
fi

# ---------------------------------------------------------------------------
# The module must still be healthy after all of that
# ---------------------------------------------------------------------------

# Release everything created above before asserting on the reference count.
for d in "${CREATED_DM[@]:-}"; do
	[ -n "$d" ] && dm_remove_safe "$d"
done
CREATED_DM=()

assert_true "module refcount is zero at the end" wait_module_refcnt dm_rtier 0

if modprobe -r dm_rtier 2>/dev/null; then
	ok "module still unloads after every error path"
	modprobe dm-rtier 2>/dev/null || true
else
	fail "module still unloads after every error path" \
		"refcnt=$(module_refcnt dm_rtier); a leaked reference needs a reboot"
fi

# A working device must still come up afterwards, proving nothing was left
# in a broken state.
if [ -x "$DMRADM" ] && rtier_target_registered; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	rc=$(try_ctr "${DM_PREFIX}recovered" "$CACHE" "$ZDEV")
	assert_eq "a valid device still works after the error paths" "0" "$rc"
fi

# An unrecognized control message must be a clean error (three-piece
# discipline: clean report, no oops, refcount unchanged), not a fault.
if [ -x "$DMRADM" ] && rtier_target_registered && \
	dmsetup info "${DM_PREFIX}recovered" >/dev/null 2>&1; then
	before=$(module_refcnt dm_rtier)
	dmesg_mark
	dmsetup message "${DM_PREFIX}recovered" 0 bogus-command >/dev/null 2>&1
	assert_ne "an unrecognized message is rejected" "0" "$?"
	assert_no_kernel_oops "an unrecognized message does not fault the kernel"
	assert_true "no module reference leaked after an unrecognized message" \
		wait_module_refcnt dm_rtier "$before"
fi

print_summary "kernel error paths"
