#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Bio hot path (stage 19): the D1 inline READ fast path with
# preflight bitmap pinning and lossless hand-over to the chunk worker.
#
# The fast path processes a READ bio inline in the submitter context
# when its chunk has no work in flight and all bitmap blocks the read
# can touch are already in the metadata cache (preflight pins); any
# miss hands the bio to the worker untouched (defer exit). The suite
# verifies, in order:
#
#   1. the deadlock regression (stage 19 section 1.6): fresh target,
#      cold metadata cache, dd write + read, shadow switch both
#      states, all timeout-wrapped - a hang is a red;
#   2. the empty sequential zone defer field (P6 guard / defer exit
#      1): discard a migrated chunk to weight 0, remount with cold
#      bitmaps, read inline - either defer path is legal, the field
#      asserts "no hang + correct zeros + refcnt 0";
#   3. fast/slow/defer mixed correctness: warm then concurrent reads
#      and same-chunk concurrent writes, per-block data roundtrip,
#      status counters fast>0 slow>0 and defer converges to 0;
#   4. cold hand-over via cache eviction: a big layout sweeps the
#      target chunk's bitmap out of the metadata cache, the next
#      inline read defers and replays with correct data (no canary
#      WARN);
#   5. the range-law field: 256 MiB zones (two bitmap blocks per
#      zone), a fully valid chunk read inline must pin both blocks
#      (defer stays 0, data exact);
#   9. reclaim concurrency: migration load with concurrent inline
#      reads, data integrity;
#   9b. write defer under reclaim: a write to a chunk whose cache zone
#      is being demoted must defer (defer-write > 0) instead of sleeping
#      the submitter thread in rtier_wait_for_reclaim (copy_throttle
#      widens the demotion window);
#   10. suspend/resume storm with concurrent I/O;
#   11. the three-piece invariant on every error path (no oops,
#       refcnt 0, clean remove).
#
# Sections 6/7/8 (shadow write invalidation P2, bzone allocation P5,
# discard shadow mirror P4) belong to the D2 write/discard fast path
# and are added with that stage.
#
# Field discipline (t24/t25/t26): middle chunks only (udev probes
# read the first and last chunk and rotate LRU state), every
# module-parameter pin goes through set_module_param at the top level
# (never in a subshell), every risky I/O is timeout-wrapped so a hang
# turns into a failed assertion instead of a stuck suite, and the
# leak signal is the module refcount (a hung inline wait leaks it,
# see the stage 19 incident record).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "bio hot path"

if ! is_root; then
	skip "bio hot path" "requires root"; print_summary "bio hot path"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "bio hot path" "dmradm not built"; print_summary "bio hot path"; exit 0
fi
if ! have_zloop; then
	skip "bio hot path" "zloop unavailable"; print_summary "bio hot path"; exit 0
fi
if ! have_cmd fio; then
	skip "bio hot path" "fio unavailable"; print_summary "bio hot path"; exit 0
fi

DM="${DM_PREFIX}hotpath"

HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
SHADOW_P="/sys/module/dm_rtier/parameters/tier_shadow"

# Middle chunks only: udev probes read chunk 0 and the last chunk.
C2=2
C3=3
C4=4

dmesg_mark

# ---------------------------------------------------------------------------
# Prologue: pin the reclaim gate to 0 for the migration fields and the
# shadow switch for the deadlock-regression two states. Both are
# restored by the common EXIT trap.
# ---------------------------------------------------------------------------

modprobe dm-rtier >/dev/null 2>&1 || true
set_module_param "$HWM_P" 0

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Standard pair: 2 GiB zloop (32 x 64 MiB zones, 4 conventional) +
# <size> loop cache.
new_pair() {
	ZDEV=$(zloop_create 0 2048 64 4) || return 1
	CACHE=$(loop_create hotpath-cache "${1:-512M}") || return 1
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	ZONE_BLOCKS=$((ZONE_SECTORS / 8))
	SMR_ZONES=$(( $(blockdev --getsz "$ZDEV") / ZONE_SECTORS ))
}

