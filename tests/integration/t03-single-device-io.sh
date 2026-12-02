#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Two-device target tests: bringing the target up via dmradm and via raw
# dmsetup, table/status reporting, data integrity, suspend/resume and teardown.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "two device target"

if ! is_root; then
	skip "target tests" "requires root"; print_summary "two device target"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "target tests" "dmradm not built"; print_summary "two device target"; exit 0
fi
if ! have_zloop; then
	skip "target tests" "zloop unavailable"; print_summary "two device target"; exit 0
fi
modprobe dm-rtier 2>/dev/null || true
if ! rtier_target_registered; then
	skip "target tests" "rtier target not registered"
	print_summary "two device target"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create t3-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-two"

# ---------------------------------------------------------------------------
# dmradm --start / --stop
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}two" >/dev/null 2>&1 \
	|| { fail "format device"; print_summary "two device target"; exit 1; }

dmesg_mark
out=$("$DMRADM" --start "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "dmradm --start succeeds" "0" "$rc"
assert_no_kernel_oops "start does not fault the kernel"

DM="${DM_PREFIX}two"
track_dm "$DM"

assert_file_exists "mapped device node exists" "/dev/mapper/$DM"

# The target must be the renamed one, never the in-tree "zoned" target.
table=$(dmsetup table "$DM" 2>&1)
assert_contains "table uses the rtier target" "$table" " rtier "
assert_not_contains "table does not use the zoned target" "$table" " zoned "

status=$(dmsetup status "$DM" 2>&1)
assert_contains "status reports the rtier target" "$status" "rtier"
assert_contains "status reports zone counts" "$status" "zones"
assert_contains "status reports cache zones" "$status" "cache"
assert_contains "status reports sequential zones" "$status" "sequential"

# dmradm derives the DM UUID from the metadata UUID with a dmr- prefix.
uuid=$(dmsetup info "$DM" | awk '/^UUID:/ {print $2}')
assert_contains "DM UUID uses the dmr- prefix" "$uuid" "dmr-"
assert_not_contains "DM UUID does not use the dmz- prefix" "$uuid" "dmz-"

# Holding a reference must be visible in the module refcount.
refcnt=$(module_refcnt dm_rtier)
[ "$refcnt" -ge 1 ] \
	&& ok "module refcount is held while a target exists" \
	|| fail "module refcount is held while a target exists" "refcnt=$refcnt"

# ---------------------------------------------------------------------------
# Data integrity
# ---------------------------------------------------------------------------

if mkfs_mount "/dev/mapper/$DM" "$MNT"; then
	ok "mkfs.ext4 and mount succeed on the target"

	if io_roundtrip "$MNT" 200; then
		ok "200MiB survives a umount/remount cycle"
	else
		fail "200MiB survives a umount/remount cycle"
	fi

	# Many small files exercise the metadata and buffer zone paths rather
	# than one big sequential stream.
	mkdir -p "$MNT/many"
	if for i in $(seq 1 200); do
		dd if=/dev/urandom of="$MNT/many/f$i" bs=4k count=3 status=none || exit 1
	done; then
		sync
		sums=$(cd "$MNT/many" && sha256sum ./* | sha256sum | awk '{print $1}')
		remount "$DM" "$MNT"
		sums2=$(cd "$MNT/many" && sha256sum ./* | sha256sum | awk '{print $1}')
		assert_eq "200 small files survive a remount" "$sums" "$sums2"
	else
		fail "write 200 small files"
	fi

	# Overwriting in place is the interesting case for a log-structured
	# target: the old blocks must be invalidated, not returned.
	dd if=/dev/urandom of="$MNT/rw.bin" bs=1M count=20 status=none
	sync
	sum_a=$(sha256sum "$MNT/rw.bin" | awk '{print $1}')
	dd if=/dev/urandom of="$MNT/rw.bin" bs=1M count=20 conv=notrunc status=none
	sync
	sum_b=$(sha256sum "$MNT/rw.bin" | awk '{print $1}')
	assert_ne "in-place overwrite changes the data" "$sum_a" "$sum_b"
	remount "$DM" "$MNT"
	assert_eq "overwritten data persists across remount" "$sum_b" \
		"$(sha256sum "$MNT/rw.bin" | awk '{print $1}')"

	# fsck must find a clean filesystem after a normal unmount.
	umount "$MNT"
	if have_cmd e2fsck; then
		out=$(e2fsck -fn "/dev/mapper/$DM" 2>&1); rc=$?
		[ $rc -le 1 ] \
			&& ok "e2fsck reports a clean filesystem" \
			|| fail "e2fsck reports a clean filesystem" "rc=$rc" "$out"
	else
		skip "fsck check" "e2fsck unavailable"
	fi
	mount "/dev/mapper/$DM" "$MNT"
else
	fail "mkfs.ext4 and mount succeed on the target"
fi

# ---------------------------------------------------------------------------
# Suspend / resume
# ---------------------------------------------------------------------------

dmesg_mark
if dmsetup suspend "$DM" 2>/dev/null; then
	ok "target suspends"
	state=$(dmsetup info "$DM" | awk '/^State:/ {print $2}')
	assert_contains "suspended state is reported" "$state" "SUSPENDED"
	if dmsetup resume "$DM" 2>/dev/null; then
		ok "target resumes"
		state=$(dmsetup info "$DM" | awk '/^State:/ {print $2}')
		assert_contains "active state is reported after resume" "$state" "ACTIVE"
	else
		fail "target resumes"
	fi
	assert_no_kernel_oops "suspend/resume does not fault the kernel"
	# Data must still be intact after the suspend cycle.
	assert_true "filesystem still usable after suspend/resume" \
		bash -c "touch '$MNT/after-resume' && sync"
else
	fail "target suspends"
fi

umount "$MNT" 2>/dev/null

# ---------------------------------------------------------------------------
# Teardown
# ---------------------------------------------------------------------------

out=$("$DMRADM" --stop "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "dmradm --stop succeeds" "0" "$rc"
if dmsetup ls | awk '{print $1}' | grep -qx "$DM"; then
	fail "target is gone after stop"
else
	ok "target is gone after stop"
	CREATED_DM=()
fi
assert_true "module refcount returns to zero" wait_module_refcnt dm_rtier 0

# ---------------------------------------------------------------------------
# Raw dmsetup path (no dmradm involved)
# ---------------------------------------------------------------------------

dmesg_mark
if dm_create_rtier "${DM_PREFIX}raw" "$CACHE" "$ZDEV"; then
	ok "target can be created with plain dmsetup"
	assert_contains "raw target status is rtier" \
		"$(dmsetup status "${DM_PREFIX}raw")" "rtier"
	assert_no_kernel_oops "raw create does not fault the kernel"
	dm_remove_safe "${DM_PREFIX}raw" && ok "raw target removes" \
		|| fail "raw target removes"
	CREATED_DM=()
else
	fail "target can be created with plain dmsetup"
fi

print_summary "two device target"
