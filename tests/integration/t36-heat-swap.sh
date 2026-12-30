#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Per-chunk heat observability (heat-hist / heat-top / --heat
# debugfs dump) and the migrate segment's swap counters (vetoed /
# cooldown-skip). The bounded status snapshot is cross-validated against
# the full --heat dump as the independent truth source.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "heat observability + swap counters"

if ! is_root; then
	skip "heat observability" "requires root"; print_summary "heat observability + swap counters"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "heat observability" "dmradm not built"; print_summary "heat observability + swap counters"; exit 0
fi
if ! have_zloop; then
	skip "heat observability" "zloop unavailable"; print_summary "heat observability + swap counters"; exit 0
fi

dmesg_mark

# --heat reads debugfs; mount it if not already (tests run as root).
if ! mountpoint -q /sys/kernel/debug 2>/dev/null; then
	mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true
fi

COOLDOWN_P="/sys/module/dm_rtier/parameters/migrate_debug_cooldown_secs"

# One 4K read bio at the chunk start: exactly one heat bump.
read_chunk4k() {
	local dm="$1" chunk="$2"

	dd if="/dev/mapper/$dm" of=/dev/null bs=4K count=1 \
		skip=$((chunk * 16384)) status=none
}

# Wait until a promote counter reaches (or passes) the goal.
wait_promo() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 60); do
		[ "$(promote_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create heat-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}heat"

assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"

# Short scan period so the aging pass (which snapshots heat-hist/top)
# runs promptly; gate off so reclaim migrates and both tiers carry heat.
assert_true "start" "$DMRADM" --start "$CACHE" "$ZDEV" \
	--param=tier_heat_age_period=2
track_dm "$DM"

# The kernel writes its first checkpoint on the first metadata flush, so the
# "no checkpoint written yet" state (the "age N/A" token) is only visible
# before any I/O. Pin the token and that the parser still reads the rest of
# the ckpt line around it.
st_out=$("$DMRADM" --status "$CACHE" --legacy 2>/dev/null)
assert_contains "a fresh target reports an unknown checkpoint age" \
	"$st_out" "age N/A"
assert_contains "the ckpt line is still parsed around it" \
	"$st_out" "ckpt: on, gen"

set_target_param "$DM" reclaim_cache_free_hwm 0

# ---------------------------------------------------------------------------
# 1. Heat snapshot: ordered reads heat chunks; the aging scan snapshots
#    heat-hist / heat-top; --heat reads the full dump.
# ---------------------------------------------------------------------------

# Write two chunks and read them back (ordered): the cache-resident
# writes/reads heat the cache, reclaim migrates to the SMR and the SMR
# reads heat the migrated chunks.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=128 conv=fsync status=none
for c in 0 1; do
	dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 \
		skip=$((c * 64)) status=none
done

# Wait for at least one aging scan (period 2 s) to snapshot the heat.
sleep 4

heat_dump=$("$DMRADM" --status "$CACHE" --heat 2>/dev/null)
nr_chunks=$(printf '%s\n' "$heat_dump" | grep -c '^    chunk ')
# grep -c always prints a number, so comparing it against "" was vacuous;
# assert the dump itself is non-empty instead.
assert_ne "the --heat dump is not empty" "" "$heat_dump"
assert_true "the --heat dump lists every chunk" \
	[ "$nr_chunks" -gt 0 ]

# The -H alias is the documented shorthand for --heat: it must print the
# same table.
h_dump=$("$DMRADM" --status "$CACHE" -H 2>/dev/null)
assert_contains "the -H alias prints the heat table" "$h_dump" "    chunk "
assert_eq "the -H alias lists every chunk" "$nr_chunks" \
	"$(printf '%s\n' "$h_dump" | grep -c '^    chunk ')"
assert_contains "the heat histogram is 64 power-law buckets" "$h_dump" \
	"64 power-law buckets, 8 rows x 8 columns"
assert_contains "the heat histogram starts at 0" "$h_dump" "0-100:"
assert_contains "the heat histogram ends at 65535" "$h_dump" \
	"42406-65535:"


# heat-hist must be present and sum to nr_chunks (the snapshot covers the
# whole array, including zero-heat chunks).
assert_contains "the promote segment carries heat-hist" \
	"$(promote_seg "$DM")" "heat-hist"
hist_vals=$(promote_seg "$DM" | sed -n 's/.*heat-hist //; s/ heat-top.*//p')
hist_sum=$(printf '%s\n' "$hist_vals" | tr ' ' '\n' | \
	awk '{s+=$1} END {print s}')
assert_eq "heat-hist sums to nr_chunks" "$nr_chunks" "$hist_sum"

# heat-top: at least one chunk is non-zero after the reads.
assert_contains "the promote segment carries heat-top" \
	"$(promote_seg "$DM")" "heat-top"

# Cross-validate the full --heat dump against heat-sum: the scan
# snapshots heat-sum BEFORE the aging halving (the pre-age access-heat
# total), then halves the live array right after, so the full dump
# (live array) is about heat_sum/2 plus any bumps since - each chunk
# can undercount the sum by at most 1 on the halving, and reads in
# flight can bump at most ~nr_chunks between snapshot and read.
heat_sum=$(promote_field "$DM" heat-sum)
full_sum=$("$DMRADM" --status "$CACHE" --heat 2>/dev/null | \
	sed -n 's/^    chunk [0-9]* heat \([0-9]*\) tier .*/\1/p' | \
	awk '{s+=$1} END {print s}')
assert_true "the --heat full sum is not below heat-sum (pre-age)" \
	[ "$full_sum" -ge $(((heat_sum - nr_chunks) / 2)) ]
assert_true "the --heat full sum does not exceed heat-sum (pre-age)" \
	[ "$full_sum" -le $((heat_sum + nr_chunks)) ]

# ---------------------------------------------------------------------------
# 2. Swap counters: the migrate segment exposes vetoed and cooldown-skip.
# ---------------------------------------------------------------------------

assert_contains "the migrate segment carries vetoed" \
	"$(migrate_seg "$DM")" "vetoed"
v0=$(migrate_field "$DM" vetoed)
# assert_eq/ok/fail always return 0, so the "|| [ "$v0" -ge 0 ]" fallback
# was unreachable dead code; the numeric test fails on an empty or
# non-numeric field, which is what this assertion is for.
assert_true "vetoed is a numeric counter" [ "$v0" -ge 0 ] 2>/dev/null

# The dmradm --status parser/printer must surface the new fields too (not
# just the raw dmsetup status grep): --json exercises
# dmr_status_parse_promote (heat-hist/heat-top) and
# dmr_status_parse_migrate (vetoed). This closes the HIGH-2 observability
# path that raw-grep assertions would never exercise.
json_out=$("$DMRADM" --status "$CACHE" --json 2>/dev/null)
assert_contains "dmradm --status --json prints vetoed" "$json_out" '"vetoed"'
assert_contains "dmradm --status --json prints heat-hist" "$json_out" \
	'"heat_hist"'

cleanup_tracked

# Poll a migrate-segment counter until it reaches (or passes) the goal.
# The counters are only advanced by the 2 s scan worker, so a fixed
# sleep right after the heating reads misses the first scan tick on a
# loaded host (the +1 then lags ~1 s). Poll with a generous budget
# instead; the cooldown pin in each section keeps the paired "moved 0"
# assertion stable for the whole budget.
wait_mig() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 20); do
		[ "$(migrate_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

# ---------------------------------------------------------------------------
# 3. batch-冷却面: a just-demoted chunk whose heat is still high must be
#    skipped from the batch promote loop (cooldown_skip) - the
#    ping-pong damper. cooldown is pinned LONG so it cannot expire.
# ---------------------------------------------------------------------------

set_module_param "$COOLDOWN_P" 60

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create heat-cache3 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}cool"
assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start" "$DMRADM" --start "$CACHE" "$ZDEV" \
	--param=tier_heat_age_period=2
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
set_target_param "$DM" tier_promote_heat_min 2

