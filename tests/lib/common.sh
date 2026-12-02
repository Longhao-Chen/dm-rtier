# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Shared helpers for the dm-rtier test suite.
#
# This file is meant to be sourced, not executed.

# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------

TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PROJECT_DIR="$(cd "$TESTS_DIR/.." && pwd)"
TOOLS_DIR="$PROJECT_DIR/tools"
DMRADM="$TOOLS_DIR/src/dmradm"

# Scratch area for loop backing files and temporary output.
: "${SCRATCH_DIR:=/tmp/dm-rtier-tests}"

# All device-mapper devices created by the suite use this prefix, so that
# cleanup can never touch anything that was not created by us.
DM_PREFIX="dmrt"

# zloop device ids owned by the suite.
ZLOOP_BASE_DIR="/var/local/zloop"

# ---------------------------------------------------------------------------
# Counters and logging
# ---------------------------------------------------------------------------

TESTS_RUN=0
TESTS_PASSED=0
TESTS_FAILED=0
TESTS_SKIPPED=0
FAILED_NAMES=()

if [ -t 1 ] && [ -z "${NO_COLOR:-}" ]; then
	C_RED=$'\033[31m'; C_GRN=$'\033[32m'; C_YEL=$'\033[33m'
	C_BLU=$'\033[34m'; C_BLD=$'\033[1m';  C_OFF=$'\033[0m'
else
	C_RED=; C_GRN=; C_YEL=; C_BLU=; C_BLD=; C_OFF=
fi

log()      { printf '%s\n' "$*"; }
log_info() { printf '%s==>%s %s\n' "$C_BLU" "$C_OFF" "$*"; }
log_warn() { printf '%swarn:%s %s\n' "$C_YEL" "$C_OFF" "$*" >&2; }
log_err()  { printf '%serror:%s %s\n' "$C_RED" "$C_OFF" "$*" >&2; }

suite_banner() {
	printf '\n%s%s%s\n' "$C_BLD" "=== $* ===" "$C_OFF"
}

# ok <name>
ok() {
	TESTS_RUN=$((TESTS_RUN + 1))
	TESTS_PASSED=$((TESTS_PASSED + 1))
	printf '  %sPASS%s %s\n' "$C_GRN" "$C_OFF" "$1"
}

# fail <name> [detail...]
fail() {
	local name="$1"; shift
	TESTS_RUN=$((TESTS_RUN + 1))
	TESTS_FAILED=$((TESTS_FAILED + 1))
	FAILED_NAMES+=("$name")
	printf '  %sFAIL%s %s\n' "$C_RED" "$C_OFF" "$name"
	if [ $# -gt 0 ]; then
		printf '       %s\n' "$@"
	fi
}

# skip <name> <reason>
skip() {
	TESTS_RUN=$((TESTS_RUN + 1))
	TESTS_SKIPPED=$((TESTS_SKIPPED + 1))
	printf '  %sSKIP%s %s (%s)\n' "$C_YEL" "$C_OFF" "$1" "$2"
}

# ---------------------------------------------------------------------------
# Assertions
#
# Each assertion counts as one test and never aborts the suite, so that a
# single failure does not hide the rest of the results.
# ---------------------------------------------------------------------------

# assert_eq <name> <expected> <actual>
assert_eq() {
	if [ "$2" = "$3" ]; then
		ok "$1"
	else
		fail "$1" "expected: '$2'" "actual:   '$3'"
	fi
}

# assert_ne <name> <not-expected> <actual>
assert_ne() {
	if [ "$2" != "$3" ]; then
		ok "$1"
	else
		fail "$1" "value should differ from '$2'"
	fi
}

# assert_true <name> <cmd...>   -- command must exit 0
assert_true() {
	local name="$1"; shift
	local out rc
	out=$("$@" 2>&1); rc=$?
	if [ $rc -eq 0 ]; then
		ok "$name"
	else
		fail "$name" "command: $*" "exit:    $rc" "output:  ${out:-<none>}"
	fi
}

# assert_false <name> <cmd...>  -- command must exit non-zero
assert_false() {
	local name="$1"; shift
	local out rc
	out=$("$@" 2>&1); rc=$?
	if [ $rc -ne 0 ]; then
		ok "$name"
	else
		fail "$name" "command unexpectedly succeeded: $*" "output: ${out:-<none>}"
	fi
}

# assert_contains <name> <haystack> <needle>
assert_contains() {
	case "$2" in
	*"$3"*) ok "$1" ;;
	*)      fail "$1" "expected to contain: '$3'" "actual: '$2'" ;;
	esac
}

