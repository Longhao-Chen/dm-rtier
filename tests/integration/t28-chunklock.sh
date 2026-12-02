#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# P1 minimal discriminator: chunk-work lifecycle under contention.
# The chunk-lock split serializes the per-chunk state
# with a per-cw spinlock and the radix/xarray with xa RCU. The
# historical deadlock of the first split attempt was a
# worker finalize missing the spin_unlock on the "refcount not zero"
# path; this field reproduces exactly that shape: a single chunk
# hammered by concurrent writers (worker processing window + new
# bios arriving) and a rapid create/remove cycle across many
# chunks. Every phase is timeout-wrapped: a leaked cw lock hangs
# here in seconds, not in the 883s soft-lockup it took the full
# suite to find.
#
# Also the discriminator of the variant (worker finalize missing the
# unlock): it must hang/timeout on the broken build and stay green
# on the correct one. Run:
#   sudo./t28-chunklock.sh

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "chunk work lifecycle"

if ! is_root; then
	skip "chunk work lifecycle" "requires root"; print_summary "chunk work lifecycle"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "chunk work lifecycle" "dmradm not built"; print_summary "chunk work lifecycle"; exit 0
fi
if ! have_zloop; then
	skip "chunk work lifecycle" "zloop unavailable"; print_summary "chunk work lifecycle"; exit 0
fi
if ! have_cmd fio; then
	skip "chunk work lifecycle" "fio unavailable"; print_summary "chunk work lifecycle"; exit 0
fi

DM="${DM_PREFIX}cw"

dmesg_mark

# Stop the target with a short timeout: a leaked cw lock hangs here.
stop_pair() {
	timeout 30 dmsetup remove "$DM" >/dev/null 2>&1
	return $?
}

# ---------------------------------------------------------------------------
# 1. Single-chunk contention: continuous concurrent writes to ONE
# chunk (fio, numjobs 8 x iodepth 16, region = 64 blocks of chunk 2).
# The first bio creates the cw inline; the following bios queue
# behind it; the worker processes the queue while NEW bios keep
# arriving and requeue the work - the exact "queue_work succeeds
# inside the processing window, worker finalize refcount stays > 0"
# shape of the historical deadlock. Timeout-wrapped.
# ---------------------------------------------------------------------------

printf '\n== 1. single-chunk concurrent writers ==\n'

ZDEV=$(zloop_create 0 2048 64 4) || fail "device setup"
CACHE=$(loop_create cw-cache 512M) || fail "cache"
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || fail "format"
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
track_dm "$DM"

# 8 jobs hammering 64 blocks of one chunk for 6 seconds: sustained
# overlap between the worker processing window and the submit side.
offset=$((2 * 256 * 64 * 4096))
timeout 60 fio --name=cw --filename="/dev/mapper/$DM" --rw=randwrite \
	--bs=4K --iodepth=16 --numjobs=8 --ioengine=libaio --direct=1 \
	--size=256K --offset="$offset" --runtime=6 --time_based=1 \
	--buffer_pattern=0x5a --group_reporting=1 >/dev/null 2>&1
assert_true "single-chunk writers complete" [ $? -eq 0 ]

# Verify the region reads back (all blocks written, pattern verifies
# through the block layer). A leaked cw lock would have hung the
# timeout above already; this is the data-integrity half.
timeout 60 fio --name=cwv --filename="/dev/mapper/$DM" --rw=randread \
	--bs=4K --iodepth=16 --numjobs=4 --ioengine=libaio --direct=1 \
	--size=256K --offset="$offset" --verify=pattern \
	--verify_pattern=0x5a --verify_fatal=1 --group_reporting=1 \
	>/dev/null 2>&1
assert_true "single-chunk region reads back" [ $? -eq 0 ]

# The slow path must have been taken: with only 64 blocks and 8 jobs
# the cw is permanently resident and every bio after the first
# queues through the worker.
slow=$(biopath_field "$DM" slow)
assert_true "worker path present (slow counter set)" [ -n "$slow" ]
assert_true "worker path exercised (slow > 0)" [ "$slow" -gt 0 ]

assert_no_kernel_oops "no kernel fault on the single-chunk field"
stop_pair || fail "clean remove"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0
cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Rapid create/remove cycle: many chunks each touched once, so the
# chunk work is created, processed and freed for every chunk - the
# xa_cmpxchg creation race, the RCU-delayed free and the refcount
# zero path all get exercised. Concurrent, timeout-wrapped.
# ---------------------------------------------------------------------------

printf '\n== 2. rapid chunk work create/remove ==\n'

ZDEV=$(zloop_create 0 2048 64 4) || fail "device setup"
CACHE=$(loop_create cw-cache 512M) || fail "cache"
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || fail "format"
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
track_dm "$DM"

# 256 chunks x 2 rounds, 8 concurrent: every chunk gets a lone 4K
# write (worker path creates + frees the cw), repeated to hit the
# xa_cmpxchg loser path. The chunk stride is 1 (the write offset is
# the chunk index itself): the 512M cache holds 8 chunks of 64M, so
# reuse the same 8 chunks across rounds instead of touching chunk 56.
# Collect the PIDs and wait for each one: a bare "wait" returns 0 however
# the jobs ended, so "[ $? -eq 0 ]" after it could never fail.
cycle_rc=0
for r in 1 2; do
	pids=()
	for c in 0 1 2 3 4 5 6 7; do
		dd if=/dev/urandom of="$SCRATCH_DIR/cw-c$r-$c.bin" \
			bs=4K count=1 status=none || fail "payload $r.$c"
		timeout 60 dd if="$SCRATCH_DIR/cw-c$r-$c.bin" \
			of="/dev/mapper/$DM" bs=4K \
			seek=$((c * 256 * 64 + r * 100)) count=1 conv=fsync \
			status=none &
		pids+=($!)
	done
	for pid in "${pids[@]}"; do
		wait "$pid" || cycle_rc=1
	done
done
assert_eq "create/remove cycle completes" "0" "$cycle_rc"

# Every block verifies (the creation race must never lose a write).
for r in 1 2; do
	for c in 0 1 2 3 4 5 6 7; do
		timeout 30 dd if="/dev/mapper/$DM" \
			of="$SCRATCH_DIR/cw-v$r-$c.bin" bs=4K \
			skip=$((c * 256 * 64 + r * 100)) count=1 iflag=direct \
			status=none || fail "verify $r.$c"
		cmp "$SCRATCH_DIR/cw-c$r-$c.bin" "$SCRATCH_DIR/cw-v$r-$c.bin"
		assert_true "create/remove block $r.$c intact" [ $? -eq 0 ]
	done
done

assert_no_kernel_oops "no kernel fault on the create/remove field"
stop_pair || fail "clean remove"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0
cleanup_tracked

print_summary "chunk work lifecycle"
