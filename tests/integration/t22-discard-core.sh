#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Physical discard of free SSD space, core behaviour: free-time staging
# with the flush-bounded splice and its dual cap, the explicit "discard"
# target message (full-disk scan with cursor + budget), the status
# accounting, live reload safety and the suspend interactions - the idle
# quiesce and the flush gate (invariant #1: no TRIM before the unmap is
# durable, including dtr with staged zones). The backend-fallback and
# error-injection sections live in t22-discard-scan.sh and
# t22-discard-errors.sh; the helpers are in lib/discard.sh.
#
# Section map to the original t22-ssd-discard.sh - §N below is this
# file's own numbering, restarting at 1 here:
#   §1 basics                       <- Section 1
#   §2 live reload                  <- unnumbered block A
#   §3 idle suspend quiesce         <- unnumbered block B
#   §4 flush-gated discard          <- unnumbered block C
#      (incl. dtr with staged zones)
#   §5 noflush suspend + pending batch <- new (P1-4 regression: the chunk
#      workqueue must drain before the discard stop bit)

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
source "$(dirname "$(readlink -f "$0")")/../lib/discard.sh"
trap common_cleanup EXIT

discard_setup "SSD physical discard"

# ---------------------------------------------------------------------------
# Section 1: basic behaviour (64 MiB zones, small cache)
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: basics"

ZDEV=$(zloop_create 0 2048 64 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22a-cache 1G) || discard_abort "create cache device"
DM="${DM_PREFIX}22a"
MNT="$SCRATCH_DIR/mnt-t22a"

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1

# The tiering gate (reclaim_cache_free_hwm, default 20) would stop the
# reclaim-driven frees this suite observes: pin the gate-off behaviour
# (0 = 恒回收); common_cleanup restores it on exit. The pin must come
# BEFORE --start: the ctr copies the module defaults into the target's
# parameter block, so setting the sysfs value afterwards only affects
# targets created later (this pin was a no-op where it used to sit).
set_module_param /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm 0

"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
track_dm "$DM"

st=$(dmsetup status "$DM")
assert_contains "status exposes discard accounting" "$st" \
	"discard idle pending 0 staged 0 peak 0"

if ! mkfs_mount_static "/dev/mapper/$DM" "$MNT"; then
	discard_abort "mkfs and mount"
fi

# Positive path only exists on backends that report discard support; the
# loop device does when its backing file system supports punch-hole.
dmax=$(cat "/sys/block/$(diskstats_name "$CACHE")/queue/discard_max_bytes" 2>/dev/null || echo 0)

dd if=/dev/urandom of="$MNT/keep.bin" bs=1M count=100 status=none
sync
sum_keep=$(sha256sum "$MNT/keep.bin" | awk '{print $1}')

# Freeing zones must stage them, not discard them: the physical trim only
# follows the metadata flush. Then the worker issues one full-zone trim
# per freed cache zone. A discard-emptied data zone stays mapped until
# reclaim frees it, so the filler consumes nearly all cache zones: the
# write load itself schedules reclaim (free < 30%), and the reclaimed
# free -> staged -> flush -> discard chain follows deterministically.
dd if=/dev/zero of="$MNT/filler" bs=1M count=700 status=none
sync
rm -f "$MNT/filler"
sync
sec_base=$(discard_sectors "$CACHE")
fstrim "$MNT" >/dev/null 2>&1
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1

if [ "${dmax:-0}" -gt 0 ] 2>/dev/null; then
	assert_true "freed cache zones are physically discarded on the SSD" \
		wait_for 60 disc_grew "$CACHE" "$sec_base"
	assert_true "discard queue drains back to zero pending" \
		wait_for 20 pending_zero
	assert_true "staging drains after the reclaim frees" \
		wait_for 20 staged_zero
else
	assert_eq "no physical discard on a backend without discard support" \
		"$sec_base" "$(discard_sectors "$CACHE")"
	ok "no-discard backend keeps working (free path staged nothing)"
fi

# The explicit full-disk trim message must trim the remaining free cache
# zones and drain cleanly.
sec_base=$(discard_sectors "$CACHE")
assert_true "discard message is accepted" \
	dmsetup message "$DM" 0 discard
if [ "${dmax:-0}" -gt 0 ] 2>/dev/null; then
	assert_true "discard message trims the free cache zones" \
		wait_for 30 disc_grew "$CACHE" "$sec_base"
else
	sleep 2
	assert_eq "discard message is a quiet no-op without discard support" \
		"$sec_base" "$(discard_sectors "$CACHE")"
fi
assert_true "scan terminates cleanly" wait_for 20 scan_idle
assert_true "staging settles back to zero after the scan" \
	wait_for 20 staged_zero

