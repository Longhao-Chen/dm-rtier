#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Path B (read without chunk work) write-read race + writer-starvation
# discriminator. Written BEFORE the path-B
# wiring: it must stay green on the current
# cw-serialized code (no false positive) and turn red on the broken
# path-B mutations (validated in step 4).
#
#   section 7: write-read race - a 4K writer to one end of a chunk and
#     concurrent readers verifying the rest of the SAME chunk must never
#     see a zero-fill / torn block. The chunk is shared per-chunk state
#     (same cw, same bitmap mblk), so a write that runs inline while
#     readers are in flight (the "write path misses the readers check"
#     mutation) corrupts the readers' view.
#   section 8: writer starvation - continuous readers on a chunk plus a
#     sparse write must complete the write in a bounded time. The
#     "writer pending blocks new readers" invariant is what guarantees
#     that; removing it lets new readers join forever and the writer
#     hangs (timeout-wrapped here).
#
# Run:
#   sudo./t29-rw.sh
#
# Mutation harness (applied in step 4 - each must
# turn t29 red):
#   - write path misses the readers check (inline "no cw" instead of
#     "no cw && readers==0")                     -> section 7 (zero-fill)
#   - queue_work misses the double gate / re-check -> section 7
#   - read_acquire drops the W re-check          -> section 7
#   - read slow path misses the readers gate     -> section 7
#   - chunk_wake misses the !is_inline gate      -> section 7
#   - write DEFER clears the writers count early -> section 7
#   - read_release misses the last-reader wakeup -> section 8 (hang)
#   - op_is_writer misses DISCARD/WRITE_ZEROES   -> section 8 (hang)
#   - write does not increment writers (no "writer blocks new readers")
#                                                 -> section 8 (hang)
set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "path B write-read race"

if ! is_root; then
	skip "path B write-read race" "requires root"; print_summary "path B write-read race"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "path B write-read race" "dmradm not built"; print_summary "path B write-read race"; exit 0
fi
if ! have_zloop; then
	skip "path B write-read race" "zloop unavailable"; print_summary "path B write-read race"; exit 0
fi
if ! have_cmd fio; then
	skip "path B write-read race" "fio unavailable"; print_summary "path B write-read race"; exit 0
fi

DM="${DM_PREFIX}rw"

# Chunk geometry: 64 MiB zone => 16384 4K blocks per chunk. Chunk 2
# (middle chunk: udev probes read chunk 0 and the last chunk).
CHUNK_BLOCKS=$((64 * 256))	# 16384
CHUNK_OFF=$((2 * CHUNK_BLOCKS * 4096))	# 128 MiB
CHUNK_SIZE=$((CHUNK_BLOCKS * 4096))	# 64 MiB

dmesg_mark

stop_pair() {
	timeout 30 dmsetup remove "$DM" >/dev/null 2>&1
	return $?
}

# ---------------------------------------------------------------------------
# 7. Write-read race: 1 writer (0xBB) to the head of chunk 2 + 4 readers
# verifying 0xAA on the tail of the SAME chunk, running concurrently.
# The writer and the readers share the chunk's per-chunk state (cw +
# bitmap mblk); a write that runs inline while readers are in flight
# (the "write path misses the readers check" mutation) must make the
# readers observe a zero-fill and fail the 0xAA verification.
# ---------------------------------------------------------------------------

printf '\n== 7. write-read race ==\n'

ZDEV=$(zloop_create 0 2048 64 4) || fail "device setup"
CACHE=$(loop_create rw-cache 512M) || fail "cache"
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || fail "format"
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
track_dm "$DM"

# Fill the whole chunk with 0xAA (every block mapped + valid).
timeout 90 fio --name=fill --filename="/dev/mapper/$DM" --rw=write \
	--bs=4K --iodepth=16 --numjobs=4 --ioengine=libaio --direct=1 \
	--size="$CHUNK_SIZE" --offset="$CHUNK_OFF" --buffer_pattern=0xaa \
	--group_reporting=1 >/dev/null 2>&1
assert_true "chunk fill (0xaa) completes" [ $? -eq 0 ]

