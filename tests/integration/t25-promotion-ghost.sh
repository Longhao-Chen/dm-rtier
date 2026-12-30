#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Tiering promotion (SMR -> SSD), part 1 of 5: the ghost table (immediate
# promotion of a chunk right after its first post-demotion read) and the
# -EINTR resume / cooldown protocol.
#
# Split out of the former single promotion suite; the shared fixtures (the
# parameter pins, the device pair, the status pollers) live in
# tests/lib/promotion.sh, and the suite/section map is in tests/README.md.
#
# Ghost promotion scenario: a chunk is migrated to the SMR with the reclaim
# gate pinned to 0 (hwm 0 = gate off; the promotion gate is ALSO closed while
# reclaim_cache_free_hwm == 0, so every section restores it to 60 first), the
# migration pushes a ghost entry, and the FIRST read after that submits the
# promotion. The submit may hit an active zone (the trigger read holds a
# refcount) and retry at HZ/10 - that is design behaviour, the protocol is
# bounded-retry, not one-shot.
#
# Determinism notes: promotion requests are driven by single 4K reads (one bio
# = one submit); a 64 MiB dd read is 64 bios whose arrival may straddle a
# cooldown window, which breaks "submits == 1" style assertions.
#
# The suite must not leave any tiering parameter changed: every pin goes
# through set_module_param (restored by the EXIT trap).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"

TITLE="promotion: ghost path"
promotion_setup "$TITLE"

# ---------------------------------------------------------------------------
# 1. Ghost immediate promotion + the promotion gate
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

# The payload is random so the round trip proves data, not zeros.
dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
SUM_BEFORE=$(sha256sum "$PAYLOAD" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD" || fail "migrate the payload chunk"
assert_eq "the demotion pushed one ghost entry" "1" \
	"$(promote_field "$DM" ghost)"

# Gate-closed control: close the reclaim gate FIRST (with it off, the
# gate-off unconditional reclaim (hwm 0 = 恒回收) would steal
# the fresh writes), then fill the cache so the free percentage is below
# tier_promote_free_hwm (70). 4 free of 6 = 66%: below the promotion
# mark, at or above the reclaim gate (60), so the fill is stable.
set_target_param "$DM" reclaim_cache_free_hwm 60
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C3 * 64)) \
	conv=fsync status=none
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C4 * 64)) \
	conv=fsync status=none
# Synchronous read-backs: queue behind the writes and prove they landed
# before the free-count assertions.
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C3 * 64)) \
	status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C4 * 64)) \
	status=none
assert_eq "the fill leaves 4 of 6 cache zones free" "4" "$(cache_free "$DM")"

# Repeated reads of the SMR chunk while the gate is closed: the first
# submission is refused by the gate at the worker entry (gated grows)
# and arms the ghost cooldown; later reads inside the window neither
# resubmit nor promote (ghost-hit-cooldown/promoting skip), and the
# chunk stays on the SMR.
for _r in 1 2 3 4 5; do read_chunk4k "$DM" "$C2"; done
assert_true "the closed gate refuses the promotions (gated grows)" \
	wait_promo "$DM" gated 1
# Poll quickly for the cooldown so the follow-up read is still inside the
# 1 s window armed by promotion_setup.
armed=0
for _i in $(seq 1 100); do
	if [ "$(promote_field "$DM" cooldowns)" -ge 1 ]; then
		armed=1
		break
	fi
	sleep 0.02
done
assert_eq "the gate refusal arms the ghost cooldown" "1" "$armed"
assert_eq "the closed gate produced exactly one submit" "1" \
	"$(promote_field "$DM" submits)"
# One more read inside the window must be skipped by the cooldown skip
# path, not turned into a fresh request_id.
read_chunk4k "$DM" "$C2"
assert_true "reads inside the cooldown are skipped" \
	[ "$(promote_field "$DM" ghost-hit-cooldown)" -ge 1 ]
assert_eq "the cooldown skip added no submit" "1" \
	"$(promote_field "$DM" submits)"
assert_eq "the gate keeps the chunk on the SMR (moved)" "0" \
	"$(promote_field "$DM" moved)"
assert_eq "the gate keeps the chunk on the SMR (cache free)" "4" \
	"$(cache_free "$DM")"

# Reopen the gate: the cache fill migrates away (reclaim gate off),
# then the gate comes back for the promotion itself.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "drain the cache fill"
set_target_param "$DM" reclaim_cache_free_hwm 60

# The gate-rejected reads above armed the ghost cooldown (1 s in this
# suite via promotion_setup); let it expire before the trigger read.
sleep 2
seq0=$(seq_free "$DM")
read_chunk4k "$DM" "$C2"
assert_true "the post-cooldown read promotes the chunk back to the SSD" \
	wait_promo "$DM" moved 1
assert_eq "the promotion consumed one cache zone" "5" "$(cache_free "$DM")"
assert_true "the promotion freed one sequential zone" \
	wait_seq_free "$DM" "$((seq0 + 1))"
assert_eq "the promotion freed one sequential zone" "$((seq0 + 1))" \
	"$(seq_free "$DM")"

