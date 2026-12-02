#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Shared fixture for the discard suite family (t22-discard-core.sh,
# t22-discard-scan.sh, t22-discard-errors.sh): the module-parameter pin
# helpers, the device/status poll helpers and the common suite prologue.
# No assertions live here - the "file §N" mapping of the individual
# sections is in the mapping table of tests/README.md.
#
# Sourced after lib/common.sh. It deliberately overrides common.sh's
# argument-taking cache_free() with the argument-less ($DM-based) variant
# the discard sections poll.

# ---------------------------------------------------------------------------
# Module-parameter pin helpers. Every pin goes through set_module_param
# (lib/common.sh), which records the previous value so that common_cleanup
# restores it in the EXIT trap even when a suite fails mid-section.
#
# The behaviour/tuning parameters are per-target: the constructor copies
# the module-parameter defaults at ctr time, so a pin only affects targets
# created AFTER it. The pins are therefore called at their original
# positions relative to the --start calls (never all at once before the
# first device of a file) - moving one earlier changes the conditions a
# section runs under.
# ---------------------------------------------------------------------------

DISCARD_PARAM_HWM=/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm
DISCARD_PARAM_BATCH=/sys/module/dm_rtier/parameters/discard_batch_count
DISCARD_PARAM_BDEV_DYING=/sys/module/dm_rtier/parameters/tier_debug_bdev_dying

# Gate off (0 = 恒回收): the tiering gate (default 20) would stop the
# reclaim-driven frees the discard sections observe.
discard_pin_hwm_zero()       { set_module_param "$DISCARD_PARAM_HWM" 0; }
# cap 0: the dual-cap arithmetic degrades to one zone per batch.
discard_pin_batch_zero()     { set_module_param "$DISCARD_PARAM_BATCH" 0; }
# 64 is the module default every suite must leave behind.
discard_pin_batch_default()  { set_module_param "$DISCARD_PARAM_BATCH" 64; }
# Test-only debug hook: the next rtier_check_bdev() forces RTIER_BDEV_DYING
# (the real triggers are unconstructible on stacked devices). Only ever set
# through set_module_param, and restored within the section that armed it.
discard_pin_bdev_dying()     { set_module_param "$DISCARD_PARAM_BDEV_DYING" 1; }
discard_pin_bdev_dying_off() { set_module_param "$DISCARD_PARAM_BDEV_DYING" 0; }

# ---------------------------------------------------------------------------
# Helpers. The poll helpers read live state at poll time, so they must be
# functions, not command substitutions (those would freeze their value).
# The discard accounting is the last field of the status line:
#  ... discard <idle|scanning> pending N staged N peak N...
# ---------------------------------------------------------------------------

disc_state()   { dmsetup status "$DM" | grep -oP 'discard \K\S+(?= pending)'; }
disc_pending() { dmsetup status "$DM" | grep -oP 'discard \S+ pending \K[0-9]+' || echo 0; }
disc_staged()  { dmsetup status "$DM" | grep -oP 'discard \S+ pending [0-9]+ staged \K[0-9]+' || echo 0; }
disc_peak()    { dmsetup status "$DM" | grep -oP 'peak \K[0-9]+' || echo 0; }
cache_free()   { dmsetup status "$DM" | grep -oP '\d+(?=/\d+ cache)'; }
ckpt_gen()     { dmsetup status "$1" | grep -oP 'ckpt \S+ gen \K\d+'; }

# Sum of the kc_err counters over both reclaim segments (each is only
# printed when nonzero, so the default reads 0).
kc_err_sum() {
	dmsetup status "$DM" | grep -oP 'kc_err \K\d+' | \
		awk '{ s += $1 } END { print s + 0 }'
}

pending_zero() { [ "$(disc_pending)" = "0" ]; }
staged_zero()  { [ "$(disc_staged)" = "0" ]; }
staged_nonzero() { [ "$(disc_staged)" -gt 0 ]; }
scan_idle()    { [ "$(disc_state)" = "idle" ]; }

# True once the kernel logged a per-zone discard failure. Must be a
# function: wait_for re-runs it at poll time, while a command
# substitution in the argument list would freeze its value.
disc_fail_seen() {
	[ "$(dmesg_since | grep -c 'Discard zone .* failed')" -gt 0 ]
}

# disc_grew <dev> <baseline>: true once the discard sector counter moved.
disc_grew() { [ "$(discard_sectors "$1")" -gt "$2" ]; }

# zone_sectors <zloop-dev>: sectors per zone as reported by the kernel.
zone_sectors() {
	local n
	n=$(diskstats_name "$1")
	cat "/sys/block/$n/queue/chunk_sectors" 2>/dev/null
}

# mkfs + mount with the background inode-table zeroing disabled: the
# zeroing writes consume freed zones and would muddle the discard
# accounting observations.
mkfs_mount_static() {
	local dev="$1" mnt="$2"
	mkdir -p "$mnt" || return 1
	mkfs.ext4 -q -F -E lazy_itable_init=0,lazy_journal_init=0 \
		"$dev" >/dev/null 2>&1 || return 1
	mount "$dev" "$mnt" || return 1
	track_mount "$mnt"
}

# Drive the background reclaim to completion so that the next few seconds
# are quiet (no reclaim frees racing the discard accounting). "Settled" is
# a stable free-cache count over several seconds.
reclaim_settle() {
	local i prev stable cur
	for i in 1 2 3 4; do
		dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
		sleep 3
	done
	prev=""
	stable=0
	for i in $(seq 1 60); do
		cur=$(cache_free)
		[ "$cur" = "$prev" ] && stable=$((stable + 1)) || stable=0
		[ "$stable" -ge 5 ] && return 0
		prev=$cur
		sleep 1
	done
	return 0
}

# ---------------------------------------------------------------------------
# Suite prologue
# ---------------------------------------------------------------------------

DISCTITLE=""

# Count a hard setup failure, print the summary and stop the suite.
# Plain assertion failures never abort (see assert_true in common.sh);
# this is only for errors where continuing would be pointless.
discard_abort() { fail "$1"; print_summary "$DISCTITLE"; exit 1; }

# discard_setup <title> [pin_fn ...]
# suite_banner, the root/dmradm/zloop/target-registration skips, the
# kernel-log mark and the pre-test module pins whose original position was
# before every target of the calling file. Further pins stay at their own
# positions inside the sections (see the pin helpers above).
discard_setup() {
	local pin title="${1:?}"
	DISCTITLE="$title"
	suite_banner "$title"

	if ! is_root; then
		skip "$title" "requires root"; print_summary "$title"; exit 0
	fi
	if [ ! -x "$DMRADM" ]; then
		skip "$title" "dmradm not built"; print_summary "$title"; exit 0
	fi
	if ! have_zloop; then
		skip "$title" "zloop unavailable"; print_summary "$title"; exit 0
	fi

	modprobe dm-rtier 2>/dev/null || true
	if ! rtier_target_registered; then
		skip "$title" "rtier target not registered"
		print_summary "$title"; exit 0
	fi

	shift
	for pin in "$@"; do
		"$pin" || discard_abort "pin the module parameters ($pin)"
	done

	dmesg_mark
}
