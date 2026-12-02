#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Tiering: cache-free high-water mark gate + cold-first reclaim.
#
# Plan A (the gate): while the cache (SSD) free percentage is at or above
# reclaim_cache_free_hwm, reclaim stops entirely - hot data stays resident
# on the SSD. Plan B (cold-first): when reclaim must run, the coldest
# buffer zone (LRU head) goes first, not the heaviest.
#
# Layout used throughout: 512 MiB cache / 64 MiB zones gives 8 emulated
# cache zones, 2 of which hold the two metadata sets, so 6 usable cache
# zones; the 2 GiB SMR contributes 30 data chunks. "free/total" below
# therefore counts out of 6, and one 64 MiB chunk shifts the free ratio
# by 100/6 = 16%.
#
# The message-driven reclaim migrates exactly when the tiering gate is
# open: no idle/busy (LOW/HIGH) branches remain, so the
# gate under test is now the sole reclaim decision (plus SUSPEND/dev0/
# FORCE).
#
# Determinism notes (learned the hard way): udev-style probes read the
# first and last chunks of a freshly created device at unpredictable
# times, and each read rotates the touched zones to the LRU tail - so
# the cold/hot chunks deliberately live on middle chunks (2 and 3) that
# no probe touches. Block-device writeback order is likewise not
# guaranteed, so every write phase ends with synchronous read-backs: a
# read of the same chunk queues behind the pending writes in the
# per-chunk work and its completion proves the writes were processed.
# The LRU order itself is re-established after construction by two
# ordered reads (cold first, hot last).
#
# This suite is the only place that exercises the gate: it must NOT pin
# reclaim_cache_free_hwm to 0 like the recovery/discard suites do.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "tiering"

if ! is_root; then
	skip "tiering tests" "requires root"; print_summary "tiering"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "tiering tests" "dmradm not built"; print_summary "tiering"; exit 0
fi
if ! have_zloop; then
	skip "tiering tests" "zloop unavailable"; print_summary "tiering"; exit 0
fi

DM="${DM_PREFIX}tier"

dmesg_mark

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

cache_free()  { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }
cache_total() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+/\d+(?= cache)' | awk -F/ '{print $2}'; }
seq_free()    { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ sequential)'; }
# The trailing debug segment; "\b" keeps the match off the "rtier"
# target name at the start of the status string. Only the base tokens
# (hwm/free/gated): the append-only byte-accounting tail is a newer-
# kernel extension not part of this suite's assertions (t23 cross-
# checks it against the raw accounting).
tier_seg()    { dmsetup status "$1" 2>/dev/null | grep -oP '\btier \K([^ ]+ ){5}[^ ]+'; }

HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"

# Chunks used by the constructions. Chunk 0 and the last chunk get read
# by device probing (start and end of the device), so the payloads live
# in the middle, out of the probes' reach.
COLD_CHUNK=2
HOT_CHUNK=3
COLD_MB=$((COLD_CHUNK * 64))
HOT_MB=$((HOT_CHUNK * 64))

# Wait until the free cache zone count reaches (or passes) the goal.
wait_free() {
	local dm="$1" goal="$2" i

	for i in $(seq 1 60); do
		[ "$(cache_free "$dm")" -ge "$goal" ] && return 0
		sleep 1
	done
	return 1
}

new_pair() {
	ZDEV=$(zloop_create 0 2048 64 4) || return 1
	CACHE=$(loop_create tier-cache 512M) || return 1
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	SMR_ZONES=$(( $(blockdev --getsz "$ZDEV") / ZONE_SECTORS ))
}

start_pair() {
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

# The dump-map line for one chunk: "chunk N: dzone X  bzone Y".
dump_chunk() {
	local out="$1" chunk="$2" col="$3"

	printf '%s\n' "$out" | awk -v c="$chunk" -v col="$col" \
		'$1=="chunk" && $2==(c ":") {
			if (col == "dzone") print $4;
			else print $6;
			exit
		}'
}

# ---------------------------------------------------------------------------
# 1. The gate: with plenty of free cache, reclaim does not run
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "tiering"; exit 1; }
start_pair || { fail "start target"; print_summary "tiering"; exit 1; }

# Keep the construction deterministic: the default gate is already
# closed at 100% free, so pin it explicitly (the suite-level trap
# restores the original value on exit).
set_target_param "$DM" reclaim_cache_free_hwm 60

# One 64 MiB chunk: 5 of 6 cache zones free = 83%.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek="$COLD_MB" \
	conv=fsync status=none
sync
# Synchronous read-back: queues behind the write and proves it landed.
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$COLD_MB" \
	status=none
assert_eq "one chunk leaves 5 of 6 cache zones free" "5" "$(cache_free "$DM")"
assert_eq "the usable cache totals 6 zones" "6" "$(cache_total "$DM")"
seq0=$(seq_free "$DM")


set_target_param "$DM" reclaim_cache_free_hwm 70
assert_true "reclaim message with the gate closed" \
	dmsetup message "$DM" 0 reclaim

