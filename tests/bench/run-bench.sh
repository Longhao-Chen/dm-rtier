#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# dm-rtier performance harness (stage 19). Standalone entry:
# NOT part of run-tests.sh - performance numbers on a shared host are
# only meaningful as before/after comparisons run by the same scripts,
# never as absolute assertions.
#
# Usage:
#   sudo./run-bench.sh                  # nvme profile (realistic latency)
#   sudo./run-bench.sh --hdd            # + SMR-resident read / migration
#   sudo./run-bench.sh --instant        # zero-latency CPU-ceiling mode
#   sudo./run-bench.sh --quick          # skip the multi-job shapes
#   sudo./run-bench.sh --perf           # perf record attribution pass
#
# Device simulation (calibrated against real measurements, see
# README.md):
#
#   cache (SSD) : null_blk regular, irqmode=TIMER, completion_nsec =
#                  174000 - the measured NVMe clat of the production
#                  SSD (4K randread d64 nj1: 364k IOPS @ 174us).
#   smr (HDD)   : null_blk zoned; completion_nsec = 0 for fills and
#                  migrations, 10_000_000 (10ms seek) for the
#                  SMR-resident random-read phase, 13_000 (300MiB/s
#                  sequential @ 4K) for the migration bandwidth phase.
#
# Fidelity limits (documented, not hidden): the hrtimer completion
# path of null_blk TIMER mode serializes at ~77k IOPS, so the latency
# profile reproduces the per-IO latency but NOT the parallelism of the
# real NVMe (365k-1.77M IOPS). CPU-ceiling questions must be asked in
# --instant mode (zero latency, ~1.1M device ceiling, well above the
# rtier CPU path). A real SMR HDD completes seeks ~serially; run the
# smr-read phase at iodepth=1 for the honest ~100 IOPS shape.
#
# The harness only touches devices it creates itself (null_blk names
# carry the dmrt prefix, the DM target is dmrtbench) and tears
# everything down on exit.

set -u
BENCH_DIR="$(dirname "$(readlink -f "$0")")"
source "$BENCH_DIR/../lib/common.sh"
trap common_cleanup EXIT

PROFILE=nvme
QUICK=0
PERF=0
CACHE_DEV=""
for a in "$@"; do
	case "$a" in
	--hdd) PROFILE=hdd ;;
	--instant) PROFILE=instant ;;
	--quick) QUICK=1 ;;
	--perf) PERF=1 ;;
	--cache) shift; CACHE_DEV="$1" ;;
	esac
done

if ! is_root; then
	echo "bench requires root" >&2; exit 1
fi
if ! have_nullblk; then
	echo "bench requires null_blk" >&2; exit 1
fi
if ! command -v fio >/dev/null; then
	echo "bench requires fio" >&2; exit 1
fi
if ! command -v jq >/dev/null; then
	echo "bench requires jq" >&2; exit 1
fi

if [ -n "$CACHE_DEV" ]; then
	if [ ! -b "$CACHE_DEV" ]; then
		echo "$CACHE_DEV is not a block device" >&2; exit 1
	fi
	if mount | grep -q "$(readlink -f "$CACHE_DEV")"; then
		echo "$CACHE_DEV is mounted, refusing" >&2; exit 1
	fi
	echo "WARNING: $CACHE_DEV will be --format'ed (all data destroyed)" >&2
fi

DM="dmrtbench"
CACHE_LAT_NS="${CACHE_LAT_NS:-174000}"	# measured NVMe read clat
SMR_SEEK_NS=10000000			# 10ms HDD seek
SMR_SEQ_NS=13000			# 300MiB/s sequential @ 4K

