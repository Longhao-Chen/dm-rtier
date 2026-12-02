#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Concurrency loss matrix: bare cache device vs rtier cache-resident,
# 4K randread or randwrite, across the concurrency axis (d1 / d64 /
# nj8 / nj16 / nj32). Reports IOPS and clat for both and the rtier/bare
# loss per point. Same-host A/B only (run-tests.sh is the correctness
# suite; these numbers are relative and flake on host noise).
#
# Usage: sudo ./concurrency-loss.sh --cache /dev/nvme0n1 [--rw randwrite]
#   SIZE: working-set bytes (default 4G), must stay cache-resident.
set -u
BENCH_DIR="$(dirname "$(readlink -f "$0")")"
source "$BENCH_DIR/../lib/common.sh"
trap common_cleanup EXIT

CACHE_DEV=""
RW="${BENCH_RW:-randread}"
while [ $# -gt 0 ]; do
	case "$1" in
	--cache) CACHE_DEV="$2"; shift 2 ;;
	--rw) RW="$2"; shift 2 ;;
	*) shift ;;
	esac
done

is_root || { echo "requires root" >&2; exit 1; }
have_nullblk || { echo "requires null_blk" >&2; exit 1; }
command -v fio >/dev/null || { echo "requires fio" >&2; exit 1; }
command -v jq >/dev/null || { echo "requires jq" >&2; exit 1; }

if [ -n "$CACHE_DEV" ]; then
	if [ ! -b "$CACHE_DEV" ]; then
		echo "$CACHE_DEV is not a block device" >&2; exit 1
	fi
	if mount | grep -q "$(readlink -f "$CACHE_DEV")"; then
		echo "$CACHE_DEV is mounted, refusing" >&2; exit 1
	fi
	echo "WARNING: $CACHE_DEV will be --format'ed (all data destroyed)" >&2
else
	echo "no --cache given; use --cache /dev/nvme0n1" >&2; exit 1
fi

DM="dmrtbench"
SIZE="${BENCH_SIZE:-4G}"
RUNTIME="${BENCH_RUNTIME:-15}"

# The five concurrency points (4K, direct, libaio):
#   name   iodepth  numjobs
CONFIGS="d1:1:1 d64:64:1 nj8:64:8 nj16:64:16 nj32:64:32"

# fio_run <name> <dev> <iodepth> <numjobs> [size]
# prints "IOPS clat_us"
fio_run() {
	local name="$1" dev="$2" depth="$3" nj="$4" size="${5:-$SIZE}"
	local key="${RW#rand}"

	fio --name="$name" --filename="$dev" --rw="$RW" --bs=4K \
		--iodepth="$depth" --numjobs="$nj" --ioengine=libaio \
		--direct=1 --size="$size" --runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 --output-format=json 2>/dev/null \
		| jq -r --arg k "$key" \
		'.jobs[0][$k] | "\(.iops|round) \(.clat_ns.mean/1000|round)"'
}

# fill: write the whole working set (randwrite, high depth) so later
# reads hit mapped cache-resident data.
fill() {
	fio --name=fill --filename="/dev/mapper/$DM" --rw=randwrite --bs=4K \
		--iodepth=64 --numjobs=4 --ioengine=libaio --direct=1 \
		--size="$SIZE" --group_reporting=1 >/dev/null 2>&1
}

echo "== concurrency loss matrix =="
echo "   cache: $CACHE_DEV (real device, will be --format'ed)"
echo "   size $SIZE, runtime ${RUNTIME}s/fio, $RW 4K"

# ---------------------------------------------------------------------------
# Phase 0: bare cache device
# ---------------------------------------------------------------------------
printf '\n== 0. bare cache device ==\n'
declare -A BARE_IOPS BARE_CLAT
for cfg in $CONFIGS; do
	name="${cfg%%:*}"; rest="${cfg#*:}"; depth="${rest%%:*}"; nj="${rest##*:}"
	read iops clat <<<"$(fio_run "bare-$name" "$CACHE_DEV" "$depth" "$nj")"
	BARE_IOPS[$name]=$iops; BARE_CLAT[$name]=$clat
	printf "   %-6s (d=%s nj=%s): %8s IOPS @ %6sus\n" "$name" "$depth" "$nj" "$iops" "$clat"
done

# ---------------------------------------------------------------------------
# Phase 1: rtier cache-resident
# ---------------------------------------------------------------------------
printf '\n== 1. rtier cache-resident ==\n'
ZDEV=$(nullblk_create "${DM_PREFIX}benchsmr" 65536 64 1 1 1) || exit 1
modprobe dm-rtier >/dev/null 2>&1 || true
"$DMRADM" --format "$CACHE_DEV" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || { echo "format failed" >&2; exit 1; }
"$DMRADM" --start "$CACHE_DEV" "$ZDEV" >/dev/null 2>&1 \
	|| { echo "start failed" >&2; exit 1; }
track_dm "$DM"

fill "$SIZE" || { echo "fill failed" >&2; exit 1; }

declare -A RTIER_IOPS RTIER_CLAT
for cfg in $CONFIGS; do
	name="${cfg%%:*}"; rest="${cfg#*:}"; depth="${rest%%:*}"; nj="${rest##*:}"
	read iops clat <<<"$(fio_run "rtier-$name" "/dev/mapper/$DM" "$depth" "$nj")"
	RTIER_IOPS[$name]=$iops; RTIER_CLAT[$name]=$clat
	printf "   %-6s (d=%s nj=%s): %8s IOPS @ %6sus\n" "$name" "$depth" "$nj" "$iops" "$clat"
done

# ---------------------------------------------------------------------------
# Report: rtier/bare loss
# ---------------------------------------------------------------------------
printf '\n== loss (rtier vs bare) ==\n'
printf '   %-6s %12s %12s %8s\n' "point" "bare IOPS" "rtier IOPS" "loss"
for cfg in $CONFIGS; do
	name="${cfg%%:*}"
	b=${BARE_IOPS[$name]}; r=${RTIER_IOPS[$name]}
	if [ "$b" -gt 0 ]; then
		loss=$(awk -v b="$b" -v r="$r" 'BEGIN{printf "%.1f%%", (b-r)*100/b}')
	else
		loss="n/a"
	fi
	printf '   %-6s %12s %12s %8s\n' "$name" "$b" "$r" "$loss"
done

printf '\n== bio-path + cw-work counters ==\n'
echo "   $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"
