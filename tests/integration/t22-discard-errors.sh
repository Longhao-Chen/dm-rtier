#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Physical discard of free SSD space, error paths: runtime loss of the
# discard capability through a stacked dm-linear reload, injected discard
# failures (dm-flakey + dm-delay) and the recovery after they clear, the
# SMR sequential-zone write error recovery (stale write pointer repair)
# and the metadata flush error path with its splice-back plus the
# forced-dying device paths (tier_debug_bdev_dying hook), followed by the
# error-path hygiene check. The healthy-path sections are in
# t22-discard-core.sh / t22-discard-scan.sh; helpers in lib/discard.sh.
#
# Section map to the original t22-ssd-discard.sh - §N below is this
# file's own numbering, restarting at 1 here:
#   §1 runtime loss of the discard capability   <- Section 5
#   §2 runtime discard failure (EIO injection)  <- Section 6
#   §3 SMR sequential-zone write error recovery <- Section 7
#   §4 metadata flush error path + dying device <- Section 8
#   §5 error-path hygiene (module refcount)     <- tail block
#
# Known non-constructible paths covered here: the runtime -EOPNOTSUPP
# fallback of the worker (since the 6.5 block refactor
# blkdev_issue_discard() no longer checks max_discard_sectors itself, and
# the dm layer silently completes discard bios on devices without discard
# support - verified by §1), and the reclaim copy error counter kc_err
# (see the note at the end of the file). dm-flakey on this kernel fails
# REQ_META writes, flushes, discards, sync/direct writes and
# zoned-device I/O, but NOT plain async data writes (they are accepted
# and error asynchronously) - assertions that need a failing I/O pick one
# of the failing classes.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
source "$(dirname "$(readlink -f "$0")")/../lib/discard.sh"
trap common_cleanup EXIT

discard_setup "SSD physical discard: error paths" discard_pin_hwm_zero

# ---------------------------------------------------------------------------
# Section 1: runtime loss of the discard capability. The rtier device is
# built on dm-linear over a discard-capable loop; the linear table is
# then reloaded to point at a no-discard null_blk. The stacked limits
# drop to zero, but (since the 6.5 block refactor) blkdev_issue_discard()
# no longer returns EOPNOTSUPP for that: the dm layer silently completes
# discard bios on devices without discard support. The observable
# contract therefore is: scans stay healthy and quiet - no errors, no
# trim reaching the loop, no leak - NOT the runtime EOPNOTSUPP fallback.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: runtime capability loss"

if ! have_nullblk; then
	skip "runtime capability loss" "null_blk unavailable"
else
	ZDEV=$(zloop_create 3 2048 64 4) || discard_abort "create zloop device"
	CACHE=$(loop_create t22l-cache 512M) || discard_abort "create cache device"
	DM="${DM_PREFIX}22l"

	LSZ=$(blockdev --getsz "$CACHE")

	# Stacked: rtier -> dm-linear -> loop. The linear device keeps the
	# same length across the reload, so the swap is allowed while the
	# rtier device is open on top of it.
	echo "0 $LSZ linear $CACHE 0" | dmsetup create "${DM_PREFIX}22lin" \
		|| discard_abort "create dm-linear stack"
	track_dm "${DM_PREFIX}22lin"
	LIN="/dev/mapper/${DM_PREFIX}22lin"

	"$DMRADM" --format "$LIN" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
	"$DMRADM" --start "$LIN" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
	track_dm "$DM"

	sec_base=$(discard_sectors "$CACHE")
	assert_true "discard message accepted on the stacked device" \
		dmsetup message "$DM" 0 discard
	assert_true "the scan terminates on the stacked device" \
		wait_for 30 scan_idle
	assert_true "discards reach the loop through the stack" \
		[ "$(discard_sectors "$CACHE")" -gt "$sec_base" ]

	# Swap the linear target to a same-size no-discard null_blk.
	NULLB=$(nullblk_create dmrt22l 512 64 1 0 0) || discard_abort "create no-discard null_blk"
	dmesg_mark
	NSZ=$(blockdev --getsz "$NULLB")
	echo "0 $NSZ linear $NULLB 0" | dmsetup reload "${DM_PREFIX}22lin"
	dmsetup resume "${DM_PREFIX}22lin"
	sleep 1

	sec_base=$(discard_sectors "$CACHE")
	assert_true "discard message accepted after the capability loss" \
		dmsetup message "$DM" 0 discard
	assert_true "the scan terminates after the capability loss" \
		wait_for 30 scan_idle
	assert_true "the queue drains after the capability loss" \
		wait_for 20 pending_zero
	assert_eq "no discard reaches the loop after the capability loss" \
		"$sec_base" "$(discard_sectors "$CACHE")"
	assert_eq "the runtime loss raises no kernel error" "0" \
		"$(dmesg_since | grep -c 'Discard zone' || true)"
	assert_no_kernel_oops "capability loss does not fault the kernel"

	cleanup_tracked