# Working set (stays cache-resident in the cache phase; the cache
# device is 32G so anything up to ~16G is safe).
SIZE="${BENCH_SIZE:-2G}"
# Migration working set for the hdd phases (smaller: the migration
# reads the cache at 174us/IO, so 2G would take minutes).
MIGR_SIZE="${BENCH_MIGR_SIZE:-512M}"
RUNTIME="${BENCH_RUNTIME:-15}"

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# bench_nullblk <name> <size_mb> <zsize> <conv> <discard> <zoned>
#               <completion_nsec> <irqmode>
# Like nullblk_create, plus a power cycle to apply the TIMER irqmode
# and the per-IO completion delay (both are only writable offline).
bench_nullblk() {
	local name="$1" size="$2" zsize="$3" conv="${4:-0}" \
		disc="${5:-1}" zon="${6:-0}" lat="${7:-0}" irq="${8:-0}"
	local d="/sys/kernel/config/nullb/$name"

	nullblk_create "$name" "$size" "$zsize" "$conv" "$disc" "$zon" \
		>/dev/null || return 1
	if [ "$lat" != 0 ] || [ "$irq" != 0 ]; then
		echo 0 > "$d/power" || return 1
		[ "$irq" != 0 ] && echo "$irq" > "$d/irqmode"
		echo "$lat" > "$d/completion_nsec" || return 1
		echo 1 > "$d/power" || return 1
	fi
	printf '/dev/%s\n' "$name"
	return 0
}

# fill <size> -- write the whole region with fio (high depth: the
# benchmark devices have real per-IO latency, dd at depth 1 would
# take minutes). Every chunk of the region gets a 4K write, so every
# read in the later phases hits mapped data (an unmapped read would
# zero-fill without touching the device and lie about the device
# latency).
fill() {
	local size="$1"

	fio --name=fill --filename="/dev/mapper/$DM" --rw=randwrite \
		--bs=4K --iodepth=64 --numjobs=4 --ioengine=libaio \
		--direct=1 --size="$size" --group_reporting=1 \
		>/dev/null 2>&1
}

# fio_run <name> <rw> <depth> <njobs> [size]
fio_run() {
	local name="$1" rw="$2" depth="$3" nj="$4" size="${5:-$SIZE}"
	local key="${rw#rand}"

	fio --name="$name" --filename="/dev/mapper/$DM" \
		--rw="$rw" --bs=4K --iodepth="$depth" --numjobs="$nj" \
		--ioengine=libaio --direct=1 --size="$size" \
		--runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 --output-format=json \
		2>/dev/null | jq -r --arg k "$key" \
		'.jobs[0][$k] | "\(.iops|round) IOPS, clat mean \(.clat_ns.mean/1000|round) us"'
}

# fio_bare <name> <dev> <rw> <depth> <njobs>
fio_bare() {
	local name="$1" dev="$2" rw="$3" depth="$4" nj="$5"
	local key="${rw#rand}"

	fio --name="$name" --filename="$dev" \
		--rw="$rw" --bs=4K --iodepth="$depth" --numjobs="$nj" \
		--ioengine=libaio --direct=1 --size="$SIZE" \
		--runtime="$RUNTIME" --time_based=1 \
		--group_reporting=1 --output-format=json \
		2>/dev/null | jq -r --arg k "$key" \
		'.jobs[0][$k] | "\(.iops|round) IOPS, clat mean \(.clat_ns.mean/1000|round) us"'
}

biopath() {
	dmsetup status "$DM" 2>/dev/null | grep -o "bio-path.*"
}

# start_pair [smr_lat_ns] -- format + start the rtier target.
start_pair() {
	local smr_lat="${1:-0}"

	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"
	return 0
}

