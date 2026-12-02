#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Module identity self-check in --status: dkms install
# replaces the .ko on disk but never an already loaded module image, so
# after a rebuild the kernel can silently keep running the old code
# while the status string shows the new counters. --status compares the
# srcversion of the running image (/sys/module/dm_rtier/srcversion)
# with the srcversion of the module a fresh modprobe would load
# (modinfo -F srcversion dm_rtier) and warns on stderr when they
# differ. This suite drives the warning through a fake modinfo shadowed
# in PATH (deterministic mismatch) and through the real module state.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "module identity self-check"

if ! is_root; then
	skip "module identity self-check" "requires root"; print_summary "module identity self-check"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "module identity self-check" "dmradm not built"; print_summary "module identity self-check"; exit 0
fi
if ! have_zloop; then
	skip "module identity self-check" "zloop unavailable"; print_summary "module identity self-check"; exit 0
fi

dmesg_mark

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create mod-identity-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}mid"

assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start a live target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

# A helper running --status human or JSON and capturing stderr separately.
status_run() {
	local mode="$1"
	if [ "$mode" = json ]; then
		"$DMRADM" --status "$CACHE" "$ZDEV" --json \
			2>"$SCRATCH_DIR/t38-stderr"
	else
		"$DMRADM" --status "$CACHE" "$ZDEV" \
			2>"$SCRATCH_DIR/t38-stderr"
	fi
}

# The warning marker and its reload hint, as printed by the tool.
MARK="warning: running dm_rtier module"
HINT="modprobe -r dm_rtier && modprobe dm_rtier"

# ---------------------------------------------------------------------------
# 1. Real module state: the warning appears iff the running image's
#    srcversion differs from the installed module's. The test reads the
#    same two sources the tool reads, so it is correct both on a host
#    whose loaded module matches the .ko and on a stale-module host.
# ---------------------------------------------------------------------------

RUN_SV=$(cat /sys/module/dm_rtier/srcversion 2>/dev/null || true)
DISK_SV=$(modinfo -F srcversion dm_rtier 2>/dev/null || true)

if [ -n "$RUN_SV" ] && [ -n "$DISK_SV" ]; then
	if [ "$RUN_SV" != "$DISK_SV" ]; then
		status_run human
		rc=$?
		assert_eq "exit code stays 0 on a real mismatch" "0" "$rc"
		assert_contains "human output warns on a real mismatch" \
			"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
		status_run json
		assert_contains "json stderr warns on a real mismatch" \
			"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
		out=$("$DMRADM" --status "$CACHE" "$ZDEV" --json 2>/dev/null)
		first=$(printf '%s' "$out" | head -c 1)
		assert_eq "json stdout stays an object on a real mismatch" "{" "$first"
	else
		status_run human
		assert_not_contains "human output is quiet when the module matches" \
			"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
		status_run json
		assert_not_contains "json stderr is quiet when the module matches" \
			"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
	fi
fi

# ---------------------------------------------------------------------------
# 2. Deterministic mismatch: shadow modinfo in PATH with a fake that
#    reports a different srcversion than the running image. The tool
#    shells out to modinfo, so the fake forces the warning.
# ---------------------------------------------------------------------------

FAKEBIN="$SCRATCH_DIR/t38-fakebin"
mkdir -p "$FAKEBIN"
printf '#!/bin/sh\necho DEADBEEF0123456789ABCDEF0123456789\n' \
	> "$FAKEBIN/modinfo"
chmod +x "$FAKEBIN/modinfo"

PATH="$FAKEBIN:$PATH" status_run human
rc=$?
assert_eq "exit code stays 0 with a fake mismatch" "0" "$rc"
assert_contains "human output warns on a fake mismatch" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
assert_contains "the warning carries the reload hint" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "$HINT"
assert_contains "the warning names the fake srcversion" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "DEADBEEF0123456789ABCDEF0123456789"

# The JSON report itself (stdout) is not polluted by the warning.
out=$("$DMRADM" --status "$CACHE" "$ZDEV" --json 2>/dev/null)
first=$(printf '%s' "$out" | head -c 1)
assert_eq "json stdout starts with an object under a fake mismatch" "{" "$first"
assert_not_contains "the warning never lands in json stdout" \
	"$out" "$MARK"

# ---------------------------------------------------------------------------
# 3. Deterministic match: the fake modinfo reports the running image's
#    own srcversion -> no warning.
# ---------------------------------------------------------------------------

printf '#!/bin/sh\necho %s\n' "$RUN_SV" > "$FAKEBIN/modinfo"
PATH="$FAKEBIN:$PATH" status_run human
assert_not_contains "human output is quiet when the fake matches" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"
PATH="$FAKEBIN:$PATH" status_run json
assert_not_contains "json stderr is quiet when the fake matches" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"

# ---------------------------------------------------------------------------
# 4. Missing installed module (modinfo reports nothing): silent.
# ---------------------------------------------------------------------------

printf '#!/bin/sh\nexit 1\n' > "$FAKEBIN/modinfo"
PATH="$FAKEBIN:$PATH" status_run human
assert_not_contains "human output is quiet when modinfo finds nothing" \
	"$(cat "$SCRATCH_DIR/t38-stderr")" "$MARK"

rm -rf "$FAKEBIN" "$SCRATCH_DIR/t38-stderr"

cleanup_tracked
assert_no_kernel_oops "module identity tests do not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "module identity self-check"
