#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# SMR shadow zones: zero-writeback eviction, shadow observation,
# mount normalization and the checkpoint data recovery.
#
# A shadow is the redundant SMR copy of a promoted (SSD-resident)
# chunk: the eviction switches back to it without copying anything.
# The suite exercises the full lifecycle (create / consume / write
# invalidation / discard partial sync / pressure reap / switch drain /
# crash round trip / recovery), the recovery normalization (reset
# shadow zones and colliding mirror entries degrade, never abort) and
# the three-piece invariant on every error path.
#
# Field discipline (t24/t25): middle chunks only (udev probes read the
# first and last chunk and rotate LRU state), mkfs paths use
# -E lazy_itable_init=0 (no background writes), every module-parameter
# pin goes through set_module_param at the top level (never in a
# subshell), the reclaim gate is pinned to 0 for migrations and
# restored to 60 before any promotion, and the settle loops are on
# the 10s+ scale. The shadow switch itself is pinned in the prologue
# (1) so the whole suite runs with shadows on.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "shadow zones"

if ! is_root; then
	skip "shadow zone tests" "requires root"; print_summary "shadow zones"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "shadow zone tests" "dmradm not built"; print_summary "shadow zones"; exit 0
fi
if ! have_zloop; then
	skip "shadow zone tests" "zloop unavailable"; print_summary "shadow zones"; exit 0
fi

DM="${DM_PREFIX}shadow"

HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
FREE_HWM_P="/sys/module/dm_rtier/parameters/tier_promote_free_hwm"
ENABLE_P="/sys/module/dm_rtier/parameters/tier_enable"
GHOST_P="/sys/module/dm_rtier/parameters/tier_promote_ghost"
HEAT_P="/sys/module/dm_rtier/parameters/tier_promote_heat"
PERIOD_P="/sys/module/dm_rtier/parameters/tier_heat_age_period"
MIN_P="/sys/module/dm_rtier/parameters/tier_promote_heat_min"
SHADOW_P="/sys/module/dm_rtier/parameters/tier_shadow"
PRESSURE_P="/sys/module/dm_rtier/parameters/tier_shadow_pressure"

# Payload chunks: middle chunks only (see the header).
C2=2
C3=3
C4=4

dmesg_mark

# ---------------------------------------------------------------------------
# Prologue: pin the aging period (the scan timer arms from the ctr-time
# value; the pressure reaper runs in the scan work) and the tiering
# switches before the first ctr.
# ---------------------------------------------------------------------------

modprobe dm-rtier >/dev/null 2>&1 || true
set_module_param "$PERIOD_P" 2
set_module_param "$ENABLE_P" 0
set_module_param "$SHADOW_P" 1
set_module_param "$PRESSURE_P" 10

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Wait until the free cache zone count reaches (or passes) the goal.
wait_free() {
	local dm="$1" goal="$2" i

	for i in $(seq 1 60); do
		[ "$(cache_free "$dm")" -ge "$goal" ] && return 0
		sleep 1
	done
	return 1
}

