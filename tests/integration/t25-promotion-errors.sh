#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Tiering promotion (SMR -> SSD), part 4 of 5: the give-up and error counters
# and the switch hierarchy - the buffer-shape give-up, the parameter clamping
# (aging period, batch enqueue), the two-level AND of the switches and the
# promotion copy error (promote-err, SMR-side read failure under a flakey).
#
# Split out of the former single promotion suite; the shared fixtures live in
# tests/lib/promotion.sh, and the suite/section map is in tests/README.md.
#
# dm-flakey semantics this file relies on (measured on this host): a zoned
# (SMR) read failure IS injectable with error_reads, and zone management passes
# through the flakey, so the SMR can sit under it.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"

TITLE="promotion: switches and errors"
promotion_setup "$TITLE"

# ---------------------------------------------------------------------------
# 1. Give-up counting: the buffer-shape path
# ---------------------------------------------------------------------------
# A chunk whose buffer zone holds valid blocks only beyond the data
# zone write pointer is the "wrong direction" shape: promoting would
# merge the buffer back into the SMR. The round gives up instead of
# promoting, and that throttling must be visible (gave-up counter) -
# otherwise the operator cannot tell "wrong direction" apart from the
# gate or read-pressure refusals.
#
# Construction: 1 MiB of sequential data leaves the chunk on the SMR
# with a 256-block write pointer after the demotion; a buffered write
# at block 1024 (beyond the write pointer) then creates the buffer
# shape.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

# Partial chunk (256 valid blocks), then demote: the SMR zone write
# pointer ends at block 256.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=1 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if=/dev/mapper/$DM of=/dev/null bs=1M count=1 skip=$((C2 * 64)) \
	status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "migrate the partial chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# The buffered write beyond the write pointer creates the buffer
# shape (valid blocks after wp).
dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((C2 * 16384 + 1024)) conv=fsync status=none
assert_eq "the buffered write consumed a cache zone" "5" \
	"$(cache_free "$DM")"

# The read submits; the worker finds the buffer shape and gives up.
read_chunk4k "$DM" "$C2"
assert_true "the buffer-shape round is counted as a give-up" \
	wait_promo "$DM" gave-up 1
assert_eq "the wrong-direction shape does not promote" "0" \
	"$(promote_field "$DM" moved)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Parameter clamping and the reclaim-gate cross check
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1

# age period 0 clamps to 1 s: the scan keeps running, no hot spin
# (a delay-0 spin would rack up hundreds of scans in 5 s).
set_target_param "$DM" tier_heat_age_period 0
s0=$(promote_field "$DM" scans)
sleep 5
s1=$(promote_field "$DM" scans)
assert_true "the 0 period clamps to ~1 s scans (lower bound)" \
	[ "$((s1 - s0))" -ge 2 ]
assert_true "the 0 period does not hot-spin (upper bound)" \
	[ "$((s1 - s0))" -le 8 ]

# UINT_MAX clamps to 86400 s: no scan for a while (the overflow bug
# would turn the huge value into a tiny delay and hot spin).
set_target_param "$DM" tier_heat_age_period 4294967295
s0=$(promote_field "$DM" scans)
sleep 6
s1=$(promote_field "$DM" scans)
assert_true "the huge period clamps to 86400 s (no overflow spin)" \
	[ "$((s1 - s0))" -le 2 ]
set_target_param "$DM" tier_heat_age_period 2

# reclaim_cache_free_hwm == 0 disables promotion entirely (ghost on:
# the read submits, the worker refuses at the gate).
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" reclaim_cache_free_hwm 0
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "migrate the chunk"
read_chunk4k "$DM" "$C2"
assert_true "the reclaim gate off cross check refuses promotion" \
	wait_promo "$DM" gated 1
assert_true "the gate refusal arms the ghost cooldown" \
	wait_promo "$DM" cooldowns 1
assert_eq "no promotion while the reclaim gate is off" "0" \
	"$(promote_field "$DM" moved)"
# The gate refusal armed the ghost cooldown (1 s in this suite); wait for
# it to expire before the trigger read.
sleep 2
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
assert_true "the promotion resumes with the gate restored" \
	wait_promo "$DM" moved 1

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Switch hierarchy (two-level AND)
# ---------------------------------------------------------------------------

