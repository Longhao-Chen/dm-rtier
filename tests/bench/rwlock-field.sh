#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# per-chunk RW-lock discriminator field (research: "nj8 多线程真实瓶颈").
# Measures the same-chunk read contention that the exclusive per-chunk
# serialization (cw->lock) causes: many concurrent jobs reading a small
# chunk set serialize on the per-chunk lock.
#
# Discriminator contract (run BEFORE and AFTER the RW change, same host):
#   - slowpath (__pv_queued_spin_lock_slowpath) is the lock-wait signal;
#     it is dominated by cw->lock + mblk_lock in this read-only field.
#   - the RW change (reads share, writes exclusive) must collapse the
#     cw->lock part, so slowpath drops ~half while nj8 IOPS rises.
#   - mutation discriminator: reverting read-sharing (readers=1) must
#     push slowpath back up (the field turns RED on a no-op change).
#
# Usage: sudo ./rwlock-field.sh [--cache <dev>]
# NOT part of run-tests.sh: perf numbers are same-host A/B only.
set -u
BENCH_DIR="$(dirname "$(readlink -f "$0")")"
source "$BENCH_DIR/../lib/common.sh"
trap common_cleanup EXIT

CACHE_DEV=""
for a in "$@"; do
	case "$a" in
	--cache) shift; CACHE_DEV="$1" ;;
	esac
done

is_root || { echo "requires root" >&2; exit 1; }
have_nullblk || { echo "requires null_blk" >&2; exit 1; }
command -v fio >/dev/null || { echo "requires fio" >&2; exit 1; }
command -v jq >/dev/null || { echo "requires jq" >&2; exit 1; }
PERF_BIN=$(command -v perf_7.0 || command -v perf) || { echo "requires perf" >&2; exit 1; }

DM="dmrtbench"
SIZE="${BENCH_SIZE:-4G}"
RUNTIME="${BENCH_RUNTIME:-15}"

echo "== rwlock discriminator field =="
if [ -n "$CACHE_DEV" ]; then
	CACHE="$CACHE_DEV"
	echo "   cache: $CACHE (real device, will be --format'ed)"
else
	CACHE=$(nullblk_create "${DM_PREFIX}benchcache" 32768 64 0 1 0) || exit 1
fi
ZDEV=$(nullblk_create "${DM_PREFIX}benchsmr" 65536 64 1 1 1) || exit 1

modprobe dm-rtier >/dev/null 2>&1 || true
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" >/dev/null 2>&1 || { echo "format failed" >&2; exit 1; }
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || { echo "start failed" >&2; exit 1; }
track_dm "$DM"

fio --name=fill --filename="/dev/mapper/$DM" --rw=randwrite --bs=4K \
	--iodepth=64 --numjobs=4 --ioengine=libaio --direct=1 --size="$SIZE" \
	--group_reporting=1 >/dev/null 2>&1

echo "   pre:  $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"

"$PERF_BIN" record -o "$BENCH_DIR/rwlock-perf.data" -F 999 \
	fio --name=rwlock --filename="/dev/mapper/$DM" --rw=randread --bs=4K \
		--iodepth=64 --numjobs=8 --ioengine=libaio --direct=1 \
		--size="$SIZE" --runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 --output-format=json \
	> "$BENCH_DIR/rwlock-fio.json" 2>/dev/null

iops=$(jq -r '.jobs[0].read.iops|round' "$BENCH_DIR/rwlock-fio.json")
clat=$(jq -r '.jobs[0].read.clat_ns.mean/1000|round' "$BENCH_DIR/rwlock-fio.json")
slow=$( "$PERF_BIN" report -i "$BENCH_DIR/rwlock-perf.data" --stdio \
	--sort symbol 2>/dev/null | \
	awk '/__pv_queued_spin_lock_slowpath/{printf "%.1f", $1; exit}')

echo "   nj8 randread: ${iops} IOPS @ ${clat}us"
echo "   slowpath:     ${slow:-0}%"
echo "   post: $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"

rm -f "$BENCH_DIR/rwlock-perf.data" "$BENCH_DIR/rwlock-fio.json"