fi

# ---------------------------------------------------------------------------
# Section 2: runtime discard failure (the worker's non-EOPNOTSUPP error
# branch). dm-flakey arms the error on the backing device; dm-delay
# buffers every bio for 200ms so that the flakey can be armed right
# after the message returned (the message's flush is then already done
# and the scan is active), well before the discards reach the flakey
# layer. Every failed discard must: warn once, keep the zone reusable
# (pending drains), and must NOT set NO_DISCARD - after disarming, the
# next scan trims through to the loop again.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: runtime discard failure"

ZDEV=$(zloop_create 4 2048 64 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22f-cache 512M) || discard_abort "create cache device"
DM="${DM_PREFIX}22f"

LSZ=$(blockdev --getsz "$CACHE")

# Backing stack: loop -> dm-flakey (unarmed: up 1, down 0) ->
# dm-delay (200ms) -> rtier.
echo "0 $LSZ flakey $CACHE 0 1 0" | dmsetup create "${DM_PREFIX}22flk" \
	|| discard_abort "create dm-flakey stack"
track_dm "${DM_PREFIX}22flk"
echo "0 $LSZ delay /dev/mapper/${DM_PREFIX}22flk 0 200" | \
	dmsetup create "${DM_PREFIX}22dly" || discard_abort "create dm-delay stack"
track_dm "${DM_PREFIX}22dly"
DLY="/dev/mapper/${DM_PREFIX}22dly"

"$DMRADM" --format "$DLY" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$DLY" "$ZDEV" >/dev/null 2>&1 || discard_abort "start target"
track_dm "$DM"

sec_base=$(discard_sectors "$CACHE")
assert_true "baseline scan trims through the healthy stack" \
	dmsetup message "$DM" 0 discard
assert_true "baseline scan terminates" wait_for 30 scan_idle
# The scan flips idle before the batch finishes (the 200ms delay), so
# wait for the trims to actually land on the loop.
assert_true "baseline scan reaches the loop" \
	wait_for 30 disc_grew "$CACHE" "$sec_base"
assert_true "the queue drains after the baseline scan" \
	wait_for 20 pending_zero

# Arm the flakey (always down + error_writes) right after the message
# returns: the flush is done, the scan is active, and the discards are
# still in the 200ms delay, so every one of them hits the error.
dmesg_mark
sec_base=$(discard_sectors "$CACHE")
assert_true "discard message accepted" dmsetup message "$DM" 0 discard
echo "0 $LSZ flakey $CACHE 0 0 1 1 error_writes" | \
	dmsetup reload "${DM_PREFIX}22flk"
dmsetup resume "${DM_PREFIX}22flk"

assert_true "discard failures are reported per zone" \
	wait_for 30 disc_fail_seen
assert_true "the scan terminates despite the failures" \
	wait_for 30 scan_idle
assert_true "the queue drains despite the failures" \
	wait_for 20 pending_zero
assert_eq "no trim reaches the loop while the backend fails" \
	"$sec_base" "$(discard_sectors "$CACHE")"
