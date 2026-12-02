#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Stale but self-consistent checkpoint (test gap #9).
#
# The most dangerous failure mode of this feature is not a crash or a torn
# write: it is a checkpoint that is *semantically* older than the data on the
# zoned device. Such a checkpoint is perfectly valid (CRCs match, no
# duplicate zones), but its mapping table points chunks at zones that have
# since been reset and reused, so a recovery from it serves stale data.
#
# This suite produces that state deliberately: write content, checkpoint it,
# then keep writing (with the mirror throttle stretched out so no new
# checkpoint is taken), destroy the SSD and recover from the stale
# checkpoint. The assertions are that the recovered metadata is still
# self-consistent (--check passes, --start works) but that a checksumming
# upper layer (ZFS mirror) detects the stale data and repairs it from the
# surviving mirror leg - never silently serving wrong data.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "stale checkpoint"

if ! is_root; then
	skip "stale checkpoint" "requires root"; print_summary "stale checkpoint"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "stale checkpoint" "dmradm not built"; print_summary "stale checkpoint"; exit 0
fi
if ! have_zloop; then
	skip "stale checkpoint" "zloop unavailable"; print_summary "stale checkpoint"; exit 0
fi
if ! have_cmd zpool || ! have_cmd zfs || ! zpool version >/dev/null 2>&1; then
	skip "stale checkpoint" "ZFS unavailable"; print_summary "stale checkpoint"; exit 0
fi

DM="${DM_PREFIX}stale"
POOL="dmrtstale"
DATA_MB=64
IMG_A="$SCRATCH_DIR/stale-a.bin"
IMG_B="$SCRATCH_DIR/stale-b.bin"
MNT="/$POOL"

dmesg_mark

# Restore the checkpoint module parameters whatever happens: a run that aborts
# midway must not leave mirroring disabled for every subsequent suite.
CKPT_INTERVAL_SAVED=$(cat /sys/module/dm_rtier/parameters/ckpt_interval_ms 2>/dev/null)
CKPT_DISABLE_SAVED=$(cat /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null)
restore_ckpt_params() {
	echo "${CKPT_INTERVAL_SAVED:-60000}" \
		> /sys/module/dm_rtier/parameters/ckpt_interval_ms 2>/dev/null || true
	echo "${CKPT_DISABLE_SAVED:-0}" \
		> /sys/module/dm_rtier/parameters/ckpt_disable 2>/dev/null || true
}
trap 'restore_ckpt_params; common_cleanup' EXIT

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }
ckpt_gen()   { dmsetup status "$1" 2>/dev/null | grep -oP 'ckpt \S+ gen \K\d+'; }


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

refcnt_settles() {
	local i
	for i in $(seq 1 10); do
		[ "$(module_refcnt dm_rtier)" = "0" ] && return 0
		sleep 1
	done
	return 1
}

# Synchronisation only, never a pass/fail criterion: the ZFS repair time on a
# loaded host ranged from 25 s to >600 s (measured in full runs), so any fixed
# budget used as a criterion is a flake generator. The suite's criteria are
# the data assertions at the end (every leg ONLINE, no data errors, content
# == B); a read through the pool heals the stale block on demand, so a
# still-running repair cannot make them pass spuriously.
wait_pool_healthy() {
	local pool="$1" out state i
	for i in $(seq 1 120); do
		out=$(zpool status "$pool" 2>/dev/null)
		state=$(printf '%s\n' "$out" | awk '/^ state:/{print $2}')
		if [ "$state" = "ONLINE" ] && ! printf '%s\n' "$out" | \
			grep -qE 'resilver in progress|scrub in progress' && \
			zpool status -x "$pool" 2>/dev/null | grep -q 'is healthy'; then
			return 0
		fi
		sleep 1
	done
	return 1
}

zpool_cleanup() { zpool destroy -f "$POOL" >/dev/null 2>&1 || true; }
trap 'restore_ckpt_params; zpool_cleanup; common_cleanup' EXIT

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create stale-cache 512M) || { fail "create cache device"; exit 1; }
SPARE=$(loop_create stale-spare 2048M) || { fail "create mirror leg"; exit 1; }

# ---------------------------------------------------------------------------
# Write content A, checkpoint it
# ---------------------------------------------------------------------------

assert_true "format the target" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start the target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

# The tiering gate (reclaim_cache_free_hwm, default 20) would block the
# idle reclaim that migrates the payload to the SMR: pin the legacy
# behaviour (0 = gate disabled); common_cleanup restores it on exit.
set_target_param "$DM" reclaim_cache_free_hwm 0

assert_true "create the mirrored pool" \
	zpool create -f "$POOL" mirror "/dev/mapper/$DM" "$SPARE"

dd if=/dev/urandom of="$IMG_A" bs=1M count="$DATA_MB" status=none
SUM_A=$(sha256sum "$IMG_A" | awk '{print $1}')
dd if="$IMG_A" of="$MNT/f1.bin" bs=1M conv=fsync status=none
reclaim_settle "$DM"
assert_true "checkpoint content A" dmsetup message "$DM" 0 ckpt
GEN_A=$(ckpt_gen "$DM")
assert_true "content A was checkpointed" [ "${GEN_A:-0}" -ge 1 ]
ok "content A written and checkpointed (gen $GEN_A)"

# ---------------------------------------------------------------------------
# Overwrite with content B, but let the checkpoint go stale
# ---------------------------------------------------------------------------