# build_pair <smr_completion_ns> -- create the cache and SMR devices
# with the given SMR per-IO latency. With --cache <dev> the cache is
# the given REAL device (measured bare in phase 0, formatted in each
# phase); otherwise a null_blk device with the calibrated 174us
# latency stands in. The SMR latency is FIXED at creation time:
# null_blk applies a power cycle to change it and the power cycle
# WIPES the device data (null_del_dev frees the memory tree), so the
# benchmark must never switch the latency under a live target - each
# phase builds its own pair.
build_pair() {
	local smr_lat="$1"

	if [ -n "$CACHE_DEV" ]; then
		CACHE="$CACHE_DEV"
	else
		CACHE=$(bench_nullblk "${DM_PREFIX}benchcache" 32768 64 0 1 0 \
			"$CACHE_LAT_NS" 2) || return 1
	fi
	ZDEV=$(bench_nullblk "${DM_PREFIX}benchsmr" 65536 64 1 1 1 \
		"$smr_lat" 2) || return 1
	return 0
}

echo "== dm-rtier benchmark ($PROFILE profile) =="
echo "   cache: ${CACHE_LAT_NS}ns/IO, smr: profile-dependent, "
echo "   size $SIZE, runtime ${RUNTIME}s/fio"

# ---------------------------------------------------------------------------
# Phase 0: bare cache device calibration (nvme/hdd profiles)
# ---------------------------------------------------------------------------
if [ "$PROFILE" != instant ]; then
	printf '\n== 0. bare cache device (calibration) ==\n'
	if [ -n "$CACHE_DEV" ]; then
		echo "   (real device $CACHE_DEV)"
		echo "   randread d1:   $(fio_bare br1 "$CACHE_DEV" randread 1 1)"
		echo "   randread d64:  $(fio_bare br64 "$CACHE_DEV" randread 64 1)"
		if [ "$QUICK" -eq 0 ]; then
			echo "   randread nj8:  $(fio_bare br8 "$CACHE_DEV" randread 64 8)"
		fi
		echo "   randwrite d64: $(fio_bare bw64 "$CACHE_DEV" randwrite 64 1)"
	else
		BARE=$(bench_nullblk "${DM_PREFIX}benchbare" 32768 64 0 1 0 \
			"$CACHE_LAT_NS" 2) || exit 1
		echo "   randread d1:   $(fio_bare br1 "$BARE" randread 1 1)"
		echo "   randread d64:  $(fio_bare br64 "$BARE" randread 64 1)"
		if [ "$QUICK" -eq 0 ]; then
			echo "   randread nj8:  $(fio_bare br8 "$BARE" randread 64 8)"
		fi
		echo "   randwrite d64: $(fio_bare bw64 "$BARE" randwrite 64 1)"
		cleanup_tracked
	fi
fi

# ---------------------------------------------------------------------------
# Phase 1: cache-resident rtier (all profiles)
# ---------------------------------------------------------------------------
printf '\n== 1. rtier cache-resident ==\n'
if [ "$PROFILE" = instant ]; then
	CACHE=$(bench_nullblk "${DM_PREFIX}benchcache" 32768 64 0 1 0 0 0) || exit 1
	ZDEV=$(bench_nullblk "${DM_PREFIX}benchsmr" 65536 64 1 1 1 0 0) || exit 1
else
	build_pair 0 || exit 1
fi
modprobe dm-rtier >/dev/null 2>&1 || true
start_pair || exit 1

# Warm the working set (stays cache-resident: hwm 60 gates reclaim).
fill "$SIZE" || fail "working set fill"

echo "   pre:  $(biopath)"
echo "   randread d1:   $(fio_run rr1 randread 1 1)"
echo "   randread d64:  $(fio_run rr64 randread 64 1)"
if [ "$QUICK" -eq 0 ]; then
	echo "   randread nj8:  $(fio_run rr8 randread 64 8)"
fi
echo "   randwrite d64: $(fio_run rw64 randwrite 64 1)"
echo "   post: $(biopath)"

