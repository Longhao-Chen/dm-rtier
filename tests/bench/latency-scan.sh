#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Backing-device latency scan: sweep dm-delay's completion_nsec on a
# regular (non-zoned) test device and measure the d1 randread
# latency of a bare loop/nll_blk stack vs a rtier target on top. The
# slope of the resulting curve shows whether the target amplifies
# backing latency; the y-intercept at delay 0 is the fixed per-bio
# overhead (the number the D1 fast path targets).
#
# Usage: sudo ./latency-scan.sh
# The script only touches devices it creates itself.

set -u
BENCH_DIR="$(dirname "$(readlink -f "$0")")"
source "$BENCH_DIR/../lib/common.sh"
trap common_cleanup EXIT

if ! is_root || ! have_nullblk || ! command -v fio >/dev/null; then
	echo "requires root + null_blk + fio" >&2; exit 1
fi

DELAY_DEV="${DM_PREFIX}delay"
SCAN_DEV="${DM_PREFIX}latscan"

nullblk_create "$DELAY_DEV" 4096 0 0 1 0 >/dev/null || exit 1
nullblk_create "$SCAN_DEV" 4096 0 0 1 0 >/dev/null || exit 1

echo "# delay_ns  avg_lat_us"
for delay in 0 10 20 50 100 200; do
	[ "$delay" -eq 0 ] && continue
	dmsetup remove "$DM_PREFIX"d 2>/dev/null
	echo "0 $(blockdev --getsz /dev/$DELAY_DEV) delay /dev/$DELAY_DEV 0 0 /dev/$SCAN_DEV 0 0 100 ${delay}000" \
		| dmsetup create "${DM_PREFIX}d" >/dev/null 2>&1 || continue
	track_dm "${DM_PREFIX}d"
	lat=$(fio --name=scan --filename="/dev/mapper/${DM_PREFIX}d" \
		--rw=randread --bs=4K --iodepth=1 --ioengine=libaio \
		--direct=1 --size=1G --runtime=10 --time_based=1 \
		--minimal 2>/dev/null | awk -F';' '{print $40/1000}')
	printf "%7d  %.1f\n" "$delay" "${lat:-0}"
done
