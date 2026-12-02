#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Dual metadata set generation regime (C regime): the flush path staggers
# the two sets' super block generations (the log commits at primary + 1
# and the primary completes at primary + 2), so the sets never rest on
# equal generations. The loader keeps a permanent tie branch for the
# legacy / transitional equal-generation state: byte-identical sets load,
# a differing pair (a crash tore one set) refuses to load.
#
# Coverage:
#  - fresh format (equal generations, identical sets) still loads;
#  - after metadata flushes the sets are exactly one generation apart
#    (dump: "staggered regime") and the target restarts;
#  - on a staggered disk, corrupting the LOWER-generation set does not
#    disturb the load (the loader uses the strictly higher, complete set);
#  - equal generations + differing sets refuse to start, with the reason
#    logged by the kernel.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "metadata generation regime (C)"

is_root    || { skip "meta regime" "requires root"; print_summary "metadata generation regime (C)"; exit 0; }
have_zloop || { skip "meta regime" "zloop unavailable"; print_summary "metadata generation regime (C)"; exit 0; }

LBL="dmr-regime"
CACHE=$(loop_create "$LBL-c" 1024M) || { skip "meta regime" "loop_create failed"; print_summary "metadata generation regime (C)"; exit 0; }
ZDEV=$(zloop_create 0 1024 64 4) || { skip "meta regime" "zloop_create failed"; print_summary "metadata generation regime (C)"; exit 0; }

# dmradm-created targets are not auto-tracked: a previous aborted run can
# leave a target of this label holding stale backing devices. Drop any
# leftover before creating a fresh pair.
dmsetup remove "$LBL" >/dev/null 2>&1 || true
dmsetup remove "$LBL-c2" >/dev/null 2>&1 || true


# refresh: fill g0/g1 (SB generations) and active ("primary"/"secondary",
# the higher-generation set) from `dmradm --dump` section-2 comparison.
refresh() {
	local d
	sleep 0.3
	d=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null)
	g0=$(printf '%s\n' "$d" | grep -oP '^    primary gen \K[0-9]+')
	g1=$(printf '%s\n' "$d" | grep -oP 'secondary gen \K[0-9]+')
	active=$(printf '%s\n' "$d" | grep -oP '^    active: \K[a-z]+')
}

rtier_dm() {
	# The target dmradm starts for a unique label is named after the
	# label; select only that one (other rtier targets may exist on the
	# host and must never be touched by this suite).
	dmsetup table | awk -v n="$LBL:" 'index($0, n) == 1 {print $1; exit}'
}

assert_true "format succeeds" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$LBL" >/dev/null 2>&1

# --- 1. Fresh format: equal generations, identical sets -> loads --------
refresh
assert_true "fresh format exposes the primary generation" [ -n "$g0" ]
assert_true "fresh format exposes the secondary generation" [ -n "$g1" ]
assert_eq "fresh format generations are equal" "$g0" "$g1"
assert_contains "dump classifies equal generations as legacy match" \
	"$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null)" \
	"match (legacy: equal generations)"

assert_true "fresh equal-generation target starts" \
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=$(rtier_dm)
assert_true "target is up" [ -n "$DM" ]

# Deterministic metadata churn + flush: a mounted filesystem writes dirty
# the chunk map and its commit/fsync traffic drives full metadata flushes
# (super block generation advances by the staggered arithmetic).
MNT="$SCRATCH_DIR/$LBL-mnt"
mkdir -p "$MNT"
assert_true "mkfs succeeds on the fresh target" \
	mkfs.ext4 -q -F -E lazy_itable_init=0,lazy_journal_init=0 "/dev/mapper/$LBL"
assert_true "mount succeeds" mount "/dev/mapper/$LBL" "$MNT"
track_mount "$MNT"
assert_true "data write succeeds" \
	dd if=/dev/urandom of="$MNT/d.bin" bs=1M count=8 status=none
sync
s0=$(sha256sum "$MNT/d.bin" | awk '{print $1}')
assert_true "unmount succeeds" umount "$MNT"
assert_true "remount succeeds" mount "/dev/mapper/$LBL" "$MNT"
s1=$(sha256sum "$MNT/d.bin" | awk '{print $1}')
assert_eq "data survives the remount" "$s0" "$s1"
assert_true "final unmount succeeds" umount "$MNT"
assert_true "stop succeeds" \
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
dmsetup remove "$LBL" >/dev/null 2>&1 || true
DM=

# --- 2. Staggered: generations differ by exactly one ----------------------
refresh
assert_true "both generations after flushes (primary)" [ -n "$g0" ]
assert_true "both generations after flushes (secondary)" [ -n "$g1" ]
diff=$((g0 > g1 ? g0 - g1 : g1 - g0))
assert_eq "after flushes the sets are one generation apart" "1" "$diff"
assert_contains "dump classifies one-apart generations as staggered" \
	"$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null)" \
	"staggered regime"

assert_true "staggered target restarts" \
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=$(rtier_dm)
assert_true "staggered target is up" [ -n "$DM" ]
assert_true "stop succeeds again" \
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=

# --- 2b. Post-log-commit flush failure promotes the committed log set -----
# P0-1 regression: fault-inject a failure of the in-place primary rewrite
# *after* the log commit. The flush must promote the committed log set (the
# one that was LOWER before the failure) to the active primary set. Without
# it the next flush rewrites the highest-generation set on disk in place and
# re-commits it at the same generation, so a crash in that window tears the
# highest set while its super block stays valid and the loader selects a
# mixed batch. The promotion is observable in the kernel log (it names the
# set the in-memory active set was switched to); without the fix the line
# does not exist at all.
refresh
active_before=$active
if [ "$active_before" = "primary" ]; then
	expected_set=1     # the higher on-disk set is set 0 -> promote set 1
