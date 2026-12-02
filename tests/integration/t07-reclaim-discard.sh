#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Reclaim (garbage collection), discard/TRIM, the target message interface
# and the physical discard of freed cache zones on the SSD side.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "reclaim and discard"

if ! is_root; then
	skip "reclaim tests" "requires root"; print_summary "reclaim and discard"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "reclaim tests" "dmradm not built"; print_summary "reclaim and discard"; exit 0
fi
if ! have_zloop; then
	skip "reclaim tests" "zloop unavailable"; print_summary "reclaim and discard"; exit 0
fi
modprobe dm-rtier 2>/dev/null || true
if ! rtier_target_registered; then
	skip "reclaim tests" "rtier target not registered"
	print_summary "reclaim and discard"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t7-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-reclaim"
DM="${DM_PREFIX}gc"

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || { fail "start target"; exit 1; }
track_dm "$DM"

# The tiering gate (reclaim_cache_free_hwm, default 20) would stop the
# reclaim this suite drives: pin the legacy behaviour (0 = gate
# disabled) on the running target (per-target: runtime sysfs no longer
# reaches an existing target).
assert_true "the reclaim gate pin to 0 succeeded" \
	set_target_param "$DM" reclaim_cache_free_hwm 0

# status field layout:
#   0 <len> rtier <n> zones <a>/<b> cache <e>/<f> sequential
# Each "x/y" pair precedes the keyword it describes and reads "unmapped/total",
# so a falling first number means zones were handed out and a rising one means
# they were reclaimed. Bulk data lands in the sequential zones.
zone_stat() {
	local kind="$1" field="$2"
	dmsetup status "$DM" | awk -v k="$kind" -v f="$field" \
		'{for (i = 1; i <= NF; i++) if ($i == k) { split($(i-1), a, "/"); print a[f]; exit }}'
}

seq_unmapped()  { zone_stat sequential 1; }
seq_total()     { zone_stat sequential 2; }
cache_total()   { zone_stat cache 2; }

# Poll until the sequential-free reading is stable over two consecutive
# polls: reclaim drains asynchronously (one zone per pass), so a single
# snapshot is timing-dependent. Bounded so a regression cannot hang the
# suite; on timeout the last reading is returned.
settle_seq_free() {
	local prev="" cur
	for _ in $(seq 1 60); do
		cur=$(seq_unmapped)
		if [ -n "$prev" ] && [ "$cur" = "$prev" ]; then
			echo "$cur"; return 0
		fi
		prev=$cur
		sleep 0.5
	done
	echo "$cur"
}

total0=$(seq_total)
free0=$(seq_unmapped)
[ -n "$total0" ] && [ -n "$free0" ] \
	&& ok "status exposes sequential zone accounting ($free0/$total0)" \
	|| fail "status exposes sequential zone accounting" \
		"status: $(dmsetup status "$DM")"

# Both zone classes must be reported.
[ -n "$(cache_total)" ] \
	&& ok "status reports the cache zone total" \
	|| fail "status reports the cache zone total" \
		"status: $(dmsetup status "$DM")"

# ---------------------------------------------------------------------------
# Message interface
# ---------------------------------------------------------------------------

assert_true "reclaim message is accepted" \
	dmsetup message "$DM" 0 reclaim

# Unknown messages must be rejected, not silently ignored.
assert_false "unknown message is rejected" \
	dmsetup message "$DM" 0 definitely-not-a-command

assert_false "empty message is rejected" \
	dmsetup message "$DM" 0 ""

# ---------------------------------------------------------------------------
# Recovery checkpoint mirroring
# ---------------------------------------------------------------------------

# The SMR device here has conventional zones, so the recovery checkpoint is
# mirrored on zone 0 and exposed through the target status.
status=$(dmsetup status "$DM")
assert_contains "checkpoint mirroring is enabled" "$status" "ckpt on"

ckpt_gen() { dmsetup status "$1" | grep -oP 'ckpt \S+ gen \K\d+'; }

gen_before=$(ckpt_gen "$DM")
assert_true "checkpoint message is accepted" \
	dmsetup message "$DM" 0 ckpt
gen_after=$(ckpt_gen "$DM")

