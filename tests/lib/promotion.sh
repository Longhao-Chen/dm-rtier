# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Shared fixtures for the promotion (SMR -> SSD) suites.
#
# The promotion engine's tests used to live in one 1900-line suite; they are
# split across the t25-promotion-*.sh family, all sourcing this file for the
# parameter pins, the device-pair helpers and the status pollers. Nothing here
# asserts anything: a suite calls promotion_setup <title> first, then its own
# sections, then print_summary <title> last (the section map is in
# tests/README.md).
#
# Layout used by the pair helpers: 512 MiB cache / 64 MiB zones gives 6 usable
# cache zones (2 hold the metadata sets); the 2 GiB SMR contributes 24 data
# zones (21 sequential + 3 conventional). Payload chunks live in the middle
# (2, 3, ...): device probing reads chunk 0 and the last chunk and rotates
# their LRU/heat state.

# ---------------------------------------------------------------------------
# Parameter paths
# ---------------------------------------------------------------------------

HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
ENABLE_P="/sys/module/dm_rtier/parameters/tier_enable"
GHOST_P="/sys/module/dm_rtier/parameters/tier_promote_ghost"
HEAT_P="/sys/module/dm_rtier/parameters/tier_promote_heat"
PERIOD_P="/sys/module/dm_rtier/parameters/tier_heat_age_period"
MIN_P="/sys/module/dm_rtier/parameters/tier_promote_heat_min"
BATCH_P="/sys/module/dm_rtier/parameters/migrate_batch"
SLICE_P="/sys/module/dm_rtier/parameters/tier_debug_copy_slice"
INVAL_P="/sys/module/dm_rtier/parameters/tier_debug_reclaim_invalidate_fail"
READONLY_P="/sys/module/dm_rtier/parameters/tier_debug_zone_readonly"
SHADOW_P="/sys/module/dm_rtier/parameters/tier_shadow"
FREE_HWM_P="/sys/module/dm_rtier/parameters/tier_promote_free_hwm"
COOLDOWN_P="/sys/module/dm_rtier/parameters/migrate_debug_cooldown_secs"
GHOST_COOLDOWN_P="/sys/module/dm_rtier/parameters/migrate_debug_ghost_cooldown_secs"

# The label of the standard (small) device pair every non-large-cache section
# restarts: sections that need the 30-zone cache or a flakey stack build their
# own DM/CACHE/ZDEV and use this one (or not) at will.
DM="${DM_PREFIX}promo"

# Payload chunks (middle chunks only: probes read chunk 0 and the
# last chunk of a fresh device and rotate LRU state).
C2=2
C3=3
C4=4

# The random payload file the data-integrity sections write, demote and
# promote back. It lives here because those sections now sit in different
# suites of the family: each suite refills it with dd before use (a
# previous suite's leftover file would be stale, not wrong, but the
# checksums must come from the same content).
PAYLOAD="$SCRATCH_DIR/promo-payload.bin"

# ---------------------------------------------------------------------------
# Preflight
# ---------------------------------------------------------------------------