# (1) A never-enabled target emits no promote segment and never scans.
set_module_param "$ENABLE_P" 0
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }
set_target_param "$DM" reclaim_cache_free_hwm 0
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
sleep 2
if dmsetup status "$DM" | grep -q '\bpromote scans\b'; then
	fail "a never-enabled target emits no promote segment"
else
	ok "a never-enabled target emits no promote segment"
fi
assert_eq "the master-off scan never counted" "" \
	"$(promote_field "$DM" scans)"

# (2) enable + ghost off: no immediate promotion, heat still works.
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
read_chunk4k "$DM" "$C2"
sleep 2
assert_eq "ghost off: no submit from the read" "0" \
	"$(promote_field "$DM" submits)"
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C2"; done
assert_true "ghost off: the heat batch still promotes" \
	wait_promo "$DM" moved 1

# (3) enable + heat off: no heat, ghost still works. The aging pass
# keeps reporting the decaying sum of the case-2 heat, so the
# assertion compares before/after: reads must not add heat (with the
# switch on, 40 reads would push the halved sum back up).
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
h0=$(promote_field "$DM" heat-sum)
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C2"; done
sleep 5
h1=$(promote_field "$DM" heat-sum)
assert_true "heat off: the reads build no heat" \
	[ "$h1" -le "$h0" ]
assert_eq "heat off: no batch promotion" "1" \
	"$(promote_field "$DM" moved)"
# demote it again and let ghost promote it.
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
assert_true "heat off: ghost still promotes" wait_promo "$DM" moved 2

# (4) both mechanisms off with the master on: the segment is emitted,
# nothing moves.
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
sleep 3
assert_contains "all mechanisms off: the segment is still emitted" \
	"$(dmsetup status "$DM")" "eff-ghost off eff-heat off"
assert_eq "all mechanisms off: no submit" "1" \
	"$(promote_field "$DM" submits)"
assert_eq "all mechanisms off: no promotion" "2" \
	"$(promote_field "$DM" moved)"

# (5) restoring the switches restores the mechanisms. The case-4
# demotion pushed no entry (ghost was off) and the chunk is still on
# the SMR, so heat brings it back first, then a fresh demotion and
# the ghost read.
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 1
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C2"; done
assert_true "heat recovered after re-enabling" \
	wait_promo "$DM" moved 3
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
assert_true "ghost recovered after re-enabling" \
	wait_promo "$DM" moved 4

# (6) runtime master off drains the queue: the resident target zone
# goes back to the cache. Demote the chunk once more (the case-5
# promotion put it on the SSD).
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$SLICE_P" 1
read_chunk4k "$DM" "$C2"
sleep 0.2
set_target_param "$DM" tier_enable 0
assert_true "the drain returns the resident target zone" \
	wait_free "$DM" 6
assert_eq "the drain stops the submissions" "3" \
	"$(promote_field "$DM" submits)"
assert_true "the drain action is counted" \
	[ "$(promote_field "$DM" drained)" -ge 1 ]
assert_contains "the drained target still emits the segment" \
	"$(dmsetup status "$DM")" "eff-ghost off eff-heat off"
