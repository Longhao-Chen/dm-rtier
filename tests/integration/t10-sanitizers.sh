#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Memory safety of the userspace tool.
#
# dmradm is rebuilt with AddressSanitizer and UndefinedBehaviorSanitizer and
# then driven through every operation against a real zoned device. This is how
# the two userspace bugs this fork carries fixes for were originally found:
#
#   - a heap buffer overflow in the zone bitmap check, caused by computing
#     "wp - start" on the ULLONG_MAX write pointer of a full zone
#   - use of uninitialised memory, because dev->bdev was malloc()ed and only
#     partly initialised for single-device targets
#
# Both are invisible in an ordinary build, so this suite is the regression
# guard for them.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap asan_cleanup EXIT

# t10-created parent only: never derive cleanup targets from the caller's
# SCRATCH_DIR directly (it may point at the repository or any directory).
ASAN_ROOT=""
ASAN_BUILD=""

asan_cleanup() {
	common_cleanup
	if [ -n "$ASAN_ROOT" ]; then
		rm -rf "$ASAN_ROOT"
	fi
	# The instrumented unit build must never leak its objects into a
	# later plain build (a stale ASan object would poison the link).
	make -C "$TESTS_DIR/unit" clean >/dev/null 2>&1 || true
}

suite_banner "memory safety (ASan/UBSan)"

if ! is_root; then
	skip "sanitizer tests" "requires root"; print_summary "memory safety"; exit 0
fi
if ! have_zloop; then
	skip "sanitizer tests" "zloop unavailable"; print_summary "memory safety"; exit 0
fi
if ! require_cmds autoreconf pkg-config gcc; then
	skip "sanitizer tests" "build tools unavailable"; print_summary "memory safety"; exit 0
fi

# Confirm the toolchain actually supports the sanitizers before relying on them.
if ! echo 'int main(void){return 0;}' | \
	gcc -fsanitize=address,undefined -x c - -o /dev/null 2>/dev/null; then
	skip "sanitizer tests" "compiler lacks ASan/UBSan support"
	print_summary "memory safety"; exit 0
fi

# ---------------------------------------------------------------------------
# Build an instrumented copy out of tree
# ---------------------------------------------------------------------------

mkdir -p "$SCRATCH_DIR" || {
	fail "create sanitizer scratch parent"
	print_summary "memory safety"; exit 1
}
ASAN_ROOT=$(mktemp -d "$SCRATCH_DIR/asan.XXXXXX") || {
	fail "create sanitizer scratch directory"
	print_summary "memory safety"; exit 1
}
ASAN_BUILD="$ASAN_ROOT/tools"
mkdir -p "$ASAN_BUILD"
cp -r "$TOOLS_DIR/." "$ASAN_BUILD/" 2>/dev/null
# tools/src/Makefile.am points at ../shared for the trace file ABI; the
# out-of-tree copy needs its own sibling under ASAN_ROOT.
cp -r "$PROJECT_DIR/shared" "$ASAN_ROOT/shared"

if ! (cd "$ASAN_BUILD" && make clean >/dev/null 2>&1; \
      ./autogen.sh >/dev/null 2>&1 && \
      ./configure -q \
	CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
	LDFLAGS="-fsanitize=address,undefined" >/dev/null 2>&1 && \
      make -s -j"$(nproc)" >/dev/null 2>&1); then
	fail "instrumented dmradm builds"
	print_summary "memory safety"; exit 1
fi
ok "instrumented dmradm builds"

ADMRADM="$ASAN_BUILD/src/dmradm"
ADMTRACE="$ASAN_BUILD/src/dmrt-trace"
assert_file_exists "instrumented binary exists" "$ADMRADM"
assert_file_exists "instrumented collector exists" "$ADMTRACE"

# Halt on the first error and ignore the known one-off realpath() allocation
# that is never freed before exit.
export ASAN_OPTIONS="abort_on_error=0:detect_leaks=0:halt_on_error=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

# run_clean <name> <args...> : run the instrumented tool and fail if the
# sanitizers reported anything. The tool's own exit status is not asserted -
# many of the cases below are deliberately failing operations - so use
# run_clean_ok when the command is also expected to succeed.
run_clean() {
	local name="$1"; shift
	local out rc
	out=$("$ADMRADM" "$@" 2>&1); rc=$?
	local san
	san=$(printf '%s' "$out" | grep -E 'ERROR: (Address|Leak)Sanitizer|runtime error:|SUMMARY: (Address|Undefined)' || true)
	if [ -n "$san" ]; then
		fail "$name" "sanitizer report:" "$san"
		return 1
	fi
	# 139 would mean it died from SIGSEGV despite instrumentation.
	if [ $rc -eq 139 ]; then
		fail "$name" "process died from SIGSEGV"
		return 1
	fi
	ok "$name"
	return 0
}