# assert_not_contains <name> <haystack> <needle>
assert_not_contains() {
	case "$2" in
	*"$3"*) fail "$1" "should not contain: '$3'" "actual: '$2'" ;;
	*)      ok "$1" ;;
	esac
}

# assert_file_exists <name> <path>
assert_file_exists() {
	if [ -e "$2" ]; then ok "$1"; else fail "$1" "missing: $2"; fi
}

# wait_for <timeout_s> <cmd...> -- poll every 0.5s until the command
# succeeds, up to the timeout. Returns 0 on success.
wait_for() {
	local timeout="$1"; shift
	local i
	for i in $(seq 1 $((timeout * 2))); do
		"$@" 2>/dev/null && return 0
		sleep 0.5
	done
	return 1
}

# ---------------------------------------------------------------------------
# Requirements
# ---------------------------------------------------------------------------

have_cmd() { command -v "$1" >/dev/null 2>&1; }

is_root() { [ "$(id -u)" -eq 0 ]; }

# Returns 0 if the kernel can provide zoned loopback devices.
have_zloop() {
	[ -e /dev/zloop-control ] && return 0
	modprobe zloop >/dev/null 2>&1 && [ -e /dev/zloop-control ]
}

# Check a list of commands, printing what is missing. Returns 1 if any missing.
require_cmds() {
	local missing=() c
	for c in "$@"; do
		have_cmd "$c" || missing+=("$c")
	done
	if [ ${#missing[@]} -gt 0 ]; then
		log_warn "missing commands: ${missing[*]}"
		return 1
	fi
	return 0
}

# ---------------------------------------------------------------------------
# Kernel log helpers
# ---------------------------------------------------------------------------

# Remember where the kernel log ends, so we can diff later.
# The ring buffer is cleared instead of only counting lines: once the
# buffer is full, the total line count stops growing and the old
# count-based slicing would return nothing forever (which is exactly how
# t06/t08 went blind after a few long test runs). Clearing makes the mark
# robust against a full buffer; the cost is losing unrelated kernel log
# history, which the test host accepts.
dmesg_mark() {
	dmesg -C 2>/dev/null || true
	DMESG_MARK_LINES=$(dmesg 2>/dev/null | wc -l)
}

# Print kernel log lines produced since dmesg_mark.
dmesg_since() {
	if [ "${DMESG_MARK_LINES:-0}" -eq 0 ]; then
		dmesg 2>/dev/null
		return 0
	fi
	dmesg 2>/dev/null | tail -n +"$((DMESG_MARK_LINES + 1))"
}

# Fail the named test if the kernel logged an oops/warning since the mark.
# This is how we detect that an error path crashed the kernel instead of
# returning an error, which is exactly the class of bug this project hit.
#
# Hard faults (BUG, Oops, faults) are always fatal. WARNINGS are only fatal
# when they involve the rtier module: this is a Proxmox host and unrelated
# warnings from other subsystems must not fail unrelated tests.
assert_no_kernel_oops() {
	local name="$1" out
	out=$(dmesg_since | grep -E -i 'BUG:|Oops|kernel NULL pointer|general protection fault|WARNING: CPU.*rtier|call trace' || true)
	if [ -z "$out" ]; then
		ok "$name"
	else
		fail "$name" "kernel reported a fault:" "$out"
	fi
}

# ---------------------------------------------------------------------------
# Resource tracking / cleanup
#
# Everything the suite creates is registered here and released by
# common_cleanup(), which is wired to EXIT by every suite.
# ---------------------------------------------------------------------------

CREATED_MOUNTS=()
CREATED_DM=()
PARAM_RESTORES=()

track_mount() { CREATED_MOUNTS+=("$1"); }
track_dm()    { CREATED_DM+=("$1"); echo "$1" >> "$DM_TRACK_FILE"; }

# set_module_param <path> <value>
# Change a runtime module parameter and record the previous value so that
# common_cleanup() restores it on exit, even when the suite fails or aborts.
# Without this a failing suite would leak the changed value to the later
# suites and to the host. Fails without changing anything if the path does
# not exist (module not loaded).
set_module_param() {
	local path="${1:?}" value="${2:?}" prev
	prev=$(cat "$path" 2>/dev/null) || return 1
	if ! echo "$value" > "$path" 2>/dev/null; then
		return 1
	fi
	PARAM_RESTORES+=("$path $prev")
}

# set_target_param <dm> <name> <value>
# Set a per-target tunable on a running target via dmsetup message
# (Runtime changes no longer reach an existing target through
# sysfs - the target froze the module-parameter defaults at ctr). Returns
# non-zero on an unknown name / bad value, so callers can assert it like
# any command. No restore is needed: the target is torn down at suite end.
set_target_param() {
	local dm="${1:?}" name="${2:?}" value="${3:?}"
	dmsetup message "$dm" 0 param "$name" "$value"
}

# loop_create()/zloop_create() are called through command substitution
# (e.g. CACHE=$(loop_create ...)), which runs in a subshell. Array mutations
# performed there would be lost, so loop and zloop devices are tracked through
# per-suite files in the scratch directory instead. "$$" is stable across
# command substitutions within a suite.
LOOP_TRACK_FILE="$SCRATCH_DIR/.loops.$$"
ZLOOP_TRACK_FILE="$SCRATCH_DIR/.zloops.$$"
NULLBLK_TRACK_FILE="$SCRATCH_DIR/.nullb.$$"
# DM devices are tracked through a file too (not just the CREATED_DM
# array): a track_dm call in a command substitution would lose its array
# append, so the file is the authoritative record of "devices this suite
# created". Only these are removed - never unrelated dmrt*/dmr-* devices
# the host already had.
DM_TRACK_FILE="$SCRATCH_DIR/.dm.$$"

track_loop()    { echo "$1" >> "$LOOP_TRACK_FILE"; }
track_zloop()   { echo "$1" >> "$ZLOOP_TRACK_FILE"; }
track_nullblk() { echo "$1" >> "$NULLBLK_TRACK_FILE"; }

# Safety net: only ever remove dm devices carrying our prefix.
dm_remove_safe() {
	local name="$1"
	case "$name" in
	"$DM_PREFIX"*|dmr-*) ;;
	*) log_warn "refusing to remove unexpected dm device '$name'"; return 1 ;;
	esac
	dmsetup remove "$name" >/dev/null 2>&1
}