set_module_param "$SLICE_P" 0
set_target_param "$DM" tier_enable 1
read_chunk4k "$DM" "$C2"
assert_true "the promotion works after re-enabling" \
	wait_promo "$DM" moved 5

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. migrate_batch caps the per-scan enqueue (the only module
# parameter no suite referenced). Heat-only promotion (ghost off) goes
# exclusively through scan-enqueued candidates, so with batch 1 each
# scan round moves at most one chunk and the moved counter can never
# outrun the scans counter. The 0 -> 1 clamp and the >16 -> 16 clamp
# (the OOB guard for heat_cands[]) are pinned by the shared-header
# norm unit tests; here a 0 batch must still promote (clamped to 1)
# and a huge batch must not crash (clamped to 16).
# ---------------------------------------------------------------------------

set_module_param "$BATCH_P" 1
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1

demote_chunk_aged "$C2" || fail "migrate the first chunk"
demote_chunk_aged "$C3" || fail "migrate the second chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C2"; done
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C3"; done
assert_true "batch 1: both chunks are promoted" wait_promo "$DM" moved 2
scans=$(promote_field "$DM" scans)
moved=$(promote_field "$DM" moved)
assert_true "batch 1: moved ($moved) never outruns scans ($scans)" \
	[ "$moved" -le "$scans" ]

# Batch 0: the norm clamps to 1, so the promotion still works (a
# dropped clamp would enqueue nothing and the wait would time out).
set_target_param "$DM" migrate_batch 0
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C2"; done
assert_true "batch 0 clamps to 1 and still promotes" \
	wait_promo "$DM" moved 3

# Batch 1000: the norm clamps to 16, the queue stays bounded and the
# promotion works without corrupting the fixed-size candidate array.
set_target_param "$DM" migrate_batch 1000
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C3"; done
assert_true "batch 1000 clamps to 16 and still promotes" \
	wait_promo "$DM" moved 4
assert_no_kernel_oops "the batch clamp keeps the candidate array safe"
set_target_param "$DM" migrate_batch 8

cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Promotion copy error (promote-err): the SMR under a flakey fails
# the promotion copy's source reads. The error must be counted, the
# ghost entry must survive (re-triggerable) and - after disarming -
# the same read must complete the promotion. dm-flakey passes zone
# management through, so the SMR can sit under the flakey.
# ---------------------------------------------------------------------------

ZDEV20=$(zloop_create 5 2048 64 4) || \
	{ fail "create zoned device"; print_summary "$TITLE"; exit 1; }
SMRFLK20="${DM_PREFIX}promoflk"
LSZ20=$(blockdev --getsz "$ZDEV20")
echo "0 $LSZ20 flakey $ZDEV20 0 1 0" | dmsetup create "$SMRFLK20" \
	|| { fail "create SMR flakey stack"; print_summary "$TITLE"; exit 1; }
track_dm "$SMRFLK20"
CACHE20=$(loop_create promo-cache20 512M) || \
	{ fail "create cache device"; print_summary "$TITLE"; exit 1; }
DM20="${DM_PREFIX}promoe"
"$DMRADM" --format "$CACHE20" "/dev/mapper/$SMRFLK20" --force \
	--label="$DM20" >/dev/null 2>&1
"$DMRADM" --start "$CACHE20" "/dev/mapper/$SMRFLK20" >/dev/null 2>&1 \
	|| { fail "start target"; print_summary "$TITLE"; exit 1; }
track_dm "$DM20"

set_target_param "$DM20" reclaim_cache_free_hwm 0
set_target_param "$DM20" tier_enable 1
set_target_param "$DM20" tier_promote_ghost 1
set_target_param "$DM20" tier_promote_heat 0

# Demote the chunk (write + idle + forced reclaim, the suite recipe).
dd if=/dev/zero of="/dev/mapper/$DM20" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM20" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
dmsetup message "$DM20" 0 reclaim >/dev/null 2>&1
wait_free "$DM20" 6 || fail "migrate the chunk"
set_target_param "$DM20" reclaim_cache_free_hwm 60

# Arm the SMR read failure and trigger the promotion: the copy reads
# the SMR source and must fail with promote-err counted.
dmesg_mark
echo "0 $LSZ20 flakey $ZDEV20 0 0 1 1 error_reads" | \
	dmsetup reload "$SMRFLK20"
dmsetup resume "$SMRFLK20"
sleep 1
read_chunk4k "$DM20" "$C2"
assert_true "the failed copy is counted (promote-err)" \
	wait_promo "$DM20" promote-err 1
assert_true "the failed copy arms the ghost cooldown" \
	wait_promo "$DM20" cooldowns 1
assert_eq "the failed copy promotes nothing" "0" \
	"$(promote_field "$DM20" moved)"

# Disarm: the ghost entry survived the error. The give-up armed the
# ghost cooldown (1 s in this suite via promotion_setup); let it expire,
# then the same read re-triggers and completes the promotion.
echo "0 $LSZ20 flakey $ZDEV20 0 1 0" | dmsetup reload "$SMRFLK20"
dmsetup resume "$SMRFLK20"
sleep 2
read_chunk4k "$DM20" "$C2"
assert_true "the promotion completes after the error clears" \
	wait_promo "$DM20" moved 1
assert_no_kernel_oops "the promotion error does not fault the kernel"

"$DMRADM" --stop "$CACHE20" "/dev/mapper/$SMRFLK20" >/dev/null 2>&1
CREATED_DM=()
set_target_param "$DM20" reclaim_cache_free_hwm 60
cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the promotion path did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "$TITLE"