# run_clean_ok <name> <args...> : as run_clean, but the command must also
# succeed. Without this a case that fails early (say, because the device was
# not prepared as intended) would still be reported as "memory clean" while
# exercising almost none of the code under test.
run_clean_ok() {
	local name="$1"; shift
	local out rc
	out=$("$ADMRADM" "$@" 2>&1); rc=$?
	local san
	san=$(printf '%s' "$out" | grep -E 'ERROR: (Address|Leak)Sanitizer|runtime error:|SUMMARY: (Address|Undefined)' || true)
	if [ -n "$san" ]; then
		fail "$name" "sanitizer report:" "$san"
		return 1
	fi
	if [ $rc -ne 0 ]; then
		fail "$name" "command failed with status $rc:" "$out"
		return 1
	fi
	ok "$name"
	return 0
}

# Decode a synthetic normalized trace file under ASan/UBSan. This exercises
# the collector's header/record validation and CSV path without debugfs or a
# live target; the perf/ring path is built but not driven here.
if have_cmd python3; then
	TRACE_FIXTURE="$ASAN_ROOT/asan-events.bin"
	python3 - "$TRACE_FIXTURE" <<'PYEOF'
import struct, sys
path = sys.argv[1]
fh = struct.pack("<IHHIIQQQQQII", 0x54524d44, 1, 64, 0,
                 0x01020304, 1, 2, 3, 100, 200, 256, 0)
rh = struct.pack("<HHIQIIQQ", 1, 56, 0, 150, 0, 0, 1, 1)
body = struct.pack("<IIIBBH", 7, 8, 1, 1, 0, 0)
open(path, "wb").write(fh + rh + body)
PYEOF
	tr_out=$("$ADMTRACE" decode "$TRACE_FIXTURE" 2>&1)
	tr_rc=$?
	assert_eq "dmrt-trace decode under ASan/UBSan exits zero" 0 "$tr_rc"
	if printf '%s' "$tr_out" | grep -q '^record,type=dispatch'; then
		ok "dmrt-trace decode under ASan/UBSan emits a record"
	else
		fail "dmrt-trace decode under ASan/UBSan emits a record"
	fi
	if printf '%s' "$tr_out" | grep -Eq 'ERROR: (Address|Leak)Sanitizer|runtime error:|SUMMARY:'; then
		fail "dmrt-trace decode has no sanitizer report"
	else
		ok "dmrt-trace decode has no sanitizer report"
	fi
else
	skip "dmrt-trace decode under ASan/UBSan" "python3 unavailable"
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create asan-cache 512M) || { fail "create cache device"; exit 1; }
MNT="$SCRATCH_DIR/mnt-asan"

# ---------------------------------------------------------------------------
# Format and check on a fresh device
# ---------------------------------------------------------------------------

run_clean_ok "format is memory clean" --format "$CACHE" "$ZDEV" --force
run_clean_ok "format with a label is memory clean" \
	--format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}asan"
run_clean_ok "check on a fresh device is memory clean" --check "$CACHE" "$ZDEV"
run_clean_ok "repair on a fresh device is memory clean" --repair "$CACHE" "$ZDEV"
run_clean_ok "relabel is memory clean" \
	--relabel "$CACHE" "$ZDEV" --label="${DM_PREFIX}asan2"
run_clean_ok "format with headroom is memory clean" \
	--format "$CACHE" "$ZDEV" --force --reserve=25 \
	--label="${DM_PREFIX}asan"
run_clean_ok "check with headroom is memory clean" --check "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# Regression: full sequential zones
# ---------------------------------------------------------------------------

