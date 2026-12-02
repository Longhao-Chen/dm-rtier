#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Module level tests: build artifacts, load/unload, target registration,
# superblock magic baked into the module, and reference counting.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "module basics"

if ! is_root; then
	skip "module tests" "requires root"
	print_summary "module basics"
	exit 0
fi

KVER=$(uname -r)
KO_DKMS="/lib/modules/$KVER/updates/dkms/dm-rtier.ko"
KO_BUILT="$PROJECT_DIR/kernel/dm-rtier.ko"

# ---------------------------------------------------------------------------
# Source-level invariants
# ---------------------------------------------------------------------------

# The magic is defined independently in the kernel module and in the tool.
# They must agree or nothing works, so assert it directly on the sources.
kmagic=$(sed -n "/define RTIER_MAGIC/,/))$/p" \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')
umagic=$(sed -n "/define DMR_MAGIC/,/))$/p" \
	"$TOOLS_DIR/src/dmr.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')

assert_eq "kernel magic characters are RTIR" "RTIR" "$kmagic"
assert_eq "tool magic matches kernel magic" "$kmagic" "$umagic"
assert_ne "magic is not the dm-zoned one" "DZBD" "$kmagic"

# The target name must not collide with the in-tree dm-zoned target.
tgt=$(grep -oP '^\s*\.name\s+= "\K[^"]+' "$PROJECT_DIR/kernel/dm-rtier-target.c" || true)
assert_eq "target name is rtier" "rtier" "$tgt"

# ---------------------------------------------------------------------------
# Module object
# ---------------------------------------------------------------------------

ko=""
if [ -f "$KO_DKMS" ]; then
	ko="$KO_DKMS"
elif [ -f "$KO_BUILT" ]; then
	ko="$KO_BUILT"
fi

if [ -z "$ko" ]; then
	skip "module object checks" "no dm-rtier.ko found (build or dkms install first)"
else
	assert_file_exists "module object present" "$ko"

	info=$(modinfo "$ko" 2>&1)
	assert_contains "module name is dm_rtier" "$info" "dm_rtier"
	assert_contains "module licence is GPL" "$info" "GPL"

	# The compiled constant must be the new magic, and the old one must be
	# gone entirely. This catches a stale module being installed, which is
	# otherwise very easy to miss.
	if have_cmd objdump; then
		new_cnt=$(objdump -d "$ko" | grep -c '0x52544952' || true)
		old_cnt=$(objdump -d "$ko" | grep -c '0x445a4244' || true)
		[ "$new_cnt" -gt 0 ] \
			&& ok "compiled module contains RTIR magic" \
			|| fail "compiled module contains RTIR magic" "not found in $ko"
		assert_eq "compiled module has no DZBD magic" "0" "$old_cnt"
	else
		skip "compiled magic check" "objdump not available"
	fi
fi

# ---------------------------------------------------------------------------
# Load / unload
# ---------------------------------------------------------------------------

was_loaded=no
module_loaded dm_rtier && was_loaded=yes

if [ "$was_loaded" = yes ]; then
	# Start from a known state so refcount assertions are meaningful.
	if ! modprobe -r dm_rtier 2>/dev/null; then
		log_warn "dm_rtier is loaded and cannot be removed (refcnt=$(module_refcnt dm_rtier))"
	fi
fi

if modprobe dm-rtier 2>/dev/null || insmod "$ko" 2>/dev/null; then
	ok "module loads"

	module_loaded dm_rtier \
		&& ok "module appears in lsmod" \
		|| fail "module appears in lsmod"

	rtier_target_registered \
		&& ok "rtier target is registered" \
		|| fail "rtier target is registered"

	ver=$(dmsetup targets | awk '$1 == "rtier" {print $2}')
	assert_eq "target version is v1.0.0" "v1.0.0" "$ver"

	assert_true "refcount is zero when idle" wait_module_refcnt dm_rtier 0

	# dm-rtier must be able to coexist with the in-tree dm_zoned module,
	# since the whole point of the rename is independence.
	if modprobe dm_zoned 2>/dev/null; then
		if module_loaded dm_rtier && module_loaded dm_zoned; then
			ok "coexists with in-tree dm_zoned"
		else
			fail "coexists with in-tree dm_zoned"
		fi
		modprobe -r dm_zoned 2>/dev/null
	else
		skip "coexistence with dm_zoned" "dm_zoned not available"
	fi

	# Unload must succeed cleanly; a failure here means a leaked reference.
	if modprobe -r dm_rtier 2>/dev/null; then
		ok "module unloads cleanly"
	else
		fail "module unloads cleanly" \
			"refcnt=$(module_refcnt dm_rtier) -- a leaked reference requires a reboot"
	fi

	# Leave the module loaded for the suites that follow.
	modprobe dm-rtier 2>/dev/null || true
else
	fail "module loads" "modprobe dm-rtier and insmod both failed"
	log_warn "if this is a Secure Boot system, enrol the DKMS MOK key first"
fi

print_summary "module basics"