# ---------------------------------------------------------------------------
# Section 2: live reload: the constructor must not auto-discard (it
# reads on-disk metadata that may lag the active old instance during a reload).
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: live reload"

LEN=$(dmsetup table "$DM" | awk '{print $2}')

# Drive the background reclaim to completion so that the reload window
# is quiet: reclaim migrates the remaining cache data (freeing zones,
# which stages and discards them) and then settles into its idle
# reschedule loop with nothing left to do. The reload then runs inside
# the reclaim's quiet period and no discard may appear. "Settled" is
# detected by a stable free-cache accounting over several seconds.
for _ in 1 2 3 4; do
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	sleep 3
done
prev=""
stable=0
for _ in $(seq 1 120); do
	cur=$(cache_free)
	[ "$cur" = "$prev" ] && stable=$((stable + 1)) || stable=0
	[ "$stable" -ge 10 ] && break
	prev=$cur
	sleep 1
done
wait_for 20 pending_zero
wait_for 20 staged_zero
sec_before=$(discard_sectors "$CACHE")

dd if=/dev/zero of="$MNT/reload.bin" bs=1M count=200 status=none &
DD_PID=$!
sleep 1
dmsetup reload "$DM" --table "0 $LEN rtier $CACHE $ZDEV"
reload_rc=$?
# The constructor runs synchronously inside dmsetup reload; any discard
# it issued would already be accounted for here. The resume below swaps
# in the new instance whose reclaim then migrates the concurrent write
# and (legitimately) discards the freed cache zones - that free-path
# discard must not be counted against the constructor, so the check
# samples the counter before resume.
sec_reload=$(discard_sectors "$CACHE")
dmsetup resume "$DM" >/dev/null 2>&1
wait $DD_PID

assert_eq "live reload is accepted" "0" "$reload_rc"
assert_eq "data survives a live reload" "$sum_keep" \
	"$(sha256sum "$MNT/keep.bin" | awk '{print $1}')"
assert_eq "the constructor issues no discard at reload" \
	"$sec_before" "$sec_reload"
assert_eq "no scan is auto-started at reload" "idle" "$(disc_state)"

# ---------------------------------------------------------------------------
# Section 3: idle suspend: reclaim is self-requeueing while idle, but
# the suspend must quiesce it and issue no discard while suspended.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: idle suspend quiesce"

dmesg_mark
sleep 15
sec_before=$(discard_sectors "$CACHE")
dmsetup suspend "$DM" --nolockfs
sleep 2
assert_eq "no discard issued during idle suspend" "$sec_before" \
	"$(discard_sectors "$CACHE")"
# The discard message is a silent no-op while suspended (the STOP
# check at the message entry): it must neither hang nor start a scan.
assert_true "the discard message is a silent no-op while suspended" \
	dmsetup message "$DM" 0 discard
assert_eq "the suspended no-op issues no discard" "$sec_before" \
	"$(discard_sectors "$CACHE")"
dmsetup resume "$DM" >/dev/null 2>&1
assert_no_kernel_oops "idle suspend does not fault the kernel"

assert_eq "data intact after suspend cycles" "$sum_keep" \
	"$(sha256sum "$MNT/keep.bin" | awk '{print $1}')"

# ---------------------------------------------------------------------------
# Section 4: flush-gated discard
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: flush-gated discard"

ZDEV=$(zloop_create 1 2048 64 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22g-cache 512M) || discard_abort "create cache device"
DM="${DM_PREFIX}22g"
ZS=$(zone_sectors "$ZDEV")

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
track_dm "$DM"

# The two staging observations below must not race the periodic metadata
# flush: a flush splices the staging list into the discard queue and the
# worker trims it, emptying the very state being observed (the 10 s period
# can land inside the millisecond-scale window). Pin the period high for
# this target only; the resume path still forces a delay-0 flush when staged
# zones exist, so the "drains immediately after resume" assertions hold.
set_target_param "$DM" flush_period 3600

dmax=$(cat "/sys/block/$(diskstats_name "$CACHE")/queue/discard_max_bytes" 2>/dev/null || echo 0)
if [ "${dmax:-0}" -le 0 ] 2>/dev/null; then
	skip "flush-gated discard" "backend without discard support"