start_pair() {
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

# Remount without reformatting: the on-disk map (and the cleared
# bitmap) must survive the remove/start cycle.
start_only() {
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

stop_pair() {
	timeout 60 dmsetup remove "$DM" >/dev/null 2>&1 || return 1
	return 0
}

# Wait until a shell condition (evaluated in the current shell, so
# suite functions like cache_free are visible) holds.
wait_until() {
	local what="$1" cond="$2" i

	for i in $(seq 1 60); do
		eval "$cond" >/dev/null 2>&1 && return 0
		sleep 1
	done
	return 1
}

# The leak signal: a hung inline wait (or a refcount bug) leaves the
# module referenced forever; a clean suite always returns to 0.
assert_clean() {
	assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0
}

# ---------------------------------------------------------------------------
# 1. Deadlock regression (the stage 19 section 1.6 field, head
# assertion). Fresh target, cold metadata cache: the first dd write
# goes through the worker (a cold bitmap read inside the worker is
# legal), the following read goes inline against the now-warm bitmap.
# Run with the shadow switch in both states. Every step is
# timeout-wrapped so the first-version deadlock (two D-state tasks,
# hung dmsetup remove, refcnt 1) turns into a plain red instead of a
# stuck suite.
# ---------------------------------------------------------------------------

printf '\n== 1. deadlock regression ==\n'

for shadow_state in 0 1; do
	set_module_param "$SHADOW_P" "$shadow_state"
	new_pair || fail "device setup"
	start_pair || fail "format + start"

	timeout 90 dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=2048 \
		conv=fsync status=none
	assert_true "cold-cache write completes (shadow=$shadow_state)" \
		[ $? -eq 0 ]

	timeout 90 dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=2048 \
		status=none
	assert_true "warm read completes (shadow=$shadow_state)" [ $? -eq 0 ]

	timeout 90 dd if="/dev/mapper/$DM" of=/dev/null bs=4K count=2048 \
		iflag=direct status=none
	assert_true "warm direct read completes (shadow=$shadow_state)" \
		[ $? -eq 0 ]

	# Buffered read (mpage_readahead shape): the readahead window
	# drives additional inline reads against adjacent blocks.
	timeout 90 dd if="/dev/mapper/$DM" of=/dev/null bs=128K count=16 \
		status=none
	assert_true "readahead read completes (shadow=$shadow_state)" \
		[ $? -eq 0 ]

	f=$(biopath_field "$DM" fast)
	s=$(biopath_field "$DM" slow)
	assert_true "fast counter counted inline reads (shadow=$shadow_state)" \
		[ -n "$f" ]
	assert_true "the inline read count is positive (shadow=$shadow_state)" \
		[ "$f" -gt 0 ]
	assert_true "slow counter counted worker writes (shadow=$shadow_state)" \
		[ -n "$s" ]
	assert_true "the worker write count is positive (shadow=$shadow_state)" \
		[ "$s" -gt 0 ]

	stop_pair || fail "clean remove (shadow=$shadow_state)"
	assert_no_kernel_oops "no kernel fault (shadow=$shadow_state)"
	assert_clean
	cleanup_tracked
done

# ---------------------------------------------------------------------------
# 2. Empty sequential zone defer field (P6 guard, defer exit 1).
# Migrate a chunk to the SMR, discard it to weight 0 (still mapped,
# wp > 0), remount so the bitmaps are cold, then read
# it inline: P6 must intercept (defer exit 1) or, without P6, the cold
# pins miss must take defer exit 2 - both are legal; the field only
# asserts no hang + correct zeros + refcnt 0.
# ---------------------------------------------------------------------------

printf '\n== 2. empty sequential zone inline read (P6 guard) ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

mb=$((C2 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-fill.bin" \
	bs=1M count=64 status=none || fail "payload"
timeout 120 dd if="$SCRATCH_DIR/hotpath-fill.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill chunk"
timeout 120 dd if="/dev/mapper/$DM" of=/dev/null bs=1M skip="$mb" \
	count=64 status=none || fail "readback"

reclaim_settle "$DM" 90 || fail "migration settle"
assert_true "chunk migrated to the SMR" \
	[ "$(cache_free "$DM")" -ge 6 ]

# Discard the whole chunk: the zone stays mapped with wp > 0 and
# weight 0.
timeout 60 blkdiscard -o "$((mb * 1024 * 1024))" -l 64M \
	"/dev/mapper/$DM" 2>/dev/null || fail "discard"

# Remount without reformatting: the on-disk map and the cleared
# bitmap must survive the remove/start cycle, so the chunk is still
# mapped with weight 0 when the inline read arrives.
#
# With the gate off (module pin 0 at the top of this suite)
# the reclaim worker now releases a discard-emptied sequential zone
# promptly, and it is queued at delay 0 on ctr - the empty mapped zone
# would not survive to the read. Close the gate BEFORE the remount so
# the new target is born gate-closed (cache is fully free here, so
# reclaim idles and the empty zone persists, keeping the P6-guard
# field observable). Restored to 0 right after the reads; both changes
# go through set_module_param (LIFO-restored on exit, abort-safe).
stop_pair || fail "remove after discard"
set_module_param "$HWM_P" 20
start_only || fail "remount"

d0=$(biopath_field "$DM" defer)
[ -z "$d0" ] && d0=0
timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-zero.bin" \
	bs=4K skip=$((mb * 256 + 8)) count=8 status=none
assert_true "read of the empty zone completes" [ $? -eq 0 ]
d1=$(biopath_field "$DM" defer)
[ -z "$d1" ] && d1=0
assert_true "the inline read deferred (P6 or cold pins)" \
	[ "$d1" -gt "$d0" ]
cmp "$SCRATCH_DIR/hotpath-zero.bin" \
	<(dd if=/dev/zero bs=4K count=8 status=none)
assert_true "the discarded blocks read as zeros" [ $? -eq 0 ]

# Second read: the worker warmed the bitmap, and with P6 the zone is
# still weight 0, so this must defer again - never hang.
timeout 60 dd if="/dev/mapper/$DM" of=/dev/null bs=4K \
	skip=$((mb * 256 + 8)) count=8 status=none
assert_true "warm empty-zone read completes" [ $? -eq 0 ]

assert_no_kernel_oops "no kernel fault on the empty zone field"
# Reopen the gate for the rest of the suite (see the remount comment).
set_module_param "$HWM_P" 0
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

# ---------------------------------------------------------------------------
# 2b. Deferred-read activation unwind (variant 11 discriminator). The
# boundary probe in section 5 defers via the pins miss (defer exit 2):
# the unwind must clear bioctx->zone and release BOTH activations. A
# leaked activation keeps the zone active forever, so reclaim can
# never migrate it - the settle below must return the cache to the
# layout maximum. This field lives inside the section-5 layout
# session (the 256 MiB zones provide the never-loaded second bitmap
# block that a remount no longer leaves cold: the mount preloads the
# bitmaps of every mapped zone, and with the release-time shrink
# removed they stay cached).
# ---------------------------------------------------------------------------

printf '\n== 2b. deferred-read activation unwind (boundary field) ==\n'

if have_nullblk; then
	CACHE=$(loop_create hotpath-u256-cache 4G) || fail "cache"
	ZDEV=$(nullblk_create "${DM_PREFIX}u256" 4096 256 2) || fail "smr"
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")

	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || fail "format"
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
	track_dm "$DM"

	# Write only the tail of the first bitmap block of chunk 1:
	# the second bitmap block is never loaded (the mount happened
	# before the write), so the read below misses the pins and takes
	# defer exit 2 with the full unwind.
	mb2=$((1 * 256))
	timeout 300 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-u.bin" \
		bs=4K count=18 status=none || fail "payload"
	timeout 300 dd if="$SCRATCH_DIR/hotpath-u.bin" of="/dev/mapper/$DM" \
		bs=4K seek=$((mb2 * 256 + 32750)) count=18 conv=fsync \
		status=none || fail "fill"
	d0=$(biopath_field "$DM" defer)
	[ -z "$d0" ] && d0=0
	timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-u.read" \
		bs=4K skip=$((mb2 * 256 + 32767)) count=1 iflag=direct \
		status=none
	assert_true "cold boundary read completes" [ $? -eq 0 ]
	d1=$(biopath_field "$DM" defer)
	[ -z "$d1" ] && d1=0
	assert_true "boundary read deferred (pins miss)" [ "$d1" -gt "$d0" ]
	dd if="$SCRATCH_DIR/hotpath-u.bin" of="$SCRATCH_DIR/hotpath-u.c" \
		bs=4K skip=17 count=1 status=none
	cmp "$SCRATCH_DIR/hotpath-u.c" "$SCRATCH_DIR/hotpath-u.read"
	assert_true "boundary read data exact" [ $? -eq 0 ]

	# The unwind must leave the zone reclaimable: settle back to the
	# layout maximum (a leaked activation would pin the zone
	# forever).
	reclaim_settle "$DM" 120 || fail "settle after defer"
	assert_true "deferred zone still reclaimable (no activation leak)" \
		[ "$(cache_free "$DM")" -ge 14 ]

	assert_no_kernel_oops "no kernel fault on the unwind field"
	stop_pair || fail "clean remove"
	assert_clean
	cleanup_tracked
else
	skip "deferred-read activation unwind" "null_blk unavailable"
fi

# ---------------------------------------------------------------------------
# 3. fast/slow/defer mixed correctness: warm a chunk, then run
# concurrent readers over it (inline) and concurrent same-chunk
# writers to different blocks (worker + inline-period queuing), and
# verify every block byte-exact. defer must converge to 0 once the
# bitmaps are warm.
# ---------------------------------------------------------------------------

printf '\n== 3. fast/slow/defer mixed correctness ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

# Fill chunk 2 with a known pattern and warm it.
mb=$((C2 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-pattern.bin" \
	bs=1M count=64 status=none || fail "pattern"
timeout 120 dd if="$SCRATCH_DIR/hotpath-pattern.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill"

d0=$(biopath_field "$DM" defer)
[ -z "$d0" ] && d0=0
f0=$(biopath_field "$DM" fast)
[ -z "$f0" ] && f0=0

# Warm read: the bitmap was loaded by the fill writes, so no defer is
# expected; two passes prove the convergence. The weight-sum must be
# identical before and after: the lock-free put skip must not touch
# any bitmap or weight accounting.
wsum0=$(dmsetup status "$DM" 2>/dev/null | grep -oP 'weight-sum \K[0-9]+')
timeout 60 dd if="/dev/mapper/$DM" of=/dev/null bs=4K skip=$((mb * 256)) \
	count=16 iflag=direct status=none || fail "warm read"
timeout 60 dd if="/dev/mapper/$DM" of=/dev/null bs=4K skip=$((mb * 256)) \
	count=16 iflag=direct status=none || fail "warm read 2"
wsum1=$(dmsetup status "$DM" 2>/dev/null | grep -oP 'weight-sum \K[0-9]+')
assert_true "the lock-free put weight-sum is present (before)" [ -n "$wsum0" ]
assert_true "the lock-free put weight-sum is present (after)" [ -n "$wsum1" ]
assert_true "weight-sum unchanged across the lock-free put skip" \
	[ "$wsum0" = "$wsum1" ]

f1=$(biopath_field "$DM" fast)
d1=$(biopath_field "$DM" defer)
assert_true "warm reads went inline" [ "$f1" -gt "$f0" ]
assert_true "no new defers on the warm chunk" [ "$d1" -eq "$d0" ]

# Concurrent readers: same-chunk 4K reads from 8 processes, forcing
# the chunk-lock lookup and the per-bio bookkeeping under contention.
for i in 1 2 3 4 5 6 7 8; do
	timeout 90 dd if="/dev/mapper/$DM" of="/dev/null" bs=4K \
		skip=$((mb * 256 + i * 4096)) count=1 iflag=direct \
		status=none &
done
wait
assert_true "concurrent reads complete" [ $? -eq 0 ]

# Concurrent same-chunk writers to different blocks: the writes take
# the worker path (D1), the per-chunk serialization must keep every
# block intact.
for i in 1 2 3 4 5 6; do
	dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-w$i.bin" bs=4K \
		count=1 status=none || fail "w$i payload"
done
for i in 1 2 3 4 5 6; do
	timeout 90 dd if="$SCRATCH_DIR/hotpath-w$i.bin" of="/dev/mapper/$DM" \
		bs=4K seek=$((mb * 256 + 1000 + i)) count=1 conv=fsync \
		status=none &
done
wait
assert_true "concurrent writes complete" [ $? -eq 0 ]
for i in 1 2 3 4 5 6; do
	timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-w$i.read" \
		bs=4K skip=$((mb * 256 + 1000 + i)) count=1 iflag=direct \
		status=none || fail "w$i read"
	cmp "$SCRATCH_DIR/hotpath-w$i.bin" "$SCRATCH_DIR/hotpath-w$i.read"
	assert_true "concurrent write block $i intact" [ $? -eq 0 ]
done

s=$(biopath_field "$DM" slow)
assert_true "the slow counter is present" [ -n "$s" ]
assert_true "the slow counter counted the worker writes" [ "$s" -gt 0 ]

# Per-chunk serialization discriminator (variant 1): a partially
# written SMR chunk, then TWO aligned writes at the write pointer
# issued back-to-back from one io_submit (fio iodepth 2, sequential
# 8K at the wp offset). With the INLINE marker protocol intact the
# second bio queues behind the inline first one and lands at the next
# block (both pattern blocks verify). With the protocol broken the
# worker processes the queued bio in parallel: both writers pass the
# wp check at the same offset, one write is lost and the second
# block still holds the pre-fill data - the pattern verify fails.
mb4=$((C4 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-seq.bin" \
	bs=1M count=32 status=none || fail "seq payload"
timeout 120 dd if="$SCRATCH_DIR/hotpath-seq.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb4" count=32 conv=fsync status=none || fail "seq fill"
reclaim_settle "$DM" 90 || fail "seq migration settle"
timeout 60 fio --name=wp --filename="/dev/mapper/$DM" --rw=write \
	--bs=4K --iodepth=2 --ioengine=libaio --direct=1 --size=8K \
	--offset=$((mb4 * 1048576 + 8192 * 4096)) \
	--buffer_pattern=0xabcd --verify=pattern --verify_pattern=0xabcd \
	>/dev/null 2>&1
assert_true "serialized wp writes complete" [ $? -eq 0 ]
timeout 60 fio --name=wpv --filename="/dev/mapper/$DM" --rw=read \
	--bs=4K --iodepth=2 --ioengine=libaio --direct=1 --size=8K \
	--offset=$((mb4 * 1048576 + 8192 * 4096)) \
	--buffer_pattern=0xabcd --verify=pattern --verify_pattern=0xabcd \
	--verify_fatal=1 >/dev/null 2>&1
assert_true "both serialized write blocks carry their data" \
	[ $? -eq 0 ]

assert_no_kernel_oops "no kernel fault on the mixed field"
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

# ---------------------------------------------------------------------------
# 4. Cold hand-over via cache overflow (big layout). The metadata
# cache is bounded by max_nr_mblks = min_nr_mblks + 512
# (dm-rtier-metadata.c:397-399); with 64 MiB zones (one bitmap block
# per zone) the fill + migration touches 1022 bitmap blocks, so the
# overflow during the settle evicts the earliest-touched blocks -
# chunk 1 (filled first, reclaimed first) loses its bitmap. Its next
# inline read therefore misses the pins, defers and replays with
# correct data (no canary WARN).
# ---------------------------------------------------------------------------

printf '\n== 4. cold bitmap hand-over via eviction ==\n'

if ! have_nullblk; then
	skip "cold bitmap hand-over" "null_blk unavailable"
else
	CACHE=$(loop_create hotpath-big-cache 32G) || fail "big cache"
	ZDEV=$(nullblk_create "${DM_PREFIX}bighot" 65536 64 4) || fail "big smr"
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	ZONE_BLOCKS=$((ZONE_SECTORS / 8))

	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || fail "format big layout"
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 \
		|| fail "start big layout"
	track_dm "$DM"

	# Fill a 4K block into every chunk, chunk 1 first with a distinct
	# marker: chunk 1 is the coldest zone, the settle migrates it
	# first and the later overflow evicts its bitmap block.
	timeout 30 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-evict.bin" \
		bs=4K count=1 status=none || fail "marker"
	timeout 60 dd if="$SCRATCH_DIR/hotpath-evict.bin" \
		of="/dev/mapper/$DM" bs=4K \
		seek=$((1 * 256 * 64)) count=1 conv=fsync status=none \
		|| fail "chunk 1 write"
	for c in $(seq 2 512); do
		timeout 60 dd if=/dev/zero of="/dev/mapper/$DM" \
			bs=4K seek=$((c * 256 * 64)) count=1 \
			conv=fsync status=none || fail "chunk $c write"
	done
	reclaim_settle "$DM" 300 || fail "big migration settle"

	d0=$(biopath_field "$DM" defer)
	[ -z "$d0" ] && d0=0
	timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-evict.read" \
		bs=4K skip=$((1 * 256 * 64)) count=1 iflag=direct status=none
	assert_true "cold read completes" [ $? -eq 0 ]
	d1=$(biopath_field "$DM" defer)
	[ -z "$d1" ] && d1=0
	assert_true "the evicted bitmap deferred the inline read" \
		[ "$d1" -gt "$d0" ]
	cmp "$SCRATCH_DIR/hotpath-evict.bin" "$SCRATCH_DIR/hotpath-evict.read"
	assert_true "replayed read returns the marker data" [ $? -eq 0 ]

	assert_no_kernel_oops "no kernel fault on the cold hand-over"
	stop_pair || fail "clean remove"
	assert_clean
	cleanup_tracked
fi

# ---------------------------------------------------------------------------
# 5. Range-law field: 256 MiB zones carry two bitmap blocks per zone.
# A fully valid chunk read inline must pin both blocks (the validity
# scan reads to the zone end); pinning only the bio range would slip
# a cold block into the inline path on the boundary. After warming,
# defer must stay 0 and the data must be exact.
# ---------------------------------------------------------------------------

printf '\n== 5. range law: 256 MiB zones, full chunk read ==\n'

if ! have_nullblk; then
	skip "range law field" "null_blk unavailable"
else
	CACHE=$(loop_create hotpath-z256-cache 4G) || fail "cache"
	ZDEV=$(nullblk_create "${DM_PREFIX}z256" 4096 256 2) || fail "smr"
	ZONE_SECTORS=$(cat "/sys/block/$(basename "$ZDEV")/queue/chunk_sectors")
	ZONE_BLOCKS=$((ZONE_SECTORS / 8))

	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || fail "format"
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
	track_dm "$DM"

	# Fill chunk 1 completely (256 MiB): the cache zone bitmap spans
	# two bitmap blocks.
	timeout 300 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-z256.bin" \
		bs=1M count=256 status=none || fail "payload"
	mb=$((1 * 256))
	timeout 300 dd if="$SCRATCH_DIR/hotpath-z256.bin" of="/dev/mapper/$DM" \
		bs=1M seek="$mb" count=256 conv=fsync status=none || fail "fill"

	# Warm read, then the measured 4K reads: one in the first bitmap
	# block of the zone, one past the 128 MiB boundary (second
	# bitmap block). Both bitmap blocks are warm; any defer means
	# the pin set missed the zone-end range.
	timeout 120 dd if="/dev/mapper/$DM" of=/dev/null bs=4K \
		skip=$((mb * 256)) count=1 iflag=direct status=none \
		|| fail "warm read"
	d0=$(biopath_field "$DM" defer)
	[ -z "$d0" ] && d0=0
	timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-z256.r1" \
		bs=4K skip=$((mb * 256)) count=1 iflag=direct status=none
	assert_true "first-block read completes" [ $? -eq 0 ]
	timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-z256.r2" \
		bs=4K skip=$((mb * 256 + 40000)) count=1 iflag=direct \
		status=none
	assert_true "second-block read completes" [ $? -eq 0 ]
	d1=$(biopath_field "$DM" defer)
	[ -z "$d1" ] && d1=0
	assert_true "no defers on the fully warm zone" [ "$d1" -eq "$d0" ]
	dd if="$SCRATCH_DIR/hotpath-z256.bin" of="$SCRATCH_DIR/hotpath-z256.c1" \
		bs=4K count=1 status=none
	cmp "$SCRATCH_DIR/hotpath-z256.c1" "$SCRATCH_DIR/hotpath-z256.r1"
	assert_true "first block data exact" [ $? -eq 0 ]
	dd if="$SCRATCH_DIR/hotpath-z256.bin" of="$SCRATCH_DIR/hotpath-z256.c2" \
		bs=4K skip=40000 count=1 status=none
	cmp "$SCRATCH_DIR/hotpath-z256.c2" "$SCRATCH_DIR/hotpath-z256.r2"
	assert_true "second block data exact" [ $? -eq 0 ]

	# Boundary probe (variant 10 discriminator): chunk 2 gets only
	# the last 18 blocks of its FIRST bitmap block written, so its
	# SECOND bitmap block is never loaded. A read of the last valid
	# block must pin [block, zone end) - including the cold second
	# block - and therefore defer (exit 2); the worker then replays
	# and returns the data. Pinning only the bio range (variant 10)
	# would proceed inline and hit the cold block in the validity
	# scan: canary WARN + the stage 19 deadlock.
	mb2=$((2 * 256))
	timeout 300 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-z256-b.bin" \
		bs=4K count=18 status=none || fail "boundary payload"
	timeout 300 dd if="$SCRATCH_DIR/hotpath-z256-b.bin" \
		of="/dev/mapper/$DM" bs=4K \
		seek=$((mb2 * 256 + 32750)) count=18 conv=fsync status=none \
		|| fail "boundary fill"
	db0=$(biopath_field "$DM" defer)
	[ -z "$db0" ] && db0=0
	timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-z256-b.r" \
		bs=4K skip=$((mb2 * 256 + 32767)) count=1 iflag=direct \
		status=none
	assert_true "boundary read completes" [ $? -eq 0 ]
	db1=$(biopath_field "$DM" defer)
	[ -z "$db1" ] && db1=0
	assert_true "boundary read deferred (cold second bitmap block)" \
		[ "$db1" -gt "$db0" ]
	dd if="$SCRATCH_DIR/hotpath-z256-b.bin" \
		of="$SCRATCH_DIR/hotpath-z256-b.c" bs=4K skip=17 count=1 \
		status=none
	cmp "$SCRATCH_DIR/hotpath-z256-b.c" "$SCRATCH_DIR/hotpath-z256-b.r"
	assert_true "boundary block data exact" [ $? -eq 0 ]

	assert_no_kernel_oops "no kernel fault on the range law field"
	stop_pair || fail "clean remove"
	assert_clean
	cleanup_tracked
fi

# ---------------------------------------------------------------------------
# 9. Reclaim concurrency: hwm 0 migration load with concurrent inline
# reads - the reads race the migration (the lockless read path checks
# the RECLAIM bit and re-reads the map entry; reclaim re-verifies the
# activation count). The concurrent reads verify a KNOWN block
# against the fill pattern while the migration is in flight, so a
# torn read (variant 2/4 discriminators) fails the comparison.
# ---------------------------------------------------------------------------

printf '\n== 9. reclaim migration vs concurrent inline reads ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

for c in $C2 $C3 $C4; do
	mb=$((c * 64))
	timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-m$c.bin" \
		bs=1M count=64 status=none || fail "payload $c"
	timeout 120 dd if="$SCRATCH_DIR/hotpath-m$c.bin" of="/dev/mapper/$DM" \
		bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill $c"
done

# Start the migration and read + VERIFY concurrently for a few rounds.
( for i in $(seq 1 8); do
	dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
	sleep 1
done ) &

torn=0
for i in $(seq 1 6); do
	for c in $C2 $C3 $C4; do
		mb=$((c * 64))
		# A known block: offset i*100 blocks into the chunk.
		dd if="$SCRATCH_DIR/hotpath-m$c.bin" \
			of="$SCRATCH_DIR/hotpath-m$c.blk" bs=4K \
			skip=$((i * 100)) count=1 status=none || fail "ref $c.$i"
		timeout 90 dd if="/dev/mapper/$DM" \
			of="$SCRATCH_DIR/hotpath-m$c.rblk" bs=4K \
			skip=$((mb * 256 + i * 100)) count=1 iflag=direct \
			status=none || fail "concurrent read $c.$i"
		if ! cmp -s "$SCRATCH_DIR/hotpath-m$c.blk" \
			"$SCRATCH_DIR/hotpath-m$c.rblk"; then
			torn=$((torn + 1))
		fi
	done
done
wait
assert_eq "no torn reads during migration" "0" "$torn"
reclaim_settle "$DM" 120 || fail "migration settle"

for c in $C2 $C3 $C4; do
	mb=$((c * 64))
	timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-m$c.read" \
		bs=1M skip="$mb" count=64 iflag=direct status=none \
		|| fail "readback $c"
	cmp "$SCRATCH_DIR/hotpath-m$c.bin" "$SCRATCH_DIR/hotpath-m$c.read"
	assert_true "chunk $c data intact after migration" [ $? -eq 0 ]
done

assert_no_kernel_oops "no kernel fault on the migration field"
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

# ---------------------------------------------------------------------------
# 9b. Write defer under reclaim (reclaim-conflict wait-for-state defer
# discriminator). copy_throttle=1 slows the demotion copy so the RECLAIM
# bit stays set for seconds; a write to the chunk during that window must
# DEFER (defer-write) instead of sleeping the submitter
# (rtier_wait_for_reclaim, up to 1s). Mutation "drop the preflight -EAGAIN
# guard on rtier_in_reclaim" keeps defer-write at 0 while the write still
# completes via the sleep+retry - defer-write > 0 is the discriminator.
# ---------------------------------------------------------------------------

printf '\n== 9b. reclaim migration vs inline write (reclaim-conflict defer) ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

# Slow the demotion copy so the RECLAIM bit stays set for seconds,
# giving the write a deterministic window to hit rtier_in_reclaim().
set_target_param "$DM" copy_throttle 1

mb=$((C2 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-rc.bin" \
	bs=1M count=64 status=none || fail "payload"
timeout 120 dd if="$SCRATCH_DIR/hotpath-rc.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill"

# Trigger the demotion and write to the same chunk while its cache zone
# is in reclaim (the throttled copy holds the RECLAIM bit for seconds).
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
sleep 0.5
dw0=$(biopath_field "$DM" defer-write)
[ -z "$dw0" ] && dw0=0
iu0=$(biopath_field "$DM" inline_us)
[ -z "$iu0" ] && iu0=0
timeout 60 dd if=/dev/zero of="/dev/mapper/$DM" bs=4K \
	seek=$((mb * 256 + 8)) count=1 conv=fsync status=none \
	|| fail "reclaim-race write"
dw1=$(biopath_field "$DM" defer-write)
[ -z "$dw1" ] && dw1=0
iu1=$(biopath_field "$DM" inline_us)
[ -z "$iu1" ] && iu1=0
assert_true "the reclaim-race write deferred (defer-write advanced)" \
	[ "$dw1" -gt "$dw0" ]
# The discriminator: the inline attempt must DEFER immediately, not sleep
# the submitter in rtier_wait_for_reclaim (the throttled demotion would
# make the sleep ~10s, so inline_us stays under 1s only with the fix).
assert_true "the inline attempt did not block (inline_us < 1s)" \
	[ $((iu1 - iu0)) -lt 1000000 ]

# Restore the throttle so the settle below completes promptly.
set_target_param "$DM" copy_throttle 90
reclaim_settle "$DM" 120 || fail "migration settle"

assert_no_kernel_oops "no kernel fault on the reclaim-defer field"
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

# ---------------------------------------------------------------------------
# 6. Shadow-hit write (P2 discriminator): tiering + shadow on, a
# promotion establishes a shadow, then a 4K write to the now
# SSD-resident chunk invalidates it inline. The promotion copy
# touched the shadow bitmap, so on this small field it is warm (see
# the header note: a cold shadow bitmap defers legitimately on large
# fields) - the write must go inline (defer-write stays 0) and the
# invalidation counter must advance.
# ---------------------------------------------------------------------------

printf '\n== 6. shadow-hit write (P2) ==\n'

if ! have_nullblk; then
	skip "shadow-hit write" "null_blk unavailable"
else
	new_pair || fail "device setup"
	start_pair || fail "format + start"

	# Per-target: the running target froze the
	# module-parameter defaults at ctr, so the runtime pins go
	# through the message channel. tier_enable/ghost/shadow default
	# to 1 already, but the heat period must be short for the scan
	# re-arm and the gate restore below must reach this target.
	set_target_param "$DM" tier_enable 1
	set_target_param "$DM" tier_promote_ghost 1
	set_target_param "$DM" tier_heat_age_period 2
	set_target_param "$DM" tier_shadow 1

	# Chunk 2 to the SMR, then a single 4K read promotes it back
	# (ghost) and leaves a shadow behind.
	mb=$((C2 * 64))
	timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-s.bin" \
		bs=1M count=64 status=none || fail "payload"
	timeout 120 dd if="$SCRATCH_DIR/hotpath-s.bin" of="/dev/mapper/$DM" \
		bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill"
	reclaim_settle "$DM" 90 || fail "migration settle"
	# The promotion engine is disabled while the reclaim gate is 0:
	# restore the default gate for the promotion window (t26
	# discipline).
	set_target_param "$DM" reclaim_cache_free_hwm 60
	timeout 60 dd if="/dev/mapper/$DM" of=/dev/null bs=4K \
		skip=$((mb * 256 + 8)) count=1 iflag=direct status=none \
		|| fail "promotion read"
	wait_until "promotion moved the chunk" \
		"[ \"\$(promote_field $DM moved)\" -ge 1 ]" || fail "promotion"
	wait_until "shadow established" \
		"[ \"\$(shadow_field $DM held)\" -ge 1 ]" || fail "shadow"

	# The write kills the shadow inline (P2 pins the warm shadow
	# bitmap).
	inv0=$(shadow_field "$DM" invals)
	[ -z "$inv0" ] && inv0=0
	dw0=$(biopath_field "$DM" defer-write)
	[ -z "$dw0" ] && dw0=0
	timeout 60 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-s.w" bs=4K \
		count=1 status=none || fail "w payload"
	timeout 60 dd if="$SCRATCH_DIR/hotpath-s.w" of="/dev/mapper/$DM" \
		bs=4K seek=$((mb * 256 + 8)) count=1 conv=fsync \
		status=none || fail "shadow-killing write"
	dw1=$(biopath_field "$DM" defer-write)
	[ -z "$dw1" ] && dw1=0
	assert_true "the shadow write went inline (P2 pins held)" \
		[ "$dw1" -eq "$dw0" ]
	inv1=$(shadow_field "$DM" invals)
	[ -z "$inv1" ] && inv1=0
	assert_true "the shadow invalidation was counted" \
		[ "$inv1" -gt "$inv0" ]

	# The written block reads back.
	timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-s.r" \
		bs=4K skip=$((mb * 256 + 8)) count=1 iflag=direct \
		status=none || fail "readback"
	cmp "$SCRATCH_DIR/hotpath-s.w" "$SCRATCH_DIR/hotpath-s.r"
	assert_true "shadow write data exact" [ $? -eq 0 ]

	assert_no_kernel_oops "no kernel fault on the P2 field"
	stop_pair || fail "clean remove"
	assert_clean
	cleanup_tracked
fi

# ---------------------------------------------------------------------------
# 8. Discard shadow mirror (P4 discriminator): t26 section-4 shape -
# promote with a shadow, discard a partial range of the SSD chunk
# inline (P4 pins the warm shadow bitmap), demote back and verify the
# deleted blocks read zero while the rest survives.
# ---------------------------------------------------------------------------

printf '\n== 8. discard shadow mirror (P4) ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

# Per-target: the runtime pins go through the message
# channel (the target froze the ctr-time defaults).
set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_heat_age_period 2
set_target_param "$DM" tier_shadow 1

mb=$((C2 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-d.bin" \
	bs=1M count=64 status=none || fail "payload"
timeout 120 dd if="$SCRATCH_DIR/hotpath-d.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb" count=64 conv=fsync status=none || fail "fill"
reclaim_settle "$DM" 90 || fail "migration settle"
# The promotion engine is disabled while the reclaim gate is 0:
# restore the default gate for the promotion window (t26
# discipline).
set_target_param "$DM" reclaim_cache_free_hwm 60
timeout 60 dd if="/dev/mapper/$DM" of=/dev/null bs=4K \
	skip=$((mb * 256 + 8)) count=1 iflag=direct status=none \
	|| fail "promotion read"
wait_until "promotion moved the chunk" \
	"[ \"\$(promote_field $DM moved)\" -ge 1 ]" || fail "promotion"
wait_until "shadow established" \
	"[ \"\$(shadow_field $DM held)\" -ge 1 ]" || fail "shadow"

# Discard a partial range of the SSD chunk inline: the shadow bitmap
# mirrors the deletion.
dw0=$(biopath_field "$DM" defer-write)
[ -z "$dw0" ] && dw0=0
timeout 60 blkdiscard -o "$((mb * 1024 * 1024 + 4096))" -l 4096 \
	"/dev/mapper/$DM" 2>/dev/null || fail "discard"
dw1=$(biopath_field "$DM" defer-write)
[ -z "$dw1" ] && dw1=0
assert_true "the discard went inline (P4 pins held)" \
	[ "$dw1" -eq "$dw0" ]

# Demote the chunk back onto the shadow and verify the deleted block
# reads zero while the neighbours survive.
set_target_param "$DM" reclaim_cache_free_hwm 0
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
reclaim_settle "$DM" 90 || fail "demotion settle"
assert_true "chunk demoted onto the shadow" \
	[ "$(cache_free "$DM")" -ge 6 ]
timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-d.z" bs=4K \
	skip=$((mb * 256 + 1)) count=1 iflag=direct status=none \
	|| fail "zero read"
cmp "$SCRATCH_DIR/hotpath-d.z" <(dd if=/dev/zero bs=4K count=1 status=none)
assert_true "discarded block reads zero after the demotion" [ $? -eq 0 ]
dd if="$SCRATCH_DIR/hotpath-d.bin" of="$SCRATCH_DIR/hotpath-d.c" bs=4K \
	skip=0 count=1 status=none
timeout 60 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-d.r" bs=4K \
	skip=$((mb * 256)) count=1 iflag=direct status=none \
	|| fail "head read"
cmp "$SCRATCH_DIR/hotpath-d.c" "$SCRATCH_DIR/hotpath-d.r"
assert_true "surviving block intact after the demotion" [ $? -eq 0 ]

assert_no_kernel_oops "no kernel fault on the P4 field"
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

# ---------------------------------------------------------------------------
# 10. Suspend/resume storm with concurrent I/O: the inline path must
# keep the standard completion semantics (section 3.1.1 invariant 5),
# no hung tasks, data intact, refcnt 0.
# ---------------------------------------------------------------------------

printf '\n== 10. suspend/resume storm with concurrent I/O ==\n'

new_pair || fail "device setup"
start_pair || fail "format + start"

mb=$((C3 * 64))
timeout 120 dd if=/dev/urandom of="$SCRATCH_DIR/hotpath-storm.bin" \
	bs=1M count=32 status=none || fail "payload"
timeout 120 dd if="$SCRATCH_DIR/hotpath-storm.bin" of="/dev/mapper/$DM" \
	bs=1M seek="$mb" count=32 conv=fsync status=none || fail "fill"

( for i in $(seq 1 20); do
	timeout 60 dmsetup suspend "$DM" >/dev/null 2>&1
	timeout 60 dmsetup resume "$DM" >/dev/null 2>&1
done ) &

for i in $(seq 1 10); do
	timeout 90 dd if="/dev/mapper/$DM" of=/dev/null bs=4K \
		skip=$((mb * 256 + i * 1000)) count=16 iflag=direct \
		status=none || fail "storm read $i"
done
wait
assert_true "suspend/resume storm completes" [ $? -eq 0 ]

timeout 120 dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/hotpath-storm.read" \
	bs=1M skip="$mb" count=32 iflag=direct status=none || fail "readback"
cmp "$SCRATCH_DIR/hotpath-storm.bin" "$SCRATCH_DIR/hotpath-storm.read"
assert_true "data intact after the storm" [ $? -eq 0 ]

assert_no_kernel_oops "no kernel fault on the suspend storm"
stop_pair || fail "clean remove"
assert_clean
cleanup_tracked

print_summary "bio hot path"