# Demote one chunk (records DIR_OUT), then re-heat it: heat >= min but
# the OUT cooldown must skip it from batch promotion.
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((2 * 64)) \
	status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 30); do
	[ "$(cache_free "$DM")" -ge 6 ] && break
	sleep 1
done
set_target_param "$DM" reclaim_cache_free_hwm 60
for _r in $(seq 1 8); do read_chunk4k "$DM" 2; done
assert_true "the batch cooldown skips the just-demoted chunk" \
	wait_mig "$DM" cooldown-skip 1
assert_eq "the cooldown holds the promotion (moved 0)" "0" \
	"$(promote_field "$DM" moved)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. 否决面: an in-band swap whose SMR candidate is NOT strictly hotter
#    than the SSD victim must be vetoed (vetoed) - the swap
#    veto.
#
#    Scene construction (two independent requirements, both measured):
#    a) the candidate must be COLDER than the victim by construction. Heat
#       is one bump per bio, so a 64 MiB write leaves heat ~64 and a
#       write+read pair leaves ~128; ageing halves everything every scan, so
#       two saturated chunks converge to a tie and "hot > victim" becomes a
#       coin flip (measured: candidate 67 vs victim 63 -> swapped). The
#       candidate is therefore never heated at all: its write+read run with
#       tier_enable=0 (the heat bump is gated on the switch), and only the
#       light reads after the demotion heat it (+1 each).
#    b) the OUT cooldown must cover the demote+fill phase: right after the
#       demotion free is 100% and during the fill 83%, both at/above the
#       promote mark, so the scan's BATCH path (not the swap path) could
#       enqueue the demoted chunk. It is shortened only once the fill is
#       done, and the demotion record is older than the window by then.
# ---------------------------------------------------------------------------

