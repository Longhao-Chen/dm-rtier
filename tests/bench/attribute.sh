#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Read-path CPU attribution for the d64 / nj8 loss. Builds a
# cache-resident rtier target on the real cache device, then runs
# perf record/report for d64 (nj1) and nj8 randread and prints the
# flat symbol profile with the block-layer/fio plumbing filtered out,
# so the dm-rtier functions (and their xarray/memcpy helpers) are the
# remaining CPU.
#
# Usage: sudo ./attribute.sh --cache /dev/nvme0n1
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
PERF_BIN=$(command -v perf_7.0 || command -v perf) || { echo "requires perf" >&2; exit 1; }
[ -n "$CACHE_DEV" ] || { echo "use --cache /dev/nvme0n1" >&2; exit 1; }
[ -b "$CACHE_DEV" ] || { echo "$CACHE_DEV not a block device" >&2; exit 1; }
mount | grep -q "$(readlink -f "$CACHE_DEV")" && { echo "$CACHE_DEV mounted" >&2; exit 1; }
echo "WARNING: $CACHE_DEV will be --format'ed" >&2

DM="dmrtbench"
SIZE="${BENCH_SIZE:-4G}"
RUNTIME="${BENCH_RUNTIME:-15}"

# Filter: strip the fio syscall + block-layer + null_blk plumbing so
# the dm-rtier functions stand out. Keep xa_*/memcpy for context.
FILTER='syscall|entry_SYSCALL|do_syscall|x64_sys_call|__x64_sys_io_submit|io_submit_one|aio_read|blkdev_read_iter|blkdev_direct_IO|__blkdev_direct|dio_|iov_iter|__blockdev|submit_bio|__submit_bio|blk_mq|blk_update|null_|__blk_flush|blk_finish|blk_complete|ret_from_fork|schedule|__schedule|softirq|irq_enter|irq_exit|entry_64|do_IRQ|hrtimer'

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
	echo "== $label (randread d=$depth nj=$nj) =="
	"$PERF_BIN" record -o "$BENCH_DIR/attr.data" -F 999 \
		fio --name="attr-$label" --filename="/dev/mapper/$DM" \
		--rw=randread --bs=4K --iodepth="$depth" --numjobs="$nj" \
		--ioengine=libaio --direct=1 --size="$SIZE" \
		--runtime="$RUNTIME" --time_based=1 >/dev/null 2>&1
	"$PERF_BIN" report -i "$BENCH_DIR/attr.data" --stdio --sort symbol \
		2>/dev/null | awk '/^ +[0-9]+\.[0-9]+%/ {print}' \
		| grep -vE "$FILTER" | head -24
	rm -f "$BENCH_DIR/attr.data"
}

attrib d64 64 1
attrib nj8 64 8

echo ""
echo "== bio-path counters =="
echo "   $(dmsetup status "$DM" 2>/dev/null | grep -o 'bio-path.*')"