# ---------------------------------------------------------------------------
# Phase 2/3: SMR-resident read + migration bandwidth (hdd profile).
# Each phase is an independent session: the SMR per-IO latency is
# fixed at device creation, so the 10ms-seek pair and the
# 13us-sequential pair are separate devices (a power cycle would
# wipe the device data).
# ---------------------------------------------------------------------------
if [ "$PROFILE" = hdd ]; then
	printf '\n== 2. SMR-resident random read (10ms seek) ==\n'
	cleanup_tracked
	build_pair "$SMR_SEEK_NS" || exit 1
	start_pair || exit 1
	# Fill the migration region on the cache and migrate it onto
	# the 10ms SMR (the reclaim writes are paced by the seek model
	# here: ~10s per 64MiB zone; keep the region small and wait for
	# the free count to return to the pre-fill level - the settle
	# heuristic's "three stable readings" would return early in the
	# gaps between zone completions).
	free_before=$(cache_free "$DM")
	fill "$MIGR_SIZE" || fail "phase 2 fill"
	echo 0 > /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm
	for i in $(seq 1 450); do
		dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
		sleep 2
		[ "$(cache_free "$DM")" -ge "$free_before" ] && break
	done
	echo "   migrated, cache free: $(cache_free "$DM") ($free_before before fill)"
	echo "   randread d1:   $(fio_run sr1 randread 1 1 "$MIGR_SIZE")"
	if [ "$QUICK" -eq 0 ]; then
		echo "   randread d8:   $(fio_run sr8 randread 1 8 "$MIGR_SIZE")"
	fi
	echo "   post: $(biopath)"

	printf '\n== 3. migration bandwidth (300MiB/s sequential model) ==\n'
	cleanup_tracked
	build_pair "$SMR_SEQ_NS" || exit 1
	start_pair || exit 1
	echo 60 > /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm
	free_before=$(cache_free "$DM")
	fill "$MIGR_SIZE" || fail "migration fill"
	echo 0 > /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm
	t0=$(date +%s%N)
	for i in $(seq 1 3000); do
		dmsetup message "$DM" 0 reclaim >/dev/null 2>&1
		sleep 0.2
		[ "$(cache_free "$DM")" -ge "$free_before" ] && break
	done
	t1=$(date +%s%N)
	elapsed_ms=$(( (t1 - t0) / 1000000 ))
	mb=$((512 * 256 * 4 / 1024))
	if [ "$elapsed_ms" -gt 0 ]; then
		echo "   512M migrated in $((elapsed_ms / 1000))s "
		echo "   (~$((mb * 1000 / elapsed_ms))MiB/s)"
	fi
fi

# ---------------------------------------------------------------------------
# Perf attribution pass (optional)
# ---------------------------------------------------------------------------
if [ "$PERF" -eq 1 ]; then
	if ! command -v perf_7.0 >/dev/null && ! command -v perf >/dev/null; then
		echo "perf not available" >&2
	else
		PERF_BIN=$(command -v perf_7.0 || command -v perf)
		echo ""
		echo "== perf attribution (d64 nj8 randread) =="
		"$PERF_BIN" record -g -o "$BENCH_DIR/perf.data" \
			fio --name=perfattr --filename="/dev/mapper/$DM" \
			--rw=randread --bs=4K --iodepth=64 --numjobs=8 \
			--ioengine=libaio --direct=1 --size="$SIZE" \
			--runtime="$RUNTIME" --time_based=1 >/dev/null 2>&1
		"$PERF_BIN" report -i "$BENCH_DIR/perf.data" --stdio \
			--sort symbol 2>/dev/null | grep -E "^ +[0-9]+\.[0-9]+%" \
			| grep -vE "syscall|entry_SYSCALL|do_syscall|x64_sys_call|__x64_sys_io_submit|io_submit_one|aio_read|blkdev_read_iter|blkdev_direct_IO|__blkdev_direct|dio_|iov_iter|__blockdev|submit_bio|__submit_bio|blk_mq|blk_update|null_|__blk_flush" \
			| head -16
		rm -f "$BENCH_DIR/perf.data"
	fi
fi

echo ""
echo "== bio-path counters =="
echo "   $(biopath)"
