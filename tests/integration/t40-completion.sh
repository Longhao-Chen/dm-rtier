#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Bash completion: the tools/completion/dmradm file completes
# operations (bare-word default + "--" alias), per-operation options and
# the block-device arguments. This suite drives the completion function
# with simulated COMP_WORDS/COMP_CWORD and asserts the candidate sets.
# Pure user-space: no root, no devices needed.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "bash completion"

COMPLETION="$(dirname "$(readlink -f "$0")")/../../tools/completion/dmradm"
if [ ! -f "$COMPLETION" ]; then
	skip "bash completion" "completion file not found"; print_summary "bash completion"; exit 0
fi

# shellcheck disable=SC1090
source "$COMPLETION"

# Run the completion function with a simulated command line.
# comp_run <cword> <word0> <word1> ...
comp_run() {
	COMP_CWORD="$1"
	shift
	COMP_WORDS=("$@")
	COMPREPLY=()
	_dmradm
	printf '%s\n' "${COMPREPLY[@]}"
}

# Assertion helpers over the candidate list.
expect_has() {  # <name> <cword> <needle> <words...>
	local name="$1" cword="$2" needle="$3"
	shift 3
	if comp_run "$cword" "$@" | grep -qx -- "$needle"; then
		ok "$name"
	else
		fail "$name" "expected candidate '$needle'" \
			"$(comp_run "$cword" "$@" | tr '\n' ' ')"
	fi
}
expect_lacks() {  # <name> <cword> <needle> <words...>
	local name="$1" cword="$2" needle="$3"
	shift 3
	if comp_run "$cword" "$@" | grep -qx -- "$needle"; then
		fail "$name" "unexpected candidate '$needle'"
	else
		ok "$name"
	fi
}
expect_empty() {  # <name> <cword> <words...>
	local name="$1" cword="$2"
	shift 2
	if [ -z "$(comp_run "$cword" "$@")" ]; then
		ok "$name"
	else
		fail "$name" "expected no candidates" \
			"$(comp_run "$cword" "$@" | tr '\n' ' ')"
	fi
}

# ---------------------------------------------------------------------------
# 1. Operation slot: bare words are the default, "--" aliases appear only
#    once the word starts with "-".
# ---------------------------------------------------------------------------

expect_has "empty word offers the bare operations" 1 "status" dmradm ""
expect_has "empty word offers format" 1 "format" dmradm ""
expect_has "empty word offers recover-from-smr" 1 "recover-from-smr" dmradm ""
expect_has "empty word offers help" 1 "help" dmradm ""
expect_has "prefix st offers start/stop/status" 1 "stop" dmradm "st"
expect_lacks "bare prefix does not offer the -- alias" 1 "--status" dmradm "st"
expect_has "a leading -- offers the alias spelling" 1 "--status" dmradm "--st"
expect_lacks "a leading -- does not offer the bare spelling" 1 "status" dmradm "--st"
expect_has "a lone -- offers all alias operations" 1 "--format" dmradm "--"
expect_has "a lone -- offers --help" 1 "--help" dmradm "--"
expect_has "a lone dash offers -h" 1 "-h" dmradm "-"
expect_lacks "version is not a bare-status candidate" 1 "version" dmradm "stat"

# ---------------------------------------------------------------------------
# 2. Options per operation (the general options apply to every operation).
# ---------------------------------------------------------------------------

expect_has "format offers its own options" 2 "--force" dmradm format "--"
expect_has "format offers the common options" 2 "--verbose" dmradm format "--"
expect_has "format --f narrows to --force" 2 "--force" dmradm format "--f"
expect_has "format --l narrows to --label=" 2 "--label=" dmradm format "--l"
expect_lacks "format does not offer status-only options" 2 "--json" dmradm format "--"
expect_has "status offers -w" 2 "-w" dmradm status "-"
expect_has "status offers --heat" 2 "--heat" dmradm status "--"
expect_has "status offers --json" 2 "--json" dmradm status "--js"
expect_has "status offers --legacy" 2 "--legacy" dmradm status "--leg"
expect_has "--status alias offers --legacy" 2 "--legacy" dmradm --status "--leg"
expect_lacks "dump does not offer status-only --legacy" 2 "--legacy" dmradm dump "--"
expect_has "relabel offers --label=" 2 "--label=" dmradm relabel "--"
expect_lacks "relabel does not offer format-only --force" 2 "--force" dmradm relabel "--"
expect_has "start offers --param=" 2 "--param=" dmradm start "--"
expect_has "dump offers --dump-map" 2 "--dump-map" dmradm dump "--du"
expect_has "the operation slot narrows dump- to dump-ckpt" \
	1 "dump-ckpt" dmradm "dump-"