else
	seq_free() { dmsetup status "$DM" | grep -oP '\d+(?=/\d+ sequential)'; }

	# Baseline before any data exists: every sequential zone is free.
	seq_total=$(seq_free)

	# 512 MiB cache / 64 MiB zones: 8 zones - 2 meta = 6 free.
	# Fill 384 MiB to exhaust them; reclaim (busy: 0% unmap) then
	# migrates cache data to sequential zones and frees cache zones.
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=384 status=none
	sync

	# Wait until reclaim actually migrated data into a sequential zone
	# (the sequential unmap count drops): a migrated chunk is a fully
	# written sequential zone, which the re-write below must buffer.
	# The migration is driven deterministically: settle the fill (its
	# in-flight writes otherwise terminate the reclaim copies with
	# -EINTR), then drive reclaim to completion via reclaim_settle so
	# the cache is fully free before the buffer construction below.
	# (The idle/busy distinction was removed.)
	reclaim_settle
	assert_true "reclaim migrates cache data to sequential zones" \
		[ "$(seq_free)" -lt "$seq_total" ]

	# Every chunk is written unaligned below; only the SMR-resident ones
	# buffer. Which chunks the LRU-driven migration picked is not fixed, so
	# cover all of them (nr_chunks from the super block).
	nr_chunks=$(sb_field "$CACHE" 0 32 4)

	# With the gate off (hwm 0 = 恒回收) reclaim merges the
	# freshly written buffers back into sequential zones before the
	# discard can free+stage them (the old idle/busy LOW/HIGH let reclaim
	# start only below 30% free). Close the gate and build just two
	# buffers so the cache stays above the mark: the buffers then persist
	# until the discard stages them. Retried against the periodic flush
	# landing exactly inside the tiny observation window.
	set_target_param "$DM" reclaim_cache_free_hwm 60
	dmesg_mark
	seen=0
	attempt=1
	while [ $attempt -le 6 ]; do
		# Staging is for freed *cache* zones.  Build two cache data zones
		# while the hwm gate (60) keeps reclaim out (4 of 6 zones still
		# free), then discard them: the free path stages those cache
		# zones without a following flush.  Writing only 4 KiB into each
		# chunk can land on SMR-resident chunks and free only bzones
		# (which are not cache zones), so it does not observe staging.
		dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=128 \
			status=none
		sync

		# Discarding the device frees the cache data zones; staged only,
		# no flush follows.
		blkdiscard "/dev/mapper/$DM" >/dev/null 2>&1

		# Suspend: reclaim is quiesced, the stop bit gates the
		# splice. Staged zones must be present and untrimmed.
		dmsetup suspend "$DM" --nolockfs
		sleep 1
		staged_during=$(disc_staged)
		sec_a=$(discard_sectors "$CACHE")
		sleep 2
		sec_b=$(discard_sectors "$CACHE")
		if [ "$staged_during" -gt 0 ] 2>/dev/null; then
			# Only asserted on a successful staging observation:
			# on a failed attempt (staged already flushed) this
			# would be a duplicate of the idle-suspend assertion,
			# and asserting inside the retry loop would make the
			# test count depend on the retry timing.
			assert_eq "no discard is issued while suspended with staged zones" \
				"$sec_a" "$sec_b"
			seen=1
		else
			dmsetup resume "$DM" >/dev/null 2>&1
			wait_for 20 staged_zero
			wait_for 20 pending_zero
		fi
		[ $seen = 1 ] && break
		attempt=$((attempt + 1))
	done

	assert_true "freed zones are staged, durable and untrimmed (staged > 0 while suspended)" \
		[ "$seen" = 1 ]

	# Resuming with staged zones forces the periodic flush delay to
	# zero: the staged zones must be trimmed immediately, without
	# waiting out the 10s period.
	dmsetup resume "$DM" >/dev/null 2>&1
	assert_true "resume drains the staged zones immediately" \
		wait_for 10 staged_zero
	assert_true "the staged zones are trimmed after resume" \
		wait_for 10 disc_grew "$CACHE" "$sec_b"
	assert_no_kernel_oops "flush-gated suspend does not fault the kernel"

	# -----------------------------------------------------------------
	# dtr with staged zones: removal must stay fast and issue no
	# discard of its own (staged zones were never pending, so at most
	# the one trim that was in flight when the suspend landed may
	# complete - one zone worth of sectors).
	# -----------------------------------------------------------------

	# Re-establish staging for the dtr test with the same cache-zone
	# construction as the flush-gated section: write two complete cache
	# chunks while hwm=60 keeps reclaim out (4 of 6 zones still free), then
	# discard them. Writing 4 KiB at each chunk start can land on
	# SMR-resident chunks and free only bzones, which are not cache zones
	# and therefore do not enter the discard staging list.
	set_target_param "$DM" reclaim_cache_free_hwm 60
	staged_ok=0
	for _ in 1 2 3 4 5 6; do
		dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=128 \
			status=none
		sync
		blkdiscard "/dev/mapper/$DM" >/dev/null 2>&1
		if wait_for 10 staged_nonzero; then
			staged_ok=1
			break
		fi
		wait_for 10 staged_zero
	done
	assert_true "zones are staged for the dtr test" [ "$staged_ok" = 1 ]

	sec_before=$(discard_sectors "$CACHE")
	start=$(date +%s)
	dm_remove_safe "$DM"
	elapsed=$(( $(date +%s) - start ))
	assert_true "dtr with staged zones is fast (< 10s, took ${elapsed}s)" \
		[ "$elapsed" -lt 10 ]
	assert_true "dtr issues no discard (at most the one in-flight trim)" \
		[ "$(discard_sectors "$CACHE")" -le $((sec_before + ZS)) ]
	assert_no_kernel_oops "dtr with staged zones does not fault the kernel"
