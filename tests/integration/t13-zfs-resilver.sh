#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# ZFS resilver after recovery (test gap #5).
#
# The end-to-end acceptance of the SMR mirror is: data that reclaim migrated
# to the zoned device must survive the loss of the SSD and be served back to a
# checksumming upper layer. This suite mirrors the dm-rtier device against a
# plain loop file, writes known content, migrates it to the SMR, then destroys
# the SSD, recovers from the checkpoint and imports the pool again.
#
# Hard assertions: the pool ends up ONLINE and every file's checksum matches.
# The resilver/rebuild amount is printed as an observation only: if the vdev
# labels were still on the SSD cache when it died, ZFS cannot recognise the
# recovered leg and falls back to a full "replace" rebuild.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "zfs resilver"

if ! is_root; then
	skip "zfs resilver" "requires root"; print_summary "zfs resilver"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "zfs resilver" "dmradm not built"; print_summary "zfs resilver"; exit 0
fi
if ! have_zloop; then
	skip "zfs resilver" "zloop unavailable"; print_summary "zfs resilver"; exit 0
fi
if ! have_cmd zpool || ! have_cmd zfs || ! zpool version >/dev/null 2>&1; then
	skip "zfs resilver" "ZFS unavailable"; print_summary "zfs resilver"; exit 0
fi

DM="${DM_PREFIX}zfs"
POOL="dmrtpool"
DATA_MB=200
DATA_IMG="$SCRATCH_DIR/zfs-data.bin"
MNT="/$POOL"

dmesg_mark

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

cache_free() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }
ckpt_gen()   { dmsetup status "$1" 2>/dev/null | grep -oP 'ckpt \S+ gen \K\d+'; }


dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

# ZFS releases its vdevs asynchronously, so the dm-rtier module reference
# count may take a moment to drop after export + stop. Poll briefly.
refcnt_settles() {
	local i
	for i in $(seq 1 10); do
		[ "$(module_refcnt dm_rtier)" = "0" ] && return 0
		sleep 1
	done
	return 1
}

# Wait until the pool reports ONLINE and no scan (resilver/scrub) is running.
# Synchronisation only, never a pass/fail criterion: the repair time on a
# loaded host ranged from seconds to >600 s (measured on the sibling t14), so
# a fixed budget used as a criterion is a flake generator. The criteria are
# the data assertions below; a read through the pool heals the block on
# demand, so a still-running repair cannot make them pass spuriously.
wait_pool_healthy() {
	local pool="$1" out state i
	for i in $(seq 1 120); do
		out=$(zpool status "$pool" 2>/dev/null)
		state=$(printf '%s\n' "$out" | awk '/^ state:/{print $2}')
		if [ "$state" = "ONLINE" ] && ! printf '%s\n' "$out" | \
			grep -qE 'resilver in progress|scrub in progress'; then
			return 0
		fi
		sleep 1
	done
	return 1
}

zpool_cleanup() {
	zpool destroy -f "$POOL" >/dev/null 2>&1 || true
}
trap 'zpool_cleanup; common_cleanup' EXIT

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create zfs-cache 512M) || { fail "create cache device"; exit 1; }
SPARE=$(loop_create zfs-spare 2048M) || { fail "create mirror leg"; exit 1; }

# ---------------------------------------------------------------------------
# Build the target, mirror it, write known data, migrate to SMR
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
assert_contains "the pool is ONLINE" "$(zpool status "$POOL")" "ONLINE"

dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM_BEFORE=$(sha256sum "$DATA_IMG" | awk '{print $1}')
dd if="$DATA_IMG" of="$MNT/data.bin" bs=1M conv=fsync status=none
ok "wrote ${DATA_MB}MiB to the mirrored pool"

CACHE_BUSY=$(cache_free "$DM")
reclaim_settle "$DM"
CACHE_AFTER=$(cache_free "$DM")
assert_true "reclaim migrated the data off the SSD cache ($CACHE_BUSY -> $CACHE_AFTER)" \
	[ "${CACHE_AFTER:-0}" -gt "${CACHE_BUSY:-0}" ]

assert_true "checkpoint the migrated state" dmsetup message "$DM" 0 ckpt
assert_true "the checkpoint advanced" [ "$(ckpt_gen "$DM")" -ge 1 ]

# ---------------------------------------------------------------------------
# Export, destroy the SSD, recover, import
# ---------------------------------------------------------------------------

assert_true "export the pool" zpool export "$POOL"
assert_true "stop the target" dmr_stop "$CACHE" "$ZDEV"
CREATED_DM=()

losetup -d "$CACHE" || fail "detach the SSD"
rm -f "$SCRATCH_DIR/zfs-cache.img"
CACHE=""

NEW_CACHE=$(loop_create zfs-newcache 512M) || \
	{ fail "create replacement SSD"; exit 1; }

assert_true "recover onto the replacement SSD" \
	"$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force
assert_true "start the recovered target" \
	"$DMRADM" --start "$NEW_CACHE" "$ZDEV"
track_dm "$DM"

assert_true "import the pool" zpool import "$POOL"

# ---------------------------------------------------------------------------
# Repair if needed, then verify
# ---------------------------------------------------------------------------

if zpool status "$POOL" | grep -q "UNAVAIL"; then
	log_warn "recovered leg is UNAVAIL (vdev labels were not on the SMR);" \
		"falling back to a full 'zpool replace' rebuild"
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
assert_not_contains "the recovered leg is not UNAVAIL" \
	"$(zpool status "$POOL")" "UNAVAIL"

# The rebuild amount is an observation, not a pass/fail criterion.
resilvered=$(zpool status "$POOL" | grep -oP 'resilvered \K[0-9.BKMGTP]+' | \
	head -1)
log_info "rebuilt amount: ${resilvered:-0}"

# ---------------------------------------------------------------------------
# Hard assertions: pool healthy, data intact
# ---------------------------------------------------------------------------

assert_contains "the pool is ONLINE after recovery" "$(zpool status "$POOL")" \
	"ONLINE"

SUM_AFTER=$(sha256sum "$MNT/data.bin" | awk '{print $1}')
assert_eq "the ${DATA_MB}MiB survived the SSD loss byte for byte" \
	"$SUM_BEFORE" "$SUM_AFTER"

zpool scrub "$POOL" >/dev/null 2>&1
wait_pool_healthy "$POOL" || \
	log_warn "the scrub is still running; the data checks decide"
assert_contains "the pool is still a two-leg mirror" \
	"$(zpool status "$POOL")" "mirror-"
assert_contains "no data errors after scrub" "$(zpool status "$POOL")" \
	"errors: No known data errors"

# ---------------------------------------------------------------------------
# Teardown and health
# ---------------------------------------------------------------------------

assert_true "export the pool" zpool export "$POOL"
assert_true "stop the recovered target" dmr_stop "$NEW_CACHE" "$ZDEV"
CREATED_DM=()

assert_no_kernel_oops "no kernel oops during the zfs recovery test"
assert_true "module reference count settles back to zero" refcnt_settles

print_summary "zfs resilver"
