#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Tiering promotion (SMR -> SSD), part 3 of 5: the request lifecycle - the
# suspend/dtr wiring, the no-due round after resume (the round-end self
# re-arm), the resident-target release on the seq_data switch and on the
# redundant-request finish.
#
# Split out of the former single promotion suite; the shared fixtures live in
# tests/lib/promotion.sh, and the suite/section map is in tests/README.md.
#
# Every section here pins tier_debug_copy_slice to stretch a promotion over
# several rounds: slice == 8192 aborts after half a zone (-EINTR), slice == 1
# back-offs every round and exhausts into a cooldown.
#
# The large-cache sections (resident release, redundant finish) need the 30
# cache zones to keep the promotion gate open across the whole scenario: on the
# 6-zone layout a single buffered write drops the free count below the gate
# mark and the round never reaches the seq_data dispatch.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"

TITLE="promotion: resume and lifecycle"
promotion_setup "$TITLE"

# ---------------------------------------------------------------------------
# 1. Suspend / dtr wiring
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C2" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# A promotion in flight (the slice stretches it over three rounds):
# suspend must quiesce it, resume must complete the queued request.
set_module_param "$SLICE_P" 8192
read_chunk4k "$DM" "$C2"
dmsetup suspend "$DM" >/dev/null 2>&1
submits_s=$(promote_field "$DM" submits)
sleep 3
moved_s=$(promote_field "$DM" moved)
dmsetup resume "$DM" >/dev/null 2>&1
assert_eq "suspend froze the submits" "$submits_s" \
	"$(promote_field "$DM" submits)"
assert_eq "suspend froze the promotions" "$moved_s" \
	"$(promote_field "$DM" moved)"
assert_true "the queued request completes after resume" \
	wait_promo "$DM" moved 1
set_module_param "$SLICE_P" 0

# dtr with a promotion queued: clean removal, no oops, refcount 0.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$SLICE_P" 1
read_chunk4k "$DM" "$C2"
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
set_module_param "$SLICE_P" 0
assert_false "the target with a queued promotion is removed cleanly" \
	dmsetup status "$DM"
assert_no_kernel_oops "a promotion in flight does not fault the kernel"
assert_true "module refcount is back to zero" \
	wait_module_refcnt dm_rtier 0

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. No-due round after resume: the round-end self re-arm must fire
#    even when the round processed no request. A suspend inside an
#    HZ/10 backoff window cancels the armed timer; the resume round
#    then finds only a future next_ts and would end without arming if
#    the re-arm were coupled to "one request was processed" - the
#    queued request would stay promoting forever and hold its resident
#    target zone.
#
# Determinism: slice == 1 gives sub-millisecond copy rounds, so every
#    -EINTR backoff leaves a ~full HZ/10 window. Each suspend/resume
#    cycle re-anchors the request's deadline to the resume round, and
#    the next cycle lands mid-window by construction (the dmsetup
#    round trip is well inside HZ/10). The sliced rounds exhaust into
#    a cooldown (EINTR retry cap 3): the queue advancing to it is the
#    observable of the re-armed rounds.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C2" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$SLICE_P" 1

# First cycle: the read submits, the first round backs off (active or
# sliced -EINTR), the suspend cancels its timer and the resume round
# re-anchors the deadline.
r0=$(promote_field "$DM" retries)
a0=$(promote_field "$DM" aborts)
cd0=$(promote_field "$DM" cooldowns)
read_chunk4k "$DM" "$C2"
anchored=0
for _i in $(seq 1 400); do
	if [ "$(promote_field "$DM" retries)" -gt "$r0" ] ||
	   [ "$(promote_field "$DM" aborts)" -gt "$a0" ]; then
		anchored=1
		break
	fi
	sleep 0.005
done
assert_eq "the first round backed off" "1" "$anchored"
assert_eq "the request did not exhaust before the suspend" "$cd0" \
	"$(promote_field "$DM" cooldowns)"
assert_eq "the backing-off request is visible in the queue" "1" \
	"$(promote_field "$DM" queued)"
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1