# Remove regular-file residues left behind in /dev by "dd of=<device>" (or a
# tool writing through a device path) when the device did not actually exist
# at that moment - e.g. after an interrupted run. Only plain files are ever
# touched: real DM devices are symlinks to block devices and real zloop
# devices are block devices, so "[ -f ]" can never match a live device.
cleanup_dev_residue() {
	local p
	for p in /dev/mapper/"$DM_PREFIX"* /dev/mapper/dmr-* /dev/zloop*; do
		[ -f "$p" ] || continue
		log_warn "removing stray regular file $p"
		rm -f "$p"
	done
}

common_cleanup() {
	local rc=$? i restore_path restore_val

	set +e

	# Undo runtime module-parameter changes made with set_module_param()
	# (LIFO). Runs first: the rest of the cleanup may still act on the
	# devices whose behaviour the changed parameter was affecting.
	for ((i = ${#PARAM_RESTORES[@]} - 1; i >= 0; i--)); do
		restore_path=${PARAM_RESTORES[i]%% *}
		restore_val=${PARAM_RESTORES[i]#* }
		echo "$restore_val" > "$restore_path" 2>/dev/null || true
	done
	PARAM_RESTORES=()

	for ((i = ${#CREATED_MOUNTS[@]} - 1; i >= 0; i--)); do
		umount "${CREATED_MOUNTS[i]}" >/dev/null 2>&1
	done

	for ((i = ${#CREATED_DM[@]} - 1; i >= 0; i--)); do
		dm_remove_safe "${CREATED_DM[i]}"
	done

	# The per-suite file is the authoritative record of DM devices this
	# suite created (track_dm). Only these names are removed. The previous
	# prefix sweep (dmsetup ls | awk '^dmrt|^dmr-') also removed unrelated
	# dmrt*/dmr-* devices the host already had, so it is gone.
	if [ -f "$DM_TRACK_FILE" ]; then
		while read -r dmname; do
			[ -n "$dmname" ] && dm_remove_safe "$dmname"
		done < "$DM_TRACK_FILE"
		rm -f "$DM_TRACK_FILE"
	fi

	if [ -f "$LOOP_TRACK_FILE" ]; then
		while read -r lp; do
			[ -n "$lp" ] && losetup -d "$lp" >/dev/null 2>&1
		done < "$LOOP_TRACK_FILE"
		rm -f "$LOOP_TRACK_FILE"
	fi

	if [ -f "$ZLOOP_TRACK_FILE" ]; then
		while read -r zid; do
			[ -n "$zid" ] && zloop_destroy "$zid"
		done < "$ZLOOP_TRACK_FILE"
		rm -f "$ZLOOP_TRACK_FILE"
	fi

	if [ -f "$NULLBLK_TRACK_FILE" ]; then
		while read -r nb; do
			[ -n "$nb" ] && nullblk_destroy "$nb"
		done < "$NULLBLK_TRACK_FILE"
		rm -f "$NULLBLK_TRACK_FILE"
	fi

	# Drop any regular-file residue in /dev that could break the next run
	# (e.g. a stray /dev/zloop0 would make zloop_create fail, a stray
	# /dev/mapper/dmrtrec would make dmradm --start relabel the device).
	cleanup_dev_residue

	CREATED_MOUNTS=(); CREATED_DM=()

	return $rc
}

# cleanup_tracked: stop and release every resource tracked so far and reset
# the tracking state. For suites that run several independent sections
# (each creating its own devices). Uses the same tracking machinery as
# common_cleanup(), and anything that fails to be released here stays
# registered for the exit trap - tracking is never cleared to hide a
# failure (a device whose remove failed is re-tried by common_cleanup).
cleanup_tracked() {
	local i kept

	kept=()
	for ((i = ${#CREATED_MOUNTS[@]} - 1; i >= 0; i--)); do
		if umount "${CREATED_MOUNTS[i]}" >/dev/null 2>&1; then
			unset 'CREATED_MOUNTS[i]'
		fi
	done
	CREATED_MOUNTS=("${CREATED_MOUNTS[@]}")

	for ((i = ${#CREATED_DM[@]} - 1; i >= 0; i--)); do
		if dm_remove_safe "${CREATED_DM[i]}"; then
			unset 'CREATED_DM[i]'
		fi
	done
	CREATED_DM=("${CREATED_DM[@]}")

	if [ -f "$DM_TRACK_FILE" ]; then
		kept=()
		while read -r dmname; do
			[ -z "$dmname" ] && continue
			if ! dm_remove_safe "$dmname"; then
				kept+=("$dmname")
			fi
		done < "$DM_TRACK_FILE"
		if [ ${#kept[@]} -gt 0 ]; then
			printf '%s\n' "${kept[@]}" > "$DM_TRACK_FILE"
		else
			rm -f "$DM_TRACK_FILE"
		fi
	fi

	if [ -f "$LOOP_TRACK_FILE" ]; then
		kept=()
		while read -r lp; do
			[ -z "$lp" ] && continue
			if ! losetup -d "$lp" >/dev/null 2>&1; then
				kept+=("$lp")
			fi
		done < "$LOOP_TRACK_FILE"
		if [ ${#kept[@]} -gt 0 ]; then
			printf '%s\n' "${kept[@]}" > "$LOOP_TRACK_FILE"
		else
			rm -f "$LOOP_TRACK_FILE"
		fi
	fi

	if [ -f "$ZLOOP_TRACK_FILE" ]; then
		kept=()
		while read -r zid; do
			[ -z "$zid" ] && continue
			if ! zloop_destroy "$zid"; then
				kept+=("$zid")
			fi
		done < "$ZLOOP_TRACK_FILE"
		if [ ${#kept[@]} -gt 0 ]; then
			printf '%s\n' "${kept[@]}" > "$ZLOOP_TRACK_FILE"
		else
			rm -f "$ZLOOP_TRACK_FILE"
		fi
	fi

	if [ -f "$NULLBLK_TRACK_FILE" ]; then
		kept=()
		while read -r nb; do
			[ -z "$nb" ] && continue
			if ! nullblk_destroy "$nb"; then
				kept+=("$nb")
			fi
		done < "$NULLBLK_TRACK_FILE"
		if [ ${#kept[@]} -gt 0 ]; then
			printf '%s\n' "${kept[@]}" > "$NULLBLK_TRACK_FILE"
		else
			rm -f "$NULLBLK_TRACK_FILE"
		fi
	fi
}

# ---------------------------------------------------------------------------
# zloop management
# ---------------------------------------------------------------------------

# zloop_create <id> [capacity_mb] [zone_size_mb] [conv_zones]
# Echoes the device path on success.
zloop_create() {
	local id="${1:?zloop id required}"
	local cap="${2:-2048}" zsize="${3:-64}" conv="${4:-4}"
	local dev="/dev/zloop$id"

	# A stale device from an aborted run would silently change the geometry
	# under the test, so always start from a clean slate.
	zloop_destroy "$id"

	mkdir -p "$ZLOOP_BASE_DIR/$id" || return 1
	echo "add id=$id,capacity_mb=$cap,zone_size_mb=$zsize,conv_zones=$conv" \
		> /dev/zloop-control || return 1

	# Device creation is asynchronous with respect to udev.
	local i
	for i in $(seq 1 50); do
		[ -b "$dev" ] && break
		sleep 0.1
	done
	[ -b "$dev" ] || return 1

	track_zloop "$id"
	printf '%s\n' "$dev"
}

zloop_destroy() {
	local id="$1"
	[ -e /dev/zloop-control ] || return 0
	echo "remove id=$id" > /dev/zloop-control 2>/dev/null || return 1
	rm -rf "$ZLOOP_BASE_DIR/$id" 2>/dev/null
	return 0
}

# loop_create <name> <size> -- e.g. loop_create cache 512M ; echoes device
loop_create() {
	local name="$1" size="$2" img dev
	img="$SCRATCH_DIR/$name.img"
	mkdir -p "$SCRATCH_DIR"
	rm -f "$img"
	truncate -s "$size" "$img" || return 1
	dev=$(losetup --find --show "$img") || return 1
	track_loop "$dev"
	printf '%s\n' "$dev"
}

# ---------------------------------------------------------------------------
# null_blk zoned devices
#
# zloop always rounds the capacity down to a whole number of zones, so it can
# never produce a runt (shorter last) zone. null_blk can, which is the only way
# to test the runt handling.
# ---------------------------------------------------------------------------

have_nullblk() {
	[ -d /sys/kernel/config/nullb ] && return 0
	modprobe null_blk nr_devices=0 >/dev/null 2>&1 &&
		[ -d /sys/kernel/config/nullb ]
}

# nullblk_create <name> <size_mb> <zone_size_mb> <conv_zones> [discard] [zoned]
# The name must carry the suite prefix, it becomes the device name in /dev.
# The optional discard argument (1 or 0) controls the reported discard
# capability of the device (default 1); the optional zoned argument
# (1 or 0, default 1) creates a regular device when set to 0.
# Echoes the device path on success.
nullblk_create() {
	local name="$1" size="$2" zsize="$3" conv="${4:-1}" disc="${5:-1}" zon="${6:-1}"
	local d="/sys/kernel/config/nullb/$name"
	local i

	case "$name" in
	"$DM_PREFIX"*) ;;
	*) log_err "nullblk name '$name' lacks the $DM_PREFIX prefix"; return 1 ;;
	esac

	nullblk_destroy "$name"
	mkdir "$d" 2>/dev/null || return 1
	track_nullblk "$name"

	echo "$zon" > "$d/zoned" || return 1
	echo "$zsize" > "$d/zone_size" || return 1
	echo "$conv" > "$d/zone_nr_conv" || return 1
	echo "$size" > "$d/size" || return 1
	echo 4096 > "$d/blocksize" || return 1
	echo 1 > "$d/memory_backed" || return 1
	echo "$disc" > "$d/discard" || return 1
	echo 1 > "$d/power" || return 1

	for i in $(seq 1 50); do
		[ -b "/dev/$name" ] && break
		sleep 0.1
	done
	[ -b "/dev/$name" ] || return 1

	printf '/dev/%s\n' "$name"
}

nullblk_destroy() {
	local name="$1" d="/sys/kernel/config/nullb/$1"

	# Never touch a device this suite did not create.
	case "$name" in
	"$DM_PREFIX"*) ;;
	*) log_warn "refusing to remove unexpected nullb device '$name'"; return 1 ;;
	esac

	[ -d "$d" ] || return 0
	echo 0 > "$d/power" 2>/dev/null || return 1
	rmdir "$d" 2>/dev/null
	return 0
}

# ---------------------------------------------------------------------------
# dm-rtier helpers
# ---------------------------------------------------------------------------

# Create a raw rtier target over the given devices without using dmradm.
# dm_create_rtier <name> <dev> [dev...]
dm_create_rtier() {
	local name="$1"; shift
	local sectors total=0 d
	# The target size is the sum of the device capacities.
	for d in "$@"; do
		sectors=$(blockdev --getsz "$d") || return 1
		total=$((total + sectors))
	done
	if echo "0 $total rtier $*" | dmsetup create "$name" >/dev/null 2>&1; then
		track_dm "$name"
		return 0
	fi
	return 1
}

# Read the 4-byte on-disk superblock magic as ASCII.
sb_magic_ascii() {
	dd if="$1" bs=4096 count=1 2>/dev/null | od -A n -c -N 4 | tr -d ' \n'
}

# Read the on-disk label from the superblock.
#
# Layout of struct dm_rtier_super: the trailing comments in tools/src/dmr.h
# are cumulative end offsets, so crc ends at 48 and dmr_label[32] occupies
# bytes 48..79.
sb_label() {
	dd if="$1" bs=1 skip=48 count=32 2>/dev/null | tr -d '\0'
}

# Read a little-endian unsigned integer field of a super block.
# sb_field <dev> <block> <byte-offset> <size>
sb_field() {
	dd if="$1" bs=4096 skip="$2" count=1 iflag=direct 2>/dev/null | \
		od -A n -j "$3" -N "$4" -t "u$4" | tr -d ' \n'
}

# Named super block fields (offsets derived from the cumulative end offsets
# in struct dm_rtier_super, tools/src/dmr.h). The optional second argument is
# the block the super block lives at, default 0 (primary set / tertiary).
sb_gen()            { sb_field "$1" "${2:-0}"   8 8; }
sb_sb_block()       { sb_field "$1" "${2:-0}"  16 8; }
sb_nr_meta_blocks() { sb_field "$1" "${2:-0}"  24 4; }
sb_nr_map_blocks()  { sb_field "$1" "${2:-0}"  36 4; }
sb_nr_shadow_blocks() { sb_field "$1" "${2:-0}" 120 4; }
sb_nr_bitmap_blocks() { sb_field "$1" "${2:-0}" 40 4; }
sb_features()       { sb_field "$1" "${2:-0}" 112 4; }

# Write random data to a mounted filesystem and verify it survives a
# umount/remount cycle. io_roundtrip <mountpoint> <size_mb>
io_roundtrip() {
	local mnt="$1" mb="$2" dev sum
	dev=$(findmnt -n -o SOURCE --target "$mnt") || return 1
	dd if=/dev/urandom of="$mnt/io.bin" bs=1M count="$mb" status=none || return 1
	sync
	sum=$(sha256sum "$mnt/io.bin" | awk '{print $1}')
	umount "$mnt" || return 1
	mount "$dev" "$mnt" || return 1
	[ "$(sha256sum "$mnt/io.bin" | awk '{print $1}')" = "$sum" ]
}

# Format + mount an rtier device. mkfs_mount <dm-device> <mountpoint>
mkfs_mount() {
	local dev="$1" mnt="$2"
	mkdir -p "$mnt" || return 1
	mkfs.ext4 -q -F "$dev" >/dev/null 2>&1 || return 1
	mount "$dev" "$mnt" || return 1
	track_mount "$mnt"
}

# remount <dm-name> <mnt> -- unmount and mount again, asserting both steps.
# "umount X && mount X" (or two unchecked lines) made a failed unmount turn
# the following "data survives a remount" comparison into a comparison of
# the same mount with itself, which always passes. Both steps are recorded
# as assertions so the failure is visible instead of silently green.
remount() {
	local dm="$1" mnt="$2"

	assert_true "the filesystem unmounts ($dm)" umount "$mnt"
	assert_true "the filesystem mounts again ($dm)" \
		mount "/dev/mapper/$dm" "$mnt"
}

# ---------------------------------------------------------------------------
# dmsetup status accounting helpers
# ---------------------------------------------------------------------------

cache_free()  { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'; }
cache_total() { dmsetup status "$1" 2>/dev/null | grep -oP '\d+/\d+(?= cache)' | awk -F/ '{print $2}'; }
seq_free()    { dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ sequential)' | tail -1; }

# The trailing tiering debug segment; "\b" keeps the match off the
# "rtier" target name at the start of the status string.
tier_seg()    { dmsetup status "$1" 2>/dev/null | grep -oP '\btier \K.*'; }
promote_seg() { dmsetup status "$1" 2>/dev/null | grep -oP '\bpromote \K.*'; }
migrate_seg() { dmsetup status "$1" 2>/dev/null | grep -oP '\bmigrate \K.*'; }
shadow_seg()  { dmsetup status "$1" 2>/dev/null | grep -oP '\bshadow \K.*'; }
shadow_obs_seg() { dmsetup status "$1" 2>/dev/null | grep -oP 'shadow-obs \K.*'; }
biopath_seg() { dmsetup status "$1" 2>/dev/null | grep -oP '\bbio-path \K.*'; }

# promote_field <dm> <field> -- one whitespace-delimited value of the
# promote status segment (e.g. "moved", "submits", "eff-gate"). The
# leading-space match keeps "ghost" from matching inside "eff-ghost".
promote_field() {
	local dm="$1" field="$2"
	promote_seg "$dm" | grep -oP "(^| )$field \K[^ ]+"
}

# migrate_field <dm> <field> -- one whitespace-delimited value of the
# migrate status segment (promoted, swapped, cooldown-skip, no-candidate,
# vetoed, emergency).
migrate_field() {
	local dm="$1" field="$2"
	migrate_seg "$dm" | grep -oP "(^| )$field \K[^ ]+"
}

# shadow_field <dm> <field> -- one whitespace-delimited value of the
# shadow status segment (e.g. "held", "evictions", "invals", "reaped",
# "eff").
shadow_field() {
	local dm="$1" field="$2"
	shadow_seg "$dm" | grep -oP "(^| )$field \K[^ ]+"
}

# shadow_obs_field <dm> <field> -- one whitespace-delimited value of the
# shadow-obs segment (reads, writes, discards, smr-reads, smr-writes).
shadow_obs_field() {
	local dm="$1" field="$2"
	shadow_obs_seg "$dm" | grep -oP "(^| )$field \K[^ ]+"
}

# biopath_field <dm> <field> -- one whitespace-delimited value of the
# bio-path status segment (fast, slow, defer, defer-write, inline_us).
biopath_field() {
	local dm="$1" field="$2"
	biopath_seg "$dm" | grep -oP "(^| )$field \K[^ ]+"
}

# ---------------------------------------------------------------------------
# Reclaim settle
# ---------------------------------------------------------------------------

# reclaim_settle <dm> [timeout_s]
# Drive the reclaim message until the free-cache accounting stops
# changing (migration settled): message + poll for three stable
# readings. The free-cache count is the observable of the message-driven
# cache -> SMR migration. (The 10 s idle gate is gone; with
# hwm 0 the message migrates unconditionally, so there is no pre-message
# settle delay - the poll below is the entire wait.)
reclaim_settle() {
	local dm="${1:?}" timeout="${2:-60}" prev="" cur stable=0 i

	for i in $(seq 1 "$timeout"); do
		dmsetup message "$dm" 0 reclaim >/dev/null 2>&1
		sleep 1
		cur=$(cache_free "$dm")
		[ -n "$cur" ] || return 0
		if [ "$cur" = "$prev" ]; then
			stable=$((stable + 1))
			[ "$stable" -ge 3 ] && return 0
		else
			stable=0
		fi
		prev="$cur"
	done
	return 0
}

# reclaim_settle_seq <dm> [timeout_s]
# Like reclaim_settle, but settles on the sequential free-zone count
# (the observable of the message-driven cache -> SMR migration when the
# assertion target is the SMR sequential pool rather than the cache).
reclaim_settle_seq() {
	local dm="${1:?}" timeout="${2:-60}" prev="" cur stable=0 i

	for i in $(seq 1 "$timeout"); do
		dmsetup message "$dm" 0 reclaim >/dev/null 2>&1
		sleep 1
		cur=$(seq_free "$dm")
		[ -n "$cur" ] || return 0
		if [ "$cur" = "$prev" ]; then
			stable=$((stable + 1))
			[ "$stable" -ge 3 ] && return 0
		else
			stable=0
		fi
		prev="$cur"
	done
	return 0
}

# ---------------------------------------------------------------------------
# Backend discard accounting
#
# /proc/diskstats fields 15-17 are the discard completion count, the number
# of discards merged and the number of sectors discarded for the device.
# discard_stat <device-path> prints the three numbers for the named device
# (e.g. "loop0" for /dev/loop0).
# ---------------------------------------------------------------------------

diskstats_name() {
	local dev="$1" name
	name=$(readlink -f "$dev" 2>/dev/null || echo "$dev")
	basename "$name"
}

# discard_completed <dev> -- number of discard requests completed
discard_completed() {
	awk -v n="$(diskstats_name "$1")" '$3 == n { print $15 }' /proc/diskstats
}

# discard_sectors <dev> -- number of 512-byte sectors discarded
discard_sectors() {
	awk -v n="$(diskstats_name "$1")" '$3 == n { print $17 }' /proc/diskstats
}

# ---------------------------------------------------------------------------
# Module helpers
# ---------------------------------------------------------------------------

module_loaded() { lsmod | awk '{print $1}' | grep -qx "$1"; }

module_refcnt() {
	cat "/sys/module/$1/refcnt" 2>/dev/null || echo -1
}

# Wait up to ~10s for a module's refcount to reach <want>. DM device
# removal can outlive the device-name unregister (the target type's
# module_put and any draining worker are asynchronous with respect to the
# remove ioctl), so an immediate refcnt sample is racy. A real leak still
# times out here and fails the caller.
wait_module_refcnt() {
	local mod="$1" want="$2" i
	for i in $(seq 1 20); do
		[ "$(module_refcnt "$mod")" = "$want" ] && return 0
		sleep 0.5
	done
	return 1
}

rtier_target_registered() {
	dmsetup targets 2>/dev/null | awk '{print $1}' | grep -qx rtier
}

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------

print_summary() {
	local title="${1:-Summary}"
	printf '\n%s%s%s\n' "$C_BLD" "--- $title ---" "$C_OFF"
	printf 'total %d, %spassed %d%s, %sfailed %d%s, %sskipped %d%s\n' \
		"$TESTS_RUN" \
		"$C_GRN" "$TESTS_PASSED" "$C_OFF" \
		"$C_RED" "$TESTS_FAILED" "$C_OFF" \
		"$C_YEL" "$TESTS_SKIPPED" "$C_OFF"
	if [ ${#FAILED_NAMES[@]} -gt 0 ]; then
		printf 'failed tests:\n'
		printf '  - %s\n' "${FAILED_NAMES[@]}"
	fi
	[ "$TESTS_FAILED" -eq 0 ]
}