# Data round trip through demotion + promotion.
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/promo-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
SUM_AFTER=$(sha256sum "$SCRATCH_DIR/promo-read.bin" | awk '{print $1}')
assert_eq "the payload survives demotion + promotion" \
	"$SUM_BEFORE" "$SUM_AFTER"

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Promoting dedup: one submit per entry lifetime
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C2" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

read_chunk4k "$DM" "$C2"
# Repeated reads inside the promoting window must not resubmit.
for _r in 1 2 3 4 5; do read_chunk4k "$DM" "$C2"; done
sleep 3
assert_eq "the promoting window dedups the reads (submits)" "1" \
	"$(promote_field "$DM" submits)"
# The window reads interrupt the in-flight copy (TERMINATE): the
# promotion may need the resume protocol or even the cooldown. Either
# way it lands; the cooldown case re-triggers with one more read.
if [ "$(promote_field "$DM" moved)" != "1" ]; then
	sleep 2
	read_chunk4k "$DM" "$C2"
fi
assert_true "the promotion lands" wait_promo "$DM" moved 1

# The entry is gone after the promotion: reads do not resubmit.
submits_now=$(promote_field "$DM" submits)
read_chunk4k "$DM" "$C2"
sleep 3
assert_eq "no submit after the entry was removed" "$submits_now" \
	"$(promote_field "$DM" submits)"

# A new demotion re-pushes the entry: the dedup is per-entry-lifetime.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
assert_true "the re-demoted chunk promotes again" \
	wait_promo "$DM" moved 2
assert_eq "the new entry lifetime submitted again" "$((submits_now + 1))" \
	"$(promote_field "$DM" submits)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Resume convergence under the debug copy slice (slice = B/2)
#
# With slice == ceil(B/2) the copy yields -EINTR after half the zone,
# resumes from copy_block, yields once more after the second half and
# completes on the third round (nothing left to copy): exactly two
# aborts, no restart from block 0.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
demote_chunk "$C2" "$PAYLOAD" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# B = weight of the chunk = 16384 blocks; slice = ceil(B/2).
set_module_param "$SLICE_P" 8192
read_chunk4k "$DM" "$C2"
assert_true "the sliced copy converges within three rounds" \
	wait_promo "$DM" moved 1
assert_eq "the slice produced exactly two aborts" "2" \
	"$(promote_field "$DM" aborts)"
r=$(promote_field "$DM" retries)
assert_true "the resume needed at least 2 retries (active + eintr)" \
	[ "$r" -ge 2 ]
assert_true "the resume stayed within 3 retries" \
	[ "$r" -le 3 ]

dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/promo-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
assert_eq "the payload survives the sliced promotion" \
	"$(sha256sum "$PAYLOAD" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/promo-read.bin" | awk '{print $1}')"

# Read-pressure accompaniment (weak assertion): under a continuous
# read loop the promotion still lands (the -EINTR resume protocol
# keeps it converging; exhaustion falls back to the cooldown and the
# ongoing reads re-trigger it). aborts only asserted monotonically:
# a real TERMINATE is timing-dependent.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
aborts0=$(promote_field "$DM" aborts)
( i=0
  while [ "$(promote_field "$DM" moved)" -lt 2 ] && [ "$i" -lt 6000 ]; do
	dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 \
		skip=$((C2 * 16384)) status=none
	i=$((i + 1))
  done ) &
READER=$!
assert_true "the promotion lands under continuous read pressure" \
	wait_promo "$DM" moved 2
wait "$READER" 2>/dev/null
aborts1=$(promote_field "$DM" aborts)
assert_true "aborts never decreases" [ "$aborts1" -ge "$aborts0" ]

set_module_param "$SLICE_P" 0
cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Cooldown rate limiting (slice = 1)
#
# One block per round: retry_eintr exhausts after three retries, the
# entry gets a 10 s cooldown, reads inside the window neither submit
# nor promote, the read after expiry re-triggers a fresh attempt.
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
read_chunk4k "$DM" "$C2"
assert_true "the sliced attempts exhaust into a cooldown" \
	wait_promo "$DM" cooldowns 1
assert_eq "the chunk did not move while throttled" "0" \
	"$(promote_field "$DM" moved)"

# Reads inside the cooldown window neither submit nor promote.
read_chunk4k "$DM" "$C2"
sleep 3
assert_eq "the cooldown window blocks resubmits" "1" \
	"$(promote_field "$DM" submits)"
assert_eq "the cooldown window blocks promotions" "0" \
	"$(promote_field "$DM" moved)"

# The read after the cooldown expiry re-triggers a fresh attempt.
sleep 2
read_chunk4k "$DM" "$C2"
assert_true "the post-cooldown read re-triggers" \
	wait_promo "$DM" cooldowns 2
assert_eq "the re-trigger submitted again" "2" \
	"$(promote_field "$DM" submits)"

# Without the slice the promotion completes.
set_module_param "$SLICE_P" 0
sleep 2
read_chunk4k "$DM" "$C2"
assert_true "the promotion completes without the slice" \
	wait_promo "$DM" moved 1

cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the promotion path did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "$TITLE"