# Wait until the named shadow counter reaches (or passes) the goal.
wait_shadow() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 90); do
		[ "$(shadow_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

# Wait until a shell condition (evaluated in the current shell, so
# suite functions like seq_free are visible) holds.
wait_until() {
	local what="$1" cond="$2" i

	for i in $(seq 1 60); do
		eval "$cond" >/dev/null 2>&1 && return 0
		sleep 1
	done
	return 1
}

new_pair() {
	ZDEV=$(zloop_create 0 2048 64 4) || return 1
	CACHE=$(loop_create shadow-cache "${1:-512M}") || return 1
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	ZONE_BLOCKS=$((ZONE_SECTORS / 8))
	SMR_ZONES=$(( $(blockdev --getsz "$ZDEV") / ZONE_SECTORS ))
}

start_pair() {
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

# Write a deterministic payload chunk, prove it landed, migrate it to
# the SMR (the gate must already be pinned to 0) and wait until the
# free cache count is back to the layout maximum.
demote_chunk() {
	local chunk="$1" payload="${2:-}" mb

	mb=$((chunk * 64))

	if [ -n "$payload" ]; then
		dd if="$payload" of="/dev/mapper/$DM" bs=1M count=64 \
			seek="$mb" conv=fsync status=none || return 1
		dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$mb" \
			status=none || return 1
	else
		dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
			seek="$mb" conv=fsync status=none || return 1
		dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$mb" \
			status=none || return 1
	fi
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	wait_until "cache back to the layout maximum" \
		'[ "$(cache_free '"$DM"')" -ge "$(cache_total '"$DM"')" ]' \
		|| return 1
	return 0
}

# One 4K read bio at the chunk start of the given device: exactly one
# promotion submit.
read_chunk4k() {
	local dm="$1" chunk="$2"

	dd if="/dev/mapper/$dm" of=/dev/null bs=4K count=1 \
		skip=$((chunk * 16384)) status=none
}

# Promote a demoted chunk: the demotion pushed its ghost entry, one
# read submits the promotion, the shadow appears (the source SMR zone
# stays as the redundant copy: held 1, no sequential zone freed).
promote_chunk() {
	local chunk="$1"

	set_target_param "$DM" reclaim_cache_free_hwm 60
	read_chunk4k "$DM" "$chunk"
	wait_promo "$DM" moved 1 || return 1
	wait_shadow "$DM" held 1 || return 1
	return 0
}

wait_promo() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 90); do
		[ "$(promote_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

# ---------------------------------------------------------------------------
# 1. Observation baseline: the unconditional counters count with the
# shadow switch in both states (the discriminator of "unconditional").
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" tier_shadow 0

o1=$(shadow_obs_seg "$DM")
w1=$(printf '%s' "$o1" | grep -oP '(^| )writes \K\d+')
r1=$(printf '%s' "$o1" | grep -oP '(^| )reads \K\d+')
d1=$(printf '%s' "$o1" | grep -oP 'discards \K\d+')

dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 status=none
blkdiscard -o 0 -l 4096 "/dev/mapper/$DM" >/dev/null 2>&1

o2=$(shadow_obs_seg "$DM")
w2=$(printf '%s' "$o2" | grep -oP '(^| )writes \K\d+')
r2=$(printf '%s' "$o2" | grep -oP '(^| )reads \K\d+')
d2=$(printf '%s' "$o2" | grep -oP 'discards \K\d+')

assert_true "the observation counts writes with the shadow switch off" \
	[ "${w2:-0}" -gt "${w1:-0}" ]
assert_true "the observation counts reads with the shadow switch off" \
	[ "${r2:-0}" -gt "${r1:-0}" ]
assert_true "the observation counts discards with the shadow switch off" \
	[ "${d2:-0}" -gt "${d1:-0}" ]
assert_eq "the shadow segment reports eff off with the switch off" "off" \
	"$(shadow_field "$DM" eff)"

# Same again with the switch on: the counters are unconditional, the
# eff token flips.
set_target_param "$DM" tier_shadow 1

o1=$(shadow_obs_seg "$DM")
w1=$(printf '%s' "$o1" | grep -oP '(^| )writes \K\d+')
r1=$(printf '%s' "$o1" | grep -oP '(^| )reads \K\d+')
d1=$(printf '%s' "$o1" | grep -oP 'discards \K\d+')

dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 seek=8 status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 skip=8 status=none
blkdiscard -o $((8 * 4096)) -l 4096 "/dev/mapper/$DM" >/dev/null 2>&1

o2=$(shadow_obs_seg "$DM")
w2=$(printf '%s' "$o2" | grep -oP '(^| )writes \K\d+')
r2=$(printf '%s' "$o2" | grep -oP '(^| )reads \K\d+')
d2=$(printf '%s' "$o2" | grep -oP 'discards \K\d+')

assert_true "the observation counts writes with the shadow switch on" \
	[ "${w2:-0}" -gt "${w1:-0}" ]
assert_true "the observation counts reads with the shadow switch on" \
	[ "${r2:-0}" -gt "${r1:-0}" ]
assert_true "the observation counts discards with the shadow switch on" \
	[ "${d2:-0}" -gt "${d1:-0}" ]
assert_eq "the shadow segment reports eff on with the switch on" "on" \
	"$(shadow_field "$DM" eff)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Creation + zero-writeback eviction
#
# Demote a payload chunk, promote it (the source SMR zone becomes the
# shadow: held 1, and - unlike a plain promotion - NO sequential zone
# is freed), evict it (held drops, evictions grows, and again no new
# sequential zone is allocated: seq_free stays put), round trip the
# data, and repeat the promote+evict cycle: the seq-zone weight sum
# never changes (no SMR write happened).
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

PAYLOAD="$SCRATCH_DIR/shadow-payload.bin"
dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
SUM_BEFORE=$(sha256sum "$PAYLOAD" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD" || fail "migrate the payload chunk"
assert_eq "the demotion pushed one ghost entry" "1" \
	"$(promote_field "$DM" ghost)"

seq0=$(seq_free "$DM")
promote_chunk "$C2" || fail "promote the payload chunk"
assert_eq "the shadow creation holds one shadow" "1" \
	"$(shadow_field "$DM" held)"
assert_eq "the shadow creation frees no sequential zone" "$seq0" \
	"$(seq_free "$DM")"

# Data round trip: promote -> read back.
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/shadow-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
SUM_AFTER=$(sha256sum "$SCRATCH_DIR/shadow-read.bin" | awk '{print $1}')
assert_eq "the payload survives the promotion" "$SUM_BEFORE" "$SUM_AFTER"

# Evict: the reclaim gate off drives the cache->SMR demotion, which
# consumes the shadow (zero write-back).
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "the eviction consumes the shadow" \
	wait_shadow "$DM" evictions 1
assert_eq "the zero-writeback eviction held no shadow left" "0" \
	"$(shadow_field "$DM" held)"
assert_eq "the zero-writeback eviction allocates no sequential zone" "$seq0" \
	"$(seq_free "$DM")"

# Data round trip: eviction -> read back (the chunk is on the SMR
# again, on the very zone the shadow held).
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/shadow-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
SUM_AFTER=$(sha256sum "$SCRATCH_DIR/shadow-read.bin" | awk '{print $1}')
assert_eq "the payload survives the zero-writeback eviction" \
	"$SUM_BEFORE" "$SUM_AFTER"

# The hwm-0 readback above read the SMR chunk while its ghost entry was
# armed; the resulting promotion attempts were gate-rejected, which arms
# the ghost cooldown (default 10 s). Wait it out before the trigger read
# of the second cycle, or that read would be skipped by the cooldown.
sleep 11

# Second promote+evict cycle: zero SMR writes means the seq-zone
# weight sum is unchanged end to end. The sum is taken from the dump
# §5 zone table (independent of the live accounting). Guard: at least
# one seq-req row must match, otherwise both sums would degrade to
# "no rows" and compare equal trivially (dump format drift would
# silently green the assertion).
seq_weight_sum() {
	"$DMRADM" --dump "$CACHE" "$ZDEV" --dump-zones 2>/dev/null | \
		awk '$3=="seq-req" { w=$17; s+=w; n++ }
		     END { if (!n) { print -1; exit 1 } print s+0 }'
}

set_target_param "$DM" reclaim_cache_free_hwm 60
WSUM_BEFORE=$(seq_weight_sum) ||
	fail "the zone dump lists seq-req zones"
read_chunk4k "$DM" "$C2"
wait_promo "$DM" moved 2 || fail "second promotion"
assert_eq "the second promotion holds the shadow again" "1" \
	"$(shadow_field "$DM" held)"
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "the second eviction is zero-writeback too" \
	wait_shadow "$DM" evictions 2
WSUM_AFTER=$(seq_weight_sum) ||
	fail "the zone dump lists seq-req zones"
assert_eq "no SMR write happened across promote+evict cycles" \
	"$WSUM_BEFORE" "$WSUM_AFTER"

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Write invalidation: a cache write kills the shadow wholesale
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C3" || fail "migrate the chunk"
promote_chunk "$C3" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

seq0=$(seq_free "$DM")
# Write 4K into the SSD copy: the shadow goes stale wholesale.
dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((C3 * 16384)) conv=fsync status=none
assert_true "the cache write invalidates the shadow" \
	wait_shadow "$DM" invals 1
assert_eq "the invalidated shadow is not held anymore" "0" \
	"$(shadow_field "$DM" held)"
# The shadow zone comes back through the asynchronous reset: seq_free
# eventually grows by one.
assert_true "the shadow zone is reset and freed" \
	wait_until "seq_free back to the layout maximum" \
		'[ "$(seq_free '"$DM"')" -ge '"$((seq0 + 1))"' ]'

# The eviction now takes the regular copy path (allocating a fresh
# sequential zone for the write-invalidated chunk data).
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "evict the written chunk"

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Discard partial sync: discarded blocks stay dead through a
# zero-writeback eviction (the design's highest-value assertion)
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

PAYLOAD="$SCRATCH_DIR/shadow-discard.bin"
dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
SUM_BEFORE=$(sha256sum "$PAYLOAD" | awk '{print $1}')

demote_chunk "$C4" "$PAYLOAD" || fail "migrate the payload chunk"
promote_chunk "$C4" || fail "promote the payload chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

# Discard 16M in the middle of the chunk (blocks 16M..32M): the
# shadow is NOT killed, the deleted blocks are mirrored into its
# bitmap. Head and tail stay intact on both sides of the hole.
blkdiscard -o $(((C4 * 64 + 16) * 1024 * 1024)) -l $((16 * 1024 * 1024)) \
	"/dev/mapper/$DM" >/dev/null 2>&1
sleep 2
assert_eq "the discard does not kill the shadow" "1" \
	"$(shadow_field "$DM" held)"
assert_true "the discard was observed" \
	[ "$(printf '%s' "$(shadow_obs_seg "$DM")" | \
	     grep -oP 'discards \K\d+')" -ge 1 ]

# Evict: zero-writeback onto the shadow.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "the eviction consumes the shadow" \
	wait_shadow "$DM" evictions 1

# Read back: the discarded 16M range is zero, head and tail round
# trip byte for byte.
ZERO_SUM=$(dd if=/dev/zero bs=1M count=16 status=none | sha256sum | \
	awk '{print $1}')
hole_sum=$(dd if="/dev/mapper/$DM" bs=1M count=16 \
	skip=$(((C4 * 64) + 16)) status=none | sha256sum | awk '{print $1}')
assert_eq "the discarded blocks read back as zero" "$ZERO_SUM" "$hole_sum"
head_before=$(dd if="$PAYLOAD" bs=1M count=16 status=none | sha256sum | \
	awk '{print $1}')
tail_before=$(dd if="$PAYLOAD" bs=1M count=32 skip=32 status=none | \
	sha256sum | awk '{print $1}')
head_after=$(dd if="/dev/mapper/$DM" bs=1M count=16 skip=$((C4 * 64)) \
	status=none | sha256sum | awk '{print $1}')
tail_after=$(dd if="/dev/mapper/$DM" bs=1M count=32 \
	skip=$(((C4 * 64) + 32)) status=none | sha256sum | awk '{print $1}')
assert_eq "the head of the chunk survives the discard+eviction" \
	"$head_before" "$head_after"
assert_eq "the tail of the chunk survives the discard+eviction" \
	"$tail_before" "$tail_after"

cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Crash round trip: the shadow survives an unmount and the mount
# normalization accepts it (the persistence discriminator)
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
# tier_enable must survive the crash round trip: the remounted ctr below
# copies the module-parameter default, so pin it globally before the first
# start (this target's ctr copies it too). The per-target message alone
# would be lost when the target is removed.
set_module_param "$ENABLE_P" 1
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C2" || fail "migrate the chunk"
promote_chunk "$C2" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

# Give the periodic flush time to land the shadow table entry, then
# remove the target (its dtr flushes again - the entry, the map and
# the bitmap are all durable).
sleep 12
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# The offline check tolerates the referenced shadow residue.
out=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check tolerates the shadow residue" "0" "$rc"
assert_contains "check reports the shadow residue" "$out" \
	"shadow residue"

# Mount normalization accepts the shadow: held 1 right after start.
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"
assert_eq "the mount normalization accepts the shadow" "1" \
	"$(shadow_field "$DM" held)"

# The accepted shadow still evicts with zero write-back and the data
# round trips.
seq0=$(seq_free "$DM")
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "the remounted shadow evicts zero-writeback" \
	wait_shadow "$DM" evictions 1
assert_eq "the remounted eviction allocates no sequential zone" "$seq0" \
	"$(seq_free "$DM")"
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 \
	skip=$((C2 * 16384)) status=none
ok "the remounted shadow data is readable"

cleanup_tracked

# ---------------------------------------------------------------------------
# 5b. Write invalidation crash round trip: a written shadow must not
# survive a remount (the invalidation is flushed with the write; the
# eviction after the remount serves the new data, never the stale
# shadow). This is a correctness regression test, NOT the
# discriminator of the mutation "drop the synchronous write
# invalidation": with both the correct implementation and that
# mutation the entry clear lands with the flush and the remount
# reads held 0 either way, so the mutation's crash window has no
# constructible test here (static-review conclusion).
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
# Same crash-round-trip discipline as §5: tier_enable must survive the
# remount below (it gates the shadow segment emission and the scan
# drain), so pin it globally before the first start.
set_module_param "$ENABLE_P" 1
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "migrate the chunk"
promote_chunk "$C2" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

# Write 4K of a recognisable pattern: the shadow goes stale.
printf 'shadow-invalid-pattern' | dd of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((C2 * 16384)) conv=fsync status=none
assert_true "the write invalidates the shadow" \
	wait_shadow "$DM" invals 1
assert_eq "the write drops the shadow" "0" "$(shadow_field "$DM" held)"

# Flush the invalidation, then crash-round-trip the target.
sleep 12
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"
assert_eq "the written shadow does not survive the remount" "0" \
	"$(shadow_field "$DM" held)"

# Evict and prove the NEW data is served (the mutation would
# zero-writeback the stale shadow instead).
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "evict the written chunk"
pattern=$(dd if="/dev/mapper/$DM" bs=4K count=1 skip=$((C2 * 16384)) \
	status=none)
assert_eq "the eviction after the remount serves the written data" \
	"shadow-invalid-pattern" "$pattern"

cleanup_tracked

# ---------------------------------------------------------------------------
# 6. Pressure reaping: the oldest shadows go back to the write path
# ---------------------------------------------------------------------------

# A larger cache: two promoted chunks must keep the free percentage
# above the promotion gate (70).
new_pair 1024M || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

PAYLOAD6="$SCRATCH_DIR/shadow-reap.bin"
dd if=/dev/urandom of="$PAYLOAD6" bs=1M count=64 status=none
SUM6=$(sha256sum "$PAYLOAD6" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD6" || fail "migrate the first chunk"
demote_chunk "$C3" || fail "migrate the second chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C2"
read_chunk4k "$DM" "$C3"
wait_promo "$DM" moved 2 || fail "promote both chunks"
assert_eq "both shadows are held" "2" "$(shadow_field "$DM" held)"

# Force the reaper: unmap% < pressure always holds at pressure 100.
# The scan runs every 2 s (prologue period pin).
set_target_param "$DM" tier_shadow_pressure 100
assert_true "the pressure reaper reaps the shadows" \
	wait_shadow "$DM" reaped 2
assert_eq "nothing is held after the reap" "0" "$(shadow_field "$DM" held)"

# The data stays on the SSD (the authoritative copy was never
# touched): the payload must round trip byte for byte after the reap
# (the mutation "reset via rtier_unmap_zone" clears the chunk mapping
# and the read-back returns zeros instead).
reap_sum=$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C2 * 64)) \
	status=none | sha256sum | awk '{print $1}')
assert_eq "the reaped shadows leave the SSD data intact" \
	"$SUM6" "$reap_sum"

# Restore the pressure immediately: set_module_param only restores at
# suite exit, and the forced reaper would eat every shadow the later
# sections create (the §8 promote races it).
set_target_param "$DM" tier_shadow_pressure 10

rm -f "$PAYLOAD6"

cleanup_tracked

# ---------------------------------------------------------------------------
# 7. Switch drain: tier_shadow 0 drains the held shadows
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

demote_chunk "$C4" || fail "migrate the chunk"
promote_chunk "$C4" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"
seq0=$(seq_free "$DM")

set_target_param "$DM" tier_shadow 0
assert_true "the drain empties the shadow list" \
	wait_until "shadow drain" \
		'[ "$(shadow_field '"$DM"' held)" = 0 ]'
assert_true "the drained shadow zone returns to the free list" \
	wait_until "shadow zone freed" \
		'[ "$(seq_free '"$DM"')" -ge '"$((seq0 + 1))"' ]'

# Re-enable, evict the (still SSD-resident) chunk, promote again: a
# fresh shadow appears.
set_target_param "$DM" tier_shadow 1
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "evict after re-enabling"
set_target_param "$DM" reclaim_cache_free_hwm 60
read_chunk4k "$DM" "$C4"
wait_promo "$DM" moved 2 || fail "re-promote after re-enabling"
assert_eq "the re-enabled switch holds a fresh shadow" "1" \
	"$(shadow_field "$DM" held)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 7b. Bulk drain: more shadows than one reset batch (8) drain and free
# every zone (the reset worker's round-end self re-arm discriminator -
# without it exactly 8 zones reset and the rest stay stuck on the
# queue with their counters already decremented).
#
# A 1280M cache gives 18 data chunks (20 zones minus the two
# metadata sets; chunks 2..10 are udev-safe middle chunks). The build
# runs in two phases: all nine chunks are demoted first (the reclaim
# gate pinned to 0 migrates them), then all nine are promoted (hwm 1
# keeps the gate open through the ninth promotion). The ghost TTL is
# raised first (period 120 -> TTL 240s, re-armed via suspend/resume)
# because the default 60s floor would expire the early ghost entries
# before the last promotion. The scan period is restored to 2 before
# the drain so the switch-off drain triggers promptly (it runs in the
# scan work).
# ---------------------------------------------------------------------------

new_pair 1280M || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_promote_free_hwm 1
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" tier_heat_age_period 120
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1

# Phase 1: fill nine chunks on the cache, then let idle reclaim
# migrate every one of them to the SMR (the demotion pushes the ghost
# entries the promotions need).
for c in 2 3 4 5 6 7 8 9 10; do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
		seek=$((c * 64)) conv=fsync status=none || fail "write chunk $c"
done
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
assert_true "all nine chunks migrated to the SMR" \
	wait_until "cache back to the layout maximum" \
		'[ "$(cache_free '"$DM"')" -ge "$(cache_total '"$DM"')" ]'
assert_eq "nine ghost entries were pushed" "9" \
	"$(promote_field "$DM" ghost)"

# Phase 2: promote every chunk (hwm 1 keeps reclaim gated, free_hwm 1
# keeps the promotion gate open through the ninth promotion).
set_target_param "$DM" reclaim_cache_free_hwm 1
moved=0
held=0
for c in 2 3 4 5 6 7 8 9 10; do
	read_chunk4k "$DM" "$c"
	moved=$((moved + 1))
	held=$((held + 1))
	wait_promo "$DM" moved "$moved" || fail "promote chunk $c"
	wait_shadow "$DM" held "$held" || fail "shadow chunk $c"
done
assert_eq "nine shadows are held before the bulk drain" "9" \
	"$(shadow_field "$DM" held)"

# The bulk drain: one switch flip harvests all nine shadows into the
# reset queue (far beyond one batch), the reset worker must digest
# every one of them and give the zones back.
set_target_param "$DM" tier_heat_age_period 2
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1
seq0=$(seq_free "$DM")
set_target_param "$DM" tier_shadow 0
assert_true "the bulk drain empties all nine shadows" \
	wait_until "bulk shadow drain" \
		'[ "$(shadow_field '"$DM"' held)" = 0 ]'
assert_true "all nine drained shadow zones return to the free list" \
	wait_until "bulk shadow reset" \
		'[ "$(seq_free '"$DM"')" -ge '"$((seq0 + 9))"' ]'

set_target_param "$DM" tier_shadow 1
set_target_param "$DM" reclaim_cache_free_hwm 60
set_target_param "$DM" tier_promote_free_hwm 30

cleanup_tracked

# Independent replication of dmr_recover_min_ssd_zones() (t20 mode),
# Independent replication of dmr_recover_min_ssd_zones() (t20 mode).
# The recovered layout must hold the FULL nr_chunks chunk address
# space, so the requirement is shadow-independent: a chunk rescued by
# its shadow occupies its SMR zone like any other chunk. The floor
# when the SMR absorbs every data chunk is 2x the metadata zones.
expected_min_zones() {
	local nr_chunks="$1" nr_reserved="$2" smr_zones="$3"
	local zbb=$(( ZONE_BLOCKS >> 15 )); [ "$zbb" -gt 0 ] || zbb=1
	local nr_map_blocks=$(( (nr_chunks + 511) / 512 ))
	local nr_shadow_blocks=$(( (nr_chunks + 1023) / 1024 ))
	local smr_usable=$(( smr_zones > 1 ? smr_zones - 1 : 0 ))
	local min_ssd=0 pass
	for pass in 1 2 3 4; do
		local total=$(( smr_zones + min_ssd ))
		local nr_bitmap_blocks=$(( total * zbb ))
		local nr_meta_blocks=$(( 1 + nr_map_blocks + \
			nr_shadow_blocks + nr_bitmap_blocks ))
		local nr_meta_zones=$(( (nr_meta_blocks + ZONE_BLOCKS - 1) / \
			ZONE_BLOCKS ))
		local data_overflow=0 next
		if [ $(( nr_chunks + nr_reserved )) -gt "$smr_usable" ]; then
			data_overflow=$(( nr_chunks + nr_reserved - smr_usable ))
		fi
		next=$(( 2 * nr_meta_zones + data_overflow ))
		if [ "$next" -le "$min_ssd" ]; then
			break
		fi
		min_ssd=$next
	done
	echo $(( min_ssd + 1 ))
}

# ---------------------------------------------------------------------------
# 7c. Switch-off coherence, write side: a write must invalidate the shadow
# even when the shadow switch is already 0, because the eviction consumes the
# entry regardless of the switch state (rtier_promote_shadow_take() is
# deliberately not gated). Regression for the P1-1 asymmetry: with the
# invalidation gated by rtier_shadow_eff_local(), the switch-off drain window
# (lazy: up to one scan period) let a write diverge the cache copy from the
# shadow, and the next demotion switched back to the stale shadow - the
# write was lost.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" tier_shadow 1

demote_chunk "$C2" || fail "migrate the chunk"
promote_chunk "$C2" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

# Widen the drain window: the switch-off drain runs in the scan work, which
# is currently armed at the 2 s prologue period. Pin the period high and let
# that pending arming fire once so it re-arms far out.
set_target_param "$DM" tier_heat_age_period 3600
sleep 3

INV0=$(shadow_field "$DM" invals)
set_target_param "$DM" tier_shadow 0
assert_eq "the switch is off with the shadow still held" "1" \
	"$(shadow_field "$DM" held)"

PAT="$SCRATCH_DIR/shadow-off-write.bin"
head -c 4096 /dev/zero | tr '\0' 'A' > "$PAT"
dd if="$PAT" of="/dev/mapper/$DM" bs=4K count=1 seek=$((C2 * 16384)) \
	conv=fsync status=none
assert_eq "the switch-off write invalidates the shadow" "0" \
	"$(shadow_field "$DM" held)"
assert_eq "the switch-off write is counted as an invalidation" \
	"$((INV0 + 1))" "$(shadow_field "$DM" invals)"

# Demote: with the entry gone the eviction must copy, not switch back to a
# stale shadow.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "demote after the switch-off write"
read_sum=$(dd if="/dev/mapper/$DM" bs=4K count=1 skip=$((C2 * 16384)) \
	status=none | sha256sum | awk '{print $1}')
assert_eq "the switch-off write survives the demotion" \
	"$(sha256sum "$PAT" | awk '{print $1}')" "$read_sum"

cleanup_tracked

# ---------------------------------------------------------------------------
# 7d. Switch-off coherence, discard side: a discard during the switch-off
# window must still mirror its invalidation into the shadow bitmap. The
# discard itself keeps the entry (only a write kills the shadow wholesale),
# so the next eviction consumes it - and it must not resurrect the deleted
# blocks. Regression for the P1-1 asymmetry on
# rtier_promote_cache_discard().
# ---------------------------------------------------------------------------

if ! have_cmd blkdiscard; then
	skip "switch-off discard coherence" "blkdiscard unavailable"
else
new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" tier_shadow 1

# A non-zero payload: with an all-zero chunk the "reads back zeros"
# assertion below could not tell a mirrored discard from a plain copy.
D_PAY="$SCRATCH_DIR/shadow-off-discard.bin"
dd if=/dev/urandom of="$D_PAY" bs=1M count=64 status=none
demote_chunk "$C3" "$D_PAY" || fail "migrate the chunk"
promote_chunk "$C3" || fail "promote the chunk"
assert_eq "the shadow is held" "1" "$(shadow_field "$DM" held)"

# Sanity: the promoted chunk serves the payload before the discard.
assert_eq "the promoted chunk serves the payload" \
	"$(sha256sum "$D_PAY" | awk '{print $1}')" \
	"$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C3 * 64)) status=none | \
	   sha256sum | awk '{print $1}')"

set_target_param "$DM" tier_heat_age_period 3600
sleep 3
set_target_param "$DM" tier_shadow 0
assert_eq "the switch is off with the shadow still held" "1" \
	"$(shadow_field "$DM" held)"

blkdiscard -o $((C3 * 64 * 1024 * 1024)) -l 4096 "/dev/mapper/$DM" \
	>/dev/null 2>&1
assert_eq "a discard keeps the shadow entry" "1" \
	"$(shadow_field "$DM" held)"

set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "demote after the switch-off discard"
read_sum=$(dd if="/dev/mapper/$DM" bs=4K count=1 skip=$((C3 * 16384)) \
	status=none | sha256sum | awk '{print $1}')
assert_eq "the switch-off discard reads back zeros after the demotion" \
	"$(head -c 4096 /dev/zero | sha256sum | awk '{print $1}')" "$read_sum"

cleanup_tracked
fi

# ---------------------------------------------------------------------------
# 8. checkpoint recovery: shadowed chunks are really recovered
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

# Payload: chunk 2 demoted (SMR-resident), chunk 3 promoted back
# (SSD-resident + shadow). Both must survive the SSD loss: chunk 2 by
# the plain mirror, chunk 3 by its shadow.
PAYLOAD2="$SCRATCH_DIR/shadow-rec2.bin"
PAYLOAD3="$SCRATCH_DIR/shadow-rec3.bin"
dd if=/dev/urandom of="$PAYLOAD2" bs=1M count=64 status=none
dd if=/dev/urandom of="$PAYLOAD3" bs=1M count=64 status=none
SUM2=$(sha256sum "$PAYLOAD2" | awk '{print $1}')
SUM3=$(sha256sum "$PAYLOAD3" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD2" || fail "migrate chunk 2"
demote_chunk "$C3" "$PAYLOAD3" || fail "migrate chunk 3"
promote_chunk "$C3" || fail "promote chunk 3 (shadow)"
assert_eq "chunk 3 holds a shadow" "1" "$(shadow_field "$DM" held)"

# Checkpoint both the map and the shadow table mirror, then take the
# target down before the offline tools look at the devices.
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1)
assert_contains "the checkpoint mirrors the shadow table" "$out" \
	"shadow entries: 1"
MIN_ZONES=$(printf '%s' "$out" | grep -oP \
	'minimum replacement SSD: ~\K\d+')
NR_CHUNKS=$(printf '%s' "$out" | grep -oP 'chunks: \K\d+')
NR_RESERVED=$(printf '%s' "$out" | grep -oP 'nr_reserved_seq: \K\d+')
# The minimum estimate is shadow-independent (the recovered layout
# must hold the full nr_chunks address space): cross-checked against
# the independent replication, not the tool's own arithmetic.
# NOTE: the replacement device below (512M = 8 zones) is deliberately
# SMALLER than the printed minimum (~9 zones here): that printout is
# advisory only - the hard gate is dmr_locate_metadata()'s fit check
# (chunks + reserved + metadata must fit the new geometry), which 8
# zones satisfies. If the printout ever becomes a hard reject, this
# section breaks by design.
assert_eq "the minimum replacement estimate matches the replication" \
	"$(expected_min_zones "$NR_CHUNKS" "$NR_RESERVED" "$SMR_ZONES")" \
	"$MIN_ZONES"

losetup -d "$CACHE" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/shadow-cache.img"
CACHE=""

# Recover onto a fresh SSD.
NEW_CACHE=$(loop_create shadow-new 512M) || \
	{ fail "create replacement SSD"; print_summary "shadow zones"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "the recovery succeeds" "0" "$rc"
shadow_rec=$(printf '%s' "$out" | grep -oP \
	'\d+(?= recovered from their shadow)')
assert_eq "exactly one chunk was recovered from its shadow" "1" \
	"${shadow_rec:-0}"

assert_true "check passes after the recovery" \
	"$DMRADM" --check "$NEW_CACHE" "$ZDEV"
"$DMRADM" --start "$NEW_CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"

dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/shadow-rec2-out.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
got2=$(sha256sum "$SCRATCH_DIR/shadow-rec2-out.bin" | awk '{print $1}')
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/shadow-rec3-out.bin" bs=1M count=64 \
	skip=$((C3 * 64)) status=none
got3=$(sha256sum "$SCRATCH_DIR/shadow-rec3-out.bin" | awk '{print $1}')
assert_eq "the SMR-resident chunk survives via the plain mirror" \
	"$SUM2" "$got2"
assert_eq "the shadowed chunk survives via its shadow (data recovery)" \
	"$SUM3" "$got3"

rm -f "$SCRATCH_DIR/shadow-rec2-out.bin" "$SCRATCH_DIR/shadow-rec3-out.bin"

cleanup_tracked

# ---------------------------------------------------------------------------
# 8b. Recovery normalization: a reset shadow zone is not rescued
#
# The mirror keeps the stale shadow entry while the zone was reset
# after the checkpoint (the data is physically gone). The recovery
# must degrade that chunk (dropped, rejected), not report it as
# recovered while it reads zeros.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

PAYLOAD2="$SCRATCH_DIR/shadow-res2.bin"
PAYLOAD3="$SCRATCH_DIR/shadow-res3.bin"
dd if=/dev/urandom of="$PAYLOAD2" bs=1M count=64 status=none
dd if=/dev/urandom of="$PAYLOAD3" bs=1M count=64 status=none
SUM2=$(sha256sum "$PAYLOAD2" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD2" || fail "migrate chunk 2"
demote_chunk "$C3" "$PAYLOAD3" || fail "migrate chunk 3"
promote_chunk "$C3" || fail "promote chunk 3 (shadow)"
assert_eq "chunk 3 holds a shadow" "1" "$(shadow_field "$DM" held)"

dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# The offline dump labels the shadow zone (unmapped seq, weight>0).
dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-zones 2>/dev/null)
SH_ZONE=$(printf '%s\n' "$dump" | awk '$14=="shadow-residue" { print $1; exit }')
assert_true "the shadow zone is identified in the dump" \
	[ -n "$SH_ZONE" ]
blkzone reset -o $((SH_ZONE * ZONE_SECTORS)) -l "$ZONE_SECTORS" "$ZDEV" \
	>/dev/null 2>&1
assert_true "the shadow zone reports empty after the reset" \
	grep -qP 'zcond: *1\(em\)' <(blkzone report \
		-o $((SH_ZONE * ZONE_SECTORS)) -l 1 "$ZDEV" 2>/dev/null)

losetup -d "$CACHE" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/shadow-cache.img"
CACHE=""

NEW_CACHE=$(loop_create shadow-res-new 512M) || \
	{ fail "create replacement SSD"; print_summary "shadow zones"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "the recovery still succeeds" "0" "$rc"
assert_eq "the reset shadow is not counted as recovered" "0" \
	"$(printf '%s' "$out" | \
	  grep -oP '\d+(?= recovered from their shadow)')"
assert_eq "the reset shadow is counted as rejected" "1" \
	"$(printf '%s' "$out" | \
	  grep -oP '\d+(?= shadow rescues rejected)')"

assert_true "check passes after the recovery" \
	"$DMRADM" --check "$NEW_CACHE" "$ZDEV"
"$DMRADM" --start "$NEW_CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"

ZERO_SUM=$(dd if=/dev/zero bs=1M count=64 status=none | sha256sum | \
	awk '{print $1}')
got2=$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C2 * 64)) \
	status=none | sha256sum | awk '{print $1}')
