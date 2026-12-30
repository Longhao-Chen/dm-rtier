#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
# Tiering promotion (SMR -> SSD), part 2 of 5: the heat map - the periodic
# aging scan that batch-promotes the hottest SMR-resident chunk, write
# heating, the in-band swap, promotion of a buffered (seq_data) chunk, the
# heat-persistence anti ping-pong rule and the backoff re-arm.
#
# Split out of the former single promotion suite; the shared fixtures live in
# tests/lib/promotion.sh, and the suite/section map is in tests/README.md.
#
# The old "6. (removed) structural SMR migrations do not push ghost entries"
# section is gone for good: 退化布局（nr_cache==0）已取消、SMR 常规区（除 zone 0）
# 改按软件顺序区，bio 的 RND 回退与「rnd -> seq」SMR 内部结构性迁移路径一并消失：
# 回收源恒为 cache（rtier_get_rnd_zone_for_reclaim 只选 cache 列表），
# rtier_reclaim_rnd_data 的 ghost 推入条件 rtier_is_cache(dzone) 恒真。此段
# 原测「rnd->seq 结构性迁移不推 ghost」场景不可构造。
#
# Layout: the backoff re-arm section runs on the 30-zone cache (two concurrent
# promotions each allocate a target zone, and the hysteresis headroom of the
# 6-zone layout would refuse the second one at its next round by design).

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"

TITLE="promotion: heat and swap"
promotion_setup "$TITLE"

# ---------------------------------------------------------------------------
# 1. Backoff re-arm: the round-end self re-arm re-awakes a backing-off
#    request even when a concurrent submit overwrote its timer
#
# Runs on the large cache: two concurrent promotions each allocate a
# target zone, and the hysteresis headroom of the 6-zone layout would
# refuse the second one at its next round (by design), so the 30-zone
# cache is required.
# ---------------------------------------------------------------------------

ZDEV5=$(zloop_create 1 2048 64 4) || \
	{ fail "create zoned device"; print_summary "$TITLE"; exit 1; }
CACHE5=$(loop_create promo-cache5 2G) || \
	{ fail "create large cache device"; print_summary "$TITLE"; exit 1; }
DM5="${DM_PREFIX}promoa"

set_module_param "$HWM_P" 0
set_module_param "$ENABLE_P" 1
set_module_param "$GHOST_P" 1
set_module_param "$HEAT_P" 0

"$DMRADM" --format "$CACHE5" "$ZDEV5" --force --label="$DM5" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE5" "$ZDEV5" >/dev/null 2>&1
track_dm "$DM5"

write_migrate() {
	local chunk="$1" mb

	mb=$((chunk * 64))

	dd if=/dev/zero of="/dev/mapper/$DM5" bs=1M count=64 seek="$mb" \
		conv=fsync status=none || return 1
	dd if="/dev/mapper/$DM5" of=/dev/null bs=1M count=64 skip="$mb" \
		status=none || return 1
	dmsetup message "$DM5" 0 reclaim >/dev/null 2>&1
	wait_free "$DM5" 30 || return 1
	return 0
}

write_migrate "$C2" || fail "migrate chunk A"
write_migrate "$C3" || fail "migrate chunk B"
set_target_param "$DM5" reclaim_cache_free_hwm 60

# A's promotion slices into an HZ/10 backoff; B's submit then arrives
# with delay 0 and overwrites A's timer. The round-end re-arm must
# wake A again by the minimum deadline, so both land.
set_module_param "$SLICE_P" 8192
read_chunk4k "$DM5" "$C2"
sleep 0.2
read_chunk4k "$DM5" "$C3"
assert_true "the due request B lands" wait_promo "$DM5" moved 1
assert_true "the backing-off request A is re-awoken" \
	wait_promo "$DM5" moved 2
assert_eq "A and B consumed two cache zones" "28" "$(cache_free "$DM5")"

set_module_param "$SLICE_P" 0
"$DMRADM" --stop "$CACHE5" "$ZDEV5" >/dev/null 2>&1
CREATED_DM=()
set_target_param "$DM5" reclaim_cache_free_hwm 60
cleanup_tracked

# ---------------------------------------------------------------------------
# 2. Heat-map batch promotion: the hottest SMR chunk promotes, the cold
#    one stays
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
set_target_param "$DM" tier_promote_heat_min 16

demote_chunk_aged "$C2" || fail "migrate the cold chunk"
demote_chunk_aged "$C3" || fail "migrate the hot chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# Heat only the hot chunk (reads also rotate the LRU, which is fine -
# the scan selects by heat, not by LRU).
for _r in $(seq 1 40); do read_chunk4k "$DM" "$C3"; done
assert_true "the hot chunk promotes through the heat scan" \
	wait_promo "$DM" moved 1
sleep 4
assert_eq "only the hot chunk was promoted" "1" \
	"$(promote_field "$DM" moved)"
assert_eq "the promotion consumed one cache zone" "5" "$(cache_free "$DM")"
assert_true "the heat sum snapshot is nonzero" \
	[ "$(promote_field "$DM" heat-sum)" -gt 0 ]

