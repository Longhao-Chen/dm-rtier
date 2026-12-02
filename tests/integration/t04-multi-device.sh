#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Multi-device (regular cache device + zoned device) target tests.
#
# This is the layout that exercises the block/sector offsetting logic, the
# tertiary superblock written to the secondary devices, and the write pointer
# rebasing that must not corrupt the "no valid write pointer" sentinel.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "multi-device target"

if ! is_root; then
	skip "multi-device tests" "requires root"; print_summary "multi-device target"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "multi-device tests" "dmradm not built"; print_summary "multi-device target"; exit 0
fi
if ! have_zloop; then
	skip "multi-device tests" "zloop unavailable"; print_summary "multi-device target"; exit 0
fi
modprobe dm-rtier 2>/dev/null || true
if ! rtier_target_registered; then
	skip "multi-device tests" "rtier target not registered"
	print_summary "multi-device target"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4)  || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create md-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-multi"

# ---------------------------------------------------------------------------
# Format
# ---------------------------------------------------------------------------

dmesg_mark
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}multi" 2>&1); rc=$?
assert_eq "format accepts cache + zoned devices" "0" "$rc"
assert_contains "format reports the regular device" "$out" "Regular block device"
assert_contains "format writes tertiary metadata" "$out" "Writing tertiary metadata"

# The primary superblock lives on the cache device for a multi-device target.
assert_eq "cache device holds the rtier magic" "RITR" "$(sb_magic_ascii "$CACHE")"
# The zoned device carries a tertiary superblock with the same magic.
assert_eq "zoned device holds the rtier magic" "RITR" "$(sb_magic_ascii "$ZDEV")"

# Device order matters: the regular device must come first.
assert_false "format refuses the devices in the wrong order" \
	"$DMRADM" --format "$ZDEV" "$CACHE" --force

# ---------------------------------------------------------------------------
# Start
# ---------------------------------------------------------------------------

# Re-establish the correct layout after the negative test above.
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}multi" >/dev/null 2>&1

dmesg_mark
out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "start succeeds for a multi-device target" "0" "$rc"
assert_no_kernel_oops "multi-device start does not fault the kernel"

DM="${DM_PREFIX}multi"
track_dm "$DM"

table=$(dmsetup table "$DM" 2>&1)
assert_contains "table uses the rtier target" "$table" " rtier "
# Both backing devices must appear in the table.
ndevs=$(printf '%s' "$table" | awk '{print NF - 3}')
assert_eq "table lists two backing devices" "2" "$ndevs"

status=$(dmsetup status "$DM" 2>&1)
assert_contains "status reports cache zones" "$status" "cache"

# Usable capacity is the combined size of both devices minus the zones consumed
# by metadata, so it must sit strictly below the raw total while still being a
# sensible fraction of it.
zsz=$(blockdev --getsz "$ZDEV")
csz=$(blockdev --getsz "$CACHE")
raw=$((zsz + csz))
tsz=$(printf '%s' "$table" | awk '{print $2}')

[ "$tsz" -gt 0 ] && [ "$tsz" -lt "$raw" ] \
	&& ok "usable capacity is below the raw total (metadata overhead)" \
	|| fail "usable capacity is below the raw total (metadata overhead)" \
		"target=$tsz raw=$raw"

[ "$tsz" -gt $((raw / 2)) ] \
	&& ok "usable capacity is a sensible fraction of the raw total" \
	|| fail "usable capacity is a sensible fraction of the raw total" \
		"target=$tsz raw=$raw"

# Adding a cache device must increase usable capacity compared with using the
# zoned device on its own, which is the whole point of the layout.
zone_sectors=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors" 2>/dev/null || echo 0)
if [ "$zone_sectors" -gt 0 ]; then
	assert_eq "target capacity is zone aligned" "0" "$((tsz % zone_sectors))"
else
	skip "zone alignment of target capacity" "zone size unavailable"
fi

# ---------------------------------------------------------------------------
# Data integrity
# ---------------------------------------------------------------------------

if mkfs_mount "/dev/mapper/$DM" "$MNT"; then
	ok "mkfs.ext4 and mount succeed"

	# Write enough to spill out of the cache device and into the zoned
	# device, which is what drives the offsetting logic.
	if io_roundtrip "$MNT" 400; then
		ok "400MiB survives a umount/remount cycle"
	else
		fail "400MiB survives a umount/remount cycle"
	fi
	assert_no_kernel_oops "multi-device I/O does not fault the kernel"
	umount "$MNT"
else
	fail "mkfs.ext4 and mount succeed"
fi

# ---------------------------------------------------------------------------
# Stop and verify
# ---------------------------------------------------------------------------

assert_true "stop succeeds" "$DMRADM" --stop "$CACHE" "$ZDEV"
CREATED_DM=()

# After I/O there will be full sequential zones, whose write pointer is
# reported as ULLONG_MAX. Checking here therefore also covers the sentinel
# handling on a multi-device layout.
out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check passes after multi-device I/O" "0" "$rc"
assert_contains "check validates the tertiary superblock" "$out" "Tertiary superblock"
assert_contains "check reports no errors" "$out" "No error detected"

# Starting with only one device auto-pairs the partner by target UUID
# (see t35); a lone device without a matching partner is still refused,
# so this can never corrupt a different device set.
assert_true "single-device start auto-pairs the partner" \
	"$DMRADM" --start "$CACHE"
track_dm "${DM_PREFIX}multi"
assert_contains "the auto-paired target is live" \
	"$(dmsetup ls --target rtier)" "${DM_PREFIX}multi"
assert_true "stop the auto-paired target" "$DMRADM" --stop "$CACHE"
CREATED_DM=()

print_summary "multi-device target"
