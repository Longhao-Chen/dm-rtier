#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Flush-path performance baseline for the recovery checkpoint mirror (gap #6).
#
# A checkpoint snapshots the committed map under the metadata locks and
# writes it, including the capacity-device barriers, outside those locks.
# With ckpt_interval_ms=0, every committed map change can queue a snapshot.
#
# This suite measures the cost of that worst case directly and compares the
# same write workload with the mirror enabled vs disabled. The thresholds are
# deliberately generous: the point is to catch a catastrophic regression
# (e.g. a checkpoint write that blocks for seconds, or a per-block serial
# write) rather than to benchmark the exact cost.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "flush performance"

if ! is_root; then
	skip "flush performance" "requires root"; print_summary "flush performance"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "flush performance" "dmradm not built"; print_summary "flush performance"; exit 0
fi
if ! have_zloop; then
	skip "flush performance" "zloop unavailable"; print_summary "flush performance"; exit 0
fi

DM="${DM_PREFIX}perf"

CKPT_INTERVAL_SAVED=$(cat /sys/module/dm_rtier/parameters/ckpt_interval_ms 2>/dev/null)
CKPT_DISABLE_SAVED=$(cat /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null)
restore_ckpt_params() {
	echo "${CKPT_INTERVAL_SAVED:-60000}" \
		> /sys/module/dm_rtier/parameters/ckpt_interval_ms 2>/dev/null || true
	echo "${CKPT_DISABLE_SAVED:-0}" \
		> /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null || true
}
trap 'restore_ckpt_params; common_cleanup' EXIT

# Elapsed milliseconds of a command.
elapsed_ms() {
	local start end
	start=$(date +%s%N)
	"$@" >/dev/null 2>&1
	end=$(date +%s%N)
	echo $(( (end - start) / 1000000 ))
}

dmesg_mark

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create perf-cache 512M) || { fail "create cache device"; exit 1; }

assert_true "format the target" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start the target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

assert_eq "checkpoint mirroring is enabled" "on" \
	"$(dmsetup status "$DM" | grep -oP 'ckpt \K(on|off)')"

# ---------------------------------------------------------------------------
# Direct cost of a synchronous checkpoint write
# ---------------------------------------------------------------------------

# No throttle: the worst case for the flush path. Per-target:
# the running target froze the module-parameter defaults at ctr, so this
# must go through the message channel, not sysfs.
set_target_param "$DM" ckpt_interval_ms 0

CKPT_MS1=$(elapsed_ms dmsetup message "$DM" 0 ckpt)
CKPT_MS2=$(elapsed_ms dmsetup message "$DM" 0 ckpt)
CKPT_MS3=$(elapsed_ms dmsetup message "$DM" 0 ckpt)
log_info "synchronous checkpoint write latency: ${CKPT_MS1} ${CKPT_MS2} ${CKPT_MS3} ms"

# A checkpoint write must complete in well under a second on this test device;
# anything in the multi-second range is the "HDD seek on the flush path"
# regression the throttle exists to prevent.
for ms in "$CKPT_MS1" "$CKPT_MS2" "$CKPT_MS3"; do
	assert_true "a checkpoint write completes quickly (${ms} ms)" \
		[ "$ms" -lt 5000 ]
done

# ---------------------------------------------------------------------------
# Write workload, mirror enabled (interval 0) vs disabled
# ---------------------------------------------------------------------------

# A write-and-fsync workload dirties the mapping table, so each metadata flush
# also writes a checkpoint while the mirror is enabled with interval 0.
WRITE_CMD=(dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
	oflag=direct conv=fsync status=none)

ON_MS=$(elapsed_ms "${WRITE_CMD[@]}")
log_info "64 MiB write+fsync with mirror on (interval 0): ${ON_MS} ms"

set_target_param "$DM" ckpt_disable 1
assert_eq "the mirror is off" "off" \
	"$(dmsetup status "$DM" | grep -oP 'ckpt \K(on|off)')"

OFF_MS=$(elapsed_ms "${WRITE_CMD[@]}")
log_info "64 MiB write+fsync with mirror off: ${OFF_MS} ms"

restore_ckpt_params

assert_true "the baseline workload actually ran" [ "$OFF_MS" -gt 0 ]

# The mirror adds one small SMR write plus a cache flush per metadata flush;
# the throttle keeps it rare in practice. Reject only a pathological
# regression (the workload taking an order of magnitude longer, or the
# checkpoint path effectively serialising every block).
RATIO_PCT=$(( (ON_MS * 100) / (OFF_MS ? OFF_MS : 1) ))
log_info "mirror overhead: ${RATIO_PCT}% of the baseline"
assert_true "the mirror does not make the write path pathological (${RATIO_PCT}%)" \
	[ "$RATIO_PCT" -lt 1000 ]

# ---------------------------------------------------------------------------
# Teardown and health
# ---------------------------------------------------------------------------

assert_true "stop the target" "$DMRADM" --stop "$CACHE" "$ZDEV"
CREATED_DM=()

restore_ckpt_params
assert_no_kernel_oops "no kernel oops during the flush performance test"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "flush performance"
