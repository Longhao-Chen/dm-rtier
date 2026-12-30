#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Tiering promotion (SMR -> SSD), part 5 of 5: the reclaim-abort classification
# (bitmap-invalidation failure injection, the abort/reset enqueue under strain
# and the real-error bounded retry) plus the read-only SMR rescue and the reads
# of a mapped read-only zone.
#
# Split out of the former single promotion suite; the shared fixtures live in
# tests/lib/promotion.sh, and the suite/section map is in tests/README.md.
#
# Sections 1-3 share one target (sections 2 and 3 reuse the chunk section 1
# staged), so they stay in this file. tier_enable is pinned 0 by the shared
# prologue: the demotions here must take the szone copy branch with no shadow.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"

TITLE="promotion: reclaim abort and read-only rescue"
promotion_setup "$TITLE"

# ---------------------------------------------------------------------------
# 1. Reclaim commit abort when the source bitmap invalidation fails
#
# rtier_reclaim_rnd_data() must not free/remap the cache zone if its
# bitmap invalidation fails: the seq copy is redundant, the chunk stays on
# the cache source (data intact) and the target must be quarantined/reset
# so a freed zone never carries a stale valid bitmap. Inject the failure
# (synthetic -EBUSY, so the worker requeues on the heartbeat rather than
# hot-looping), force one reclaim, then clear the hook and prove the same
# demotion completes and an offline check is clean.
# ---------------------------------------------------------------------------
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

# Gate closed for setup so writing the payload does not auto-demote it.
set_target_param "$DM" reclaim_cache_free_hwm 60
# tier_enable is pinned 0 in the prologue: the szone copy branch, no shadow.

IPAY="$SCRATCH_DIR/reclaim-abort.bin"
IREAD="$SCRATCH_DIR/reclaim-abort-read.bin"
dd if=/dev/urandom of="$IPAY" bs=1M count=64 status=none
ISUM=$(sha256sum "$IPAY" | awk '{print $1}')

dd if="$IPAY" of="/dev/mapper/$DM" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
	skip=$((C2 * 64)) status=none
free0=$(cache_free "$DM")
seq0=$(seq_free "$DM")
assert_true "payload chunk is cache-resident before the abort" \
	[ "$free0" -lt 6 ]

dmesg_mark
set_module_param "$INVAL_P" 1
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1

aborted=0
for _ in $(seq 1 30); do
	if dmesg_since | grep -q "demotion aborted"; then
		aborted=1
		break
	fi
	sleep 0.5
done
assert_eq "injected bitmap-invalidation failure aborted a demotion" \
	"1" "$aborted"
assert_eq "aborted reclaim keeps the cache zone allocated" \
	"$free0" "$(cache_free "$DM")"
assert_true "aborted demotion target is reset back to the free pool" \
	wait_seq_free "$DM" "$seq0"
assert_no_kernel_oops "aborted reclaim does not fault the kernel"

dd if="/dev/mapper/$DM" of="$IREAD" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
assert_eq "payload survives the aborted reclaim" "$ISUM" \
	"$(sha256sum "$IREAD" | awk '{print $1}')"

# Disarm and let the same cache zone demote normally.
set_module_param "$INVAL_P" 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "reclaim after clearing the injector"
dd if="/dev/mapper/$DM" of="$IREAD" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
assert_eq "payload survives the completed reclaim" "$ISUM" \
	"$(sha256sum "$IREAD" | awk '{print $1}')"

# ---------------------------------------------------------------------------
# 2. Abort/reset enqueue under strain (shadow_reset producer/consumer)
#
# rtier_promote_redundant_reset() enqueues on promote->shadow_reset from the
# reclaim worker (rtier_rwq_*), which runs in parallel with the reset worker
# (rtier_pwq_*) that peeks the same queue head. The enqueue therefore takes
# promote->lock (stage 41 repair): that peek holds promote->lock and no
# map_lock, so a map_lock-only publish has no release/acquire pairing with
# it.
#
# The race itself is invisible without KCSAN, so this section anchors the
# functional consequences and repeats them (each aborted attempt is a fresh
# enqueue from the reclaim worker racing the reset worker):
#  - the enqueued zone is really seen: the reset returns it to the seq free
#    pool in every cycle (a lost list node strands it -> wait_seq_free times
#    out, and the free count never comes back);
#  - nothing is quarantined by the pinned-retry bound (poisoned stays 0);
#  - the injected failure is not data loss: cache source keeps the payload.
# Red condition: dropping the enqueue (or losing the list node). Removing
# only the spin_lock is NOT red here - only KCSAN can flag that.
# The abort log line is DMERR_LIMIT (10 lines / 5 s): keep the cycle count
# below that or the per-cycle grep marker goes blind.
# ---------------------------------------------------------------------------
SPAY="$SCRATCH_DIR/reclaim-strain.bin"
SREAD="$SCRATCH_DIR/reclaim-strain-read.bin"
dd if=/dev/urandom of="$SPAY" bs=1M count=64 status=none
SSUM=$(sha256sum "$SPAY" | awk '{print $1}')