# promotion_setup <title> -- banner, environment gates, dmesg marker and the
# global parameter pins. Every pin goes through set_module_param, so the EXIT
# trap restores it; the pins must happen BEFORE the first ctr (the scan work
# arms its timer and the target copies the defaults at ctr time - a runtime
# change only affects the next arming / the next target).
promotion_setup() {
	local title="$1"

	suite_banner "$title"

	if ! is_root; then
		skip "$title tests" "requires root"
		print_summary "$title"; exit 0
	fi
	if [ ! -x "$DMRADM" ]; then
		skip "$title tests" "dmradm not built"
		print_summary "$title"; exit 0
	fi
	if ! have_zloop; then
		skip "$title tests" "zloop unavailable"
		print_summary "$title"; exit 0
	fi

	dmesg_mark

	modprobe dm-rtier >/dev/null 2>&1 || true
	# The aging period must be pinned before the first ctr.
	set_module_param "$PERIOD_P" 2
	set_module_param "$ENABLE_P" 0
	# Shadow pin: the promotion suites assert the promotion mechanics
	# without shadows (the promotion success would otherwise keep the source
	# SMR zone as a shadow and change the free-zone accounting they assert
	# on). The shadow behaviour itself is t26's subject.
	set_module_param "$SHADOW_P" 0
	# Pin the promote mark to the pre-merge value: the gate-closed control
	# (4 of 6 cache zones free = 66%) is below 70, so promotion is refused
	# regardless of the new 30 default.
	set_module_param "$FREE_HWM_P" 70
	# The batch promote path now consumes the per-chunk migration cooldown (a
	# just-demoted chunk is not immediately re-promoted by heat). These suites
	# exercise the promotion MECHANICS (write-heat, -EINTR backoff, swap); the
	# cooldown itself is the subject of t36's batch-冷却面 section. Pin it to
	# 1 s (< the 2 s scan period) so it always expires before the next scan.
	set_module_param "$COOLDOWN_P" 1
	# Ghost cooldown override: the ghost anti-duplicate window is a
	# compile-time 10 s; pin it to 1 s so the "post-cooldown re-trigger"
	# scenarios (the exhausted-attempt cooldown) wait ~2 s instead of 11 s.
	set_module_param "$GHOST_COOLDOWN_P" 1
}

# ---------------------------------------------------------------------------
# Status pollers. They read live state at poll time, so they must be called
# in the parent shell (never inside $(...) or assert_*, which run a subshell).
# ---------------------------------------------------------------------------

# Wait until the free cache zone count reaches (or passes) the goal.
wait_free() {
	local dm="$1" goal="$2" i

	for i in $(seq 1 60); do
		[ "$(cache_free "$dm")" -ge "$goal" ] && return 0
		sleep 1
	done
	return 1
}

# Wait until the named promote counter reaches (or passes) the goal.
wait_promo() {
	local dm="$1" field="$2" goal="$3" i

	for i in $(seq 1 60); do
		[ "$(promote_field "$dm" "$field")" -ge "$goal" ] 2>/dev/null &&
			return 0
		sleep 1
	done
	return 1
}

# Wait until the free sequential zone count reaches (or passes) the
# goal. The source SMR zone of a promotion is only returned to the free
# list by the async flush-first reset worker (rtier_promote_reset_defer),
# so seq_free lags the moved counter by up to a worker round (~1 s on a
# loaded host): an assert right after wait_promo(moved) races that
# worker and flakes. Poll with -ge so an overshoot (a second zone
# freed) returns immediately and the caller's exact assert_eq reports
# it, instead of timing out at 60 s.
wait_seq_free() {
	local dm="$1" goal="$2" i

	for i in $(seq 1 60); do
		[ "$(seq_free "$dm")" -ge "$goal" ] 2>/dev/null && return 0
		sleep 1
	done
	return 1
}