expect_has "recover-from-smr offers --dry-run" 2 "--dry-run" dmradm recover-from-smr "--"
expect_has "recover-from-smr offers --backup-tertiary=" 2 "--backup-tertiary=" \
	dmradm recover-from-smr "--"
expect_has "check only offers the common options" 2 "--verbose" dmradm check "--"
expect_lacks "check does not offer --force" 2 "--force" dmradm check "--"
expect_has "an unknown operation still offers the common options" 2 "--vverbose" \
	dmradm bogus "--"

# Options may also be completed after a device argument.
expect_has "options follow the device argument" 3 "--force" dmradm format /dev/sda "--"

# ---------------------------------------------------------------------------
# 3. --param= completes the per-target parameter keys (mirror list).
# ---------------------------------------------------------------------------

expect_has "--param= offers a per-target key" 2 "reclaim_cache_free_hwm" \
	dmradm start "--param="
expect_has "--param= offers swap_heat_margin" 2 "swap_heat_margin" \
	dmradm start "--param="
expect_has "--param=rec narrows to reclaim keys" 2 "reclaim_cache_free_hwm" \
	dmradm start "--param=rec"
expect_empty "--param=<key>= takes no further completion" 2 \
	dmradm start "--param=reclaim_cache_free_hwm="

# The full mirror list: exactly the 19 per-target keys and none of the
# 6 global debug hooks (they are sysfs-only, not message/ctr settable).
# Kept as a literal so a mismatch with the kernel's per-target table is
# caught here, not silently in the shell.
PARAMS_FULL="ckpt_disable ckpt_interval_ms discard_batch_count \
reclaim_cache_free_hwm tier_enable tier_promote_ghost tier_promote_heat \
tier_heat_age_period migrate_batch migrate_emergency_free_hwm \
tier_promote_free_hwm tier_promote_heat_min tier_shadow tier_shadow_pressure \
lru_throttle_hz reclaim_heartbeat flush_period copy_throttle swap_heat_margin"
got=$(comp_run 2 dmradm start "--param=" | sort | tr '\n' ' ')
expect_has "--param= lists every per-target key" 2 "flush_period" \
	dmradm start "--param="
assert_eq "the --param= key set is exactly the 19 per-target keys" \
	"$(printf '%s\n' $PARAMS_FULL | sort | tr '\n' ' ')" "$got"
for hook in tier_debug_copy_slice tier_debug_bdev_dying \
	tier_debug_reclaim_invalidate_fail tier_debug_zone_readonly \
	migrate_debug_cooldown_secs migrate_debug_ghost_cooldown_secs; do
	expect_lacks "--param= excludes the debug hook $hook" 2 "$hook" \
		dmradm start "--param="
done
expect_lacks "--param= is not offered under another operation" 2 "copy_throttle" \
	dmradm format "--param="

# ---------------------------------------------------------------------------
# 4. Device arguments: block devices complete while a slot is open, and
#    no devices are offered once the operation's slots are filled.
# ---------------------------------------------------------------------------

# ---------------------------------------------------------------------------
# 4. Device arguments: block devices complete while a slot is open, and
#    no devices are offered once the operation's slots are filled. The
#    host device list is self-probed so the assertions hold on any box.
# ---------------------------------------------------------------------------

DEV=""
for b in /sys/class/block/*; do
	[ -e "$b" ] || continue
	name=${b##*/}
	[ -e "/dev/$name" ] || continue
	DEV="/dev/$name"
	break
done

if [ -n "$DEV" ]; then
	# First device slot (cword 2): the typed prefix completes.
	expect_has "format offers the first device slot" 2 "$DEV" \
		dmradm format "$DEV"
	# Second device slot (cword 3, one device already given).
	expect_has "format offers the second device slot" 3 "$DEV" \
		dmradm format "$DEV" "$DEV"
	# Both slots filled (cword 4): no further device candidates.
	expect_empty "format offers no device after two filled slots" 4 \
		dmradm format "$DEV" "$DEV" ""
	# Options still complete at that point (not swallowed by devices).
	expect_has "options still complete after the device slots" 4 "--force" \
		dmradm format "$DEV" "$DEV" "--"
else
	skip "device completion" "no block device to probe with"
fi

# help takes no devices (its count is zero, so even a device-like word
# must not produce candidates).
expect_empty "help takes no device argument" 2 dmradm help "/dev/sda"

# ---------------------------------------------------------------------------
# 5. Determinism: repeated runs give identical results (no state leakage).
# ---------------------------------------------------------------------------

a=$(comp_run 1 dmradm "")
b=$(comp_run 1 dmradm "")
assert_eq "repeated completion is deterministic" "$a" "$b"

print_summary "bash completion"