"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

dump=$("$DMRADM" --dump "$CACHE" "$ZDEV" --dump-map 2>&1); rc=$?
assert_eq "dump of the promoted device succeeds" "0" "$rc"
dhot=$(printf '%s\n' "$dump" | awk -v c="$C3" \
	'$1=="chunk" && $2==(c ":") {print $4; exit}')
dcold=$(printf '%s\n' "$dump" | awk -v c="$C2" \
	'$1=="chunk" && $2==(c ":") {print $4; exit}')
assert_true "the hot chunk is SSD-resident" [ "$dhot" -ge "$SMR_ZONES" ]
assert_true "the cold chunk stayed on the SMR" [ "$dcold" -lt "$SMR_ZONES" ]

cleanup_tracked

# ---------------------------------------------------------------------------
# 3. Write heat: unaligned writes to an SMR chunk heat it too
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
set_target_param "$DM" tier_promote_heat_min 16

demote_chunk_aged "$C2" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# 40 unaligned 4K writes below the write pointer: buffered writes (a
# buffer zone holds them), each heating the SMR-resident chunk. This
# is the high-cost pattern promotion exists for (bzone + reclaim_buf
# merge back into the SMR). 40 (not 16) leaves headroom: the candidate
# threshold compares the pre-age heat, while the queue/swap ranking uses
# the halved value, so keep both comfortably above the floor.
for _w in $(seq 1 40); do
	dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 \
		seek=$((C2 * 16384 + _w)) conv=fsync status=none
done
assert_true "the write heat promotes the chunk" \
	wait_promo "$DM" moved 1
assert_eq "the promotion kept the buffer zone (cache free)" "5" \
	"$(cache_free "$DM")"

cleanup_tracked

# ---------------------------------------------------------------------------
# 4. The in-band swap (hot set flow, the free hysteresis fix)
# ---------------------------------------------------------------------------

ZDEV9=$(zloop_create 2 2048 64 4) || \
	{ fail "create zoned device"; print_summary "$TITLE"; exit 1; }
CACHE9=$(loop_create promo-cache9 2G) || \
	{ fail "create large cache device"; print_summary "$TITLE"; exit 1; }
DM9="${DM_PREFIX}promog"

set_module_param "$HWM_P" 0
set_module_param "$ENABLE_P" 1
set_module_param "$GHOST_P" 0
set_module_param "$HEAT_P" 1
set_module_param "$MIN_P" 16

"$DMRADM" --format "$CACHE9" "$ZDEV9" --force --label="$DM9" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE9" "$ZDEV9" >/dev/null 2>&1
track_dm "$DM9"

# One SMR chunk + a cache fill to 60% free (below the promotion mark
# of 70; the reclaim gate at 60 keeps the fill stable).
dd if=/dev/zero of="/dev/mapper/$DM9" bs=1M count=64 seek=$((C2 * 64)) \
	conv=fsync status=none
dd if="/dev/mapper/$DM9" of=/dev/null bs=1M count=64 skip=$((C2 * 64)) \
	status=none
sleep 11
dmsetup message "$DM9" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 30); do
	[ "$(cache_free "$DM9")" -ge 30 ] && break
	sleep 1
done
# Under u16 heat the demoted chunk's residual heat can outlive the fill:
# while the free percentage is above the promote mark the aging scan
# would batch-promote it and skew the free-zone count. Park the candidate
# threshold above the pre-age heat max (65535) before opening the
# promote gate; the aging pass keeps halving heat, so the residual is
# gone before the swap reads).
set_target_param "$DM9" tier_promote_heat_min 65536
set_target_param "$DM9" reclaim_cache_free_hwm 60

for _c in $(seq 5 16); do
	dd if=/dev/zero of="/dev/mapper/$DM9" bs=1M count=64 \
		seek=$((_c * 64)) conv=fsync status=none
done
sync
assert_eq "the fill lands at 60% free (below the promotion mark)" "18" \
	"$(cache_free "$DM9")"

# The fill above gives every cache chunk substantial (u16) heat. The swap
# veto (hot > victim, strict) would veto the swap unless the SMR candidate
# is strictly hotter than the coldest SSD chunk. Age the freshly-written
# cache chunks down first, then heat the SMR chunk with O_DIRECT 4K reads
# (each read is one bio = one heat bump); the u16 ceiling is far above the
# 255 bumps, so the candidate ends up hotter than the aged victims.
sleep 12
dd if="/dev/mapper/$DM9" of=/dev/null bs=4K count=255 \
	iflag=direct skip=$((C2 * 16384)) status=none
# Let the reads land while the candidate threshold is still parked, then
# restore it for the swap scan: the demoted chunk's residual heat did not
# trigger a batch promotion during the fill/sleep (see above).
set_target_param "$DM9" tier_promote_heat_min 16
# The in-band swap  promotes the hot chunk and evicts one
# coldest victim (net zero, hot set flows) instead of refusing - the fix
# for the free hysteresis defect.
assert_true "the in-band swap promotes the hot chunk" \
	wait_promo "$DM9" moved 1