# The message is synchronous, so the generation must have advanced by the time
# it returns - "gen" merely appearing in the status proves nothing, it is
# printed even when mirroring is off.
assert_true "the checkpoint generation advanced ($gen_before -> $gen_after)" \
	[ "${gen_after:-0}" -gt "${gen_before:-999999}" ]

# A second message must advance it again, i.e. the ping-pong keeps working.
dmsetup message "$DM" 0 ckpt
gen_third=$(ckpt_gen "$DM")
assert_true "a second checkpoint advances the generation again ($gen_after -> $gen_third)" \
	[ "${gen_third:-0}" -gt "${gen_after:-999999}" ]

# ---------------------------------------------------------------------------
# Fill, free, reclaim
# ---------------------------------------------------------------------------

if ! mkfs_mount "/dev/mapper/$DM" "$MNT"; then
	fail "mkfs and mount"
	print_summary "reclaim and discard"; exit 1
fi
ok "filesystem created for reclaim testing"

dd if=/dev/urandom of="$MNT/big.bin" bs=1M count=250 status=none
sync
sum=$(sha256sum "$MNT/big.bin" | awk '{print $1}')

free_used=$(seq_unmapped)
# The fill forces reclaim asynchronously (the gate is pinned to 0 at
# the top of this suite): poll for the sequential consumption instead
# of asserting the immediate value - an unchanged count is a real
# regression signal, never a skip.
for _ in $(seq 1 30); do
	free_used=$(seq_unmapped)
	[ "$free_used" -lt "$free0" ] && break
	sleep 1
done
assert_true "writing consumes sequential zones ($free0 -> $free_used)" \
	[ "$free_used" -lt "$free0" ]

# Data must be intact before we start freeing things.
assert_eq "data is intact before reclaim" "$sum" \
	"$(sha256sum "$MNT/big.bin" | awk '{print $1}')"

# Settle the fill level: the first < free0 poll above can fire while
# reclaim is still draining, so the post-discard comparison below uses a
# stable baseline (timing-independent).
free_fill=$(settle_seq_free)

# ---------------------------------------------------------------------------
# Discard / TRIM
# ---------------------------------------------------------------------------

rm -f "$MNT/big.bin"
sync

if have_cmd fstrim; then
	out=$(fstrim -v "$MNT" 2>&1); rc=$?
	assert_eq "fstrim succeeds on the target" "0" "$rc"
	assert_contains "fstrim reports trimmed bytes" "$out" "trimmed"
else
	skip "fstrim" "fstrim unavailable"
fi

# Snapshot the backend discard accounting before the reclaim below frees
# more zones, so the increment below is attributed to the reclaim-driven
# frees. Note this is NOT a zero baseline: mkfs, the filler writes and the
# fstrim above have already freed and trimmed zones (the busy reclaim they
# triggered is what made the counter reach the tens of thousands), so the
# assertion below only proves the +N increment from this reclaim.
disc_before=$(discard_completed "$CACHE")
[ -n "$disc_before" ] || disc_before=0
cache_discard_max=$(cat "/sys/block/$(diskstats_name "$CACHE")/queue/discard_max_bytes" 2>/dev/null || echo 0)

dmesg_mark
assert_true "reclaim message after discard" dmsetup message "$DM" 0 reclaim

# Reclaim runs asynchronously in a workqueue, so poll rather than sleep once.
free_after=$(settle_seq_free)

# A discard-emptied sequential data zone stays mapped (weight 0, no
# buffer zone) and its release is reclaim's job:
# rm+fstrim empties the filler's sequential zones, so the settled level
# after the reclaim must EXCEED the settled fill level. Equality (the
# zones never return until the chunk is rewritten) is the SMR capacity
# strand defect - ">=" would pass on the stalled case and is not enough.
[ "$free_after" -gt "$free_fill" ] \
	&& ok "discard-emptied sequential zones return to the pool ($free_fill -> $free_after)" \
	|| fail "discard-emptied sequential zones return to the pool" \
		"$free_fill -> $free_after"

assert_no_kernel_oops "reclaim does not fault the kernel"

# ---------------------------------------------------------------------------
# Physical discard of freed cache zones (SSD side)
#
# Cache zones freed by the discard/reclaim above are staged at free time,
# handed to the discard worker once a metadata flush made the unmap
# durable, and then trimmed on the regular device. The trim lands on the
# backing loop device, whose /proc/diskstats discard fields (15-17) count
# it. Backends without discard support are skipped by the ctr probe: in
# that case nothing may be issued and the accounting must still drain.
# ---------------------------------------------------------------------------