# Two more back-to-back cycles: each resume round runs with the
# request's deadline still in the future (the previous resume round
# re-anchored it ~HZ/10 out), so each is a no-due round - the exact
# window the round-end re-arm rule exists for.
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1

# Without the unconditional round-end re-arm the request froze at the
# first no-due resume round: no timer armed, no resubmit, the aborts
# and cooldown counters both frozen. The queue only advances to its
# cooldown through re-armed rounds.
a3=$(promote_field "$DM" aborts)
cd3=$(promote_field "$DM" cooldowns)
advanced=0
for _i in $(seq 1 10); do
	if [ "$(promote_field "$DM" cooldowns)" -gt "$cd3" ] ||
	   [ "$(promote_field "$DM" aborts)" -gt "$a3" ]; then
		advanced=1
		break
	fi
	sleep 1
done
assert_eq "the request advances after the no-due resume rounds" "1" \
	"$advanced"
assert_eq "the throttled promotion did not move the chunk" "0" \
	"$(promote_field "$DM" moved)"
assert_true "no resident target zone is left behind after the cooldown" \
	wait_free "$DM" 6

# Without the slice the promotion completes (the post-cooldown read
# re-triggers a fresh attempt, as in t25-promotion-ghost.sh §4).
set_module_param "$SLICE_P" 0
sleep 2
read_chunk4k "$DM" "$C2"
assert_true "the promotion completes without the slice" \
	wait_promo "$DM" moved 1

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Resident target release on the seq_data switch: a request that
#    allocated a target and backed off (-EINTR) must give the target
#    back when a later round finds the chunk has a buffer zone - the
#    seq_data merge takes the buffer and the resident target can never
#    be used again. The success path does not free it: leaking it
#    shrinks the cache for good, silently (no counter observes it).
#
# The large cache keeps the promotion gate open across the whole
# scenario (resident + buffer + 28 free = 93%): on the 6-zone layout
# the buffered write alone drops the free count below the gate mark
# and the round never reaches the seq_data dispatch.
#
# Determinism: slice == 8192 makes the first -EINTR round allocate
# the target, copy half the zone and back off with it held. The
# unaligned write lands in the backoff window (or blocks on the
# reclaim lock of a copy round in flight and completes right after
# its abort - either way the buffer exists before the promotion can
# finish). Once the write has landed the slice is turned off, so the
# merge completes in one round instead of exhausting the -EINTR retry
# cap. The payload check proves the buffer path was really taken
# (block 1 carries the overwrite).
# ---------------------------------------------------------------------------

ZDEV14=$(zloop_create 3 2048 64 4) || \
	{ fail "create zoned device"; print_summary "$TITLE"; exit 1; }
CACHE14=$(loop_create promo-cache14 2G) || \
	{ fail "create large cache device"; print_summary "$TITLE"; exit 1; }
DM14="${DM_PREFIX}promob"

set_module_param "$HWM_P" 0
set_module_param "$ENABLE_P" 1
set_module_param "$GHOST_P" 1
set_module_param "$HEAT_P" 0

"$DMRADM" --format "$CACHE14" "$ZDEV14" --force --label="$DM14" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE14" "$ZDEV14" >/dev/null 2>&1
track_dm "$DM14"

dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
dd if="$PAYLOAD" of="/dev/mapper/$DM14" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM14" of=/dev/null bs=1M count=64 \
	skip=$((C2 * 64)) status=none
dmsetup message "$DM14" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 60); do
	[ "$(cache_free "$DM14")" -ge 30 ] && break
	sleep 1
done
assert_eq "the demotion leaves the large cache fully free" "30" \
	"$(cache_free "$DM14")"
set_target_param "$DM14" reclaim_cache_free_hwm 60
set_module_param "$SLICE_P" 8192

read_chunk4k "$DM14" "$C2"
resident=0
for _i in $(seq 1 400); do
	if [ "$(promote_field "$DM14" aborts)" -ge 1 ] &&
	   [ "$(cache_free "$DM14")" = "29" ] &&
	   [ "$(promote_field "$DM14" moved)" = "0" ]; then
		resident=1
		break
	fi
	sleep 0.005
