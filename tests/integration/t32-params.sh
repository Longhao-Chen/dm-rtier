#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Per-target parameters: the 16 behaviour/tuning parameters
# are per-target, configured at ctr via the table (--start --param=...)
# and at runtime via "dmsetup message ... param <name> <value>". This
# suite exercises the two config channels, the rejections, the reload
# fallback, the per-target independence and the --status/--dump
# observability split (effective values vs module defaults).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "per-target parameters"

if ! is_root; then
	skip "per-target parameters" "requires root"; print_summary "per-target parameters"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "per-target parameters" "dmradm not built"; print_summary "per-target parameters"; exit 0
fi
if ! have_zloop; then
	skip "per-target parameters" "zloop unavailable"; print_summary "per-target parameters"; exit 0
fi

dmesg_mark

HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
ENABLE_P="/sys/module/dm_rtier/parameters/tier_enable"

# One per-target effective value straight from the kernel status "param"
# segment (dmsetup status), the independent truth source.
param_field() {
	local dm="$1" name="$2"
	dmsetup status "$dm" 2>/dev/null | grep -oP "param .*\b$name \K[0-9]+"
}

# One value from the tool's --status "module params" line (effective).
status_field() {
	local cache="$1" zdev="$2" name="$3"
	"$DMRADM" --status "$cache" "$zdev" --legacy 2>/dev/null | \
		grep -oP "$name=\K[^ ]+" | head -1
}

# One value from the tool's --status --json module_params object.
status_json_field() {
	local cache="$1" zdev="$2" name="$3"
	"$DMRADM" --status "$cache" "$zdev" --json 2>/dev/null | \
		grep -oP '"'"$name"'": "[^"]*"' | head -1 | \
		sed -E 's/^[^"]*"([^"]*)": "([^"]*)"/\2/'
}

# One value from the tool's --dump (offline, module defaults).
dump_field() {
	local cache="$1" zdev="$2" name="$3"
	"$DMRADM" --dump "$cache" "$zdev" 2>/dev/null | \
		grep -oP "$name=\K[^ ]+" | head -1
}

# ---------------------------------------------------------------------------
# 1. Two instances coexist and keep independent parameter copies
# ---------------------------------------------------------------------------

Z1=$(zloop_create 0 1024 64 4) || { fail "create zoned device A"; exit 1; }
C1=$(loop_create params-cache-a 512M) || { fail "create cache device A"; exit 1; }
Z2=$(zloop_create 1 1024 64 4) || { fail "create zoned device B"; exit 1; }
C2=$(loop_create params-cache-b 512M) || { fail "create cache device B"; exit 1; }
DMA="${DM_PREFIX}pa"
DMB="${DM_PREFIX}pb"

assert_true "format target A" \
	"$DMRADM" --format "$C1" "$Z1" --force --label="$DMA"
assert_true "format target B" \
	"$DMRADM" --format "$C2" "$Z2" --force --label="$DMB"
assert_true "start target A" "$DMRADM" --start "$C1" "$Z1"
track_dm "$DMA"
assert_true "start target B" "$DMRADM" --start "$C2" "$Z2"
track_dm "$DMB"

assert_eq "both targets start at the default hwm" "20" \
	"$(param_field "$DMA" reclaim_cache_free_hwm)"
assert_eq "both targets start at the default hwm" "20" \
	"$(param_field "$DMB" reclaim_cache_free_hwm)"
assert_eq "default heat period" "400" \
	"$(param_field "$DMA" tier_heat_age_period)"
assert_eq "default heat min" "16" \
	"$(param_field "$DMA" tier_promote_heat_min)"

set_target_param "$DMA" reclaim_cache_free_hwm 70
assert_eq "the message reaches only target A" "70" \
	"$(param_field "$DMA" reclaim_cache_free_hwm)"
assert_eq "target B keeps its own copy" "20" \
	"$(param_field "$DMB" reclaim_cache_free_hwm)"

# reclaim_heartbeat: same per-target independence.
assert_eq "both targets start at the default heartbeat" "10" \
	"$(param_field "$DMA" reclaim_heartbeat)"
assert_eq "both targets start at the default heartbeat" "10" \
	"$(param_field "$DMB" reclaim_heartbeat)"

set_target_param "$DMA" reclaim_heartbeat 30
assert_eq "the heartbeat message reaches only target A" "30" \
	"$(param_field "$DMA" reclaim_heartbeat)"