got3=$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C3 * 64)) \
	status=none | sha256sum | awk '{print $1}')
assert_eq "the mirror-resident chunk survives" "$SUM2" "$got2"
assert_eq "the reset-shadow chunk reads zero (dead shadow rejected)" \
	"$ZERO_SUM" "$got3"

rm -f "$PAYLOAD2" "$PAYLOAD3"
cleanup_tracked

# ---------------------------------------------------------------------------
# 8c. Recovery normalization: a shadow entry colliding with the mirror
# map degrades the chunk instead of aborting the recovery
#
# A torn shadow-table copy (or any stale mirror artifact) can carry an
# entry pointing at a zone the mirror map already references. The
# recovery must refuse the rescue (rejected) and continue; the mirror
# mapping survives, the colliding chunk is dropped.
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "shadow zones"; exit 1; }
start_pair || { fail "start target"; print_summary "shadow zones"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

PAYLOAD2="$SCRATCH_DIR/shadow-col2.bin"
PAYLOAD3="$SCRATCH_DIR/shadow-col3.bin"
dd if=/dev/urandom of="$PAYLOAD2" bs=1M count=64 status=none
dd if=/dev/urandom of="$PAYLOAD3" bs=1M count=64 status=none
SUM2=$(sha256sum "$PAYLOAD2" | awk '{print $1}')

demote_chunk "$C2" "$PAYLOAD2" || fail "migrate chunk 2"
demote_chunk "$C3" "$PAYLOAD3" || fail "migrate chunk 3"
promote_chunk "$C3" || fail "promote chunk 3 (shadow)"
assert_eq "chunk 3 holds a shadow" "1" "$(shadow_field "$DM" held)"

dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
losetup -d "$CACHE" >/dev/null 2>&1
rm -f "$SCRATCH_DIR/shadow-cache.img"
CACHE=""

# Patch the best slot's shadow table: chunk 3's entry points at chunk
# 2's mirror-mapped zone (the collision). CRCs and the generation are
# recomputed so the slot still validates completely.
if have_cmd python3; then
	inj=$(python3 - "$ZDEV" <<'PY'
import os, struct, sys, zlib, mmap

BLK = 4096
CKPT_MAGIC = 0x5254434b

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR | os.O_DIRECT)
try:
    aligned = mmap.mmap(-1, BLK)

    def rd(blk):
        assert os.preadv(fd, [aligned], blk * BLK) == BLK
        return bytearray(aligned[:BLK])

    def wr(blk, data):
        aligned[:BLK] = bytes(data)
        assert os.pwritev(fd, [aligned], blk * BLK) == BLK

    sbA = rd(1)
    assert struct.unpack_from('<I', sbA, 0)[0] == CKPT_MAGIC, "slot A magic"
    nr_map_blocks = struct.unpack_from('<I', sbA, 24)[0]
    nr_shadow_blocks = struct.unpack_from('<I', sbA, 100)[0]
    nr_crc_blocks = ((nr_map_blocks + nr_shadow_blocks) * 4 + BLK - 1) // BLK
    slot_blocks = 1 + nr_map_blocks + nr_shadow_blocks + nr_crc_blocks
    slots = {0: 1, 1: 1 + slot_blocks}
    best, best_gen = None, -1
    for slot, sb_blk in slots.items():
        sb = rd(sb_blk)
        if struct.unpack_from('<I', sb, 0)[0] != CKPT_MAGIC:
            continue
        gen = struct.unpack_from('<Q', sb, 8)[0]
        if gen > best_gen:
            best, best_gen = slot, gen
    if best is None:
        sys.exit("no valid checkpoint slot found")
    sb_blk = slots[best]
    sb = rd(sb_blk)
    nr_chunks = struct.unpack_from('<I', sb, 20)[0]
    nr_zoned = struct.unpack_from('<I', sb, 48)[0]

    maps = [rd(sb_blk + 1 + i) for i in range(nr_map_blocks)]
    sh = [rd(sb_blk + 1 + nr_map_blocks + i)
          for i in range(nr_shadow_blocks)]

    # A mirror-mapped SMR zone and the chunk holding a shadow entry.
    smr_zone = None
    shadow_chunk = None
    for c in range(nr_chunks):
        blk, idx = divmod(c, 512)
        dzone = struct.unpack_from('<I', maps[blk], idx * 8)[0]
        if dzone != 0xffffffff and dzone < nr_zoned and smr_zone is None:
            smr_zone = dzone
    for c in range(nr_chunks):
        blk, idx = divmod(c, 1024)
        if struct.unpack_from('<I', sh[blk], idx * 4)[0] != 0xffffffff:
            shadow_chunk = c
            break
    if smr_zone is None or shadow_chunk is None:
        sys.exit("no suitable chunk pair found")

    sh_blk, sh_idx = divmod(shadow_chunk, 1024)
    struct.pack_into('<I', sh[sh_blk], sh_idx * 4, smr_zone)

    gen = best_gen + 10
    struct.pack_into('<Q', sb, 8, gen)
    crc = bytearray(nr_crc_blocks * BLK)
    for i, m in enumerate(maps):
        struct.pack_into('<I', crc, 4 * i, crc32_le(0, bytes(m)))
    for i, m in enumerate(sh):
        struct.pack_into('<I', crc, 4 * (nr_map_blocks + i),
                         crc32_le(0, bytes(m)))
    struct.pack_into('<I', sb, 16, 0)
    struct.pack_into('<I', sb, 16, crc32_le(gen, bytes(sb)))

    for i, m in enumerate(sh):
        wr(sb_blk + 1 + nr_map_blocks + i, m)
    for i in range(nr_crc_blocks):
        wr(sb_blk + 1 + nr_map_blocks + nr_shadow_blocks + i,
           crc[i * BLK:(i + 1) * BLK])
    os.fsync(fd)
    wr(sb_blk, sb)
    os.fsync(fd)
    print("patched shadow entry of chunk %u to map zone %u"
          % (shadow_chunk, smr_zone))
finally:
    os.close(fd)
PY
	) 2>&1
	[ $? -eq 0 ] || { fail "inject shadow collision: $inj"; \
		print_summary "shadow zones"; exit 1; }
	ok "$inj"