# Wait for the reclaim / periodic flush to splice the staged zones and
# for the discard worker to drain them.
disc_after=$disc_before
for _ in $(seq 1 60); do
	sleep 1
	disc_after=$(discard_completed "$CACHE")
	[ "${disc_after:-0}" -gt "${disc_before:-0}" ] && break
done

# The discard queue drains back to zero pending once the worker is done.
pend=1
for _ in $(seq 1 20); do
	pend=$(dmsetup status "$DM" | grep -oP 'pending \K[0-9]+' || echo 1)
	[ "$pend" = "0" ] && break
	sleep 1
done

if [ "${cache_discard_max:-0}" -gt 0 ] 2>/dev/null; then
	assert_true "freed cache zones are physically discarded ($disc_before -> $disc_after)" \
		[ "${disc_after:-0}" -gt "${disc_before:-0}" ]
	assert_eq "discard queue drains back to zero pending" "0" "$pend"
else
	assert_eq "no physical discard on a backend without discard support" \
		"$disc_before" "$disc_after"
	ok "no-discard backend keeps working (accounting drained)"
fi


# ---------------------------------------------------------------------------
# The single rm+fstrim cycle above proves discard-emptied sequential zones
# return (strictly beyond the settled fill level). A repeated-cycle version
# was tried and dropped: per-cycle filesystem metadata churn (lazy inode
# table zeroing, journal reuse) legitimately moves the sequential free
# level by several zones, so any tolerance tight enough to catch the
# strand defect (~1 zone/cycle) is also tight enough to flake green runs.
# The monotonic-collapse regime is covered by the deterministic first-cycle
# assertion above and by the t22-class discard suites.
# ---------------------------------------------------------------------------

# ---------------------------------------------------------------------------
# The filesystem must remain usable throughout
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$MNT/after-gc.bin" bs=1M count=50 status=none
sync
sum2=$(sha256sum "$MNT/after-gc.bin" | awk '{print $1}')
remount "$DM" "$MNT"
assert_eq "data written after reclaim survives a remount" "$sum2" \
	"$(sha256sum "$MNT/after-gc.bin" | awk '{print $1}')"

if have_cmd e2fsck; then
	umount "$MNT"
	out=$(e2fsck -fn "/dev/mapper/$DM" 2>&1); rc=$?
	[ $rc -le 1 ] \
		&& ok "filesystem is consistent after reclaim" \
		|| fail "filesystem is consistent after reclaim" "rc=$rc" "$out"
	mount "/dev/mapper/$DM" "$MNT"
fi

umount "$MNT" 2>/dev/null
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

# Metadata must still be valid after all the reclaim activity.
assert_true "metadata is valid after reclaim" "$DMRADM" --check "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# Checkpoint message with mirroring off: a target without the CKPT
# feature (no conventional SMR zone 0) must refuse the message with
# -ENODEV instead of silently doing nothing.
# ---------------------------------------------------------------------------

ZC0=$(zloop_create 3 1024 64 0) || ZC0=""
C0=$(loop_create t7-cache0 512M) || C0=""
if [ -n "$ZC0" ] && [ -n "$C0" ]; then
	DM0="${DM_PREFIX}gco"
	"$DMRADM" --format "$C0" "$ZC0" --force --label="$DM0" \
		>/dev/null 2>&1
	"$DMRADM" --start "$C0" "$ZC0" >/dev/null 2>&1
	track_dm "$DM0"
	st0=$(dmsetup status "$DM0")
	assert_contains "mirroring is off without a conventional zone 0" \
		"$st0" "ckpt off"
	dmsetup message "$DM0" 0 ckpt >/dev/null 2>&1
	assert_ne "the ckpt message fails with mirroring off" "0" "$?"
	"$DMRADM" --stop "$C0" "$ZC0" >/dev/null 2>&1
	CREATED_DM=()
	losetup -d "$C0" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/t7-cache0.img"
else
	skip "ckpt message with mirroring off" "could not create a conv-free zloop"
fi

print_summary "reclaim and discard"