else
	expected_set=0
fi

assert_true "target restarts for the failure injection" \
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=$(rtier_dm)
assert_true "target is up for the failure injection" [ -n "$DM" ]
mkdir -p "$MNT"
assert_true "mount for the failure injection succeeds" \
	mount "/dev/mapper/$LBL" "$MNT"
track_mount "$MNT"

dmesg_mark
# Armed at the top level, never inside assert_true: its restore record lives
# in a shell array that a command-substitution subshell would discard (the
# sysfs write would survive and leak the armed hook).
FAIL_P=/sys/module/dm_rtier/parameters/tier_debug_flush_primary_fail
set_module_param "$FAIL_P" 1
hook_rc=$?
assert_true "the failure injection hook is armed" [ "$hook_rc" -eq 0 ]
for i in 1 2 3 4 5 6; do
	dd if=/dev/urandom of="$MNT/f.bin" bs=1M count=4 status=none
	sync
	if dmesg_since | grep -q "after log commit"; then
		break
	fi
	sleep 1
done
assert_contains "the post-log-commit failure is reported" \
	"$(dmesg_since)" "after log commit"
assert_contains "the committed log set was promoted to primary" \
	"$(dmesg_since)" "promoted log set $expected_set to primary"

# The same target instance must keep working after the failure, and the next
# successful flush must restore the staggered state.
assert_true "data write after the injected failure succeeds" \
	dd if=/dev/urandom of="$MNT/g.bin" bs=1M count=4 status=none
sync
assert_eq "data survives the injected failure" "4194304" \
	"$(stat -c %s "$MNT/g.bin")"
assert_true "unmount after the injection succeeds" umount "$MNT"
assert_true "stop after the injection succeeds" \
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
dmsetup remove "$LBL" >/dev/null 2>&1 || true
DM=

refresh
assert_true "generations after the failure injection (primary)" [ -n "$g0" ]
assert_true "generations after the failure injection (secondary)" [ -n "$g1" ]
assert_eq "sets stay one generation apart after the recovery" "1" \
	"$((g0 > g1 ? g0 - g1 : g1 - g0))"
assert_true "target reloads after the failure injection" \
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=$(rtier_dm)
assert_true "target is up after the failure injection" [ -n "$DM" ]
assert_true "stop succeeds after the failure injection" \
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
DM=

# --- 3. Corrupting the LOWER-generation set does not disturb the load ---
refresh
assert_true "generations available for the corruption step (primary)" \
	[ -n "$g0" ]
assert_true "generations available for the corruption step (secondary)" \
	[ -n "$g1" ]
assert_true "the active set is known for the corruption step" \
	[ -n "$active" ]
pg=$(grep -oP 'primary at global block \K[0-9]+' \
	<("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null))
sg=$(grep -oP 'secondary at global block \K[0-9]+' \
	<("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null))
if [ "$g0" -lt "$g1" ]; then
	low_local=0            # primary is the lower set
elif [ "$g1" -lt "$g0" ]; then
	low_local=$((sg - pg)) # secondary is the lower set
else
	skip "lower-set corruption" "not staggered (equal generations)"
	print_summary "metadata generation regime (C)"
	exit 0
fi
dd if=/dev/zero of="$CACHE" bs=4096 seek=$((low_local + 1)) count=1 \
	conv=notrunc,fsync status=none
assert_true "lower-set corruption does not block the load" \
	"$DMRADM" --start "$CACHE" "$ZDEV"
DM=$(rtier_dm)
assert_true "target is up after lower-set corruption" [ -n "$DM" ]
assert_true "stop succeeds" \
	"$DMRADM" --stop "$CACHE" "$ZDEV"
DM=

# --- 4. Equal generations + torn set -> refuse to load --------------------
CACHE2=$(loop_create "$LBL-c2" 1024M)
ZDEV2=$(zloop_create 1 1024 64 4)
assert_true "second format succeeds" \
	"$DMRADM" --format "$CACHE2" "$ZDEV2" --force --label="$LBL"
dd if=/dev/zero of="$CACHE2" bs=4096 seek=2 count=1 conv=notrunc,fsync status=none

# The mark below clears the ring: check the start/stop cycles of sections
# 1-3 before wiping their log.
assert_no_kernel_oops "no kernel oops in the staggered-regime sections"
dmesg_mark
if "$DMRADM" --start "$CACHE2" "$ZDEV2" >/dev/null 2>&1; then
	assert_true "equal-generation torn pair refuses to start" false
	# The refusal regression already failed the assertion above; the
	# target unexpectedly started and must be cleaned so it cannot
	# pollute the rest of the run (a leftover device holds module
	# refcnt at 1 and makes the zloop/loop teardown busy). Use
	# dmradm --stop (it retries transient EBUSY) and assert the
	# outcome: a cleanup failure is itself reported instead of
	# silently leaking the device. assert_true() already captures the
	# tool output internally (shown on failure), so the call must not
	# be redirected - that would hide its own PASS/FAIL line too.
	assert_true "cleanup of the unexpectedly-started torn target" \
		"$DMRADM" --stop "$CACHE2" "$ZDEV2"
	assert_true "no torn target remains after the cleanup" \
		[ -z "$(rtier_dm)" ]
else
	assert_true "equal-generation torn pair refuses to start" true
	assert_contains "the refusal is logged with the reason" \
		"$(dmesg_since)" "Equal-generation metadata sets differ"
fi

assert_no_kernel_oops "the metadata regime test does not fault the kernel"
assert_true "module reference count is back to zero" \
	wait_module_refcnt dm_rtier 0

print_summary "metadata generation regime (C)"