fi

cleanup_tracked

# ---------------------------------------------------------------------------
# Section 5: suspend --noflush with a full pending batch and a writer that
# needs a cache zone. rtier_suspend() drains the chunk workqueue BEFORE
# setting the discard stop bit: a chunk worker waiting for a free cache zone
# must still be woken by the discard worker (the stop path keeps the pending
# bits for resume, so stopping first leaves it waiting forever and
# flush_workqueue(chunk_wq) never returns). "dmsetup suspend --noflush"
# skips the DM core's in-flight-I/O drain, so it is the only entry that runs
# the postsuspend hook with chunk work still in flight. Regression for
# P1-4: without the order fix this section hangs; the timeout turns that
# into a failed assertion, but the kernel workqueue stays wedged (run it on
# a throwaway host).
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: noflush suspend with a pending batch"

ZDEV=$(zloop_create 1 2048 64 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22n-cache 512M) || discard_abort "create cache device"
DM="${DM_PREFIX}22n"

# A delayed cache backend widens the discard window: every TRIM is held for
# 1 s, so a full batch of free cache zones stays pending for seconds.
LSZ=$(blockdev --getsz "$CACHE")
echo "0 $LSZ delay $CACHE 0 1000" | dmsetup create "${DM_PREFIX}22ndly" \
	|| discard_abort "create dm-delay stack"
track_dm "${DM_PREFIX}22ndly"
DLY="/dev/mapper/${DM_PREFIX}22ndly"

dmax=$(cat "/sys/block/$(diskstats_name "$DLY")/queue/discard_max_bytes" \
	2>/dev/null || echo 0)
if [ "${dmax:-0}" -le 0 ] 2>/dev/null; then
	skip "noflush suspend with a pending batch" \
		"backend without discard support"
else
	"$DMRADM" --format "$DLY" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
	"$DMRADM" --start "$DLY" "$ZDEV" >/dev/null 2>&1 \
		|| discard_abort "start target"
	track_dm "$DM"
	# Keep reclaim out of the window: the only zone source must be the
	# discard worker's completions.
	set_target_param "$DM" reclaim_cache_free_hwm 60

	free0=$(cache_free "$DM")
	# The scan hands every free cache zone to the worker (nothing is
	# staged), so the whole free set becomes pending.
	assert_true "the discard message starts the scan" \
		dmsetup message "$DM" 0 discard
	pend=0
	for _i in $(seq 1 20); do
		pend=$(disc_pending)
		[ "$pend" -ge "$free0" ] && break
		sleep 1
	done
	assert_true "the whole free set is pending (pending=$pend, free=$free0)" \
		[ "$pend" -ge "$free0" ]

	# A write to an unmapped chunk needs a cache zone: with every free zone
	# pending it waits in rtier_wait_for_free_zones().
	( dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 \
		seek=$((2 * 16384)) conv=fsync status=none
	  echo $? > "$SCRATCH_DIR/t22n-write.rc" ) &
	WPID=$!
	sleep 2

	start=$(date +%s)
	timeout 40 dmsetup suspend --noflush "$DM"; rc=$?
	elapsed=$(( $(date +%s) - start ))
	assert_eq "suspend --noflush returns while the batch is pending" \
		"0" "$rc"
	log_info "suspend --noflush took ${elapsed}s"

	dmsetup resume "$DM" >/dev/null 2>&1
	wait "$WPID"
	assert_eq "the waiting write completes after resume" "0" \
		"$(cat "$SCRATCH_DIR/t22n-write.rc")"
	assert_true "the pending batch drains" wait_for 20 pending_zero
	assert_no_kernel_oops "noflush suspend does not fault the kernel"

	# The cache is a stacked dm-delay device, so tear the target down by
	# name (dmradm --stop would match the delay device, not the target).
	dm_remove_safe "$DM"
	CREATED_DM=()
	assert_true "module refcount is back to zero" \
		wait_module_refcnt dm_rtier 0
fi

cleanup_tracked

print_summary "SSD physical discard: basics"