# Gate closed so writing does not auto-demote the fresh cache zone.
set_target_param "$DM" reclaim_cache_free_hwm 60
dd if="$SPAY" of="/dev/mapper/$DM" bs=1M count=64 seek=$((C3 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C3 * 64)) \
	status=none
sfree0=$(cache_free "$DM")
sseq0=$(seq_free "$DM")
assert_true "strain chunk is cache-resident before the aborts" \
	[ "$sfree0" -lt 6 ]

# Keep the injector armed across the whole loop: no attempt may complete, so
# every assertion below is stable and every cycle is one more enqueue.
set_target_param "$DM" reclaim_cache_free_hwm 0
set_module_param "$INVAL_P" 1
for strain in 1 2 3; do
	dmesg_mark
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	aborted=0
	for _ in $(seq 1 40); do
		if dmesg_since | grep -q "demotion aborted"; then
			aborted=1
			break
		fi
		sleep 0.5
	done
	assert_eq "strain $strain: the abort enqueued a redundant reset" \
		"1" "$aborted"
	assert_eq "strain $strain: the cache source keeps its zone" \
		"$sfree0" "$(cache_free "$DM")"
	assert_true "strain $strain: the queued zone is reset back to free" \
		wait_seq_free "$DM" "$sseq0"
	# The shadow segment is not emitted while the master switch is off and
	# every counter is zero, so an absent segment means "nothing was ever
	# quarantined" just as an explicit 0 does.
	assert_eq "strain $strain: nothing was quarantined" "0" \
		"$(shadow_field "$DM" poisoned | grep . || echo 0)"
done
# Close the gate before disarming, so no attempt completes under the next
# section's feet and the payload stays exactly where it was written.
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$INVAL_P" 0
assert_no_kernel_oops "the repeated aborts do not fault the kernel"
dd if="/dev/mapper/$DM" of="$SREAD" bs=1M count=64 skip=$((C3 * 64)) \
	status=none
assert_eq "payload survives three aborted demotions" "$SSUM" \
	"$(sha256sum "$SREAD" | awk '{print $1}')"

# ---------------------------------------------------------------------------
# 3. Real-error classification: bounded retry, then heartbeat back-off
#
# The injector's legacy value 1 returns -EBUSY, which the reclaim worker
# classifies as "back off to the heartbeat" immediately - so the tests
# above never exercise the REAL-error classification. Real invalidation
# errors are -EIO/-ENOMEM (a bitmap mblock read/alloc failure in
# rtier_invalidate_blocks): with the gate open they used to fall through
# to an unbounded delay-0 requeue, hot-spinning the reclaim kworker for as
# long as the error persisted on an alive device. The worker now retries
# at delay 0 at most RTIER_RECLAIM_ERR_STREAK_MAX (4) times and then backs
# off to the heartbeat until a pass succeeds.
#
# Inject errno 5 (-EIO) and count the "demotion aborted" log lines after
# the burst: the bounded code settles at ~4 (the streak max), the old code
# spins straight into the DMERR_LIMIT burst cap (10 lines / 5 s) and keeps
# growing every interval. Timing budget: each aborting pass still does a
# full 64 MiB copy, so the four-pass burst takes ~2-3 s; sample at +5 s
# and again at +9 s (fixed: 4 then 4; spinning: 10 then 20).
# ---------------------------------------------------------------------------
set_module_param "$INVAL_P" 5        # -EIO (real-error class), gate still 60
dmesg_mark
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1

# Pin the heartbeat long so the short window after the burst cannot catch an
# ordinary heartbeat requeue: once the burst has settled, only a delay-0 spin
# could add more aborts. Restored after the assertion.
set_target_param "$DM" reclaim_heartbeat 60

aborted=0
for _ in $(seq 1 40); do
	if [ "$(dmesg_since | grep -c "demotion aborted")" -ge 1 ]; then
		aborted=1
		break
	fi
	sleep 0.5
done
assert_eq "the real -EIO aborts the demotion" "1" "$aborted"