# Wait until the named promote counter is stable for 3 seconds.
wait_promo_stable() {
	local dm="$1" field="$2" i prev cur stable=0

	prev=$(promote_field "$dm" "$field")
	for i in $(seq 1 20); do
		sleep 1
		cur=$(promote_field "$dm" "$field")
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
# Device pair (the standard 512 MiB cache / 2 GiB SMR pair)
# ---------------------------------------------------------------------------

# new_pair/start_pair leave ZDEV, CACHE, ZONE_SECTORS and SMR_ZONES set for
# the caller (SMR_ZONES is the global-zone-id boundary the --dump assertions
# compare against).
new_pair() {
	ZDEV=$(zloop_create 0 2048 64 4) || return 1
	CACHE=$(loop_create promo-cache 512M) || return 1
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	SMR_ZONES=$(( $(blockdev --getsz "$ZDEV") / ZONE_SECTORS ))
}

start_pair() {
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

# ---------------------------------------------------------------------------
# Payload helpers
# ---------------------------------------------------------------------------

# Write a deterministic payload chunk, prove it landed, migrate it to
# the SMR (the gate must already be pinned to 0), and wait until the
# free cache count is back to the layout maximum.
# _demote_chunk <chunk> [payload-file] [aged]
# Write + read back a payload chunk, then reclaim it to the SMR. The
# payload write and readback are O_DIRECT: a buffered 64 MiB write is
# written back as 4K bios and a buffered readback can merge/readahead
# into an unpredictable bio count (thousands of heat bumps, which the u16
# heat keeps far above heat_min for many aging periods); 1 MiB O_DIRECT
# I/O keeps the fixture heat small and deterministic enough for the
# settle below. With "aged"
# (third arg non-empty) a heat-aging settle (11 s = 5 halvings at the
# 2 s scan period) precedes the reclaim so the freshly-written heat
# drops below the (pre-age) heat_min 16 before the batch scan can re-promote a
# just-demoted chunk. Without "aged" the reclaim is event-driven
# (wait_free polls) - the heat-0 (ghost) sections do not need the aging
# and skip the settle.
_demote_chunk() {
	local chunk="$1" payload="${2:-}" aged="${3:-}" mb

	mb=$((chunk * 64))

	if [ -n "$payload" ]; then
		dd if="$payload" of="/dev/mapper/$DM" bs=1M count=64 \
			seek="$mb" oflag=direct conv=fsync status=none || return 1
		dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$mb" \
			iflag=direct status=none || return 1
	else
		dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=64 \
			seek="$mb" oflag=direct conv=fsync status=none || return 1
		dd if="/dev/mapper/$DM" of=/dev/null bs=1M count=64 skip="$mb" \
			iflag=direct status=none || return 1
	fi
	[ -n "$aged" ] && sleep 11
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	wait_free "$DM" 6 || return 1
	return 0
}

# demote_chunk <chunk> [payload-file]: event-driven demote (no aging).
demote_chunk() {
	_demote_chunk "$1" "${2:-}" ""
}

# demote_chunk_aged <chunk> [payload-file]: demote with a heat-aging
# settle before the reclaim (heat-1 batch/swap sections).
demote_chunk_aged() {
	_demote_chunk "$1" "${2:-}" "aged"
}

# One 4K read bio at the chunk start of the default device: exactly
# one promotion submit (a 64 MiB dd read is 64 bios whose arrival may
# straddle a cooldown window, which breaks "submits == 1" assertions).
read_chunk4k() {
	local dm="$1" chunk="$2"

	dd if="/dev/mapper/$dm" of=/dev/null bs=4K count=1 \
		skip=$((chunk * 16384)) status=none
}

# ---------------------------------------------------------------------------
# On-disk mapping inspection (offline, after --stop)
# ---------------------------------------------------------------------------

# map_ids <cache_dev> <chunk> -- "dzone bzone" of the chunk from the
# primary mapping block (block 1; entries are 8 bytes, little endian).
map_ids() {
	python3 - "$1" "$2" <<'PY'
import os, struct, sys
BLK = 4096
fd = os.open(sys.argv[1], os.O_RDONLY)
try:
    mb = os.pread(fd, BLK, BLK)
    d, b = struct.unpack_from('<II', mb, int(sys.argv[2]) * 8)
    print(d, b)
finally:
    os.close(fd)
PY
}
UNMAPPED_ID=4294967295

# map_refs <cache_dev> <zone_id> -- how many chunk entries in the primary
# mapping block reference the zone as data or buffer zone.
map_refs() {
	python3 - "$1" "$2" <<'PY'
import os, struct, sys
BLK = 4096
zid = int(sys.argv[2])
fd = os.open(sys.argv[1], os.O_RDONLY)
try:
    mb = os.pread(fd, BLK, BLK)
    n = 0
    for off in range(0, BLK, 8):
        d, b = struct.unpack_from('<II', mb, off)
        if d == zid or b == zid:
            n += 1
    print(n)
finally:
    os.close(fd)
PY
}