# Writer: hammer the first 256K (64 blocks) of the chunk with 0xBB.
# Readers: verify 0xAA on the remaining blocks, concurrently. The
# readers' region never receives the writer's data, so a passing
# 0xAA verify is the correct outcome; a zero-fill (torn block-valid
# state) is the discriminator's red signal.
WRITER_SZ=$((64 * 4096))	# 256K
RD_OFF=$((CHUNK_OFF + WRITER_SZ))
RD_SZ=$((CHUNK_SIZE - WRITER_SZ))

timeout 40 fio --name=rw-w --filename="/dev/mapper/$DM" --rw=randwrite \
	--bs=4K --iodepth=8 --numjobs=1 --ioengine=libaio --direct=1 \
	--size="$WRITER_SZ" --offset="$CHUNK_OFF" --buffer_pattern=0xbb \
	--runtime=10 --time_based=1 --group_reporting=1 >/dev/null 2>&1 &
wpid=$!
sleep 1

timeout 40 fio --name=rw-r --filename="/dev/mapper/$DM" --rw=randread \
	--bs=4K --iodepth=16 --numjobs=4 --ioengine=libaio --direct=1 \
	--size="$RD_SZ" --offset="$RD_OFF" --verify=pattern \
	--verify_pattern=0xaa --verify_fatal=1 --runtime=8 --time_based=1 \
	--group_reporting=1 >/dev/null 2>&1
rc=$?
wait "$wpid"
assert_true "readers never observe a zero-fill block" [ $rc -eq 0 ]

assert_no_kernel_oops "no kernel fault on the write-read field"
stop_pair || fail "clean remove"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0
cleanup_tracked

# ---------------------------------------------------------------------------
# 8. Writer starvation: continuous readers on chunk 2 + a sparse 4K
# write. The write must complete in a bounded time (the readers drain;
# the "writer pending blocks new readers" invariant guarantees no
# new reader joins). Removing that invariant lets readers join forever
# and the write hangs - the timeout below is the discriminator.
# ---------------------------------------------------------------------------

printf '\n== 8. writer starvation ==\n'

ZDEV=$(zloop_create 0 2048 64 4) || fail "device setup"
CACHE=$(loop_create rw-cache 512M) || fail "cache"
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM" \
	>/dev/null 2>&1 || fail "format"
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1 || fail "start"
track_dm "$DM"

timeout 90 fio --name=fill --filename="/dev/mapper/$DM" --rw=write \
	--bs=4K --iodepth=16 --numjobs=4 --ioengine=libaio --direct=1 \
	--size="$CHUNK_SIZE" --offset="$CHUNK_OFF" --buffer_pattern=0xaa \
	--group_reporting=1 >/dev/null 2>&1
assert_true "chunk fill (0xaa) completes" [ $? -eq 0 ]

# Continuous readers on the chunk (long runtime, high concurrency so
# the readers counter stays > 0 continuously), then a sparse write
# must land within the timeout. With 8 jobs x depth 64 (512 in flight)
# the readers counter is ~8 at any instant, so the write reliably sees
# readers > 0 and must wait for the last reader's wake-up.
timeout 40 fio --name=st-r --filename="/dev/mapper/$DM" --rw=randread \
	--bs=4K --iodepth=64 --numjobs=8 --ioengine=libaio --direct=1 \
	--size="$CHUNK_SIZE" --offset="$CHUNK_OFF" \
	--runtime=15 --time_based=1 --group_reporting=1 >/dev/null 2>&1 &
rpid=$!
sleep 2

# A known block: chunk 2 block 1000 (well inside the chunk). The
# payload content is irrelevant for the starvation check - only the
# write completing in bounded time matters.
wblock=$((2 * CHUNK_BLOCKS + 1000))
dd if=/dev/zero of="$SCRATCH_DIR/rw-w.bin" bs=4K count=1 status=none \
	2>/dev/null

timeout 20 dd if="$SCRATCH_DIR/rw-w.bin" of="/dev/mapper/$DM" bs=4K \
	seek="$wblock" count=1 conv=fsync status=none 2>/dev/null
assert_true "sparse write completes under continuous reads" [ $? -eq 0 ]
wait "$rpid"

assert_no_kernel_oops "no kernel fault on the starvation field"
stop_pair || fail "clean remove"
assert_true "module refcount is back to zero" wait_module_refcnt dm_rtier 0
cleanup_tracked

print_summary "path B write-read race"