# Give a would-be migration ample time (64 MiB kcopyd + flush is well
# under this), then assert nothing moved.
sleep 3
assert_eq "the tier segment reports the closed gate" \
	"hwm 70 free 83 gated yes" "$(tier_seg "$DM")"
assert_eq "no cache zone was migrated" "5" "$(cache_free "$DM")"
assert_eq "no sequential zone was consumed" "$seq0" "$(seq_free "$DM")"
assert_eq "tier free matches the dmsetup accounting" \
	"$(( $(cache_free "$DM") * 100 / $(cache_total "$DM") ))" \
	"$(echo "$(tier_seg "$DM")" | grep -oP 'free \K\d+')"

# ---------------------------------------------------------------------------
# 2. Control: the same scene with the gate disabled migrates
# ---------------------------------------------------------------------------

set_target_param "$DM" reclaim_cache_free_hwm 0
assert_true "reclaim message with the gate disabled" \
	dmsetup message "$DM" 0 reclaim
assert_true "the chunk migrates once the gate is open" \
	wait_free "$DM" 6
assert_eq "the tier segment reports the open gate" \
	"hwm 0 free 100 gated no" "$(tier_seg "$DM")"
assert_true "the migration consumed a sequential zone" \
	[ "$(seq_free "$DM")" -lt "$seq0" ]

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Cold-first reclaim of data chunks (the hwm as a stop gate)
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "tiering"; exit 1; }
start_pair || { fail "start target"; print_summary "tiering"; exit 1; }
set_target_param "$DM" reclaim_cache_free_hwm 60

# Two chunks: the cold chunk written first, the hot chunk second. The
# ordered synchronous read-backs (cold, then hot) re-establish the LRU
# order regardless of the writeback order and prove the writes landed.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek="$COLD_MB" \
	conv=fsync status=none
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek="$HOT_MB" \
	conv=fsync status=none
sync
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$COLD_MB" \
	status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$HOT_MB" \
	status=none

free_before=$(cache_free "$DM")
total=$(cache_total "$DM")
assert_eq "two chunks leave 4 of 6 cache zones free" "4" "$free_before"

# Stop gate: migrating one more zone raises the free ratio to exactly
# this mark, which closes the gate again. rtier_do_reclaim() moves one
# zone per work run and re-evaluates should_reclaim afterwards, so
# exactly one zone must move - no suspend, no races.
hwm=$(( (free_before + 1) * 100 / total ))
set_target_param "$DM" reclaim_cache_free_hwm "$hwm"
assert_true "reclaim message at the stop gate" dmsetup message "$DM" 0 reclaim

assert_true "exactly one chunk migrates" wait_free "$DM" $((free_before + 1))
sleep 2
assert_eq "the gate closes after exactly one migration" \
	"$((free_before + 1))" "$(cache_free "$DM")"
assert_eq "the tier segment reports the dynamic hwm and the gate" \
	"hwm $hwm free $hwm gated yes" "$(tier_seg "$DM")"

# Control for the same scene: disable the gate and the hot chunk follows.
set_target_param "$DM" reclaim_cache_free_hwm 0
assert_true "reclaim message with the gate disabled" \
	dmsetup message "$DM" 0 reclaim
assert_true "the hot chunk migrates too" wait_free "$DM" 6

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>&1); rc=$?
assert_eq "dump of the migrated device succeeds" "0" "$rc"
d0=$(dump_chunk "$dump" "$COLD_CHUNK" dzone)
d1=$(dump_chunk "$dump" "$HOT_CHUNK" dzone)
assert_true "the cold chunk ended up on the SMR" \
	[ "$d0" -lt "$SMR_ZONES" ]
assert_true "the hot chunk followed after the gate was disabled" \
	[ "$d1" -lt "$SMR_ZONES" ]

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Cold-first reclaim of buffered chunks (plan B proper)
#
# Two chunks are migrated to the SMR first (with the gate disabled),
# then each gets a non-aligned write *after* its write pointer, which
# creates a buffer zone. The buffers are constructed so that the LRU
# order (A cold, B hot) is the opposite of the weight order (A light,
# B heavy): upstream's heaviest-first heuristic picks B, the cold-first
# change picks A. A write at or below the write pointer would take the
# seq-data branch instead (frees the SMR zone, cache free unchanged)
# and the stop-gate polling below would never close - the construction
# must force the reclaim_buf branch (buffer valid blocks >= dzone wp).
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "tiering"; exit 1; }
start_pair || { fail "start target"; print_summary "tiering"; exit 1; }
set_target_param "$DM" reclaim_cache_free_hwm 0

# A: 1 MiB payload (light, cold). B: 32 MiB payload (heavy, hot).
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=1 seek="$COLD_MB" \
	conv=fsync status=none
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=32 seek="$HOT_MB" \
	conv=fsync status=none
sync
# Synchronous read-backs: prove both writes are fully processed before
# the migration starts copying them.
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=1 skip="$COLD_MB" \
	status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=32 skip="$HOT_MB" \
	status=none

assert_true "reclaim message for the initial migration" \
	dmsetup message "$DM" 0 reclaim
assert_true "both payload chunks migrate to the SMR" wait_free "$DM" 6