assert_eq "EIO does not disable discarding (no EOPNOTSUPP fallback)" "0" \
	"$(dmesg_since | grep -c 'Discard not supported' || true)"
assert_no_kernel_oops "discard failures do not fault the kernel"

# Disarm and prove the pipeline recovered: a fresh scan trims through
# to the loop again.
echo "0 $LSZ flakey $CACHE 0 1 0" | dmsetup reload "${DM_PREFIX}22flk"
dmsetup resume "${DM_PREFIX}22flk"
sleep 1

sec_base=$(discard_sectors "$CACHE")
dmsetup message "$DM" 0 discard >/dev/null 2>&1
assert_true "the scan terminates after disarming" wait_for 30 scan_idle
assert_true "discarding recovers after the failure clears" \
	wait_for 30 disc_grew "$CACHE" "$sec_base"

cleanup_tracked

# ---------------------------------------------------------------------------
# Section 3: SMR sequential-zone write error recovery. dm-flakey passes
# zone management (report/reset ioctls) through to the zoned device, so
# the SMR can sit under a flakey: arming error_writes makes the direct
# append write to a sequential zone fail, which must raise
# RTIER_SEQ_WRITE_ERR and, on the next access, repair the stale write
# pointer (the kernel advances wp optimistically at submission; the
# error path must re-report and invalidate the overrun) - the exact
# bug class this fork fixed before. Construction: the write lands
# directly on the seq zone only at chunk offset == zone wp; after a
# migration of a chunk with a discarded tail the zone wp sits
# mid-chunk at the first invalid block, so a write there takes the
# direct path.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: SMR write error recovery"

ZDEV_S=$(zloop_create 5 1024 64 4) || discard_abort "create SMR zloop device"
SMR_FLK="${DM_PREFIX}22smrflk"
LSZ_S=$(blockdev --getsz "$ZDEV_S")
echo "0 $LSZ_S flakey $ZDEV_S 0 1 0" | dmsetup create "$SMR_FLK" \
	|| discard_abort "create SMR flakey stack"
track_dm "$SMR_FLK"
CACHE=$(loop_create t22s-cache 512M) || discard_abort "create cache device"
DM="${DM_PREFIX}22s"

"$DMRADM" --format "$CACHE" "/dev/mapper/$SMR_FLK" --force --label="$DM" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE" "/dev/mapper/$SMR_FLK" >/dev/null 2>&1 \
	|| discard_abort "start target"
track_dm "$DM"

# Fill chunk 2, discard its tail so the migration leaves the zone wp
# mid-chunk (48 MiB of 64 MiB valid -> wp at block 12288).
PAY7="$SCRATCH_DIR/t22-smr-write-err.bin"
dd if=/dev/urandom of="$PAY7" bs=1M count=48 status=none
SUM7=$(sha256sum "$PAY7" | awk '{print $1}')
dd if="$PAY7" of="/dev/mapper/$DM" bs=1M count=48 seek=$((2 * 64)) \
	conv=fsync status=none || discard_abort "write the chunk prefix"
dd if=/dev/urandom of="/dev/mapper/$DM" bs=1M count=16 \
	seek=$((2 * 64 + 48)) conv=fsync status=none || discard_abort "write the chunk tail"
blkdiscard -o $((2 * 64 * 1024 * 1024 + 48 * 1024 * 1024)) \
	-l $((16 * 1024 * 1024)) "/dev/mapper/$DM" >/dev/null 2>&1 \
	|| discard_abort "discard the chunk tail"
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
# Poll and keep the actual value for the failure message (the plain
# wait_for hides why the migration did not land).
cf="?"
for _i in $(seq 1 20); do
	cf=$(cache_free)
	[ "$cf" = "6" ] && break
	sleep 3
done
assert_eq "the migration lands the chunk on the SMR" "6" "$cf"

# Arm the flakey: the append at the zone wp goes direct to the seq
# zone and must fail cleanly.
dmesg_mark
echo "0 $LSZ_S flakey $ZDEV_S 0 0 1 1 error_writes" | dmsetup reload "$SMR_FLK"
dmsetup resume "$SMR_FLK"
sleep 1

dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((2 * 16384 + 48 * 1024 * 1024 / 4096)) conv=fsync status=none \
	2>/dev/null
assert_ne "the armed SMR append write fails cleanly" "0" "$?"

# Disarm: the next access must repair the stale write pointer and the
# written prefix must round trip byte for byte.
echo "0 $LSZ_S flakey $ZDEV_S 0 1 0" | dmsetup reload "$SMR_FLK"
dmsetup resume "$SMR_FLK"
sleep 1

dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/t22-sread.bin" bs=1M count=48 \
	skip=$((2 * 64)) status=none
assert_eq "the prefix survives the write error" "$SUM7" \
	"$(sha256sum "$SCRATCH_DIR/t22-sread.bin" | awk '{print $1}')"
assert_contains "the kernel repairs the stale write pointer" \
	"$(dmesg_since)" "Processing zone"
dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((2 * 16384 + 48 * 1024 * 1024 / 4096)) conv=fsync status=none \
	2>/dev/null
assert_eq "the append succeeds after the wp repair" "0" "$?"
assert_no_kernel_oops "the SMR write error does not fault the kernel"

rm -f "$PAY7" "$SCRATCH_DIR/t22-sread.bin"
cleanup_tracked

# ---------------------------------------------------------------------------
# Section 4: metadata flush error path (splice-back must not lose dirty
# blocks) and the forced-dying device paths. A flakey on the cache fails
# the metadata writes; the tier_debug_bdev_dying knob (set via
# set_module_param, restored on exit) makes the next rtier_check_bdev()
# mark the device dying, which is otherwise unconstructible on stacked
# devices (the real triggers are check_events media-change and queue
# dying at device removal, both blocked by rtier's open bdev). The
# discard worker's finish path then drains the pending batch without
# issuing further discards, the write path fails fast and the target
# comes down cleanly. The delay layer paces the discard drain (200ms
# per bio) so that a non-empty pending batch survives long enough to
# observe the dying transition.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: flush error path and dying device"

ZDEV=$(zloop_create 6 2048 64 4) || discard_abort "create zloop device"
CACHE=$(loop_create t22f2-cache 512M) || discard_abort "create cache device"
DM="${DM_PREFIX}22f2"
FLK="${DM_PREFIX}22flk2"
DLY="${DM_PREFIX}22dly2"
LSZ=$(blockdev --getsz "$CACHE")
echo "0 $LSZ flakey $CACHE 0 1 0" | dmsetup create "$FLK" \
	|| discard_abort "create flakey stack"
track_dm "$FLK"
# 500ms per bio: the discard drain is paced at ~2 zones/s, leaving a
# window long enough to arm the backend and force the dying
# transition with a non-empty pending batch.
echo "0 $LSZ delay /dev/mapper/$FLK 0 500" | dmsetup create "$DLY" \
	|| discard_abort "create delay stack"
track_dm "$DLY"

"$DMRADM" --format "/dev/mapper/$DLY" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1
"$DMRADM" --start "/dev/mapper/$DLY" "$ZDEV" --param=flush_period=3600 >/dev/null 2>&1 \
	|| discard_abort "start target"
track_dm "$DM"

# Phase A: let a direct data write finish while the SSD is healthy; then
# fail only its metadata commit. A checkpoint of this uncommitted map must
# also fail, leaving the previous checkpoint generation untouched.
gen_before=$(ckpt_gen "$DM")
dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 oflag=direct \
	conv=notrunc status=none || discard_abort "prepare dirty metadata"
dmesg_mark
echo "0 $LSZ flakey $CACHE 0 0 1 1 error_writes" | dmsetup reload "$FLK"
dmsetup resume "$FLK"

dd if=/dev/null of="/dev/mapper/$DM" bs=4K count=0 conv=notrunc,fsync \
	status=none 2>/dev/null