# Wait for the burst to reach the streak bound instead of a fixed sample
# window: every aborting pass still copies a full chunk, which on a loaded
# host can take several seconds. "Unchanged across three consecutive 2 s
# samples" can therefore land *inside* one pass, break the wait early and
# let a later abort trip the not-spinning assertion (reproduced on the
# test host in 1 of 5 runs: burst=1, later 2). The bounded code emits
# exactly the streak max (4: three delay-0 retries, then the heartbeat
# back-off) and then nothing until the 60 s heartbeat, so waiting for that
# count is deterministic. A spinning worker reaches the count immediately
# and then keeps growing, so the settled assertion below still catches the
# regression.
STREAK_MAX=4
burst=0
for _ in $(seq 1 45); do
	burst=$(dmesg_since | grep -c "demotion aborted")
	[ "$burst" -ge "$STREAK_MAX" ] && break
	sleep 2
done
assert_true "the abort burst produced at least one abort" \
	[ "$burst" -ge 1 ]
assert_true "the abort burst respects the streak bound" \
	[ "$burst" -le 6 ]
sleep 5
again=$(dmesg_since | grep -c "demotion aborted")
assert_eq "the worker is in heartbeat back-off, not spinning" \
	"$burst" "$again"
set_target_param "$DM" reclaim_heartbeat 10
assert_eq "the armed period demotes nothing (cache source kept)" \
	"$sfree0" "$(cache_free "$DM")"
assert_true "every aborted target is reset back to the free pool" \
	wait_seq_free "$DM" "$sseq0"

# Disarm (gate first, then the injector) and let the same cache zone
# demote normally - recovery proves the error path leaves no debris.
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$INVAL_P" 0
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "reclaim after clearing the real-error injector"
set_target_param "$DM" reclaim_cache_free_hwm 60
dd if="/dev/mapper/$DM" of="$SREAD" bs=1M count=64 skip=$((C3 * 64)) \
	status=none
assert_eq "payload survives the real-error abort and recovery" "$SSUM" \
	"$(sha256sum "$SREAD" | awk '{print $1}')"
assert_eq "the error streak leaves nothing quarantined" "0" \
	"$(shadow_field "$DM" poisoned | grep . || echo 0)"
assert_no_kernel_oops "the real-error classification does not fault the kernel"


"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
assert_true "offline check is clean after the abort/recovery cycle" \
	"$DMRADM" --check "$CACHE" "$ZDEV"
cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Read-only SMR rescue: a wp-less dzone must be copied OUT, not written
#
# A chunk mapped to a zone that degrades to READONLY keeps its newer data
# in the cache buffer. The reclaim direction test cannot use wp_block
# (clamped to 0 for a wp-less zone) or it picks rtier_reclaim_buf and
# writes back into the read-only zone. The rescue must merge the SMR zone
# OUT into the cache buffer (rtier_reclaim_seq_data) and quarantine the
# degraded zone off the allocation lists.
# ---------------------------------------------------------------------------
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
# Consume the three conventional SMR zones (global ids 1-3) first: the
# wp_block==0 length/corruption semantics (and the direction bug) only
# apply to a hard-sequential zone, id >= 4.
for _f in 3 4 5; do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
		seek=$((_f * 64)) conv=fsync status=none
	dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
		skip=$((_f * 64)) status=none
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	wait_free "$DM" 6 || fail "demote filler chunk $_f"
done

RPAY="$SCRATCH_DIR/ro-rescue.bin"
RREAD="$SCRATCH_DIR/ro-rescue-read.bin"
dd if=/dev/urandom of="$RPAY" bs=1M count=64 status=none
RSUM=$(sha256sum "$RPAY" | awk '{print $1}')

dd if="$RPAY" of="/dev/mapper/$DM" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
	skip=$((C2 * 64)) status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "demote the payload chunk"
assert_eq "the payload chunk is SMR-resident" "6" "$(cache_free "$DM")"

# Close the reclaim gate before buffering: with the gate open (hwm 0 =
# unconditional reclaim) the next reclaim heartbeat merges the fresh buffer
# zone back into the SMR data zone (rtier_reclaim_buf) and frees it, so the
# offline map below reads bzone UNMAPPED and this section's premise is gone.
# Measured: the merge lands at ~11 s = one reclaim_heartbeat after the write,
# i.e. the outcome depended on how fast ckpt+stop beat that heartbeat. The
# gate is reopened right after the restart below, so the rescue itself still
# runs with reclaim on.
set_target_param "$DM" reclaim_cache_free_hwm 60