# Close the gate during the buffer construction so the gate-off
# unconditional reclaim cannot steal the fresh buffers.
set_target_param "$DM" reclaim_cache_free_hwm 1

# Non-aligned writes after each dzone's write pointer: A's wp is 256
# blocks (1 MiB), B's is 8192 (32 MiB); the write lands one block past
# it, in a fresh buffer zone.
A_BLK=$((COLD_CHUNK * 16384 + 257))
B_BLK=$((HOT_CHUNK * 16384 + 8193))
dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 seek="$A_BLK" \
	conv=fsync status=none
dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 seek="$B_BLK" \
	conv=fsync status=none
sync
# Ordered synchronous read-backs (A first, B last): the LRU tail is
# B regardless of the write processing order, and the reads prove the
# buffer writes landed.
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 skip="$A_BLK" \
	status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 skip="$B_BLK" \
	status=none

free_before=$(cache_free "$DM")
total=$(cache_total "$DM")
assert_eq "two buffers leave 4 of 6 cache zones free" "4" "$free_before"

hwm=$(( (free_before + 1) * 100 / total ))
set_target_param "$DM" reclaim_cache_free_hwm "$hwm"
assert_true "reclaim message at the stop gate" dmsetup message "$DM" 0 reclaim

assert_true "exactly one buffer zone is reclaimed" \
	wait_free "$DM" $((free_before + 1))
sleep 2
assert_eq "the gate closes after exactly one migration" \
	"$((free_before + 1))" "$(cache_free "$DM")"
assert_eq "the tier segment reports the dynamic hwm and the gate" \
	"hwm $hwm free $hwm gated yes" "$(tier_seg "$DM")"

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>&1); rc=$?
assert_eq "dump of the buffered device succeeds" "0" "$rc"
b0=$(dump_chunk "$dump" "$COLD_CHUNK" bzone)
b1=$(dump_chunk "$dump" "$HOT_CHUNK" bzone)
assert_true "the cold light buffer was merged first" \
	[ "$b0" = "4294967295" ]
# An empty parse result also differs from the sentinel, so require the
# entry to exist first.
if [ -z "$b1" ]; then
	fail "the hot heavy buffer stayed on the cache" \
		"the dump has no bzone entry for chunk $HOT_CHUNK"
else
	assert_true "the hot heavy buffer stayed on the cache" \
		[ "$b1" != "4294967295" ]
fi
assert_true "both data zones are on the SMR (cold)" \
	[ "$(dump_chunk "$dump" "$COLD_CHUNK" dzone)" -lt "$SMR_ZONES" ]
assert_true "both data zones are on the SMR (hot)" \
	[ "$(dump_chunk "$dump" "$HOT_CHUNK" dzone)" -lt "$SMR_ZONES" ]

# Control: disable the gate and the second buffer follows.
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 0
assert_true "reclaim message with the gate disabled" \
	dmsetup message "$DM" 0 reclaim
assert_true "the hot buffer migrates too" wait_free "$DM" 6
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>&1); rc=$?
assert_eq "second dump succeeds" "0" "$rc"
assert_eq "the second buffer was merged after the gate opened" \
	"4294967295" "$(dump_chunk "$dump" "$HOT_CHUNK" bzone)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Degenerate geometry: no usable cache zones -> format must refuse
#
# An SSD of 2 full zones + one runt (136 MiB / 64 MiB zones) has
# nr_cache_zones = 3, of which 2 are metadata sets and the runt is
# offline: nr_cache == 0. The degraded layout is now rejected outright:
# without at least one usable cache zone the bio write path has no
# cache zone to allocate from and would hang in
# rtier_wait_for_free_zones(). format must refuse regardless of how many
# conventional zones the SMR contributes (the RND fallback is gone), so
# the refusal is unconditional.
# ---------------------------------------------------------------------------

for _conv in 0 1 2; do
	ZDEV2=$(zloop_create 1 256 64 "$_conv") || \
		{ fail "create degenerate zoned device (conv=$_conv)"; print_summary "tiering"; exit 1; }
	CACHE2=$(loop_create tier-nocache-ssd 136M) || \
		{ fail "create degenerate SSD"; print_summary "tiering"; exit 1; }

	out=$("$DMRADM" --format "$CACHE2" "$ZDEV2" --force \
		--label="${DM_PREFIX}tiern" 2>&1); rc=$?
	assert_ne "format refuses the degenerate geometry (conv=$_conv)" \
		"0" "$rc"
	assert_contains "the refusal names the reason (conv=$_conv)" "$out" \
		"No random data zones available"
	# Nothing may have been written to the SSD: the primary super
	# block starts at block 0 of the regular device and its magic is
	# the first 4 bytes. (--dump cannot be used for this check: it
	# runs the same geometry validation and reports the refusal
	# instead of reading the blank device.)
	assert_ne "no super block was written (conv=$_conv)" "RITR" \
		"$(sb_magic_ascii "$CACHE2")"

	cleanup_tracked
done

assert_no_kernel_oops "the degenerate geometry does not fault the kernel"

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "tiering did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "tiering"
