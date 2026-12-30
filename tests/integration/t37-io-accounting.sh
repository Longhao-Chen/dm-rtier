#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Copy-engine SSD I/O accounting (migrate ssd-read-sectors /
# ssd-write-sectors) and the read hit-rate denominator (shadow-obs
# smr-reads / smr-writes). Demotion (reclaim) reads the SSD and must bump
# ssd-read-sectors; promotion writes the SSD and must bump
# ssd-write-sectors; an SMR-resident read bumps smr-reads but not the
# cache hit counter; a cache-resident read bumps the cache hit counter.
# An SMR-resident unaligned write is shape-deferred inline and replayed
# by the worker: the observation must count that bio exactly once
# (smr-writes +1, defer-write +1), not once on each attempt.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "copy-engine SSD I/O + hit-rate denominator"

if ! is_root; then
	skip "io accounting" "requires root"; print_summary "io accounting"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "io accounting" "dmradm not built"; print_summary "io accounting"; exit 0
fi
if ! have_zloop; then
	skip "io accounting" "zloop unavailable"; print_summary "io accounting"; exit 0
fi

dmesg_mark

# Read one 4K block at the start of a data chunk (64 MiB = 16384 blocks).
read4k() {
	local dm="$1" chunk="$2"

	dd if="/dev/mapper/$dm" of=/dev/null bs=4K count=1 \
		skip=$((chunk * 16384)) status=none 2>/dev/null
}

# Write one 4K block at the start of a data chunk. conv=fsync makes the
# writeback complete before the caller reads the status counters.
write4k() {
	local dm="$1" chunk="$2"

	dd if=/dev/zero of="/dev/mapper/$dm" bs=4K count=1 \
		seek=$((chunk * 16384)) conv=fsync status=none 2>/dev/null
}

# Wait until a migrate counter reaches (or passes) the goal. Re-reads the
# field inside the loop (unlike wait_for + $(...), which is evaluated once
# when the command is built).
wait_migrate() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 60); do
		[ "$(migrate_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create ioacct-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}ioacct"

# Chunk 2 is a middle chunk: udev probing reads chunk 0 and the last
# chunk, so the discriminator stays free of probe noise.
CHUNK=2

assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
# Gate off so the write migrates to the SMR (demotion) during settle.
set_target_param "$DM" reclaim_cache_free_hwm 0

# ---------------------------------------------------------------------------
# 1. Demotion (reclaim) reads the SSD -> ssd-read-sectors bumps.
# ---------------------------------------------------------------------------
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
	seek=$((CHUNK * 64)) conv=fsync status=none
reclaim_settle "$DM"

# -gt 0, not "!= 0": assert_ne passes when the field is missing (an empty
# string differs from "0"), so a parse failure used to look like a pass.
assert_true "ssd-read-sectors is non-zero after demotion" \
	[ "$(migrate_field "$DM" ssd-read-sectors)" -gt 0 ] 2>/dev/null

# Re-open the promote gate: hwm 0 keeps the migration direction at EVICT,
# which disables promotion entirely. hwm 60 also stops
# the unconditional reclaim so the chunk stays SMR-resident.
set_target_param "$DM" reclaim_cache_free_hwm 60

# ---------------------------------------------------------------------------
# 2. An SMR-resident unaligned write is shape-deferred inline and replayed
#    by the worker; the observation must count the bio exactly once.
#    Pre-fix the mapping path observed on both attempts (smr-writes +2).
# ---------------------------------------------------------------------------
defer_before=$(biopath_field "$DM" defer-write)
smr_w_before=$(shadow_obs_field "$DM" smr-writes)
write4k "$DM" "$CHUNK"
assert_eq "SMR-resident unaligned write defers inline (shape check)" "1" \
	"$(( $(biopath_field "$DM" defer-write) - defer_before ))"
assert_eq "the deferred SMR write is observed exactly once" "1" \
	"$(( $(shadow_obs_field "$DM" smr-writes) - smr_w_before ))"

# ---------------------------------------------------------------------------
# 3. SMR-resident read bumps the miss side, not the cache hit side.
# ---------------------------------------------------------------------------
reads_before=$(shadow_obs_field "$DM" reads)
smr_before=$(shadow_obs_field "$DM" smr-reads)
read4k "$DM" "$CHUNK"
assert_ne "SMR read bumps smr-reads" "$smr_before" \
	"$(shadow_obs_field "$DM" smr-reads)"
assert_eq "SMR read does not bump cache reads" "$reads_before" \
	"$(shadow_obs_field "$DM" reads)"

# ---------------------------------------------------------------------------
# 4. Promotion writes the SSD -> ssd-write-sectors bumps.
# ---------------------------------------------------------------------------
assert_true "the SMR read promotes the chunk back to the SSD" \
	wait_migrate "$DM" promoted 1
assert_true "ssd-write-sectors is non-zero after promotion" \
	[ "$(migrate_field "$DM" ssd-write-sectors)" -gt 0 ] 2>/dev/null

# ---------------------------------------------------------------------------
# 5. Cache-resident read bumps the hit side.
# ---------------------------------------------------------------------------
reads_before=$(shadow_obs_field "$DM" reads)
read4k "$DM" "$CHUNK"
assert_ne "cache read bumps shadow-obs reads" "$reads_before" \
	"$(shadow_obs_field "$DM" reads)"

cleanup_tracked
assert_no_kernel_oops "io accounting tests do not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "copy-engine SSD I/O + hit-rate denominator"