# Stretch the throttle so the mirror is not refreshed while B is written and
# reclaimed; then disable it entirely so the clean-stop final checkpoint is
# skipped as well. Per-target: the running target froze the
# module-parameter defaults at ctr, so these must go through the message
# channel, not sysfs.
set_target_param "$DM" ckpt_interval_ms 3600000

dd if=/dev/urandom of="$IMG_B" bs=1M count="$DATA_MB" status=none
SUM_B=$(sha256sum "$IMG_B" | awk '{print $1}')
dd if="$IMG_B" of="$MNT/f1.bin" bs=1M conv=fsync status=none
reclaim_settle "$DM"

GEN_B=$(ckpt_gen "$DM")
assert_eq "the checkpoint stayed stale while B was written" "$GEN_A" "$GEN_B"

set_target_param "$DM" ckpt_disable 1

assert_true "export the pool" zpool export "$POOL"
assert_true "stop the target" dmr_stop "$CACHE" "$ZDEV"
CREATED_DM=()

losetup -d "$CACHE" || fail "detach the SSD"
rm -f "$SCRATCH_DIR/stale-cache.img"
CACHE=""

# ---------------------------------------------------------------------------
# Recover from the stale checkpoint
# ---------------------------------------------------------------------------

restore_ckpt_params

NEW_CACHE=$(loop_create stale-newcache 512M) || \
	{ fail "create replacement SSD"; exit 1; }

out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "recover succeeds from the stale checkpoint" "0" "$rc"
assert_contains "recover warns about checksum-based upper layers" "$out" \
	"checksum"

# The recovered metadata is internally consistent (no duplicate or out-of-range
# zones), but it is semantically stale: chunks written after the checkpoint are
# unmapped, while their zones physically still hold data. "dmradm --check"
# surfaces exactly that as "unmapped sequential zone not empty" - this is the
# correct detection of staleness, not a false positive, and it returns non-zero
# so scripts can act on it. (An earlier gap note expected "--check 干净"
# here, but that was over-simplified: a stale recovery is precisely the
# case check is meant to flag.)
out=$("$DMRADM" --check "$NEW_CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "check detects the staleness" "0" "$rc"
assert_contains "check reports the stale zones" "$out" \
	"unmapped sequential zone not empty"

assert_true "the recovered target starts" \
	"$DMRADM" --start "$NEW_CACHE" "$ZDEV"
track_dm "$DM"

# ---------------------------------------------------------------------------
# ZFS must detect the stale data and repair it from the mirror
# ---------------------------------------------------------------------------

assert_true "import the pool" zpool import "$POOL"

# Bring the recovered leg back (or replace it if its label was stale) and let
# ZFS resilver/scrub its way back to health.
if zpool status "$POOL" | grep -q "UNAVAIL"; then
	log_warn "recovered leg is UNAVAIL; rebuilding it from the mirror"
	leg=$(zpool status "$POOL" | grep -oP '^\s+\d+\s+UNAVAIL' | \
		awk '{print $1}' | head -1)
	if [ -n "$leg" ]; then
		assert_true "replace the missing leg" \
			zpool replace "$POOL" "$leg" "/dev/mapper/$DM"
	else
		fail "replace the missing leg"
	fi
else
	assert_true "bring the recovered leg back online" \
		zpool online "$POOL" "$DM"
fi

wait_pool_healthy "$POOL" || \
	log_warn "the resilver is still running; the data checks decide"
resilvered=$(zpool status "$POOL" | grep -oP 'resilvered \K[0-9.BKMGTP]+' | \
	head -1)
log_info "rebuilt amount: ${resilvered:-0}"
assert_not_contains "the recovered leg is not UNAVAIL" \
	"$(zpool status "$POOL")" "UNAVAIL"

# Scrub to force checksum verification of every block on every leg; this is
# what catches a stale-but-checksum-valid data block that a resilver would not
# revisit. Its completion is not gated either (see above).
zpool scrub "$POOL" >/dev/null 2>&1
wait_pool_healthy "$POOL" || \
	log_warn "the scrub is still running; the data checks decide"
assert_contains "the pool is still a two-leg mirror" \
	"$(zpool status "$POOL")" "mirror-"

# ---------------------------------------------------------------------------
# Hard assertions: no silent wrong data
# ---------------------------------------------------------------------------

assert_contains "the pool is ONLINE after repair" "$(zpool status "$POOL")" \
	"ONLINE"
assert_contains "no data errors after repair" "$(zpool status "$POOL")" \
	"errors: No known data errors"

SUM_FINAL=$(sha256sum "$MNT/f1.bin" | awk '{print $1}')
assert_eq "the file matches content B, not the stale content A" \
	"$SUM_B" "$SUM_FINAL"
assert_ne "the final content differs from the stale content A" \
	"$SUM_A" "$SUM_FINAL"

# ---------------------------------------------------------------------------
# Teardown and health
# ---------------------------------------------------------------------------

assert_true "export the pool" zpool export "$POOL"
assert_true "stop the recovered target" dmr_stop "$NEW_CACHE" "$ZDEV"
CREATED_DM=()

restore_ckpt_params
assert_no_kernel_oops "no kernel oops during the stale checkpoint test"
assert_true "module reference count settles back to zero" refcnt_settles

print_summary "stale checkpoint"