# The drain (hwm 0) demotes the promoted chunk back to the SMR; the
# re-heated chunk is promoted again by the next in-band swap.
set_target_param "$DM9" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM9" 0 reclaim >/dev/null 2>&1
for _i in $(seq 1 60); do
	[ "$(cache_free "$DM9")" -ge 30 ] && break
	sleep 1
done
set_target_param "$DM9" reclaim_cache_free_hwm 60

for _r in $(seq 1 40); do read_chunk4k "$DM9" "$C2"; done
assert_true "the swap re-promotes the drained chunk" \
	wait_promo "$DM9" moved 2
wait_promo_stable "$DM9" moved
assert_eq "no ping-pong: the moved count stays at two" "2" \
	"$(promote_field "$DM9" moved)"

"$DMRADM" --stop "$CACHE9" "$ZDEV9" >/dev/null 2>&1
CREATED_DM=()
cleanup_tracked

# ---------------------------------------------------------------------------
# 5. Promotion of a buffered chunk (seq_data case)
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 1
set_target_param "$DM" tier_promote_heat 0

dd if=/dev/urandom of="$PAYLOAD" bs=1M count=64 status=none
demote_chunk "$C2" "$PAYLOAD" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# One unaligned write below the write pointer: buffer-zone shape with
# the valid block before the wp (the seq_data promotion case).
dd if=/dev/zero of="/dev/mapper/$DM" bs=4K count=1 \
	seek=$((C2 * 16384 + 1)) conv=fsync status=none
assert_eq "the buffered write consumed a cache zone" "5" \
	"$(cache_free "$DM")"

seq0=$(seq_free "$DM")
read_chunk4k "$DM" "$C2"
assert_true "the buffered chunk promotes via the seq_data merge" \
	wait_promo "$DM" moved 1
# seq_data: the buffer zone became the data zone - no new cache
# allocation, the SMR zone goes back.
assert_eq "the seq_data promotion allocates no new cache zone" "5" \
	"$(cache_free "$DM")"
assert_true "the seq_data promotion freed the sequential zone" \
	wait_seq_free "$DM" "$((seq0 + 1))"
assert_eq "the seq_data promotion freed the sequential zone" "$((seq0 + 1))" \
	"$(seq_free "$DM")"

dd if="/dev/mapper/$DM" of="$SCRATCH_DIR/promo-read.bin" bs=1M count=64 \
	skip=$((C2 * 64)) status=none
# The first block is payload, block 1 is the zero overwrite.
head -c 4096 "$PAYLOAD" > "$SCRATCH_DIR/promo-expect.bin"
dd if=/dev/zero bs=4096 count=1 status=none >> "$SCRATCH_DIR/promo-expect.bin"
head -c 8192 "$SCRATCH_DIR/promo-read.bin" > "$SCRATCH_DIR/promo-got.bin"
assert_eq "the buffered overwrite survives the merge" \
	"$(sha256sum "$SCRATCH_DIR/promo-expect.bin" | awk '{print $1}')" \
	"$(sha256sum "$SCRATCH_DIR/promo-got.bin" | awk '{print $1}')"

cleanup_tracked

# ---------------------------------------------------------------------------
# 6. Heat survives migration (anti ping-pong)
# ---------------------------------------------------------------------------

new_pair || { fail "create devices"; print_summary "$TITLE"; exit 1; }
start_pair || { fail "start target"; print_summary "$TITLE"; exit 1; }

set_target_param "$DM" reclaim_cache_free_hwm 0
set_target_param "$DM" tier_enable 1
set_target_param "$DM" tier_promote_ghost 0
set_target_param "$DM" tier_promote_heat 1
set_target_param "$DM" tier_promote_heat_min 2

demote_chunk_aged "$C2" || fail "migrate the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# Heat it and let the batch path promote it to the SSD.
for _r in $(seq 1 64); do read_chunk4k "$DM" "$C2"; done
assert_true "the heated chunk promotes to the SSD" \
	wait_promo "$DM" moved 1

# Slow the aging way down and demote it again (no reads in between).
set_target_param "$DM" tier_heat_age_period 300
set_target_param "$DM" reclaim_cache_free_hwm 0
sleep 11
dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
wait_free "$DM" 6 || fail "re-demote the chunk"
set_target_param "$DM" reclaim_cache_free_hwm 60

# Without any further read the surviving heat must promote it again.
# The scan's pending timer was armed at the old (300 s) period: a
# suspend/resume cycle re-arms it at the new value (the resume path
# re-queues the scan at the current period).
set_target_param "$DM" tier_heat_age_period 2
dmsetup suspend "$DM" >/dev/null 2>&1
dmsetup resume "$DM" >/dev/null 2>&1
assert_true "the surviving heat re-promotes the chunk" \
	wait_promo "$DM" moved 2

cleanup_tracked

# ---------------------------------------------------------------------------
# Three-piece invariant: no oops, module refcount back to zero
# ---------------------------------------------------------------------------

assert_no_kernel_oops "the promotion path did not fault the kernel"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0

print_summary "$TITLE"
