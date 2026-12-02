#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# QoS ioprio block-layer delivery (verification gap): the copy
# engine's explicit ioprio must reach the block layer, not merely be echoed
# by the qos status segment (which is self-referential - it reads back the
# module's own ctx->qos_class). ftrace's block_rq_issue event records the
# per-request ioprio class, so it is the independent truth source:
#   - reclaim copy writes to the SMR carry IDLE (the background copy yields);
#   - the emergency copy (cache exhausted) carries RT;
#   - user writes to the cache carry BE (the default class);
#   - the SMR queue runs mq-deadline, which honours RT > BE > IDLE ordering.
# Because every copy write to the SMR is asserted to carry the same class,
# a single hard-seq zone can never mix ioprio classes (the mq-deadline 2024
# "different priority request on the same zone" bug is guarded structurally).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "qos ioprio delivery"

if ! is_root; then
	skip "qos ioprio" "requires root"; print_summary "qos ioprio"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "qos ioprio" "dmradm not built"; print_summary "qos ioprio"; exit 0
fi
if ! have_zloop; then
	skip "qos ioprio" "zloop unavailable"; print_summary "qos ioprio"; exit 0
fi

TRACE_DIR=/sys/kernel/debug/tracing
if [ ! -w "$TRACE_DIR/trace" ] || \
   [ ! -e "$TRACE_DIR/events/block/block_rq_issue/enable" ]; then
	skip "qos ioprio" "ftrace block_rq_issue unavailable"; print_summary "qos ioprio"; exit 0
fi

dmesg_mark

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create qos-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}qos"

# major:minor in decimal, comma-separated to match the trace's "%d,%d".
dev_majmin() {
	printf '%d,%d' "$((16#$(stat -c %t "$1")))" "$((16#$(stat -c %T "$1")))"
}
ZMM=$(dev_majmin "$ZDEV")
CMM=$(dev_majmin "$CACHE")

trace_clear()   { echo > "$TRACE_DIR/trace"; }
trace_enable()  { echo 1 > "$TRACE_DIR/events/block/block_rq_issue/enable"; }
trace_disable() { echo 0 > "$TRACE_DIR/events/block/block_rq_issue/enable"; }

# Emit the ioprio class of every non-metadata WRITE request to <mm> whose
# byte size is exactly <wantbytes> (0 = no size filter). The reclaim copy
# chunk is exactly RTIER_COPY_BUF_BLOCKS (128) blocks = 512 KiB = 524288
# bytes. The filter must be EXACT and must drop REQ_META: the checkpoint
# mirror writes up to 1 MiB multi-page REQ_META bios to the same device
# (rtier_ckpt_rdwr_map()), which a ">= 512 KiB" filter misreads as copy
# traffic - its default (BE) class then fails this test for a write that is
# not the copy engine. The "dd" comm filter additionally drops foreground
# user writes to SMR-resident chunks (dd submits them direct to the zoned
# device at the zone write pointer, with its own BE class); only kernel
# copy traffic submitted by the reclaim/promote workers is classed here.
trace_write_classes() {
	local mm="$1" wantbytes="$2" nocomm="${3:-}"
	awk -v mm="$mm" -v want="$wantbytes" -v nocomm="$nocomm" '
		{
			for (i = 1; i <= NF; i++) {
				if ($i != "block_rq_issue:")
					continue
				dev   = $(i + 1)
				rwbs  = $(i + 2)
				bytes = $(i + 3)
				cls   = $(i + 8)
				if (dev == mm && rwbs ~ /W/ && rwbs !~ /M/ &&
				    (nocomm == "" || $NF != "[" nocomm "]") &&
				    (want == 0 || bytes + 0 == want)) {
					split(cls, a, ",")
					print a[1]
				}
				break
			}
		}' "$TRACE_DIR/trace"
}

# Ensure ftrace is disabled even when the suite fails mid-way (the earlier
# `trap common_cleanup EXIT` is superseded so both cleanups run).
trap 'trace_disable 2>/dev/null; common_cleanup' EXIT

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || { fail "start target"; exit 1; }
track_dm "$DM"

# Gate CLOSED for the fill so it stays in the cache: the trace window below
# must contain only the message-driven demotion. With the gate open the fill
# migrates while it runs, and a later user write to a chunk that just became
# SMR-resident is submitted deferred (from a chunk worker, so a "dd" comm
# filter misses it) with the user's BE class - a legitimate foreground write
# that is not the copy engine.
set_target_param "$DM" reclaim_cache_free_hwm 60

# ---------------------------------------------------------------------------
# 1. Normal reclaim copy = IDLE, user write = BE
# ---------------------------------------------------------------------------

dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=128 conv=fsync status=none
sync
# Pre-demotion baseline: sequential zones free before reclaim runs.
seq_total=$(dmsetup status "$DM" | grep -oP '\d+(?=/\d+ sequential)')

# Capture only the demotion: no user write runs inside this window.
trace_clear
trace_enable
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "reclaim migrates cache data to the SMR" \
	wait_for 60 [ "$(dmsetup status "$DM" | grep -oP '\d+(?=/\d+ sequential)')" -lt "$seq_total" ]
trace_disable

copy_classes=$(trace_write_classes "$ZMM" 524288)
assert_ne "the SMR copy writes are captured" "" "$copy_classes"
assert_eq "reclaim copy writes carry IDLE only" "idle" \
	"$(printf '%s\n' "$copy_classes" | sort -u)"

# User writes still carry BE: a separate window with a plain cache write
# (the gate is closed again so it is not migrated away mid-window).
set_target_param "$DM" reclaim_cache_free_hwm 60
trace_clear
trace_enable
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=8 conv=fsync status=none
sync
trace_disable
user_classes=$(trace_write_classes "$CMM" 0)
assert_contains "user cache writes carry BE" \
	"$(printf '%s\n' "$user_classes" | sort -u | tr '\n' ' ')" "be"

# The scheduler must honour the class split (RT > BE > IDLE).
assert_contains "the SMR queue runs mq-deadline" \
	"$(cat "/sys/block/$(diskstats_name "$ZDEV")/queue/scheduler" 2>/dev/null)" \
	"mq-deadline"

# ---------------------------------------------------------------------------
# 2. Emergency reclaim = RT
# ---------------------------------------------------------------------------

trace_clear
trace_enable
# Exhaust the cache: free drops below the emergency threshold (10%), so the
# copy engine switches to RT + full throttle while the cache is starved.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=384 conv=fsync status=none
sync
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
sleep 6
trace_disable

emerg_classes=$(trace_write_classes "$ZMM" 524288)
assert_contains "the emergency copy carries RT" \
	"$(printf '%s\n' "$emerg_classes" | sort -u | tr '\n' ' ')" "rt"

cleanup_tracked
assert_no_kernel_oops "qos ioprio tests do not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "qos ioprio"
