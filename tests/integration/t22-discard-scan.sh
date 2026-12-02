#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Physical discard of free SSD space, scan and backend variation: the
# "discard" target message as a full-disk scan with cursor + budget, its
# batching under the dual cap (including the cap 0 degradation and the
# pending high-water mark), scan termination under concurrent
# writes/frees/reclaim and the alloc-vs-scan race, the no-discard
# backend fallback and the SSD runt zone. The core behaviour sections
# are in t22-discard-core.sh, the error-injection ones in
# t22-discard-errors.sh, the helpers in lib/discard.sh.
#
# Section map to the original t22-ssd-discard.sh - §N below is this
# file's own numbering, restarting at 1 here:
#   §1 batching, scan termination, alloc-vs-scan races  <- Section 2
#   §2 no-discard backend (null_blk discard=0)          <- Section 3
#   §3 SSD runt zone is never trimmed                   <- Section 4

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
source "$(dirname "$(readlink -f "$0")")/../lib/discard.sh"
trap common_cleanup EXIT

discard_setup "SSD physical discard: scans and backends" discard_pin_hwm_zero

# ---------------------------------------------------------------------------
# Section 1: batching, scan termination, alloc-vs-scan races
# (16 MiB zones, 128 cache zones on a 2 GiB loop)
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: batching and scans"

# The cap is changed through the tracked helper: common_cleanup restores
# the previous value on exit even when the suite fails mid-section.
discard_pin_batch_zero \
	|| discard_abort "shrink the discard batch cap to 0"

ZDEV=$(zloop_create 1 2048 16 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22b-cache 2048M) || discard_abort "create cache device"
DM="${DM_PREFIX}22b"
MNT="$SCRATCH_DIR/mnt-t22b"
ZS=$(zone_sectors "$ZDEV")

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
track_dm "$DM"

dmax=$(cat "/sys/block/$(diskstats_name "$CACHE")/queue/discard_max_bytes" 2>/dev/null || echo 0)
if [ "${dmax:-0}" -le 0 ] 2>/dev/null; then
	skip "batching and scan tests" "backend without discard support"
