#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Random read + write matrix: bare cache device vs rtier cache-resident,
# 4K randread/randwrite, across the concurrency axis
# (d1 / d8 / d64 / nj4 / nj8 / nj16 / nj32 / nj64). Reports IOPS for both
# and the rtier/bare loss per point. Same-host A/B only.
#
# Usage: sudo ./rw-matrix.sh --cache /dev/nvme0n1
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
[ -n "$CACHE_DEV" ] || { echo "use --cache /dev/nvme0n1" >&2; exit 1; }
[ -b "$CACHE_DEV" ] || { echo "$CACHE_DEV not a block device" >&2; exit 1; }
mount | grep -q "$(readlink -f "$CACHE_DEV")" && { echo "$CACHE_DEV mounted" >&2; exit 1; }
echo "WARNING: $CACHE_DEV will be --format'ed (all data destroyed)" >&2

DM="dmrtbench"
SIZE="${BENCH_SIZE:-4G}"
RUNTIME="${BENCH_RUNTIME:-10}"

# name:iodepth:numjobs
CONFIGS="d1:1:1 d8:8:1 d64:64:1 nj4:64:4 nj8:64:8 nj16:64:16 nj32:64:32 nj64:64:64"

# fio_randrw <name> <dev> <rw> <depth> <nj> [size]  -> IOPS
fio_randrw() {
	local name="$1" dev="$2" rw="$3" depth="$4" nj="$5" size="${6:-$SIZE}"
	local key="${rw#rand}"

	fio --name="$name" --filename="$dev" --rw="$rw" --bs=4K \
		--iodepth="$depth" --numjobs="$nj" --ioengine=libaio \
		--direct=1 --size="$size" --runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 --output-format=json 2>/dev/null \
		| jq -r --arg k "$key" '.jobs[0][$k] | "\(.iops|round)"'
}

fill() {
	fio --name=fill --filename="/dev/mapper/$DM" --rw=randwrite --bs=4K \
		--iodepth=64 --numjobs=4 --ioengine=libaio --direct=1 \
		--size="$SIZE" --group_reporting=1 >/dev/null 2>&1
}

echo "== rw matrix =="
echo "   cache: $CACHE_DEV (will be --format'ed), size $SIZE, runtime ${RUNTIME}s"

# ---------------------------------------------------------------------------
# bare
# ---------------------------------------------------------------------------
printf '\n== bare ==\n'
declare -A BARE_R BARE_W
for cfg in $CONFIGS; do
	name="${cfg%%:*}"; rest="${cfg#*:}"; depth="${rest%%:*}"; nj="${rest##*:}"
	BARE_R[$name]=$(fio_randrw "br-$name" "$CACHE_DEV" randread "$depth" "$nj")
	BARE_W[$name]=$(fio_randrw "bw-$name" "$CACHE_DEV" randwrite "$depth" "$nj")
	printf "   %-5s  R %9s  W %9s\n" "$name" "${BARE_R[$name]}" "${BARE_W[$name]}"
done

# ---------------------------------------------------------------------------
# rtier (cache-resident: fill first, then overwrite)
# ---------------------------------------------------------------------------
printf '\n== rtier ==\n'
ZDEV=$(nullblk_create "${DM_PREFIX}benchsmr" 65536 64 1 1 1) || exit 1
modprobe dm-rtier >/dev/null 2>&1 || true
"$DMRADM" --format "$CACHE_DEV" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || { echo "format failed" >&2; exit 1; }
"$DMRADM" --start "$CACHE_DEV" "$ZDEV" >/dev/null 2>&1 \
	|| { echo "start failed" >&2; exit 1; }
track_dm "$DM"

fill "$SIZE" || { echo "fill failed" >&2; exit 1; }

declare -A RTIER_R RTIER_W
for cfg in $CONFIGS; do
	name="${cfg%%:*}"; rest="${cfg#*:}"; depth="${rest%%:*}"; nj="${rest##*:}"
	RTIER_R[$name]=$(fio_randrw "rr-$name" "/dev/mapper/$DM" randread "$depth" "$nj")
	RTIER_W[$name]=$(fio_randrw "rw-$name" "/dev/mapper/$DM" randwrite "$depth" "$nj")
	printf "   %-5s  R %9s  W %9s\n" "$name" "${RTIER_R[$name]}" "${RTIER_W[$name]}"
done

# ---------------------------------------------------------------------------
# loss
# ---------------------------------------------------------------------------
printf '\n== loss (rtier vs bare) ==\n'
printf '   %-5s %9s %9s\n' "point" "read loss" "write loss"
for cfg in $CONFIGS; do
	name="${cfg%%:*}"
	br=${BARE_R[$name]}; rr=${RTIER_R[$name]}
	bw=${BARE_W[$name]}; rw=${RTIER_W[$name]}
	rl=$(awk -v b="$br" -v r="$rr" \
		'BEGIN{if(b>0)printf "%.1f%%",(b-r)*100/b; else printf "n/a"}')
	wl=$(awk -v b="$bw" -v r="$rw" \
		'BEGIN{if(b>0)printf "%.1f%%",(b-r)*100/b; else printf "n/a"}')
	printf '   %-5s %9s %9s\n' "$name" "$rl" "$wl"
done

printf '\n== bio-path + cw-work + pathb ==\n'
echo "   $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"
