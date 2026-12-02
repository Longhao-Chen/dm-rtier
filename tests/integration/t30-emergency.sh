#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Emergency mode (migrate_emergency_free_hwm): below the threshold the
# migrate status reports "emergency yes" and the fast reclaim goes
# full-throttle. This suite checks the
# deterministic observable - the emergency state reporting - and the
# module-parameter restore discipline. The full-throttle reclaim path
# itself is timing-bound and covered structurally by the t22 reclaim
# suites; here we only assert the state that flips deterministically.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "emergency mode"

if ! is_root; then
	skip "emergency mode" "requires root"; print_summary "emergency mode"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "emergency mode" "dmradm not built"; print_summary "emergency mode"; exit 0
fi
if ! have_zloop; then
	skip "emergency mode" "zloop unavailable"; print_summary "emergency mode"; exit 0
fi

DM="${DM_PREFIX}emerg"
EMERG_P="/sys/module/dm_rtier/parameters/migrate_emergency_free_hwm"
HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"

dmesg_mark

ZDEV=$(zloop_create 0 2048 64 4) || \
	{ fail "create zoned device"; print_summary "emergency mode"; exit 1; }
CACHE=$(loop_create emerg-cache 512M) || \
	{ fail "create cache device"; print_summary "emergency mode"; exit 1; }

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || { fail "format"; print_summary "emergency mode"; exit 1; }
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 \
	|| { fail "start"; print_summary "emergency mode"; exit 1; }
track_dm "$DM"

# Pin the emergency threshold high (90) so a single 64 MiB fill drops
# the free ratio below it, and pin the reclaim gate at 100 (never
# reclaims) so the free level stays put for the deterministic read.
set_target_param "$DM" migrate_emergency_free_hwm 90
set_target_param "$DM" reclaim_cache_free_hwm 100

migrate_status() {
	"$DMRADM" --status "$CACHE" "$ZDEV" --legacy 2>/dev/null | grep 'migrate:' || true
}

# Empty cache (6/6 usable zones free = 100%) is not emergency.
assert_contains "empty cache reports emergency no" "$(migrate_status)" \
	"emergency no"

# Fill one 64 MiB chunk: 5/6 = 83% free, below the 90 threshold.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 conv=fsync status=none
sync
assert_contains "filled cache reports emergency yes" "$(migrate_status)" \
	"emergency yes"

# Tear down the target before the health checks: the module refcount
# only drops to zero once the DM target is gone.
cleanup_tracked

assert_no_kernel_oops "no kernel oops during the emergency tests"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "emergency mode"