else
	if ! mkfs_mount_static "/dev/mapper/$DM" "$MNT"; then
		discard_abort "mkfs and mount"
	fi

	dd if=/dev/urandom of="$MNT/keep.bin" bs=1M count=64 status=none
	sync
	sum_keep=$(sha256sum "$MNT/keep.bin" | awk '{print $1}')

	# -----------------------------------------------------------------
	# Cap = 0: the dual-cap arithmetic degrades to one zone per batch
	# and the scan must still run to completion. The peak water mark
	# (fresh target) must be exactly 1.
	# -----------------------------------------------------------------

	sec_base=$(discard_sectors "$CACHE")
	assert_true "discard message accepted with cap 0" \
		dmsetup message "$DM" 0 discard
	assert_true "the scan terminates with cap 0" wait_for 30 scan_idle
	assert_true "cap 0 still trims the free zones" \
		[ "$(discard_sectors "$CACHE")" -gt "$sec_base" ]
	assert_eq "cap 0 degrades to one pending zone at a time" "1" \
		"$(disc_peak)"
	# "idle" only means the scan cursor finished: the last one-zone
	# batch can still be in the worker, so the drain is a liveness
	# property and must be waited for (the immediate read raced here
	# once in a full run).
	assert_true "cap 0 leaves the queue drained" wait_for 20 pending_zero

	# -----------------------------------------------------------------
	# Real cap: a full-disk scan under concurrent writes / frees /
	# reclaim. The peak water mark must be non-zero and never exceed
	# the cap. (Live 100ms polling can never observe pending on a
	# device this small, hence the water mark.)
	# -----------------------------------------------------------------

	# Per-target: the running target froze the ctr-time
	# value (0, pinned before --start above) at ctr; the runtime cap
	# change must go through the message channel.
	set_target_param "$DM" discard_batch_count 8 \
		|| discard_abort "lower the discard batch cap to 8"
	CAP=8
	peak_before=$(disc_peak)

	sec_base=$(discard_sectors "$CACHE")
	assert_true "discard message accepted" dmsetup message "$DM" 0 discard

	(
		dd if=/dev/zero of="$MNT/race1" bs=1M count=96 status=none
		rm -f "$MNT/race1"
		sync
		fstrim "$MNT" >/dev/null 2>&1
		dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
		dd if=/dev/urandom of="$MNT/keep2.bin" bs=1M count=64 status=none
		sync
	) &
	RACE_PID=$!

	assert_true "the scan terminates under concurrent activity" \
		wait_for 60 scan_idle
	wait $RACE_PID

	peak_after=$(disc_peak)
	assert_true "the scan enqueued pending zones (peak $peak_before -> $peak_after)" \
		[ "$peak_after" -gt "$peak_before" ]
	assert_true "pending never exceeds the cap (peak $peak_after <= $CAP)" \
		[ "$peak_after" -le "$CAP" ]
	assert_true "the scan trimmed free cache zones" \
		[ "$(discard_sectors "$CACHE")" -gt "$sec_base" ]

	sum_keep2=$(sha256sum "$MNT/keep2.bin" | awk '{print $1}')
	assert_eq "keep.bin intact after the scan race" "$sum_keep" \
		"$(sha256sum "$MNT/keep.bin" | awk '{print $1}')"

	# -----------------------------------------------------------------
	# Suspend immediately after firing a scan: the stop bit halts the
	# worker and no discard may be issued while suspended (at most the
	# one trim already in flight may complete). Whether the pending
	# batch is still in flight when the suspend lands is timing-
	# dependent on this rig, so the pending-survival property is not
	# asserted here (it is covered by t22-discard-core.sh §4's staged
	# suspend, which has a 10s observation window); the assertions
	# below hold either way, keeping the count deterministic.
	# -----------------------------------------------------------------

	dmsetup message "$DM" 0 discard >/dev/null 2>&1
	dmesg_mark
	dmsetup suspend "$DM" --nolockfs
	# Let any trim already in flight complete, then the discard
	# counter must freeze for the whole suspended period.
	sleep 1
	sec_a=$(discard_sectors "$CACHE")
	sleep 2
	sec_b=$(discard_sectors "$CACHE")
	dmsetup resume "$DM" >/dev/null 2>&1

	assert_eq "no discard issued while suspended" "$sec_a" "$sec_b"
	assert_true "the scan completes after resume" wait_for 30 scan_idle
	assert_true "pending drains after resume (no leaked pending bits)" \
		wait_for 20 pending_zero
	assert_no_kernel_oops "scan suspend does not fault the kernel"

	# -----------------------------------------------------------------
	# Duplicate message: accepted, no cursor reset, the scan still
	# completes.
	# -----------------------------------------------------------------

	assert_true "discard message accepted" dmsetup message "$DM" 0 discard
	assert_true "duplicate discard message is accepted" \
		dmsetup message "$DM" 0 discard
	assert_true "the scan still terminates after a duplicate message" \
		wait_for 30 scan_idle

	# -----------------------------------------------------------------
	# Repeated scan cycles stay healthy and the accounting drains.
	# -----------------------------------------------------------------

	for _ in 1 2 3; do
		dmsetup message "$DM" 0 discard
		wait_for 30 scan_idle || break
	done
	assert_true "repeated scans terminate cleanly" scan_idle
	assert_true "staging and pending drain between scans" \
		wait_for 20 pending_zero

	assert_eq "keep.bin intact after the scan cycles" "$sum_keep" \
		"$(sha256sum "$MNT/keep.bin" | awk '{print $1}')"
	assert_eq "keep2.bin intact after the scan cycles" "$sum_keep2" \
		"$(sha256sum "$MNT/keep2.bin" | awk '{print $1}')"
	assert_no_kernel_oops "scan cycles do not fault the kernel"

	# -----------------------------------------------------------------
	# Full scan coverage: on a quiet target, one scan must trim exactly
	# every free cache zone (free count x zone size sectors). A second
	# scan re-trims the same set, so its delta must equal the first.
	# -----------------------------------------------------------------

	reclaim_settle
	assert_true "staging and pending drain before the coverage scan" \
		wait_for 20 staged_zero
	assert_true "pending drains before the coverage scan" \
		wait_for 20 pending_zero

	free_zones=$(cache_free)
	sec_base=$(discard_sectors "$CACHE")
	dmsetup message "$DM" 0 discard >/dev/null 2>&1
	wait_for 30 scan_idle
	assert_eq "one scan trims every free cache zone" \
		"$((free_zones * ZS))" \
		"$(( $(discard_sectors "$CACHE") - sec_base ))"

	sec_base=$(discard_sectors "$CACHE")
	dmsetup message "$DM" 0 discard >/dev/null 2>&1
	wait_for 30 scan_idle
	assert_eq "a second scan re-trims the same set (full coverage)" \
		"$((free_zones * ZS))" \
		"$(( $(discard_sectors "$CACHE") - sec_base ))"

	# -----------------------------------------------------------------
	# (dtr with pending zones is exercised in t22-discard-core.sh §4:
	# the pending window on this rig is shorter than a single dmsetup
	# status call once all zones are trimmed, so it cannot be polled
	# reliably here.)
	# -----------------------------------------------------------------
fi

