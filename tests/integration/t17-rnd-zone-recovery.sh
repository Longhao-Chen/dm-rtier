#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Recovery of a chunk mapped to an SMR software sequential zone (the former
# conventional data zone, now RTIER_SEQ_SOFT).
#
# With the software-sequential reclassification, an SMR conventional zone
# other than zone 0 is a sequential data zone: a chunk lands on it when
# reclaim runs out of hardware sequential zones (the sequential list now
# includes the software sequential zone). This suite forces that state with
# a cramped geometry, writes enough data to consume the hardware sequential
# zone and the software sequential zone, then destroys the SSD and recovers.
#
# Two things are asserted:
#   1. The recovery rebuilds the software sequential zone with a "whole zone
#      valid" bitmap (recovery reads no bitmap - the SSD died, and the
#      checkpoint mirrors map + shadow only), and the data survives byte for
#      byte.
#   2. "dmradm --check" does not false-positive on that zone: the software
#      sequential zone's wp is rebuilt from its bitmap (highest valid + 1),
#      so a healthy mapped zone reports no "valid after wp" error.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "software sequential zone recovery"

if ! is_root; then
	skip "software sequential zone recovery" "requires root"; print_summary "software sequential zone recovery"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "software sequential zone recovery" "dmradm not built"; print_summary "software sequential zone recovery"; exit 0
fi
if ! have_zloop; then
	skip "software sequential zone recovery" "zloop unavailable"; print_summary "software sequential zone recovery"; exit 0
fi

DM="${DM_PREFIX}softr"
DATA_MB=192
DATA_IMG="$SCRATCH_DIR/softr-data.bin"
READ_IMG="$SCRATCH_DIR/softr-read.bin"

dmesg_mark

seq_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ sequential)'; }


# SMR: 256 MiB, 64 MiB zones, conv_zones=2 -> zone 0 tertiary, zone 1
# software sequential, zones 2-3 hardware sequential. --seq=1 leaves one
# free + one reserved hardware sequential zone; three chunks of data consume
# the hardware sequential zone then the software sequential zone.
ZDEV=$(zloop_create 0 256 64 2) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create softr-cache 256M) || { fail "create cache device"; exit 1; }

assert_true "format the target" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" --seq=1
assert_true "start the target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

set_target_param "$DM" reclaim_cache_free_hwm 0

# ---------------------------------------------------------------------------
# Force a chunk onto the SMR software sequential zone
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM_BEFORE=$(sha256sum "$DATA_IMG" | awk '{print $1}')
dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" \
	conv=fsync status=none

reclaim_settle_seq "$DM"

# The payload (3 chunks) consumes the hardware sequential zone and the
# software sequential zone: free seq drops to 0.
assert_eq "reclaim consumed the sequential zones (incl. software seq)" "0" \
	"$(seq_free "$DM")"

assert_true "checkpoint the mapping" dmsetup message "$DM" 0 ckpt
assert_true "stop the target" "$DMRADM" --stop "$CACHE" "$ZDEV"
CREATED_DM=()

# Sanity: the pre-recovery metadata is clean (the software sequential zone's
# bitmap-rebuilt wp must not produce a "valid after wp" false positive).
out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check is clean before the recovery" "0" "$rc"
assert_not_contains "check does not flag the software sequential zone" "$out" \
	"valid after zone wp block"

# ---------------------------------------------------------------------------
# Destroy the SSD and recover
# ---------------------------------------------------------------------------

losetup -d "$CACHE" || fail "detach the SSD"
rm -f "$SCRATCH_DIR/softr-cache.img"
CACHE=""

NEW_CACHE=$(loop_create softr-newcache 256M) || \
	{ fail "create replacement SSD"; exit 1; }

assert_true "recover onto the replacement SSD" \
	"$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force

out=$("$DMRADM" --check "$NEW_CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check is clean after the recovery" "0" "$rc"
assert_not_contains "check does not flag the recovered software sequential zone" \
	"$out" "valid after zone wp block"

assert_true "start the recovered target" \
	"$DMRADM" --start "$NEW_CACHE" "$ZDEV"
track_dm "$DM"

dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" status=none
SUM_AFTER=$(sha256sum "$READ_IMG" | awk '{print $1}')
assert_eq "the ${DATA_MB}MiB survived, including the software-sequential-zone chunk" \
	"$SUM_BEFORE" "$SUM_AFTER"

assert_true "stop the recovered target" "$DMRADM" --stop "$NEW_CACHE" "$ZDEV"
CREATED_DM=()

rm -f "$READ_IMG" "$DATA_IMG"

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the software sequential zone recovery test"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "software sequential zone recovery"
