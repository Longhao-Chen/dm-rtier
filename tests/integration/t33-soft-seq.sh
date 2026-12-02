#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# SMR conventional zones in the sequential pool (RTIER_SEQ_SOFT): zones
# other than zone 0 are part of the sequential pool (reclaim target, shadow
# source, seq accounting) but are random-writable - no hardware write
# pointer and no software wp either. This suite is the decisive guard for
# three silent-failure paths:
#   1. a non-append write lands DIRECT on the zone (no buffer zone);
#   2. promotion copies a conventional-zone chunk without dropping it
#      (rtier_reclaim_copy() source side must not read wp_block == 0);
#   3. discard invalidates the conventional-zone chunk (must not no-op).
#
# Geometry: 256 MiB SMR / 64 MiB zones / conv_zones=3 -> zone 0 tertiary,
# zone 1 software seq (reserved), zone 2 software seq (free), zone 3
# hardware seq (free). --seq=1 reserves zone 1, so the first reclaimed
# chunk lands on zone 2 (software seq).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "software sequential zones"

if ! is_root; then
	skip "software sequential zones" "requires root"; print_summary "software sequential zones"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "software sequential zones" "dmradm not built"; print_summary "software sequential zones"; exit 0
fi
if ! have_zloop; then
	skip "software sequential zones" "zloop unavailable"; print_summary "software sequential zones"; exit 0
fi

DM="${DM_PREFIX}soft"
DATA_MB=64

dmesg_mark

seq_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ sequential)'; }


wait_shadow() {
	local dm="$1" field="$2" goal="$3" i
	for i in $(seq 1 90); do
		[ "$(shadow_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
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
# 1. Classification + random write + discard.
# ---------------------------------------------------------------------------

ZDEV=$(zloop_create 0 256 64 3) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create soft-cache 512M) || { fail "create cache device"; exit 1; }

assert_true "format the target" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" --seq=1
assert_true "start the target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

# Zone 2 (conventional, non-zone-0) is in the sequential pool: the SMR
# reports its data zones as sequential (2 free seq zones: zone 2 software +
# zone 3 hardware).
st=$(dmsetup status "$DM")
assert_contains "the conventional data zone is sequential" "$st" \
	"2/2 sequential"

# hwm=0 forces the idle reclaim to migrate the chunk to the SMR.
set_target_param "$DM" reclaim_cache_free_hwm 0

# Write one deterministic 64 MiB chunk and migrate it to the software
# sequential zone (zone 2).
PAY="$SCRATCH_DIR/soft-data.bin"
dd if=/dev/urandom of="$PAY" bs=1M count="$DATA_MB" status=none
SUM_BEFORE=$(sha256sum "$PAY" | awk '{print $1}')
dd if="$PAY" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" conv=fsync status=none
reclaim_settle_seq "$DM"

# Sanity: the chunk landed on the software sequential zone (zone 2).
# --dump reads the ON-DISK map, which the periodic metadata flush
# (flush_period, default 10 s) may not have written yet: poll for the mapping
# instead of racing it (a full run under load once read it before the flush
# and saw chunk 0 as unmapped).
dump_map=""
dzone0=""
for _i in $(seq 1 20); do
	dump_map=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>/dev/null)
	dzone0=$(printf '%s\n' "$dump_map" | awk '$1=="chunk" && $2=="0:" {print $4}')
	[ -n "$dzone0" ] && break
	sleep 1
done
assert_eq "the payload chunk landed on the software sequential zone" "2" \
	"$dzone0"

# Random write: overwrite a 4K block in the MIDDLE of the chunk (offset
# 32 MiB). A sequential zone would buffer this in a bzone; a software
# sequential zone writes it direct. The discriminator is the cache free
# count: it must not drop (no buffer zone allocated).
cache0=$(cache_free "$DM")
OVW="$SCRATCH_DIR/soft-ovw.bin"
dd if=/dev/urandom of="$OVW" bs=4K count=1 status=none
dd if="$OVW" of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((32 * 1024 * 1024 / 4096)) conv=fsync status=none
# cache0 must be readable: both sides come from the same parse, so two
# empty results would compare equal and the assertion would pass on a
# failed status parse.
assert_true "the middle overwrite allocates no buffer zone" \
	[ -n "$cache0" -a "$cache0" = "$(cache_free "$DM")" ]

# Round trip: the overwrite is visible and the rest is intact.
dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/soft-read.bin" bs=1M count="$DATA_MB" \
	status=none
# The overwritten 4K at 32 MiB must match the overwrite pattern.
dd if="$SCRATCH_DIR/soft-read.bin" of="$SCRATCH_DIR/soft-ovw-read.bin" bs=4K \
	count=1 skip=$((32 * 1024 * 1024 / 4096)) status=none
assert_eq "the middle overwrite is visible" \
	"$(sha256sum "$OVW" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/soft-ovw-read.bin" | awk '{print $1}')"
# The first 4K (not overwritten) must match the original payload.
dd if="$SCRATCH_DIR/soft-read.bin" of="$SCRATCH_DIR/soft-prefix-read.bin" bs=4K \
	count=1 status=none