assert_eq "target B keeps its own heartbeat" "10" \
	"$(param_field "$DMB" reclaim_heartbeat)"

# flush_period / copy_throttle: same per-target independence.
assert_eq "both targets start at the default flush period" "10" \
	"$(param_field "$DMA" flush_period)"
set_target_param "$DMA" flush_period 30
assert_eq "the flush-period message reaches only target A" "30" \
	"$(param_field "$DMA" flush_period)"
assert_eq "target B keeps its own flush period" "10" \
	"$(param_field "$DMB" flush_period)"
set_target_param "$DMA" copy_throttle 50
assert_eq "the copy-throttle message reaches only target A" "50" \
	"$(param_field "$DMA" copy_throttle)"
assert_eq "target B keeps its own copy throttle" "90" \
	"$(param_field "$DMB" copy_throttle)"
set_target_param "$DMA" swap_heat_margin 100
assert_eq "the swap-margin message reaches only target A" "100" \
	"$(param_field "$DMA" swap_heat_margin)"
assert_eq "target B keeps its own swap margin" "0" \
	"$(param_field "$DMB" swap_heat_margin)"
set_target_param "$DMA" swap_heat_margin 70000
assert_eq "the swap margin clamps to 65535" "65535" \
	"$(param_field "$DMA" swap_heat_margin)"
set_target_param "$DMA" swap_heat_margin 0
assert_eq "the swap margin resets to the default veto" "0" \
	"$(param_field "$DMA" swap_heat_margin)"
set_target_param "$DMA" tier_promote_heat_min 65535
assert_eq "heat-min accepts the max pre-age threshold" "65535" \
	"$(param_field "$DMA" tier_promote_heat_min)"
set_target_param "$DMA" tier_promote_heat_min 65536
assert_eq "heat-min accepts the disable boundary without clamping" "65536" \
	"$(param_field "$DMA" tier_promote_heat_min)"

cleanup_tracked

# ---------------------------------------------------------------------------
# 2. ctr table parameter (--start --param=...): override, fallback,
#    unknown key and malformed value rejection
# ---------------------------------------------------------------------------

ZDEV=$(zloop_create 0 1024 64 4) || { fail "create zoned device"; exit 1; }
CACHE=$(loop_create params-cache 512M) || { fail "create cache device"; exit 1; }
DM="${DM_PREFIX}par"

assert_true "format" "$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"

assert_true "start with a ctr override" \
	"$DMRADM" --start "$CACHE" "$ZDEV" \
	--param=reclaim_cache_free_hwm=70 --param=reclaim_heartbeat=30 \
	--param=flush_period=30 --param=copy_throttle=50 \
	--param=swap_heat_margin=80
track_dm "$DM"
assert_eq "the ctr override takes effect" "70" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"
assert_eq "the heartbeat ctr override takes effect" "30" \
	"$(param_field "$DM" reclaim_heartbeat)"
assert_eq "the flush-period ctr override takes effect" "30" \
	"$(param_field "$DM" flush_period)"
assert_eq "the copy-throttle ctr override takes effect" "50" \
	"$(param_field "$DM" copy_throttle)"
assert_eq "the swap-margin ctr override takes effect" "80" \
	"$(param_field "$DM" swap_heat_margin)"
assert_contains "the table round-trips the override" \
	"$(dmsetup table "$DM")" "reclaim_cache_free_hwm=70"
assert_contains "the table round-trips the heartbeat override" \
	"$(dmsetup table "$DM")" "reclaim_heartbeat=30"
assert_contains "the table round-trips the flush-period override" \
	"$(dmsetup table "$DM")" "flush_period=30"
assert_contains "the table round-trips the copy-throttle override" \
	"$(dmsetup table "$DM")" "copy_throttle=50"
assert_contains "the table round-trips the swap-margin override" \
	"$(dmsetup table "$DM")" "swap_heat_margin=80"
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# Old 2-arg table: no overrides, all module defaults.
assert_true "start with the old two-argument table" \
	"$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
assert_eq "the two-argument table falls back to the default" "20" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"
dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# Unknown key / malformed value / missing '=' must be rejected cleanly.
out=$("$DMRADM" --start "$CACHE" "$ZDEV" --param=no_such_key=1 2>&1); rc=$?
assert_ne "an unknown parameter key is rejected" "0" "$rc"
out=$("$DMRADM" --start "$CACHE" "$ZDEV" --param=reclaim_cache_free_hwm=xyz 2>&1); rc=$?
assert_ne "a malformed parameter value is rejected" "0" "$rc"
out=$("$DMRADM" --start "$CACHE" "$ZDEV" --param=bogus 2>&1); rc=$?
assert_ne "a parameter without '=' is rejected" "0" "$rc"
assert_no_kernel_oops "rejections do not fault the kernel"