done
assert_eq "the -EINTR round holds a resident target" "1" "$resident"
assert_eq "the resident target is visible in the status" "1" \
	"$(promote_field "$DM14" resident)"

# Inside the backoff window an unaligned write buffers the chunk. If
# a copy round is in flight the write waits on the zone's reclaim
# lock and completes right after that round's abort; the write only
# returns with the buffer zone in place.
dd if=/dev/zero of="/dev/mapper/$DM14" bs=4K count=1 \
	seek=$((C2 * 16384 + 1)) conv=fsync status=none
set_module_param "$SLICE_P" 0

seq0=$(seq_free "$DM14")
assert_true "the buffered chunk promotes via the seq_data merge" \
	wait_promo "$DM14" moved 1
assert_eq "the resident target was released (no silent shrink)" "29" \
	"$(cache_free "$DM14")"
assert_true "the promotion freed the sequential zone" \
	wait_seq_free "$DM14" "$((seq0 + 1))"
assert_eq "the promotion freed the sequential zone" "$((seq0 + 1))" \
	"$(seq_free "$DM14")"

# The buffered overwrite survives the merge (the buffer path was
# really taken: block 1 carries the overwrite, the payload otherwise
# survives demotion + promotion).
dd if="/dev/mapper/$DM14" of="$SCRATCH_DIR/promo-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
head -c 4096 "$PAYLOAD" > "$SCRATCH_DIR/promo-expect.bin"
dd if=/dev/zero bs=4096 count=1 status=none >> "$SCRATCH_DIR/promo-expect.bin"
head -c 8192 "$SCRATCH_DIR/promo-read.bin" > "$SCRATCH_DIR/promo-got.bin"
assert_eq "the buffered overwrite survives the merge" \
	"$(sha256sum "$SCRATCH_DIR/promo-expect.bin" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/promo-got.bin" | awk '{print $1}')"

"$DMRADM" --stop "$CACHE14" "$ZDEV14" >/dev/null 2>&1
CREATED_DM=()
set_target_param "$DM14" reclaim_cache_free_hwm 60
cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Redundant-request finish releases the resident target (I1)
#
# A request whose chunk was moved to the SSD by someone else between
# two of its rounds hits the step-1 "goal achieved by someone else"
# path: the finish drops the entry only. If the request is a -EINTR
# backoff it still holds a resident target zone, and the finish path
# must give it back - leaking it would shrink the cache for good,
# silently (no counter observes it).
#
# Reachability note (why this section cannot force the leak): the
# only mover that can beat a backed-off request to the finish is a
# concurrent request for the same chunk (the reclaim mover is
# excluded by the headroom guard: reclaim needs free < hwm, promotion
# needs free > hwm). The dual-queue order is fixed by deadlines - the
# heat candidate backs off first, its next round always precedes the
# ghost's, so the heat candidate wins. The ghost only reaches the
# dispatch (allocating its own target) when its first round wins the
# active-zone race against the trigger read's refcount (probable
# loss, not certain loss), and only then can the leak show.
# This section therefore asserts the deterministic invariants of the
# dual-queue self-heal; the free-cache assertion is the leak detector
# on the runs where the race lets the ghost dispatch. The mutation
# check (removing the step-1 free) is validated by repeating until
# the ghost dispatches (aborts == 2 proves the ghost copied) and
# seeing free stuck at 28.
#
# Construction: slice == B (the whole chunk) makes the heat
# candidate's round copy the full zone and then yield -EINTR
# unconditionally, so it holds its resident target while backed off.
# A ghost submit for the same chunk then interleaves: its round hits
# the active-zone retry (the trigger read's refcount, design
# behaviour) or dispatches and slices. Either way the heat candidate's
# round 2 completes the promotion (its copy already covered the whole
# zone: first_valid_block(progress) returns 0 = success) and the
# ghost's next round finds the chunk on the cache: the finish path.
# The ghost entry must exist without reads submitting it first: the
# demotion pushes it with ghost on, then ghost is turned off while
# reads heat the chunk (heat only), and turned back on for the single
# final read.
# ---------------------------------------------------------------------------