dd if="$PAY" of="$SCRATCH_DIR/soft-prefix-orig.bin" bs=4K count=1 status=none
assert_eq "the non-overwritten prefix is intact" \
	"$(sha256sum "$SCRATCH_DIR/soft-prefix-orig.bin" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/soft-prefix-read.bin" | awk '{print $1}')"

# Discard: discard chunk 0, then read back zeros. The discard must
# invalidate the software sequential chunk's bitmap (target.c:569 must
# add rtier_is_seq_soft, otherwise the discard no-ops and the data
# resurrects).
if have_cmd blkdiscard; then
	blkdiscard "/dev/mapper/$DM" -o 0 -l $((DATA_MB * 1024 * 1024)) \
		>/dev/null 2>&1 || true
	dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/soft-discard-read.bin" bs=1M \
		count="$DATA_MB" status=none
	discard_sum=$(sha256sum "$SCRATCH_DIR/soft-discard-read.bin" | awk '{print $1}')
	zero_sum=$(dd if=/dev/zero bs=1M count="$DATA_MB" status=none | \
		sha256sum | awk '{print $1}')
	assert_eq "the discarded chunk reads back zeros" "$zero_sum" "$discard_sum"
else
	skip "discard invalidates the software seq chunk" "blkdiscard unavailable"
fi

assert_no_kernel_oops "the software seq random write + discard did not fault the kernel"

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()
rm -f "$PAY" "$OVW" "$SCRATCH_DIR/soft-read.bin" "$SCRATCH_DIR/soft-discard-read.bin" \
	"$SCRATCH_DIR/soft-ovw-read.bin" "$SCRATCH_DIR/soft-prefix-read.bin" \
	"$SCRATCH_DIR/soft-prefix-orig.bin"
cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Promotion round trip: the conventional-zone chunk promotes with its
#    data intact (the rtier_reclaim_copy() source side must not read a
#    zero wp_block).
# ---------------------------------------------------------------------------

ZDEV_T=$(zloop_create 5 256 64 3) || { fail "create promote zloop device"; exit 1; }
CACHE_T=$(loop_create soft-cache2 512M) || { fail "create promote cache device"; exit 1; }
DM2="${DM_PREFIX}soft2"

assert_true "format the promote target" \
	"$DMRADM" --format "$CACHE_T" "$ZDEV_T" --force --label="$DM2" --seq=1
assert_true "start the promote target" "$DMRADM" --start "$CACHE_T" "$ZDEV_T"
track_dm "$DM2"

set_target_param "$DM2" reclaim_cache_free_hwm 0
set_target_param "$DM2" tier_promote_ghost 1
set_target_param "$DM2" tier_promote_heat 0

# Write one deterministic 64 MiB chunk and migrate it to the software
# sequential zone (zone 2).
PR_PAY="$SCRATCH_DIR/soft-promote.bin"
dd if=/dev/urandom of="$PR_PAY" bs=1M count=64 status=none
PR_SUM=$(sha256sum "$PR_PAY" | awk '{print $1}')
dd if="$PR_PAY" of="/dev/mapper/$DM2" bs=1M count=64 seek=128 conv=fsync \
	status=none
dd if="/dev/mapper/$DM2" of=/dev/null bs=1M count=64 skip=128 status=none
dmsetup message "$DM2" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 60); do
	[ "$(cache_free "$DM2")" -ge "$(cache_total "$DM2")" ] 2>/dev/null && break
	sleep 1
done
assert_eq "the chunk was migrated off the cache" "$(cache_total "$DM2")" \
	"$(cache_free "$DM2")"

# Promote: raise the reclaim gate, one 4K read at the chunk start submits
# the ghost promotion, and the source zone becomes the shadow.
set_target_param "$DM2" reclaim_cache_free_hwm 60
dd if="/dev/mapper/$DM2" of=/dev/null bs=4K count=1 \
	skip=$((2 * 16384)) status=none
assert_true "the promotion moved the chunk" wait_promo "$DM2" moved 1
assert_true "the source software seq zone became the shadow" \
	wait_shadow "$DM2" held 1

# The decisive check: the promoted chunk round trips byte for byte. The
# bug (rtier_reclaim_copy() source side reads wp_block == 0) copies zero
# blocks and returns success, so the promotion silently loses the data.
dd if="/dev/mapper/$DM2" of="$SCRATCH_DIR/soft-promote-read.bin" bs=1M \
	count=64 skip=128 status=none
assert_eq "the promoted chunk survives byte for byte" "$PR_SUM" \
	"$(sha256sum "$SCRATCH_DIR/soft-promote-read.bin" | awk '{print $1}')"

assert_no_kernel_oops "the software seq promotion did not fault the kernel"

"$DMRADM" --stop "$CACHE_T" "$ZDEV_T" >/dev/null 2>&1
CREATED_DM=()
rm -f "$PR_PAY" "$SCRATCH_DIR/soft-promote-read.bin"
cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "software sequential zones did not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "software sequential zones"