# ---------------------------------------------------------------------------
# 3. Runtime message round-trip and rejection
# ---------------------------------------------------------------------------

assert_true "start for the message round-trip" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"
assert_eq "message changes the value" "0" \
	"$(dmsetup message "$DM" 0 param reclaim_cache_free_hwm 70 2>&1; echo $?)"
assert_eq "the runtime value is visible" "70" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"

assert_ne "an unknown message name is rejected" "0" \
	"$(dmsetup message "$DM" 0 param no_such_key 1 2>&1; echo $?)"
assert_ne "a malformed message value is rejected" "0" \
	"$(dmsetup message "$DM" 0 param reclaim_cache_free_hwm xyz 2>&1; echo $?)"

# tier_enable round-trip (a switch, exercises the 0/1 path).
set_target_param "$DM" tier_enable 0
assert_eq "tier_enable turns off through the message channel" "0" \
	"$(param_field "$DM" tier_enable)"
set_target_param "$DM" tier_enable 1
assert_eq "tier_enable turns back on" "1" \
	"$(param_field "$DM" tier_enable)"

# ---------------------------------------------------------------------------
# 4. Reload fallback: message changes are volatile, the ctr overrides
#    (or the module defaults) win on reload
# ---------------------------------------------------------------------------

dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
assert_true "start with a ctr override for the reload test" \
	"$DMRADM" --start "$CACHE" "$ZDEV" --param=reclaim_cache_free_hwm=50
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 70
assert_eq "message overrides the ctr value" "70" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"

# Reload with the same table (echoed by dmsetup table): back to 50.
TABLE=$(dmsetup table "$DM")
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup reload "$DM" --table "$TABLE" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1
assert_eq "reload reverts the message change to the ctr override" "50" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"

# Reload with the plain table (no overrides): back to the module default.
TABLE=$(dmsetup table "$DM" | awk '{print "0 "$2" rtier "$4" "$5}')
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup reload "$DM" --table "$TABLE" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1
assert_eq "reload without overrides reverts to the module default" "20" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"

# ---------------------------------------------------------------------------
# 5. Observability split: --status reports the effective value,
#    --dump reports the module default; human and JSON agree
# ---------------------------------------------------------------------------

dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()
assert_true "start with a ctr override for the observability test" \
	"$DMRADM" --start "$CACHE" "$ZDEV" --param=reclaim_cache_free_hwm=70
track_dm "$DM"

assert_eq "dmsetup status reports the effective value" "70" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"
assert_eq "--status human reports the effective value" "70" \
	"$(status_field "$CACHE" "$ZDEV" reclaim_cache_free_hwm)"
assert_eq "--status --json reports the effective value" "70" \
	"$(status_json_field "$CACHE" "$ZDEV" reclaim_cache_free_hwm)"
assert_eq "--dump reports the module default, not the effective value" "20" \
	"$(dump_field "$CACHE" "$ZDEV" reclaim_cache_free_hwm)"
assert_contains "--dump labels the values as defaults" \
	"$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>&1)" "module params (defaults)"

# The four debug hooks are global: --status keeps reading sysfs and
# does not fold them into the param segment.
assert_eq "the debug copy-slice hook still reads sysfs" \
	"$(cat /sys/module/dm_rtier/parameters/tier_debug_copy_slice 2>/dev/null)" \
	"$(status_field "$CACHE" "$ZDEV" tier_debug_copy_slice)"

# ---------------------------------------------------------------------------
# 6. Setter normalization: the param segment reports the effective
#    (clamped) value, not the raw over-range input
# ---------------------------------------------------------------------------

set_target_param "$DM" reclaim_cache_free_hwm 150
assert_eq "hwm 150 clamps to 100 in the param segment" "100" \
	"$(param_field "$DM" reclaim_cache_free_hwm)"
set_target_param "$DM" tier_heat_age_period 0
assert_eq "heat period 0 clamps to 1 in the param segment" "1" \
	"$(param_field "$DM" tier_heat_age_period)"
set_target_param "$DM" migrate_batch 0
assert_eq "batch 0 clamps to 1 in the param segment" "1" \
	"$(param_field "$DM" migrate_batch)"