# The large cache keeps the gate open across both resident targets
# (28/30 = 93% >= 70) - the small layout would gate the second
# request away at step 0 and mask the finish path.
ZDEV15=$(zloop_create 4 2048 64 4) || \
	{ fail "create zoned device"; print_summary "$TITLE"; exit 1; }
CACHE15=$(loop_create promo-cache15 2G) || \
	{ fail "create large cache device"; print_summary "$TITLE"; exit 1; }
DM15="${DM_PREFIX}promoi"
"$DMRADM" --format "$CACHE15" "$ZDEV15" --force --label="$DM15" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE15" "$ZDEV15" >/dev/null 2>&1
track_dm "$DM15"

set_target_param "$DM15" reclaim_cache_free_hwm 0
set_target_param "$DM15" tier_enable 1
set_target_param "$DM15" tier_promote_ghost 1
set_target_param "$DM15" tier_promote_heat 1
set_target_param "$DM15" tier_promote_heat_min 2
set_module_param "$SLICE_P" 16384

# Demote the chunk: ghost on so the entry is pushed.
dd if=/dev/zero of="/dev/mapper/$DM15" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM15" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
sleep 11
dmsetup message "$DM15" 0 reclaim >/dev/null 2>&1
wait_free "$DM15" 30 || fail "migrate the chunk"
set_target_param "$DM15" reclaim_cache_free_hwm 60

# Heat the chunk with ghost off: no submit from the reads.
set_target_param "$DM15" tier_promote_ghost 0
for _r in $(seq 1 8); do read_chunk4k "$DM15" "$C2"; done
# Wait for the scan to enqueue the heat candidate and its first
# sliced round to back off with the resident target (aborts 1). The
# batch cooldown is bypassed (migrate_debug_cooldown_secs=1),
# but the scan may still skip one round depending on the demote/scan
# phase, so poll over several scan periods.
for _i in $(seq 1 100); do
	[ "$(promote_field "$DM15" aborts)" -ge 1 ] && break
	sleep 0.1
done
assert_eq "the heat candidate backs off with a resident target" "1" \
	"$(promote_field "$DM15" aborts)"
assert_eq "the resident target is held (29 free)" "29" \
	"$(cache_free "$DM15")"

# Ghost on, one read: the dual queue is live (the promoting bit does
# not dedup against the heat candidate queue). The ghost round hits
# the active-zone retry or dispatches and slices; the heat candidate's
# round 2 completes the promotion either way.
set_target_param "$DM15" tier_promote_ghost 1
read_chunk4k "$DM15" "$C2"
assert_true "the promotion lands through the heat candidate" \
	wait_promo "$DM15" moved 1
# Exactly one promotion: the ghost's late round only finishes.
sleep 2
assert_eq "the dual queue promoted the chunk exactly once" "1" \
	"$(promote_field "$DM15" moved)"
# The redundant ghost round is processed by the single-flight promote
# worker on a later turn: under host load that turn can lag well past a
# fixed sleep. Poll the finish outcome itself (ghost removal is only ever
# produced by the finish path - the goal-achieved give-up counts first,
# then the entry is dropped) with a generous budget, then assert each
# invariant so a stale historical give-up cannot fake the check.
for _i in $(seq 1 60); do
	[ "$(promote_field "$DM15" ghost)" = "0" ] && break
	sleep 1
done
assert_eq "the ghost entry is removed after the finish" "0" \
	"$(promote_field "$DM15" ghost)"
assert_true "the redundant request is counted as a give-up" \
	[ "$(promote_field "$DM15" gave-up)" -ge 1 ]
assert_eq "the finish released the resident target (no silent shrink)" \
	"29" "$(cache_free "$DM15")"

set_module_param "$SLICE_P" 0
"$DMRADM" --stop "$CACHE15" "$ZDEV15" >/dev/null 2>&1
CREATED_DM=()
set_target_param "$DM15" reclaim_cache_free_hwm 60
cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the promotion path did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "$TITLE"
