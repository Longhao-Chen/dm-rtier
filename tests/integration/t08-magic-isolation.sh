#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Superblock magic isolation.
#
# dm-rtier uses magic 'RTIR' (0x52544952) where dm-zoned uses 'DZBD'
# (0x445a4244), so the two must refuse each other's metadata. This suite
# verifies the isolation in every direction that is safe to exercise.
#
# IMPORTANT: one direction is deliberately NOT tested. Loading the in-tree
# "zoned" target against dm-rtier metadata triggers an unfixed NULL pointer
# dereference in dm-zoned (see docs/upstream-issue-dm-zoned-null-deref.md),
# which oopses the kernel and permanently leaks a module reference, requiring
# a reboot. The equivalent check is performed against the fixed dm-rtier
# module instead.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "magic isolation"

if ! is_root; then
	skip "magic isolation tests" "requires root"; print_summary "magic isolation"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "magic isolation tests" "dmradm not built"; print_summary "magic isolation"; exit 0
fi
if ! have_zloop; then
	skip "magic isolation tests" "zloop unavailable"; print_summary "magic isolation"; exit 0
fi

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t8-cache 256M) || { fail "create cache device"; exit 1; }

RTIR_LE='\x52\x49\x54\x52'	# 0x52544952 stored little-endian
DZBD_LE='\x44\x42\x5a\x44'	# 0x445a4244 stored little-endian
SECONDARY_OFF=$((16384 * 4096))

# Patch the primary (cache block 0), secondary (cache block 16384) and
# tertiary (zoned block 0) superblock magic in one go.
patch_magic() {
	printf "$1" | dd of="$CACHE" bs=1 seek=0 count=4 \
		conv=notrunc,fsync status=none
	printf "$1" | dd of="$CACHE" bs=1 seek="$SECONDARY_OFF" count=4 \
		conv=notrunc,fsync status=none
	printf "$1" | dd of="$ZDEV" bs=1 seek=0 count=4 \
		conv=notrunc,fsync status=none
}

# ---------------------------------------------------------------------------
# dmradm writes and accepts its own magic
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
assert_eq "dmradm writes the RTIR magic" "RITR" "$(sb_magic_ascii "$CACHE")"
assert_true "dmradm accepts its own metadata" "$DMRADM" --check "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# dmradm rejects dm-zoned metadata
# ---------------------------------------------------------------------------

patch_magic "$DZBD_LE"
assert_eq "cache now carries the dm-zoned magic" "DBZD" "$(sb_magic_ascii "$CACHE")"

out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "dmradm rejects dm-zoned metadata" "0" "$rc"
assert_contains "dmradm reports the expected magic" "$out" "0x52544952"
assert_contains "dmradm reports no valid superblock" "$out" "uper block not found"
assert_ne "dmradm did not crash on foreign metadata" "139" "$rc"

out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "dmradm --start rejects dm-zoned metadata" "0" "$rc"

# ---------------------------------------------------------------------------
# The rtier target rejects dm-zoned metadata
# ---------------------------------------------------------------------------

modprobe dm-rtier 2>/dev/null || true
if rtier_target_registered; then
	dmesg_mark
	total=$(($(blockdev --getsz "$CACHE") + $(blockdev --getsz "$ZDEV")))
	echo "0 $total rtier $CACHE $ZDEV" | \
		dmsetup create "${DM_PREFIX}iso" >/dev/null 2>&1
	rc=$?
	[ $rc -eq 0 ] && track_dm "${DM_PREFIX}iso"

	assert_ne "rtier target rejects dm-zoned metadata" "0" "$rc"
	assert_no_kernel_oops "rejecting dm-zoned metadata does not fault the kernel"
	assert_true "no module reference leaked" wait_module_refcnt dm_rtier 0

	klog=$(dmesg_since | grep -i rtier || true)
	assert_contains "kernel reports the magic it wanted" "$klog" "0x52544952"
	assert_contains "kernel reports the magic it found" "$klog" "0x445a4244"
else
	skip "rtier target isolation" "rtier target not registered"
fi

# ---------------------------------------------------------------------------
# Round trip back to rtier metadata
# ---------------------------------------------------------------------------

patch_magic "$RTIR_LE"
assert_eq "magic restored to RTIR" "RITR" "$(sb_magic_ascii "$CACHE")"
assert_true "dmradm accepts the restored metadata" "$DMRADM" --check "$CACHE" "$ZDEV"

if rtier_target_registered; then
	if dm_create_rtier "${DM_PREFIX}iso2" "$CACHE" "$ZDEV"; then
		ok "rtier target accepts the restored metadata"
		dm_remove_safe "${DM_PREFIX}iso2"
		CREATED_DM=()
	else
		fail "rtier target accepts the restored metadata"
	fi
fi

# ---------------------------------------------------------------------------
# The real dm-zoned tool, if available, must also reject rtier metadata
# ---------------------------------------------------------------------------

if have_cmd dmzadm; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
	out=$(dmzadm --check "$ZDEV" 2>&1); rc=$?
	assert_ne "dmzadm rejects rtier metadata" "0" "$rc"
	assert_contains "dmzadm reports its own expected magic" "$out" "0x445a4244"
else
	skip "dmzadm cross-check" "dmzadm not installed"
fi

# ---------------------------------------------------------------------------
# The recovery checkpoint magic is isolated too
# ---------------------------------------------------------------------------
#
# The checkpoint super block lives in the same zone as the tertiary metadata
# super block, one block after it. Its magic must be distinct from both the
# rtier metadata magic and the dm-zoned one, so that a checkpoint can never be
# mistaken for a super block (or vice versa) by either project.

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}iso" \
	>/dev/null 2>&1
