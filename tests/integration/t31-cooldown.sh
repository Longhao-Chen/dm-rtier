#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Per-chunk migration cooldown: a chunk demoted
# to the SMR must not be promoted back within the cooldown window. This
# suite uses the debug cooldown override (migrate_debug_cooldown_secs)
# to stretch the window to 120 s while keeping a 5 s scan period, so
# the reclaim demotion's 11 s idle settle fits well inside the window
# and the "just-demoted chunk is skipped" scenario is deterministic.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "migration cooldown"

if ! is_root; then
	skip "cooldown" "requires root"; print_summary "cooldown"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "cooldown" "dmradm not built"; print_summary "cooldown"; exit 0
fi
if ! have_zloop; then
	skip "cooldown" "zloop unavailable"; print_summary "cooldown"; exit 0
fi

DM="${DM_PREFIX}cool"
HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
PERIOD_P="/sys/module/dm_rtier/parameters/tier_heat_age_period"
MIN_P="/sys/module/dm_rtier/parameters/tier_promote_heat_min"
COOL_P="/sys/module/dm_rtier/parameters/migrate_debug_cooldown_secs"
C2=2	# middle chunk: probe-safe (see t24 determinism notes)

dmesg_mark

ZDEV=$(zloop_create 0 2048 64 4) || \
	{ fail "create zoned device"; print_summary "cooldown"; exit 1; }
CACHE=$(loop_create cool-cache 640M) || \
	{ fail "create cache device"; print_summary "cooldown"; exit 1; }

# Pin the scan period + heat min + the debug cooldown override before
# the first --start (the scan arms its timer and reads these at ctr).
set_module_param "$PERIOD_P" 5
set_module_param "$MIN_P" 1
set_module_param "$COOL_P" 120

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || { fail "format"; print_summary "cooldown"; exit 1; }
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 \
	|| { fail "start"; print_summary "cooldown"; exit 1; }
track_dm "$DM"

cache_free()  { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }

migrate_field() {
	"$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>/dev/null | \
		sed -n 's/.*cooldown-skip \([0-9]*\).*/\1/p' | head -1
}
moved_field() {
	"$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>/dev/null | \
		sed -n 's/.*migrate: promoted \([0-9]*\).*/\1/p' | head -1
}

# Demote chunk C2 to the SMR (hwm 0: reclaim always), then wait for the
# demotion to land so the OUT record is on the clock.
set_target_param "$DM" reclaim_cache_free_hwm 0
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 30); do
	[ "$(cache_free "$DM")" -ge 5 ] && break
	sleep 1
done

# Drop the free ratio back into the in-band window [20,30) so the scan
# takes the swap branch: fill six chunks, leaving 2 of 8 free (25%).
# The band must be reachable: with promote_hwm=30 the band is 10 points
# wide, so a cache of <= 6 data zones (>= 16.7% per zone) has no free
# count inside it. 640M gives 8 data zones, so 2 free = 25% lands in
# the band.
set_target_param "$DM" reclaim_cache_free_hwm 20
for _c in 0 1 3 4 5 6; do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
		seek=$((_c * 64)) conv=fsync status=none
done
sync

# Re-heat the just-demoted chunk: a couple of reads give heat >= 2, so
# the scan's halving leaves it at >= 1 (the candidate threshold). Every
# scan within the 120 s cooldown window must skip it.
for _r in $(seq 1 4); do
	dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 \
		skip=$((C2 * 16384)) status=none
done

for _i in $(seq 1 8); do
	[ "$(migrate_field "$DM")" -ge 1 ] 2>/dev/null && break
	sleep 1
done
assert_true "the swap skips a just-demoted chunk (cooldown-skip >= 1)" \
	[ "$(migrate_field "$DM")" -ge 1 ]

# The chunk is still not promoted while the window holds.
assert_eq "the just-demoted chunk is not promoted in the window" "0" \
	"$(moved_field "$DM")"

cleanup_tracked
assert_no_kernel_oops "no kernel oops during the cooldown tests"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "cooldown"