else
	skip "shadow collision injection" "python3 unavailable"
	cleanup_tracked
	print_summary "shadow zones"
	exit 0
fi

NEW_CACHE=$(loop_create shadow-col-new 512M) || \
	{ fail "create replacement SSD"; print_summary "shadow zones"; exit 1; }
out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "the recovery survives the colliding entry" "0" "$rc"
assert_eq "the colliding entry rescues nothing" "0" \
	"$(printf '%s' "$out" | \
	  grep -oP '\d+(?= recovered from their shadow)')"
assert_eq "the colliding entry is counted as rejected" "1" \
	"$(printf '%s' "$out" | \
	  grep -oP '\d+(?= shadow rescues rejected)')"

# The rebuilt shadow table is empty, so the orphaned shadow zone
# (still holding its redundant data on the SMR) reads as an
# unreferenced non-empty zone to the offline check - the designed
# stale/orphan signal (the zone's rebuilt bitmap is zero, so the
# kernel mount leaves it on the free list and the check flags its
# write pointer).
out=$("$DMRADM" --check "$NEW_CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "check reports the orphaned shadow zone" "0" "$rc"
assert_contains "check names the unreferenced residue" "$out" \
	"unmapped sequential zone not empty"

"$DMRADM" --start "$NEW_CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"

ZERO_SUM=$(dd if=/dev/zero bs=1M count=64 status=none | sha256sum | \
	awk '{print $1}')
got2=$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C2 * 64)) \
	status=none | sha256sum | awk '{print $1}')
got3=$(dd if="/dev/mapper/$DM" bs=1M count=64 skip=$((C3 * 64)) \
	status=none | sha256sum | awk '{print $1}')
assert_eq "the mirror-mapped chunk survives the collision" "$SUM2" "$got2"
assert_eq "the colliding chunk reads zero (rescue refused)" \
	"$ZERO_SUM" "$got3"

rm -f "$PAYLOAD2" "$PAYLOAD3"
cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "shadow zone tests did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

rm -f "$SCRATCH_DIR/shadow-payload.bin" "$SCRATCH_DIR/shadow-discard.bin" \
	"$SCRATCH_DIR/shadow-read.bin" "$SCRATCH_DIR/shadow-rec2.bin" \
	"$SCRATCH_DIR/shadow-rec3.bin"

print_summary "shadow zones"
