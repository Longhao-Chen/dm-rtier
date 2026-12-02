#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Single-device auto-pairing: --start/--stop/--status accept one device and
# locate the partner by matching the dm-rtier target UUID stored at block 0
# of both devices (the SSD primary superblock and the SMR tertiary
# superblock). Two-device invocations keep working unchanged.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "single-device auto-pairing"

if ! is_root; then
	skip "single-device auto-pairing" "requires root"; print_summary "single-device auto-pairing"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "single-device auto-pairing" "dmradm not built"; print_summary "single-device auto-pairing"; exit 0
fi
if ! have_zloop; then
	skip "single-device auto-pairing" "zloop unavailable"; print_summary "single-device auto-pairing"; exit 0
fi

dmesg_mark

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create autopair-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}ap"

assert_true "format (two devices)" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"

# ---------------------------------------------------------------------------
# 1. Two-device start/stop still works.
# ---------------------------------------------------------------------------
assert_true "start with two devices" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
assert_contains "two-device start created the target" \
	"$(dmsetup ls --target rtier)" "$DM"
assert_true "stop with two devices" "$DMRADM" --stop "$CACHE" "$ZDEV"
CREATED_DM=()

# ---------------------------------------------------------------------------
# 2. SSD-only start auto-pairs the SMR; SMR-only stop finds the holder.
# ---------------------------------------------------------------------------
assert_true "start with only the SSD" "$DMRADM" --start "$CACHE"
track_dm "$DM"
assert_contains "SSD-only start created the target" \
	"$(dmsetup ls --target rtier)" "$DM"
assert_true "status with only the SMR" "$DMRADM" --status "$ZDEV" >/dev/null
assert_true "stop with only the SMR" "$DMRADM" --stop "$ZDEV"
CREATED_DM=()

# ---------------------------------------------------------------------------
# 3. SMR-only start auto-pairs the SSD; SSD-only stop finds the holder.
# ---------------------------------------------------------------------------
assert_true "start with only the SMR" "$DMRADM" --start "$ZDEV"
track_dm "$DM"
assert_contains "SMR-only start created the target" \
	"$(dmsetup ls --target rtier)" "$DM"
assert_true "status with only the SSD" "$DMRADM" --status "$CACHE" >/dev/null
assert_true "stop with only the SSD" "$DMRADM" --stop "$CACHE"
CREATED_DM=()

# ---------------------------------------------------------------------------
# 4. A device that is not dm-rtier formatted reports no partner cleanly.
# ---------------------------------------------------------------------------
EMPTY=$(loop_create autopair-empty 256M)
out=$("$DMRADM" --start "$EMPTY" 2>&1); rc=$?
assert_ne "a non-dm-rtier device is rejected" "0" "$rc"
assert_contains "the rejection names the missing partner" "$out" \
	"no partner device found"

assert_no_kernel_oops "single-device auto-pairing does not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

cleanup_tracked
print_summary "single-device auto-pairing"