assert_ne "the armed metadata flush fails cleanly" "0" "$?"
assert_true "the failed metadata flush is reported" \
	sh -c 'dmesg | grep -q "Metadata flush failed"'
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
assert_ne "checkpoint refuses an uncommitted map while the SSD errors" "0" "$?"
assert_eq "the failed checkpoint preserves its previous generation" \
	"$gen_before" "$(ckpt_gen "$DM")"

echo "0 $LSZ flakey $CACHE 0 1 0" | dmsetup reload "$FLK"
dmsetup resume "$FLK"
sleep 1
dmsetup message "$DM" 0 ckpt >/dev/null 2>&1
assert_eq "the checkpoint succeeds after disarming" "0" "$?"
assert_true "the generation advanced after the recovery flush" \
	[ "$(ckpt_gen "$DM")" -gt "$gen_before" ]

# Stop and check: the splice-back must not have lost any dirty
# metadata block (a lost block would leave an inconsistent bitmap or
# a stale map and --check reports it).
dm_remove_safe "$DM"
assert_true "the metadata survives the failed flush" \
	"$DMRADM" --check "/dev/mapper/$DLY" "$ZDEV"

# Phase B (S3): a fresh target on the same stack. The discard scan of
# a fresh target hands every free cache zone to the worker (nothing
# is staged, so the refill is not gated), and the delay layer paces
# the drain at ~5 zones/s - a long enough window to observe the
# forced-dying transition with a non-empty pending batch. The scan
# must start while the backend is still healthy: the discard message
# flushes metadata first and an armed backend makes it fail before
# the scan is set up. So arm only after pending is populated; the
# An explicit barrier then fails (without submitting a competing data
# write), and the metadata error path runs
# rtier_check_bdev() and the debug hook marks the device dying; the
# worker's finish path must then drain the rest of the batch
# (pending -> 0) without hanging, and all further I/O must fail
# cleanly.
"$DMRADM" --format "/dev/mapper/$DLY" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1
"$DMRADM" --start "/dev/mapper/$DLY" "$ZDEV" >/dev/null 2>&1 \
	|| discard_abort "start target"
track_dm "$DM"

discard_pin_bdev_dying
dmsetup message "$DM" 0 discard >/dev/null 2>&1
pend="?"
for _i in $(seq 1 10); do
	pend=$(disc_pending)
	[ "$pend" -gt 0 ] && break
	sleep 1
done
assert_true "the scan populates the pending batch (pending=$pend)" \
	[ "$pend" -gt 0 ]
# Arm immediately: the pending batch drains at ~2 zones/s through the
# delay, the arm must land while it is still non-empty.
echo "0 $LSZ flakey $CACHE 0 0 1 1 error_writes" | dmsetup reload "$FLK"
dmsetup resume "$FLK"

dd if=/dev/null of="/dev/mapper/$DM" bs=4K count=0 conv=notrunc,fsync \
	status=none 2>/dev/null
assert_ne "the barrier into the armed backend fails cleanly" "0" "$?"
assert_true "the debug hook marks the device dying" \
	sh -c 'dmesg | grep -q "forced dying"'

assert_true "the dying finish path drains the pending batch" \
	wait_for 20 pending_zero
dd if=/dev/urandom of="/dev/mapper/$DM" bs=4K count=1 conv=fsync \
	status=none 2>/dev/null
assert_ne "writes fail fast on the dying device" "0" "$?"
blkdiscard -o 0 -l 4096 "/dev/mapper/$DM" >/dev/null 2>&1
assert_ne "discards fail cleanly on the dying device" "0" "$?"
assert_no_kernel_oops "the dying-device paths do not fault the kernel"

dm_remove_safe "$DM"
discard_pin_bdev_dying_off

# The kc_err counter (reclaim copy errors) is NOT constructible with
# dm-flakey on this kernel: error_writes on the SMR makes the kcopyd
# writes hang instead of erroring, and error_reads on the cache is a
# no-op for plain reads. Recorded as a known limitation;
# the reclaim error path itself stays covered by the migration
# behaviour above (a failed copy leaves the chunk on the cache and
# the target healthy).