# Buffer the chunk: re-write its first 4K (the SAME bytes, so the payload
# checksum stays invariant) to allocate the cache bzone.
dd if="$RPAY" of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((C2 * 16384)) conv=fsync status=none
assert_eq "the buffered overwrite consumed one cache zone" "5" \
	"$(cache_free "$DM")"
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
ids=$(map_ids "$CACHE" "$C2")
RDZ=$(printf '%s' "$ids" | awk '{print $1}')
RBZ=$(printf '%s' "$ids" | awk '{print $2}')
assert_true "chunk maps to an SMR data zone" [ "$RDZ" != "$UNMAPPED_ID" ]
assert_true "payload chunk sits on a hard-sequential zone" [ "$RDZ" -ge 4 ]
assert_true "chunk has a cache buffer zone" [ "$RBZ" != "$UNMAPPED_ID" ]

# Arm via set_module_param (its EXIT record restores OFF), then disarm
# with a bare write so the recorded restore value stays OFF.
if set_module_param "$READONLY_P" "$RDZ"; then
	:
else
	fail "arm the read-only zone injector" "tier_debug_zone_readonly missing"
fi
assert_true "restart with the source zone forced read-only" \
	"$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 0

dmesg_mark
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
sleep 5
assert_no_kernel_oops "read-only rescue does not fault the kernel"
dd if="/dev/mapper/$DM" of="$RREAD" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
assert_eq "payload survives the read-only rescue" "$RSUM" \
	"$(sha256sum "$RREAD" | awk '{print $1}')"

echo "$UNMAPPED_ID" > "$READONLY_P" 2>/dev/null
# hwm 0 is unconditional reclaim, so the rescued chunk is also re-demoted
# onto a fresh writable SMR zone. Close the gate before the final parse: we
# assert the chunk LEFT the degraded zone, not which healthy zone it sits on.
set_target_param "$DM" reclaim_cache_free_hwm 100
sleep 2
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
ids=$(map_ids "$CACHE" "$C2")
assert_true "the chunk no longer maps to the degraded zone" \
	[ "$(printf '%s' "$ids" | awk '{print $1}')" != "$RDZ" ]
assert_eq "no chunk references the degraded zone any more" "0" \
	"$(map_refs "$CACHE" "$RDZ")"
assert_true "the rescued chunk stayed mapped" \
	[ "$(printf '%s' "$ids" | awk '{print $1}')" != "$UNMAPPED_ID" ]
cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Reads of a mapped read-only zone stay intact (no wp-gated zero-fill)
#
# The read path bounds its bitmap check with chunk_block < wp_block. A
# read-only/offline zone reports wp == -1 and wp_block is clamped to 0, so
# without the bitmap-authoritative exemption the gate is skipped and every
# block is zero-filled - the mapping looks readable but returns zeros. The
# degraded chunk's payload must read back byte-identical (§4 above).
# ---------------------------------------------------------------------------
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
# Conventional-zone warm-up so the payload lands on a hard-sequential zone
# (id >= 4), the class whose wp_block the clamp actually zeroes.
for _f in 3 4 5; do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
		seek=$((_f * 64)) conv=fsync status=none
	dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
		skip=$((_f * 64)) status=none
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	wait_free "$DM" 6 || fail "demote filler chunk $_f"
done

PPAY="$SCRATCH_DIR/ro-read.bin"
PREAD="$SCRATCH_DIR/ro-read-read.bin"
dd if=/dev/urandom of="$PPAY" bs=1M count=64 status=none
PSUM=$(sha256sum "$PPAY" | awk '{print $1}')

dd if="$PPAY" of="/dev/mapper/$DM" bs=1M count=64 \
	seek=$((C2 * 64)) conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
	skip=$((C2 * 64)) status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "demote the payload chunk"
assert_eq "the payload chunk is SMR-resident" "6" "$(cache_free "$DM")"
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
ids=$(map_ids "$CACHE" "$C2")
PDZ=$(printf '%s' "$ids" | awk '{print $1}')
assert_true "payload chunk maps to an SMR data zone" \
	[ "$PDZ" != "$UNMAPPED_ID" ]
assert_true "payload chunk sits on a hard-sequential zone" [ "$PDZ" -ge 4 ]

if set_module_param "$READONLY_P" "$PDZ"; then
	:
else
	fail "arm the read-only zone injector" "tier_debug_zone_readonly missing"
fi
assert_true "restart with the source zone forced read-only" \
	"$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

dmesg_mark
dd if="/dev/mapper/$DM" of="$PREAD" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
assert_eq "a mapped read-only zone still reads its data back" "$PSUM" \
	"$(sha256sum "$PREAD" | awk '{print $1}')"
assert_no_kernel_oops "reading a mapped read-only zone does not fault"