# LONG during the demote+fill (see requirement b above). Belt and braces:
# with the candidate unheated the batch path has no candidate either, but
# the cooldown keeps the window closed even if a bump slips in.
set_module_param "$COOLDOWN_P" 60

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create heat-cache4 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}veto"
assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start" "$DMRADM" --start "$CACHE" "$ZDEV" \
	--param=tier_heat_age_period=2
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
set_target_param "$DM" tier_promote_heat_min 2
# Promote mark 70 with reclaim floor 60 puts the in-band (NONE) band at
# [60, 70): free 4/6 = 66% lands there and selects the swap path.
set_target_param "$DM" tier_promote_free_hwm 70

# Demote one chunk to the SMR. The switch is OFF for its write and read so
# the chunk reaches the SMR with heat 0 (see the scene note above); the
# victims are heated after the switch is back on.
set_target_param "$DM" tier_enable 0
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((2 * 64)) \
	status=none
set_target_param "$DM" tier_enable 1
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 30); do
	[ "$(cache_free "$DM")" -ge 6 ] && break
	sleep 1
done
# Fill the cache back down into the in-band band (NONE). The fill heats the
# two SSD chunks (one bump per bio); both are far hotter than the
# never-heated SMR candidate, which is what makes the veto deterministic.
set_target_param "$DM" reclaim_cache_free_hwm 60
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((3 * 64)) \
	conv=fsync status=none
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((4 * 64)) \
	conv=fsync status=none
sync
# The fill is done: free 4/6 = 66% is the in-band NONE band, so from here
# only the swap path can act. Shorten the cooldown and let the demotion's
# OUT record expire - only the heat comparison decides from now on.
set_module_param "$COOLDOWN_P" 1
sleep 2
# Lightly heat the SMR chunk (+1 per read): still far below the victim.
for _r in $(seq 1 8); do read_chunk4k "$DM" 2; done
assert_true "the swap veto counts a not-hotter candidate" \
	wait_mig "$DM" vetoed 1
assert_eq "the veto holds the swap (no swap enqueued)" "0" \
	"$(migrate_field "$DM" swapped)"
assert_eq "the veto holds the swap (moved 0)" "0" \
	"$(promote_field "$DM" moved)"
# Swap observability: the vetoed swap was a real attempt
# (swap-attempt advanced) and the enqueue was never reached (the veto
# fires before the enqueue), so swap-enq-fail stays 0.
assert_true "the vetoed swap counted an attempt (swap-attempt)" \
	[ "$(migrate_field "$DM" swap-attempt)" -ge 1 ]
assert_eq "the vetoed swap did not reach the enqueue (swap-enq-fail 0)" "0" \
	"$(migrate_field "$DM" swap-enq-fail)"

assert_no_kernel_oops "heat observability does not fault the kernel"

cleanup_tracked
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "heat observability + swap counters"