modprobe dm-rtier 2>/dev/null || true
if rtier_target_registered && [ -x "$DMRADM" ]; then
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}asan" >/dev/null 2>&1
	"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
	track_dm "${DM_PREFIX}asan"

	# The live-target observability paths (read-only, busy check
	# skipped) must be memory clean as well.
	run_clean_ok "status on a live target is memory clean" \
		--status "$CACHE" "$ZDEV"
	run_clean_ok "status -w on a live target is memory clean" \
		--status "$CACHE" "$ZDEV" -w
	run_clean_ok "status --json on a live target is memory clean" \
		--status "$CACHE" "$ZDEV" --json
	run_clean_ok "dump on a live target is memory clean" \
		--dump "$CACHE" "$ZDEV"

	# Tiering module parameter round-trip: pin a non-default value,
	# check that both observability outputs carry it (the tier status
	# segment and the §7 module parameter line), restore. The target
	# is quiescent here, so the gate reads "closed" at 100% free.
	HWM_P="/sys/module/dm_rtier/parameters/reclaim_cache_free_hwm"
	hwmp_prev=$(cat "$HWM_P" 2>/dev/null || true)
	if [ -n "$hwmp_prev" ]; then
		set_module_param "$HWM_P" 70
		# Per-target: the tier status segment reads the
		# target's frozen copy, so the runtime value must also go
		# through the message channel (--dump still reads the global
		# sysfs value, hence the set_module_param above).
		set_target_param "${DM_PREFIX}asan" reclaim_cache_free_hwm 70
		run_clean_ok "status with a non-default tier hwm is memory clean" \
			--status "$CACHE" "$ZDEV"
		st_out=$("$ADMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1)
		assert_contains "status reports the tier parameter" "$st_out" \
			"reclaim_cache_free_hwm=70"
		assert_contains "status parses the tier segment" "$st_out" \
			"tier: hwm 70, free 100%, gated yes"
		run_clean_ok "dump with a non-default tier hwm is memory clean" \
			--dump "$CACHE" "$ZDEV"
		dump_out=$("$ADMRADM" --dump "$CACHE" "$ZDEV" 2>&1)
		assert_contains "dump reports the tier parameter" "$dump_out" \
			"reclaim_cache_free_hwm=70"
		set_module_param "$HWM_P" "$hwmp_prev"
	fi

	# Promotion segment + tiering parameter round-trip: enable the
	# promotion switch, check that the status promote segment parses
	# and the parameter lines carry the values, restore.
	ENABLE_P="/sys/module/dm_rtier/parameters/tier_enable"
	en_prev=$(cat "$ENABLE_P" 2>/dev/null || true)
	if [ -n "$en_prev" ]; then
		set_module_param "$ENABLE_P" 1
		# The live target froze its per-target copy at ctr; the module
		# default change alone does not reach it.
		set_target_param "${DM_PREFIX}asan" tier_enable 1
		run_clean_ok "status with the promote segment is memory clean" \
			--status "$CACHE" "$ZDEV"
		st_out=$("$ADMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1)
		assert_contains "status parses the promote segment" "$st_out" \
			"promote: scans 0, moved 0"
		assert_contains "status reports the tier parameters" "$st_out" \
			"tier_promote_free_hwm=30"
		run_clean_ok "dump with the tier parameters is memory clean" \
			--dump "$CACHE" "$ZDEV"
		dump_out=$("$ADMRADM" --dump "$CACHE" "$ZDEV" 2>&1)
		assert_contains "dump reports the tier parameters" "$dump_out" \
			"tier_promote_free_hwm=30"
		assert_contains "dump reports the debug copy slice parameter" \
			"$dump_out" "tier_debug_copy_slice=0"

		# Shadow segments + shadow parameter round-trip: with the
		# master switch on, the shadow segment appears and the new
		# shadow parameters must be carried by both observability
		# outputs (P8 four-place sync), restored on exit.
		SHADOW_P="/sys/module/dm_rtier/parameters/tier_shadow"
		sh_prev=$(cat "$SHADOW_P" 2>/dev/null || true)
		if [ -n "$sh_prev" ]; then
			set_module_param "$SHADOW_P" 1
			set_target_param "${DM_PREFIX}asan" tier_shadow 1
			run_clean_ok "status with the shadow segment is memory clean" \
				--status "$CACHE" "$ZDEV"
			st_out=$("$ADMRADM" --status "$CACHE" "$ZDEV" --legacy 2>&1)
			assert_contains "status parses the shadow segment" "$st_out" \
				"shadow: held 0, evictions 0"
			assert_contains "status parses the shadow-obs segment" \
				"$st_out" "shadow-obs: reads"
			assert_contains "status reports the shadow parameter" \
				"$st_out" "tier_shadow=1"
			run_clean_ok "dump with the shadow parameters is memory clean" \
				--dump "$CACHE" "$ZDEV"
			dump_out=$("$ADMRADM" --dump "$CACHE" "$ZDEV" 2>&1)
			assert_contains "dump reports the shadow parameter" \
				"$dump_out" "tier_shadow=1"
			assert_contains "dump reports the shadow pressure parameter" \
				"$dump_out" "tier_shadow_pressure=10"
			set_module_param "$SHADOW_P" "$sh_prev"
		fi
		set_module_param "$ENABLE_P" "$en_prev"
	fi

	if mkfs_mount "/dev/mapper/${DM_PREFIX}asan" "$MNT"; then
		dd if=/dev/urandom of="$MNT/fill.bin" bs=1M count=250 status=none
		sync
		umount "$MNT"
	fi
	"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
	CREATED_DM=()

	full=0
	have_cmd blkzone && \
		full=$(blkzone report "$ZDEV" 2>/dev/null | grep -c 'zcond:14(fu)' || true)
	[ "$full" -gt 0 ] \
		&& ok "device has full sequential zones for the regression ($full)" \
		|| log_warn "no full zones produced; regression coverage is weaker"

	# This is the exact command that used to overflow the bitmap buffer.
	run_clean_ok "check with full zones is memory clean" \
		--check "$CACHE" "$ZDEV"
	run_clean_ok "repair with full zones is memory clean" \
		--repair "$CACHE" "$ZDEV"

	# ------------------------------------------------------------------
	# Recovery, exercised against a checkpoint that actually has content
	# ------------------------------------------------------------------
	#
	# Re-formatting here would reset the checkpoint to an empty map, and
	# the map rebuild, the duplicate/range validation and the bitmap
	# reconstruction - the very code this suite exists to cover - would
	# never touch a single mapped chunk. So run against the checkpoint
	# left behind by the fill above, and recover onto a *separate* device
	# so the zoned device's checkpoint stays intact between cases.
	mapped=$("$ADMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'chunks: \d+ \(mapped \K\d+')
	[ "${mapped:-0}" -ge 1 ] \
		&& ok "the checkpoint has mapped chunks for the recovery cases ($mapped)" \
		|| log_warn "checkpoint has no mapped chunks; recovery coverage is weaker"

	NEW_CACHE=$(loop_create asan-newcache 512M) || \
		{ fail "create replacement device"; print_summary "memory safety"; exit 1; }

	run_clean_ok "dump-ckpt is memory clean" --dump-ckpt "$ZDEV"
	run_clean_ok "recover dry-run is memory clean" \
		--recover-from-smr "$NEW_CACHE" "$ZDEV" --dry-run
	run_clean_ok "recover is memory clean" \
		--recover-from-smr "$NEW_CACHE" "$ZDEV" --force
	run_clean_ok "check after recovery is memory clean" \
		--check "$NEW_CACHE" "$ZDEV"

	# Degraded recovery: a damaged tertiary super block takes a different
	# code path (slot A geometry, backup file, tertiary rebuild).
	dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek=0 \
		oflag=direct conv=notrunc,fsync status=none
	run_clean "recover with a damaged tertiary SB is memory clean" \
		--recover-from-smr "$NEW_CACHE" "$ZDEV" --force
	run_clean_ok "degraded recovery is memory clean" \
		--recover-from-smr "$NEW_CACHE" "$ZDEV" --force \
		--allow-missing-tertiary \
		--backup-tertiary="$SCRATCH_DIR/asan-tertiary.bak"

	# Damaged checkpoint slots: the refusal path must be clean too.
	nr_map_blocks=$("$ADMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_map_blocks \K\d+')
	nr_shadow_blocks=$("$ADMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | \
		grep -oP 'nr_shadow_blocks \K\d+')
	if [ -n "${nr_map_blocks:-}" ]; then
		dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek=1 \
			oflag=direct conv=notrunc,fsync status=none
		# slot B super block position.
		dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 \
			seek=$((2 + nr_map_blocks + nr_shadow_blocks +
				(nr_map_blocks + nr_shadow_blocks + 1023) / 1024)) \
			oflag=direct conv=notrunc,fsync status=none
		run_clean "recover on damaged slots is memory clean" \
			--recover-from-smr "$NEW_CACHE" "$ZDEV" --force
		run_clean "dump-ckpt on damaged slots is memory clean" \
			--dump-ckpt "$ZDEV"
	fi

	losetup -d "$NEW_CACHE" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/asan-newcache.img" \
		"$SCRATCH_DIR/asan-tertiary.bak"
else
	skip "full zone sanitizer regression" "rtier target unavailable"
	skip "recovery sanitizer regression" "rtier target unavailable"
fi

# ---------------------------------------------------------------------------
# Error paths must be memory clean too
# ---------------------------------------------------------------------------

# Corrupt metadata.
"$ADMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 conv=notrunc,fsync status=none
run_clean "check on damaged metadata is memory clean" --check "$CACHE" "$ZDEV"
run_clean "repair on damaged metadata is memory clean" --repair "$CACHE" "$ZDEV"

# No metadata at all.
dd if=/dev/zero of="$CACHE" bs=4096 count=64 conv=notrunc,fsync status=none
dd if=/dev/zero of="$CACHE" bs=4096 count=1 seek=16384 \
	conv=notrunc,fsync status=none
run_clean "check on a wiped device is memory clean" --check "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# The debug dump is the lenient reader: damaged metadata must be annotated,
# never accessed out of bounds. Re-format and inject damage into the
# secondary metadata set (map block, then the SB itself); the dump reads
# both sets regardless of the damage.
# ---------------------------------------------------------------------------

"$ADMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
run_clean_ok "dump on fresh metadata is memory clean" --dump "$CACHE" "$ZDEV"
run_clean_ok "dump with all detail options is memory clean" \
	--dump "$CACHE" "$ZDEV" --dump-map --dump-zones
run_clean_ok "dump json is memory clean" --dump "$CACHE" "$ZDEV" --json
run_clean_ok "dump bitmap of zone 0 is memory clean" \
	--dump "$CACHE" "$ZDEV" --dump-bitmap=0

# Corrupt the secondary set's map block: the two-set diff must read it.
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 seek=16385 \
	conv=notrunc,fsync status=none
run_clean_ok "dump with a corrupt secondary map block is memory clean" \
	--dump "$CACHE" "$ZDEV" --dump-map

# Corrupt the secondary SB itself (magic garbage): the lenient SB reader
# must print the raw values and keep going.
dd if=/dev/urandom of="$CACHE" bs=4096 count=1 seek=16384 \
	conv=notrunc,fsync status=none
run_clean_ok "dump with a corrupt secondary SB is memory clean" \
	--dump "$CACHE" "$ZDEV" --dump-zones --dump-bitmap=5

# Primary SB wiped: the dump takes the secondary set and stays clean.
"$ADMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
dd if=/dev/zero of="$CACHE" bs=4096 count=1 conv=notrunc,fsync status=none
run_clean_ok "dump on a damaged primary SB is memory clean" \
	--dump "$CACHE" "$ZDEV" --dump-map --dump-zones --json

# A blank device pair: the no-metadata refusal path must be clean too.
dd if=/dev/zero of="$CACHE" bs=4096 count=64 conv=notrunc,fsync status=none
dd if=/dev/zero of="$CACHE" bs=4096 count=1 seek=16384 \
	conv=notrunc,fsync status=none
run_clean "dump on a blank device is memory clean" --dump "$CACHE" "$ZDEV"

# Bad arguments.
run_clean "missing device is memory clean" --check /dev/does-not-exist
run_clean "help output is memory clean" --help
run_clean "version output is memory clean" --version

# ---------------------------------------------------------------------------
# Runt-zone devices must be memory clean too (null_blk is the only source)
# ---------------------------------------------------------------------------

if have_nullblk; then
	RUNT=$(nullblk_create "${DM_PREFIX}asanrunt" 200 64 1)
	RUNT_SSD=$(loop_create asan-runt-ssd 256M)
	run_clean_ok "format a runt SMR is memory clean" \
		--format "$RUNT_SSD" "$RUNT" --force --label="${DM_PREFIX}asanrunt"
	run_clean_ok "check a runt SMR is memory clean" \
		--check "$RUNT_SSD" "$RUNT" --verbose
	run_clean_ok "repair a runt SMR is memory clean" \
		--repair "$RUNT_SSD" "$RUNT"
	run_clean_ok "dump-ckpt on a runt SMR is memory clean" \
		--dump-ckpt "$RUNT"
	run_clean_ok "recover dry-run on a runt SMR is memory clean" \
		--recover-from-smr "$RUNT_SSD" "$RUNT" --dry-run
	losetup -d "$RUNT_SSD" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/asan-runt-ssd.img"
	nullblk_destroy "${DM_PREFIX}asanrunt"
else
	skip "runt SMR sanitizer regression" "null_blk unavailable"
fi

# ---------------------------------------------------------------------------
# The unit test binary under ASan/UBSan: the plain unit runner builds
# without sanitizers, so the pure helpers (address mapping, CRC, dump
# formatting, the min-SSD estimate) must be driven through the
# instrumented build here - an uninitialised read in those helpers is
# invisible to the ordinary unit run.
# ---------------------------------------------------------------------------

UNIT_DIR="$TESTS_DIR/unit"
if make -C "$UNIT_DIR" asan >/dev/null 2>&1; then
	out=$("$UNIT_DIR/test_units" 2>&1); rc=$?
	san=$(printf '%s' "$out" | grep -E 'ERROR: (Address|Leak)Sanitizer|runtime error:|SUMMARY: (Address|Undefined)' || true)
	if [ -n "$san" ]; then
		fail "unit tests under ASan/UBSan" "sanitizer report:" "$san"
	elif [ $rc -ne 0 ]; then
		fail "unit tests under ASan/UBSan" "test_units rc=$rc"
	else
		total=$(printf '%s' "$out" | grep -oP '\d+(?= tests)' | tail -1)
		ok "unit tests under ASan/UBSan ($total tests)"
	fi
	make -C "$UNIT_DIR" clean >/dev/null 2>&1
else
	fail "unit tests under ASan/UBSan" "asan build failed"
fi

# ---------------------------------------------------------------------------
# Non-zoned (ordinary HDD) capacity tier: the geometry probe, the explicit
# zone size and the HDD dump-ckpt path must be memory clean too. They exist
# only in the userspace tool, so the instrumented build is the only place an
# uninitialised read there is visible.
# ---------------------------------------------------------------------------

if have_nullblk && [ -x "$DMRADM" ]; then
	CACHE_H=$(loop_create asan-hdd-cache 512M) || \
		{ fail "create HDD cache device"; exit 1; }
	HDD_H=$(nullblk_create dmrtasan 2048 64 0 1 0) || \
		{ fail "create HDD device"; exit 1; }

	run_clean_ok "format a non-zoned capacity tier is memory clean" \
		--format "$CACHE_H" "$HDD_H" --force --zone-size=64 \
		--label="${DM_PREFIX}asanh"
	run_clean_ok "check on a non-zoned capacity tier is memory clean" \
		--check "$CACHE_H" "$HDD_H"
	run_clean_ok "dump on a non-zoned capacity tier is memory clean" \
		--dump "$CACHE_H" "$HDD_H"
	run_clean_ok "dump --json on a non-zoned capacity tier is memory clean" \
		--dump "$CACHE_H" "$HDD_H" --json
	# The probe (local block 0 of the non-zoned device) runs here with no
	# --zone-size at all.
	run_clean_ok "dump-ckpt on the non-zoned device alone is memory clean" \
		--dump-ckpt "$HDD_H"
	# A mismatching --zone-size is refused, but the refusal path must be
	# clean too: run_clean (not run_clean_ok) accepts the non-zero exit.
	run_clean "check with a mismatching zone size is memory clean" \
		--check "$CACHE_H" "$HDD_H" --zone-size=32

	# A crafted out-of-range nr_chunks (CRC fixed, so the super block is
	# "valid") must be refused by the two-set diff instead of indexing the
	# map buffer past its end (P2/T-1). ASan turns the unfixed read into a
	# hard failure; the block is patched on both sets of the cache device.
	if have_cmd python3; then
		python3 - "$CACHE_H" "0" "$((16384 * 4096))" <<'PY'
import os, struct, sys, zlib

BLK = 4096

def crc32_le(seed, data):
    return zlib.crc32(data, seed ^ 0xffffffff) ^ 0xffffffff

dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    for off in (int(sys.argv[2]), int(sys.argv[3])):
        sb = bytearray(os.pread(fd, BLK, off))
        struct.pack_into('<I', sb, 32, 1000)   # nr_chunks > map capacity
        struct.pack_into('<I', sb, 44, 0)
        gen = struct.unpack_from('<Q', sb, 8)[0]
        struct.pack_into('<I', sb, 44, crc32_le(gen, bytes(sb)))
        assert os.pwrite(fd, bytes(sb), off) == BLK
    os.fsync(fd)
finally:
    os.close(fd)
PY
		run_clean_ok "dump with out-of-range counts is memory clean" \
			--dump "$CACHE_H" "$HDD_H"
	else
		skip "out-of-range count under ASan" "python3 unavailable"
	fi
else
	skip "non-zoned capacity tier under ASan" "null_blk unavailable"
fi

print_summary "memory safety"