CKPT_MAGIC=$(dd if="$ZDEV" bs=4096 skip=1 count=1 iflag=direct 2>/dev/null | \
	od -A n -c -N 4 | tr -d ' \n')
assert_eq "the checkpoint slot carries the RTCK magic" "KCTR" "$CKPT_MAGIC"
assert_ne "the checkpoint magic differs from the metadata magic" "RITR" \
	"$CKPT_MAGIC"
assert_ne "the checkpoint magic differs from the dm-zoned magic" "DBZD" \
	"$CKPT_MAGIC"

# A checkpoint super block put where the tertiary super block belongs must be
# rejected: the two formats are not interchangeable.
dd if="$ZDEV" of="$SCRATCH_DIR/t8-tertiary.bin" bs=4096 count=1 \
	iflag=direct status=none
dd if="$ZDEV" of="$SCRATCH_DIR/t8-ckpt.bin" bs=4096 skip=1 count=1 \
	iflag=direct status=none
dd if="$SCRATCH_DIR/t8-ckpt.bin" of="$ZDEV" bs=4096 count=1 \
	oflag=direct conv=notrunc,fsync status=none

out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "a checkpoint is not accepted as a tertiary super block" "0" "$rc"
assert_contains "the tertiary check reports the magic mismatch" "$out" \
	"invalid magic"

dd if="$SCRATCH_DIR/t8-tertiary.bin" of="$ZDEV" bs=4096 count=1 \
	oflag=direct conv=notrunc,fsync status=none
assert_true "restoring the tertiary super block makes the device valid again" \
	"$DMRADM" --check "$CACHE" "$ZDEV"
rm -f "$SCRATCH_DIR/t8-tertiary.bin" "$SCRATCH_DIR/t8-ckpt.bin"

# ---------------------------------------------------------------------------
# Foreign metadata versions are refused cleanly
# ---------------------------------------------------------------------------
#
# dm-rtier restarts versioning at 1 (the first release format; the
# 1->2->3 bumps were internal pre-release churn, collapsed back to 1).
# Any on-disk version other than the current one must be refused, not
# interpreted, because the dzone_id and sb_block semantics differ.

# Patch the on-disk metadata version of the primary and secondary super blocks
# and fix up their CRCs, so that the version check is what rejects them rather
# than a CRC mismatch.
patch_version() {
	python3 - "$CACHE" "$1" "$SECONDARY_OFF" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev, version, secondary = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
fd = os.open(dev, os.O_RDWR)
try:
    for off in (0, secondary):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 4, version)
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
}

# Run the rejection checks against a patched on-disk version. The
# --check path and the --start path are different functions
# (dmr_check_sb vs dmr_load_sb) with different messages: both must
# refuse.
check_version_rejected() {
	local ver="$1"
	local name="$2"
	local out rc

	out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_ne "dmradm rejects version $ver metadata" "0" "$rc"
	assert_contains "dmradm reports the version mismatch" "$out" \
		"invalid version"
	assert_not_contains "the version is rejected before any CRC complaint" \
		"$out" "invalid crc"
	assert_ne "dmradm did not crash on a foreign version" "139" "$rc"

	out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_ne "dmradm --start rejects version $ver metadata" "0" "$rc"
	assert_contains "the start refusal reports the version" "$out" \
		"invalid metadata version"

	if rtier_target_registered; then
		dmesg_mark
		total=$(($(blockdev --getsz "$CACHE") + $(blockdev --getsz "$ZDEV")))
		echo "0 $total rtier $CACHE $ZDEV" | \
			dmsetup create "${DM_PREFIX}${name}" >/dev/null 2>&1
		rc=$?
		[ $rc -eq 0 ] && track_dm "${DM_PREFIX}${name}"
		assert_ne "the rtier target rejects version $ver metadata" "0" "$rc"
		assert_no_kernel_oops "rejecting a foreign version does not fault the kernel"
		assert_true "no module reference leaked on a foreign version" wait_module_refcnt dm_rtier 0
		klog=$(dmesg_since | grep -i rtier || true)
		assert_contains "the kernel reports the unsupported version" "$klog" \
			"version"
	fi
}

# A CRC-damaged primary super block must refuse --start (the same
# load path the start operation uses; only --check runs
# dmr_check_sb).
start_crc_rejected() {
	local out rc

	out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
	assert_ne "dmradm --start rejects a CRC-damaged superblock" "0" "$rc"
	assert_contains "the start refusal reports the CRC error" "$out" \
		"invalid crc"
}

if have_cmd python3; then
	patch_version 2; rc=$?
	assert_eq "the version patch for 2 succeeds" "0" "$rc"
	[ "$rc" -eq 0 ] && check_version_rejected 2 iso3
	patch_version 4; rc=$?
	assert_eq "the version patch for 4 succeeds" "0" "$rc"
	[ "$rc" -eq 0 ] && check_version_rejected 4 iso4

	# Restore the valid version, then damage only the primary CRC:
	# --start must refuse on the CRC alone.
	patch_version 1; rc=$?
	assert_eq "the version patch back to 1 succeeds" "0" "$rc"
	[ "$rc" -eq 0 ] || exit 1
	printf 'crc-broken' | dd of="$CACHE" bs=1 count=10 seek=44 \
		conv=notrunc,fsync status=none
	start_crc_rejected
else
	skip "foreign metadata version rejection" "python3 unavailable"
fi

# ---------------------------------------------------------------------------
# Documented, deliberately skipped test
# ---------------------------------------------------------------------------

skip "in-tree zoned target against rtier metadata" \
	"would oops the kernel via an unfixed dm-zoned NULL deref; see docs/upstream-issue-dm-zoned-null-deref.md"

print_summary "magic isolation"