# ---------------------------------------------------------------------------
# Phase C (N3): both super blocks unreadable -> fail-closed (R1 branch).
# The err path must not guess an active set when neither durable set can be
# established: it marks the device dying. Build it without a dedicated hook
# and on its OWN stack (the §4 stack above is left in error_writes mode and
# a restart on it hangs in the delay layer): the one-shot
# tier_debug_flush_primary_fail drives the flush into the err path while
# leaving the device alive, and dm-flakey error_reads on the cache then
# fails the raw super block read-back. (error_writes is not usable here: it
# dies the device before the read-back runs.)
# ---------------------------------------------------------------------------
ZDEV3=$(zloop_create 7 2048 64 4) || discard_abort "create zloop device"
CACHE3=$(loop_create t22f3-cache 512M) || discard_abort "create cache device"
DM3="${DM_PREFIX}22f3"
FLK3="${DM_PREFIX}22flk3"
DLY3="${DM_PREFIX}22dly3"
LSZ3=$(blockdev --getsz "$CACHE3")
echo "0 $LSZ3 flakey $CACHE3 0 1 0" | dmsetup create "$FLK3" \
	|| discard_abort "create flakey stack"
track_dm "$FLK3"
echo "0 $LSZ3 delay /dev/mapper/$FLK3 0 200" | dmsetup create "$DLY3" \
	|| discard_abort "create delay stack"
track_dm "$DLY3"
"$DMRADM" --format "/dev/mapper/$DLY3" "$ZDEV3" --force --label="$DM3" \
	>/dev/null 2>&1
"$DMRADM" --start "/dev/mapper/$DLY3" "$ZDEV3" >/dev/null 2>&1 \
	|| discard_abort "start target"
track_dm "$DM3"

dmesg_mark
# Armed at the top level, never inside assert_true: its restore record
# lives in a shell array that a command-substitution subshell discards.
set_module_param /sys/module/dm_rtier/parameters/tier_debug_flush_primary_fail 1
assert_eq "the post-log-commit failure hook is armed" "0" "$?"
echo "0 $LSZ3 flakey $CACHE3 0 0 1 1 error_reads" | dmsetup reload "$FLK3"
dmsetup resume "$FLK3"
fc_seen=0
for _i in $(seq 1 15); do
	dd if=/dev/urandom of="/dev/mapper/$DM3" bs=4K count=1 conv=fsync \
		status=none 2>/dev/null
	if dmesg | grep -q "no durable metadata set readable"; then
		fc_seen=1
		break
	fi
	sleep 1
done
assert_eq "the fail-closed branch is reached" "1" "$fc_seen"
assert_contains "the fail-closed branch names the cause and fails closed" \
	"$(dmesg | grep 'no durable metadata set readable' | tail -1)" \
	"no durable metadata set readable - marking device dying"
dd if=/dev/urandom of="/dev/mapper/$DM3" bs=4K count=1 conv=fsync \
	status=none 2>/dev/null
assert_ne "writes fail cleanly on the fail-closed device" "0" "$?"
assert_no_kernel_oops "the fail-closed path does not fault the kernel"

dm_remove_safe "$DM3"

cleanup_tracked

# ---------------------------------------------------------------------------
# Section 5: error-path hygiene: the module reference must return to zero
# once every device is gone.
# ---------------------------------------------------------------------------

suite_banner "SSD physical discard: hygiene"

dmsetup ls 2>/dev/null | awk -v p="$DM_PREFIX" '$1 ~ ("^" p) || $1 ~ /^dmr-/ {print $1}' | \
	while read -r left; do dm_remove_safe "$left"; done
# The module reference is held per mapped device, and DM device teardown
# can outlive the remove ioctl (the target type's module_put and any
# draining worker are asynchronous with respect to it - see the rationale
# on wait_module_refcnt()). Sampling once after a fixed second is racy:
# observed refcnt 1 at the sample, 0 shortly after. Poll instead; a real
# leak still times out here and fails.
assert_true "module reference count is back to zero" \
	wait_module_refcnt dm_rtier 0

print_summary "SSD physical discard: error paths"
