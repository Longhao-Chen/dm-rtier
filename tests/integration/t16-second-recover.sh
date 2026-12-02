#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Second failure on a differently sized SSD (test gap #10).
#
# Recovering twice, onto successively larger replacement devices, exercises the
# geometry recomputation end to end. With the zoned device placed first, SMR
# data zone ids are stable and never shift when the SSD is resized, so the
# recovery keeps them verbatim regardless of the checkpoint's nr_cache_zones.
# The key subtleties:
#
#  * "dmsetup message ckpt" after --start must rewrite the SMR checkpoint with
#    the *new* nr_cache_zones, so that a later dump reflects the refreshed SSD
#    geometry. Both slots must end up carrying the new value.
#  * A control group that skips --start must still recover correctly: the
#    checkpoint then keeps the original nr_cache_zones, which is informational
#    only and does not affect the recovery.
#
# In both cases the checksum of data migrated to the SMR must survive.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "second recovery"

if ! is_root; then
	skip "second recovery" "requires root"; print_summary "second recovery"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "second recovery" "dmradm not built"; print_summary "second recovery"; exit 0
fi
if ! have_zloop; then
	skip "second recovery" "zloop unavailable"; print_summary "second recovery"; exit 0
fi

DM="${DM_PREFIX}sec"
DATA_MB=64
DATA_IMG="$SCRATCH_DIR/sec-data.bin"
READ_IMG="$SCRATCH_DIR/sec-read.bin"

dmesg_mark

# The tiering gate (reclaim_cache_free_hwm, default 20) would block the
# idle reclaim the flows below rely on: pin the legacy behaviour
# (0 = gate disabled). This must happen at the top level of the suite:
# the flows run through command substitution, where a set_module_param
# restore record would die with the subshell while the sysfs write
# survives - a guaranteed leak into later suites.
modprobe dm-rtier 2>/dev/null || true
set_module_param /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 0

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }
ckpt_gen()   { dmsetup status "$1" 2>/dev/null | grep -oP 'ckpt \S+ gen \K\d+'; }


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

# nr_cache_zones recorded in a checkpoint slot super block (offset 40).
slot_nr_cache_zones() {
	local block="$1"
	dd if="$ZDEV" bs=4096 skip="$block" count=1 iflag=direct 2>/dev/null | \
		od -A n -j 40 -N 4 -t u4 | tr -d ' '
}

# Read the nr_cache_zones of both slots.
both_slot_cache_zones() {
	local nr_map_blocks nr_shadow_blocks slot_a slot_b
	nr_map_blocks=$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_map_blocks \K\d+')
	nr_shadow_blocks=$("$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_shadow_blocks \K\d+')
	slot_a=$(slot_nr_cache_zones 1)
	# slot B position: 1 (tertiary) + slot A size.
	slot_b=$(slot_nr_cache_zones $((2 + nr_map_blocks + nr_shadow_blocks +
		(nr_map_blocks + nr_shadow_blocks + 1023) / 1024)))
	echo "$slot_a $slot_b"
}

# Full flow: build on 256 MiB, recover onto 512 MiB (optionally --start +
# ckpt), then onto 1024 MiB, and verify the migrated data survives. Echoes the
# two slot nr_cache_zones after the intermediate step.
second_recover_flow() {
	local do_start="$1"
	local cache new1 new2 out rc sum slots

	cache=$(loop_create sec-cache 256M) || return 1
	"$DMRADM" --format "$cache" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$cache" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"

	dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" \
		conv=fsync status=none
	reclaim_settle "$DM"
	dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
	dmr_stop "$cache" "$ZDEV"
	CREATED_DM=()
	losetup -d "$cache" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/sec-cache.img"

	# First replacement: 512 MiB.
	new1=$(loop_create sec-new1 512M) || return 1
	out=$("$DMRADM" --recover-from-smr "$new1" "$ZDEV" --force 2>&1)
	[ $? -eq 0 ] || { printf '%s\n' "$out" >&2; return 1; }

	if [ "$do_start" = yes ]; then
		"$DMRADM" --start "$new1" "$ZDEV" >/dev/null 2>&1 || return 1
		track_dm "$DM"
		# Synchronous checkpoint: rewrites both slots with the new
		# geometry after the mount-time fixup already wrote one.
		dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
		dmr_stop "$new1" "$ZDEV"
		CREATED_DM=()
	fi
	losetup -d "$new1" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/sec-new1.img"

	slots=$(both_slot_cache_zones)

	# Second replacement: 1024 MiB.
	new2=$(loop_create sec-new2 1024M) || return 1
	out=$("$DMRADM" --recover-from-smr "$new2" "$ZDEV" --force 2>&1)
	[ $? -eq 0 ] || { printf '%s\n' "$out" >&2; return 1; }
	"$DMRADM" --start "$new2" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"

	dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" \
		status=none
	sum=$(sha256sum "$READ_IMG" | awk '{print $1}')
	rm -f "$READ_IMG"

	dmr_stop "$new2" "$ZDEV"
	CREATED_DM=()
	losetup -d "$new2" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/sec-new2.img"

	echo "$sum $slots"
}

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM=$(sha256sum "$DATA_IMG" | awk '{print $1}')

# ---------------------------------------------------------------------------
# Case 1: --start after the first recovery (checkpoint geometry refreshed)
# ---------------------------------------------------------------------------

result=$(second_recover_flow yes) || fail "second-recovery flow (with --start)"
GOT_SUM=$(echo "$result" | awk '{print $1}')
SLOT_A=$(echo "$result" | awk '{print $2}')
SLOT_B=$(echo "$result" | awk '{print $3}')

assert_eq "the data survives two recoveries onto larger devices" \
	"$SUM" "$GOT_SUM"
# 256 MiB -> 4 cache zones, 512 MiB -> 8. After --start + ckpt, both slots
# must carry the 512 MiB value, proving the geometry fixup took effect.
assert_eq "slot A records the refreshed geometry (8 cache zones)" "8" "$SLOT_A"
assert_eq "slot B records the refreshed geometry (8 cache zones)" "8" "$SLOT_B"

# ---------------------------------------------------------------------------
# Case 2 (control): no --start after the first recovery (checkpoint stays stale)
# ---------------------------------------------------------------------------

result=$(second_recover_flow no) || fail "second-recovery flow (no --start)"
GOT_SUM=$(echo "$result" | awk '{print $1}')
SLOT_A=$(echo "$result" | awk '{print $2}')
SLOT_B=$(echo "$result" | awk '{print $3}')

assert_eq "the stale-geometry checkpoint still recovers correctly" \
	"$SUM" "$GOT_SUM"
# Without --start the checkpoint keeps the original 256 MiB geometry (4 zones),
# which is informational only: the second recovery still recovers correctly.
assert_eq "slot A keeps the original geometry (4 cache zones)" "4" "$SLOT_A"
assert_eq "slot B keeps the original geometry (4 cache zones)" "4" "$SLOT_B"

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the second-recovery test"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "second recovery"
