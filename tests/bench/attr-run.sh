#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Runs attr-map.bt against a warm cache-resident target for d64 and
# nj8, printing the per-bio CPU decomposition for each. Default
# randread; pass --rw randwrite for the write path.
#
# Usage: sudo ./attr-run.sh --cache /dev/nvme0n1 [--rw randwrite]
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
command -v bpftrace >/dev/null || { echo "requires bpftrace" >&2; exit 1; }
[ -n "$CACHE_DEV" ] || { echo "use --cache /dev/nvme0n1" >&2; exit 1; }

DM="dmrtbench"
SIZE="${BENCH_SIZE:-4G}"
RUNTIME="${BENCH_RUNTIME:-15}"

ZDEV=$(nullblk_create "${DM_PREFIX}benchsmr" 65536 64 1 1 1) || exit 1
modprobe dm-rtier >/dev/null 2>&1 || true
"$DMRADM" --format "$CACHE_DEV" "$ZDEV" --force --label="$DM" >/dev/null 2>&1 || exit 1
"$DMRADM" --start "$CACHE_DEV" "$ZDEV" >/dev/null 2>&1 || exit 1
track_dm "$DM"

fio --name=fill --filename="/dev/mapper/$DM" --rw=randwrite --bs=4K \
	--iodepth=64 --numjobs=4 --ioengine=libaio --direct=1 --size="$SIZE" \
	--group_reporting=1 >/dev/null 2>&1 || { echo "fill failed" >&2; exit 1; }

attrib() {
	local label="$1" depth="$2" nj="$3"

	echo ""
	echo "== $label ($RW d=$depth nj=$nj) =="
	bpftrace "$BENCH_DIR/attr-map.bt" > "$BENCH_DIR/attr-$label.txt" 2>&1 &
	local bp=$!
	sleep 1
	fio --name="attr-$label" --filename="/dev/mapper/$DM" --rw="$RW" \
		--bs=4K --iodepth="$depth" --numjobs="$nj" --ioengine=libaio \
		--direct=1 --size="$SIZE" --runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 >/dev/null 2>&1
	wait "$bp"
	cat "$BENCH_DIR/attr-$label.txt"
	rm -f "$BENCH_DIR/attr-$label.txt"
}

attrib d64 64 1
attrib nj8 64 8

echo ""
echo "== bio-path counters =="
echo "   $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"
