#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Operation spelling: every operation accepts both the
# bare-word form (the documented default: format / check / start /
# stop / status / ...) and the legacy "--" prefixed alias (--format /
# --start / ...). Both spellings must behave identically; unknown
# operations must still be rejected cleanly.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "operation spelling: bare words and -- aliases"

if ! is_root; then
	skip "operation spelling" "requires root"; print_summary "operation spelling"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "operation spelling" "dmradm not built"; print_summary "operation spelling"; exit 0
fi
if ! have_zloop; then
	skip "operation spelling" "zloop unavailable"; print_summary "operation spelling"; exit 0
fi

dmesg_mark

# ---------------------------------------------------------------------------
# 1. help / version accept the bare words and the legacy spellings alike.
# ---------------------------------------------------------------------------

assert_eq "bare 'help' prints the usage" "0" \
	"$("$DMRADM" help >/dev/null 2>&1; echo $?)"
assert_eq "legacy '--help' still prints the usage" "0" \
	"$("$DMRADM" --help >/dev/null 2>&1; echo $?)"
assert_eq "short '-h' still prints the usage" "0" \
	"$("$DMRADM" -h >/dev/null 2>&1; echo $?)"
assert_eq "bare 'version' prints a version" "0" \
	"$("$DMRADM" version >/dev/null 2>&1; echo $?)"
v1=$("$DMRADM" version)
v2=$("$DMRADM" --version)
v3=$("$DMRADM" -v)
assert_eq "all version spellings agree" "$v1" "$v2"
assert_eq "short -v agrees too" "$v1" "$v3"

# An unknown operation is still rejected on stderr, whatever the prefix.
out=$("$DMRADM" bogus 2>&1); rc=$?
assert_ne "an unknown bare operation is rejected" "0" "$rc"
assert_contains "the rejection names the operation" "$out" "bogus"
out=$("$DMRADM" --bogus 2>&1); rc=$?
assert_ne "an unknown -- operation is rejected" "0" "$rc"

# ---------------------------------------------------------------------------
# 2. Full lifecycle through the bare-word forms: format, start, status,
#    stop. The DM name comes from the label given at format time.
# ---------------------------------------------------------------------------

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create op-spell-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}osp"

assert_true "bare 'format' formats the pair" \
	"$DMRADM" format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "bare 'start' creates the target" \
	"$DMRADM" start "$CACHE" "$ZDEV"
track_dm "$DM"

# The target really is up (status of the DM device succeeds).
assert_true "the target is live" \
	dmsetup status "$DM" >/dev/null 2>&1

# Bare 'status', human and JSON, against one device of the pair.
out=$("$DMRADM" status "$CACHE" 2>/dev/null)
assert_contains "bare 'status' prints the target state" "$out" "CAPACITY"
out=$("$DMRADM" status "$ZDEV" --json 2>/dev/null)
assert_contains "bare 'status' --json prints a json object" "$out" '"zones"'

# The option gates still apply to the bare spelling (-w is status-only).
out=$("$DMRADM" start "$CACHE" "$ZDEV" -w 2>&1); rc=$?
assert_ne "-w is rejected outside status" "0" "$rc"

assert_true "bare 'stop' removes the target" "$DMRADM" stop "$CACHE"
assert_false "the target is gone after stop" \
	dmsetup status "$DM" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 3. The legacy "--" spellings behave identically on the same pair.
# ---------------------------------------------------------------------------

assert_true "legacy --format works" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "legacy --start works" \
	"$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
out=$("$DMRADM" --status "$CACHE" 2>/dev/null)
assert_contains "legacy --status works" "$out" "CAPACITY"
assert_true "legacy --stop works" "$DMRADM" --stop "$CACHE"
assert_false "the target is gone after --stop" \
	dmsetup status "$DM" >/dev/null 2>&1

# ---------------------------------------------------------------------------
# 4. Other bare operations are at least dispatched (they fail on their
#    own argument handling, not on "Unknown operation"). Passing a
#    non-existent device makes every operation fail at realpath() with
#    "Device not found" - proving the bare word was recognized.
# ---------------------------------------------------------------------------

GHOST="$SCRATCH_DIR/t39-no-such-device"
out=$("$DMRADM" dump-ckpt "$GHOST" 2>&1); rc=$?
assert_ne "bare 'dump-ckpt' is not an unknown operation" "0" "$rc"
assert_not_contains "bare 'dump-ckpt' is dispatched" "$out" "Unknown operation"
assert_contains "bare 'dump-ckpt' reaches the device handling" "$out" "not found"
for op in dump check repair relabel recover-from-smr; do
	out=$("$DMRADM" "$op" "$GHOST" "$GHOST" 2>&1); rc=$?
	assert_ne "bare '$op' is not an unknown operation" "0" "$rc"
	assert_not_contains "bare '$op' is dispatched" "$out" "Unknown operation"
	assert_contains "bare '$op' reaches the device handling" "$out" "not found"
done
out=$("$DMRADM" recover-from-smr 2>&1); rc=$?
assert_ne "bare 'recover-from-smr' with no device is rejected" "0" "$rc"
assert_not_contains "bare 'recover-from-smr' is dispatched" "$out" "Unknown operation"

# ---------------------------------------------------------------------------
# 5. Table round-trip through the bare form still carries a ctr override
#    (the dispatch change must not disturb the option parser).
# ---------------------------------------------------------------------------

assert_true "bare start with a ctr override" \
	"$DMRADM" start "$CACHE" "$ZDEV" --param=reclaim_cache_free_hwm=70
track_dm "$DM"
assert_contains "the ctr override lands in the table" \
	"$(dmsetup table "$DM")" "reclaim_cache_free_hwm=70"
assert_true "bare stop finishes" "$DMRADM" stop "$CACHE"

cleanup_tracked
assert_no_kernel_oops "operation spelling tests do not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "operation spelling: bare words and -- aliases"