set_target_param "$DM" tier_shadow_pressure 150
assert_eq "shadow pressure 150 clamps to 100" "100" \
	"$(param_field "$DM" tier_shadow_pressure)"
set_target_param "$DM" tier_promote_free_hwm 150
assert_eq "promote hwm 150 clamps to 100" "100" \
	"$(param_field "$DM" tier_promote_free_hwm)"
set_target_param "$DM" reclaim_heartbeat 0
assert_eq "heartbeat 0 clamps to 1 in the param segment" "1" \
	"$(param_field "$DM" reclaim_heartbeat)"
set_target_param "$DM" reclaim_heartbeat 3601
assert_eq "heartbeat 3601 clamps to 3600 in the param segment" "3600" \
	"$(param_field "$DM" reclaim_heartbeat)"
set_target_param "$DM" flush_period 0
assert_eq "flush period 0 clamps to 1 in the param segment" "1" \
	"$(param_field "$DM" flush_period)"
set_target_param "$DM" flush_period 3601
assert_eq "flush period 3601 clamps to 3600 in the param segment" "3600" \
	"$(param_field "$DM" flush_period)"
set_target_param "$DM" copy_throttle 0
assert_eq "copy throttle 0 clamps to 1 in the param segment" "1" \
	"$(param_field "$DM" copy_throttle)"
set_target_param "$DM" copy_throttle 101
assert_eq "copy throttle 101 clamps to 100 in the param segment" "100" \
	"$(param_field "$DM" copy_throttle)"

dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# ---------------------------------------------------------------------------
# 7. Master-switch drain: tier_enable=0 lazily drains a held shadow on
#    the next scan period (message does not drain eagerly)
# ---------------------------------------------------------------------------

assert_true "format for the drain test" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start with a short scan period for the drain test" \
	"$DMRADM" --start "$CACHE" "$ZDEV" --param=tier_heat_age_period=2
track_dm "$DM"
set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0
set_target_param "$DM" tier_shadow 1

# Demote chunk 2 to the SMR, then promote it back (a held shadow).
C2=2
dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 30); do
	[ "$(cache_free "$DM")" -ge "$(cache_total "$DM")" ] && break
	sleep 1
done
set_target_param "$DM" reclaim_cache_free_hwm 60
dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=1 skip=$((C2 * 16384)) \
	status=none
for _i in $(seq 1 90); do
	[ "$(shadow_field "$DM" held)" -ge 1 ] 2>/dev/null && break
	sleep 1
done
assert_eq "the shadow is held before the master-switch drain" "1" \
	"$(shadow_field "$DM" held)"

# tier_enable=0 drains lazily on the next 2s scan period.
set_target_param "$DM" tier_enable 0
for _i in $(seq 1 30); do
	[ "$(shadow_field "$DM" held)" = "0" ] 2>/dev/null && break
	sleep 1
done
assert_eq "tier_enable=0 drains the held shadow" "0" \
	"$(shadow_field "$DM" held)"

dmsetup remove "$DM" >/dev/null 2>&1
CREATED_DM=()

# ---------------------------------------------------------------------------
# 8. Heat period re-arm: changing tier_heat_age_period does not disturb
#    the current arming (the scan still fires on the old period)
# ---------------------------------------------------------------------------

assert_true "format for the re-arm test" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start with a short scan period for the re-arm test" \
	"$DMRADM" --start "$CACHE" "$ZDEV" \
	--param=tier_heat_age_period=2 --param=tier_enable=1
track_dm "$DM"

for _i in $(seq 1 20); do
	[ "$(promote_field "$DM" scans)" -ge 2 ] 2>/dev/null && break
	sleep 1
done
assert_true "the scan runs on the short period" \
	[ "$(promote_field "$DM" scans)" -ge 2 ]
s1=$(promote_field "$DM" scans)

# Lengthen the period: the current 2s arming is unaffected and fires at
# least once more; the param segment reflects the new value.
set_target_param "$DM" tier_heat_age_period 3600
for _i in $(seq 1 10); do
	[ "$(promote_field "$DM" scans)" -gt "$s1" ] 2>/dev/null && break
	sleep 1
done
assert_true "the current arming is not disturbed by the period change" \
	[ "$(promote_field "$DM" scans)" -gt "$s1" ]
assert_eq "the param segment reports the new period" "3600" \
	"$(param_field "$DM" tier_heat_age_period)"

cleanup_tracked
assert_no_kernel_oops "per-target parameter tests do not fault the kernel"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "per-target parameters"