echo "$UNMAPPED_ID" > "$READONLY_P" 2>/dev/null
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
cleanup_tracked

# ---------------------------------------------------------------------------
# 6. A degraded (READONLY) tertiary/checkpoint zone must not make the device
# unloadable. Zone 0 of the zoned device hosts the tertiary super block and
# the checkpoint mirror; it is marked META before the zone-condition split
# (P2/K-1), so a ctr-time degradation still loads and serves data. Before
# the fix META was set only in the non-degraded branch and rtier_load_sb()
# refused the whole device with a misleading "not marked as metadata zone".
# ---------------------------------------------------------------------------
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }

# Arm the injector for global zone 0 before the first ctr.
set_module_param "$READONLY_P" 0
assert_true "the target loads with a degraded tertiary/checkpoint zone" \
	start_pair
set_target_param "$DM" reclaim_cache_free_hwm 60

Z0_PAY="$SCRATCH_DIR/ro-zone0.bin"
dd if=/dev/urandom of="$Z0_PAY" bs=1M count=4 status=none
dd if="$Z0_PAY" of="/dev/mapper/$DM" bs=1M count=4 seek=$((C2 * 64)) \
	conv=fsync status=none
assert_eq "the target serves data with a degraded zone 0" \
	"$(sha256sum "$Z0_PAY" | awk '{print $1}')" \
	"$(dd if="/dev/mapper/$DM" bs=1M count=4 skip=$((C2 * 64)) status=none | \
	   sha256sum | awk '{print $1}')"

# Disarm with a bare write so the recorded EXIT value stays OFF (AGENTS).
echo "$UNMAPPED_ID" > "$READONLY_P" 2>/dev/null
assert_no_kernel_oops "a degraded tertiary/checkpoint zone does not fault"
cleanup_tracked

# ---------------------------------------------------------------------------
# 7. Successful pass that closes the gate resets err_streak
#
# Bring the failure streak to the cap with the real -EIO injector, then
# clear the injector and drive one successful demotion with the hwm mark
# placed so that success raises free above it: the worker tail takes the
# !rtier_should_reclaim() early return, which must still clear the streak.
# Re-arm -EIO with the gate open: a reset streak retries to the cap again
# (four abort logs), while a stale streak==4 backs off on the first error
# (only one abort).
# ---------------------------------------------------------------------------
new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

# Fill 4 of 6 cache zones: free 2/6 = 33% stays above hwm 20, so the fill
# itself does not trigger reclaim.
set_target_param "$DM" reclaim_cache_free_hwm 20
for _c in $C2 $C3 $C4 5; do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
		seek=$((_c * 64)) conv=fsync status=none
done
assert_eq "the fill leaves 2 of 6 cache zones free" "2" \
	"$(cache_free "$DM")"

# hwm 40: free 33% is below the mark (needs reclaim), but one successful
# migration raises free to 3/6 = 50%, closing the gate at the worker tail.
set_target_param "$DM" reclaim_cache_free_hwm 40
set_target_param "$DM" reclaim_heartbeat 60
set_module_param "$INVAL_P" 5
dmesg_mark
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
STREAK_MAX=4
burst=0
for _i in $(seq 1 30); do
	burst=$(dmesg_since | grep -c "demotion aborted")
	[ "$burst" -ge "$STREAK_MAX" ] && break
	sleep 1
done
assert_true "the initial error burst reaches the streak bound" \
	[ "$burst" -ge "$STREAK_MAX" ]

# Let the worker settle on the 60 s heartbeat, clear the injector and
# drive exactly one successful pass through a fresh reclaim message.
sleep 2
set_module_param "$INVAL_P" 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 3 || fail "one successful pass migrates one cache zone"
assert_eq "the success is not followed by an immediate retry" "3" \
	"$(cache_free "$DM")"

# Reopen the gate (free 50% < hwm 60), re-arm -EIO and drive the next
# burst. With the reset in place it takes four aborts again; without it
# the stale streak caps on the very first error and only one is logged.
set_target_param "$DM" reclaim_cache_free_hwm 60
set_module_param "$INVAL_P" 5
dmesg_mark
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
rebound=0
for _i in $(seq 1 12); do
	rebound=$(dmesg_since | grep -c "demotion aborted")
	[ "$rebound" -ge "$STREAK_MAX" ] && break
	sleep 1
done
assert_true "a successful pass resets err_streak (next burst retries to the cap)" \
	[ "$rebound" -ge "$STREAK_MAX" ]
set_module_param "$INVAL_P" 0
assert_no_kernel_oops "the err_streak reset scenario does not fault"

cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the promotion path did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "$TITLE"