cleanup_tracked

discard_pin_batch_default \
	|| discard_abort "restore the discard batch cap"

# ---------------------------------------------------------------------------
# Section 2: no-discard backend (null_blk with discard=0) degrades quietly
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: no-discard backend"

if ! have_nullblk; then
	skip "no-discard backend" "null_blk unavailable"
else
	NULLB_SMR=$(nullblk_create dmrt22z 1024 64 1) || discard_abort "create null_blk SMR"
	NULLB_SSD=$(nullblk_create dmrt22r 512 64 1 0 0) || discard_abort "create null_blk SSD"
	DM="${DM_PREFIX}22n"
	MNT="$SCRATCH_DIR/mnt-t22n"

	dmax=$(cat "/sys/block/$(diskstats_name "$NULLB_SSD")/queue/discard_max_bytes" 2>/dev/null || echo 0)
	assert_eq "the test backend reports no discard support" "0" "$dmax"

	"$DMRADM" --format "$NULLB_SSD" "$NULLB_SMR" --force --label="$DM" >/dev/null 2>&1
	"$DMRADM" --start "$NULLB_SSD" "$NULLB_SMR" >/dev/null 2>&1 || discard_abort "start target"
	track_dm "$DM"

	dmesg_mark
	if ! mkfs_mount_static "/dev/mapper/$DM" "$MNT"; then
		discard_abort "mkfs and mount"
	fi

	dd if=/dev/urandom of="$MNT/keep.bin" bs=1M count=200 status=none
	sync
	rm -f "$MNT/keep.bin"
	sync
	fstrim "$MNT" >/dev/null 2>&1

	sec_before=$(discard_sectors "$NULLB_SSD")
	dmsetup message "$DM" 0 discard
	sleep 3
	assert_eq "no discard is ever issued to the no-discard backend" \
		"$sec_before" "$(discard_sectors "$NULLB_SSD")"
	assert_eq "scan terminates cleanly on a no-discard backend" "idle" \
		"$(disc_state)"
	assert_eq "nothing staged on a no-discard backend" "0" "$(disc_staged)"

	# The write path must be fully functional.
	dd if=/dev/urandom of="$MNT/keep2.bin" bs=1M count=100 status=none
	sync
	sum2=$(sha256sum "$MNT/keep2.bin" | awk '{print $1}')
	remount "$DM" "$MNT"
	assert_eq "data survives a remount on the no-discard backend" "$sum2" \
		"$(sha256sum "$MNT/keep2.bin" | awk '{print $1}')"
	assert_no_kernel_oops "no-discard backend does not fault the kernel"

	cleanup_tracked
fi

# ---------------------------------------------------------------------------
# Section 3: the SSD runt zone is never trimmed. A 520 MiB cache device
# with 64 MiB zones holds 8 full zones plus an 8 MiB runt. The runt is
# offline and off the unmap list; trimming it would overrun the device.
# Each worker trim accounts exactly zone_nr_sectors, so a scan must trim
# exactly "free zones x zone size" sectors - never more.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: SSD runt zone"

if ! have_nullblk; then
	skip "SSD runt zone" "null_blk unavailable"
else
	ZDEV=$(zloop_create 2 2048 64 4) || discard_abort "create zloop device"
	CACHE=$(nullblk_create dmrt22y 520 64 1 1 0) || discard_abort "create null_blk runt SSD"
	DM="${DM_PREFIX}22y"
	ZS=$(zone_sectors "$ZDEV")

	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
	track_dm "$DM"

	# The runt still occupies a global zone id (41 zones = 32 SMR
	# + 9 cache incl. runt) but is neither allocatable nor free: the
	# status cache accounting must only count the 6 full zones.
	assert_contains "the runt occupies a zone slot" \
		"$(dmsetup status "$DM")" "41 zones"
	assert_contains "the runt is never counted as a free cache zone" \
		"$(dmsetup status "$DM")" "6/6 cache"

	free_zones=$(cache_free)
	dmesg_mark
	sec_base=$(discard_sectors "$CACHE")
	assert_true "discard message accepted on a runt device" \
		dmsetup message "$DM" 0 discard
	assert_true "the scan terminates on a runt device" wait_for 30 scan_idle
	assert_true "the full zones of the runt device are trimmed" \
		[ "$(discard_sectors "$CACHE")" -gt "$sec_base" ]
	assert_eq "the runt zone is never trimmed (exact zone count)" \
		"$((free_zones * ZS))" \
		"$(( $(discard_sectors "$CACHE") - sec_base ))"
	assert_no_kernel_oops "runt discard does not fault the kernel"

	cleanup_tracked
fi

print_summary "SSD physical discard: scans and backends"
