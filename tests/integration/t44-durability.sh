#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A dirty capacity-tier overwrite needs a real backing barrier, even when
# the validity bitmap is unchanged. An SSD-only flush should skip that disk.
set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "capacity-tier write durability"
is_root || { skip "durability" "requires root"; print_summary; exit 0; }
[ -e /dev/mapper/control ] || { skip "durability" "device-mapper unavailable"; print_summary; exit 0; }
[ -x "$DMRADM" ] || { skip "durability" "dmradm not built"; print_summary; exit 0; }
require_cmds dmsetup losetup python3 || { skip "durability" "missing commands"; print_summary; exit 0; }
modprobe dm_flakey || { skip "durability" "dm-flakey unavailable"; print_summary; exit 0; }

abort() { fail "$*"; print_summary; exit 1; }
fsync_block() {
	python3 - "$1" <<'PY'
import os, sys
with open(sys.argv[1], 'rb+', buffering=0) as f:
    os.fsync(f.fileno())
PY
}
cache_free() { dmsetup status "$DM" | grep -oP '\d+(?=/\d+ cache)'; }
migration_done() {
	dmsetup message "$DM" 0 reclaim && [ "$(cache_free)" = "$FREE" ]
}
flakey_table() {
	printf '0 %s flakey %s 0 %s\n' "$LEN" "$HDD" "$1"
}
flakey_mode() {
	flakey_table "$1" | dmsetup reload "$FLK" && dmsetup resume "$FLK"
}

CACHE=$(loop_create t44-cache 512M) || abort "create cache loop"
HDD=$(loop_create t44-hdd 2048M) || abort "create capacity loop"
LEN=$(blockdev --getsz "$HDD") || abort "capacity geometry"
DM="${DM_PREFIX}44"
FLK="${DM_PREFIX}44flk"
flakey_table '1 0' | dmsetup create "$FLK" || abort "create capacity interposer"
track_dm "$FLK"
CAP="/dev/mapper/$FLK"
NODE="/dev/mapper/$DM"
BASE=$(module_refcnt dm_rtier)

"$DMRADM" format "$CACHE" "$CAP" --force --label="$DM" --seq=1 --zone-size=64 || abort "format pair"
"$DMRADM" start "$CACHE" "$CAP" --param=flush_period=3600 \
	--param=tier_enable=0 --param=reclaim_cache_free_hwm=1 \
	--param=ckpt_disable=1 || abort "activate pair"
track_dm "$DM"
FREE=$(cache_free)
[ -n "$FREE" ] || abort "read initial cache free count"

make_input() { dd if=/dev/urandom of="$1" bs=4096 count=1 status=none; }
write_at() {
	dd if="$1" of="$NODE" bs=4096 count=1 seek="$2" oflag=direct conv=notrunc status=none
}
read_at() {
	dd if="$NODE" of="$1" bs=4096 count=1 skip="$2" iflag=direct status=none
}
A="$SCRATCH_DIR/$DM.a"
B="$SCRATCH_DIR/$DM.b"
OUT="$SCRATCH_DIR/$DM.out"
make_input "$A" && make_input "$B" || abort "prepare payloads"
write_at "$A" 0 || abort "write initial SSD payload"
assert_ne "the initial write allocated a cache zone" "$FREE" "$(cache_free)"
set_target_param "$DM" reclaim_cache_free_hwm 0 || abort "open reclaim gate"
wait_for 45 migration_done || abort "migrate initial payload to capacity"
set_target_param "$DM" reclaim_cache_free_hwm 1 || abort "close reclaim gate"
fsync_block "$NODE" || abort "finish migration metadata commit"

# Reject capacity flushes with no dirty capacity writes. A fresh SSD chunk
# does not need them, so its sync remains independent of the slow tier.
flakey_mode '0 1 1 error_writes' || abort "arm capacity write errors"
assert_true "SSD-only write succeeds with capacity errors armed" write_at "$A" 16384
assert_true "SSD-only fsync skips the capacity disk" fsync_block "$NODE"
flakey_mode '1 0' || abort "disarm capacity write errors"

# An O_DSYNC direct write to a previously unmapped chunk must commit its
# mapping before returning, even without an explicit separate fsync.
GEN=$(sb_gen "$CACHE")
assert_true "direct synchronous write succeeds" dd if="$A" of="$NODE" \
	bs=4096 count=1 seek=32768 oflag=direct,dsync conv=notrunc status=none
assert_ne "synchronous write commits its metadata before returning" "$GEN" "$(sb_gen "$CACHE")"

# Overwrite an already-valid HDD block so the test also covers an empty
# metadata dirty list. Re-arm only after the lower direct write completed.
write_at "$B" 0 || abort "overwrite capacity payload"
assert_true "overwrite went to the existing capacity mapping" \
	read_at "$OUT" 0
assert_true "capacity overwrite is readable" cmp -s "$B" "$OUT"
flakey_mode '0 1 1 error_writes' || abort "re-arm capacity write errors"
assert_false "a dirty capacity flush failure reaches upper fsync" fsync_block "$NODE"
flakey_mode '1 0' || abort "restore capacity backend"
assert_true "capacity barrier can be retried after the error" fsync_block "$NODE"
assert_true "stop succeeds after recovery" "$DMRADM" stop "$CACHE" "$CAP"
assert_true "restart succeeds" "$DMRADM" start "$CACHE" "$CAP"
assert_true "read capacity data after restart" read_at "$OUT" 0
assert_true "capacity payload survives restart" cmp -s "$B" "$OUT"
assert_true "read SSD data after restart" read_at "$OUT" 16384
assert_true "SSD payload survives restart" cmp -s "$A" "$OUT"
assert_true "second stop succeeds" "$DMRADM" stop "$CACHE" "$CAP"
assert_eq "no leaked module reference" "$BASE" "$(module_refcnt dm_rtier)"
assert_no_kernel_oops "capacity barrier failure does not fault the kernel"
cleanup_tracked

suite_banner "demotion source bitmap preparation failure"
CACHE=$(loop_create t44-large-cache 2048M) || abort "create large cache loop"
HDD=$(loop_create t44-large-hdd 4096M) || abort "create large capacity loop"
DM="${DM_PREFIX}44large"
NODE="/dev/mapper/$DM"
A="$SCRATCH_DIR/$DM.a"
B="$SCRATCH_DIR/$DM.b"
OUT="$SCRATCH_DIR/$DM.out"
"$DMRADM" format "$CACHE" "$HDD" --force --label="$DM" --seq=1 --zone-size=256 || abort "format two-bitmap-page zones"
"$DMRADM" start "$CACHE" "$HDD" --param=flush_period=3600 \
	--param=tier_enable=0 --param=reclaim_cache_free_hwm=1 \
	--param=ckpt_disable=1 || abort "start large-zone pair"
track_dm "$DM"
FREE=$(cache_free)
make_input "$A" && make_input "$B" || abort "prepare multi-page payloads"
write_at "$A" 0 && write_at "$B" 32768 && fsync_block "$NODE" || abort "write both bitmap pages"
USED=$(cache_free)
assert_ne "both payloads occupy one mapped cache zone" "$FREE" "$USED"
INVAL=/sys/module/dm_rtier/parameters/tier_debug_reclaim_invalidate_fail
dmesg_mark
set_module_param "$INVAL" 4096 || abort "arm second-page acquisition failure"
set_target_param "$DM" reclaim_cache_free_hwm 0 || abort "open reclaim gate for injection"
dmsetup message "$DM" 0 reclaim || abort "kick failing demotion"
failed_after_first_page() {
	dmesg_since | grep -q 'bitmap invalidation failed, err -5 - demotion aborted'
}
wait_for 30 failed_after_first_page || abort "observe injected second-page failure"
set_target_param "$DM" reclaim_cache_free_hwm 1 || abort "close reclaim gate after injection"
assert_eq "failed migration did not release the SSD source" "$USED" "$(cache_free)"
assert_true "first bitmap page is still visible" read_at "$OUT" 0
assert_true "first bitmap page data survives the failed transaction" cmp -s "$A" "$OUT"
assert_true "second bitmap page is still visible" read_at "$OUT" 32768
assert_true "second bitmap page data survives the failed transaction" cmp -s "$B" "$OUT"
printf '0\n' > "$INVAL" || abort "disarm bitmap error"
set_target_param "$DM" reclaim_cache_free_hwm 0 || abort "open reclaim gate for retry"
wait_for 45 migration_done || abort "retry migration after failure"
assert_true "first bitmap page survives successful retry" read_at "$OUT" 0
assert_true "first bitmap page payload matches after retry" cmp -s "$A" "$OUT"
assert_true "second bitmap page survives successful retry" read_at "$OUT" 32768
assert_true "second bitmap page payload matches after retry" cmp -s "$B" "$OUT"
assert_true "stop after two-page transaction" "$DMRADM" stop "$CACHE" "$HDD"
assert_eq "no leaked module reference after two-page failure" "$BASE" "$(module_refcnt dm_rtier)"
assert_no_kernel_oops "two-page bitmap failure does not fault the kernel"
cleanup_tracked

suite_banner "retired SSD zone stays unavailable until its unmap commits"
CACHE_BACKING=$(loop_create t44-retire-cache 512M) || abort "create retired cache loop"
HDD=$(loop_create t44-retire-hdd 2048M) || abort "create retired capacity loop"
DM="${DM_PREFIX}44retire"
FLK="${DM_PREFIX}44retireflk"
NODE="/dev/mapper/$DM"
A="$SCRATCH_DIR/$DM.a"
OUT="$SCRATCH_DIR/$DM.out"
LEN=$(blockdev --getsz "$CACHE_BACKING") || abort "retired cache geometry"
cache_flakey_table() {
	printf '0 %s flakey %s 0 %s\n' "$LEN" "$CACHE_BACKING" "$1"
}
cache_flakey_mode() {
	cache_flakey_table "$1" | dmsetup reload "$FLK" && dmsetup resume "$FLK"
}
cache_flakey_table '1 0' | dmsetup create "$FLK" || abort "create cache interposer"
track_dm "$FLK"
CACHE="/dev/mapper/$FLK"
"$DMRADM" format "$CACHE" "$HDD" --force --label="$DM" --seq=1 --zone-size=64 || abort "format retirement pair"
"$DMRADM" start "$CACHE" "$HDD" --param=flush_period=3600 \
	--param=tier_enable=0 --param=reclaim_cache_free_hwm=1 \
	--param=ckpt_disable=1 || abort "start retirement pair"
track_dm "$DM"
FREE=$(cache_free)
make_input "$A" && write_at "$A" 0 && fsync_block "$NODE" || abort "establish durable SSD source"
USED=$(cache_free)
assert_ne "durable source consumes one cache zone" "$FREE" "$USED"
dmesg_mark
cache_flakey_mode '0 1 1 error_writes' || abort "block SSD metadata writes"
set_target_param "$DM" reclaim_cache_free_hwm 0 || abort "open retirement reclaim gate"
dmsetup message "$DM" 0 reclaim || abort "migrate with SSD metadata errors"
metadata_failure() { dmesg_since | grep -q 'Metadata flush failed'; }
wait_for 30 metadata_failure || abort "observe failed unmap commit"
assert_eq "failed unmap did not return the old SSD zone to the allocator" "$USED" "$(cache_free)"
cache_flakey_mode '1 0' || abort "restore SSD writes"
assert_true "retry commits the unmap" fsync_block "$NODE"
assert_eq "successful flush makes the old zone available" "$FREE" "$(cache_free)"
dmsetup remove "$DM" || abort "stop after retired zone commit"
"$DMRADM" start "$CACHE" "$HDD" || abort "restart after retired zone commit"
assert_true "read migrated payload after restart" read_at "$OUT" 0
assert_true "migration and retry preserved the payload" cmp -s "$A" "$OUT"
dmsetup remove "$DM" || abort "stop the retirement target"
assert_eq "no leaked module reference after retirement failure" "$BASE" "$(module_refcnt dm_rtier)"
assert_no_kernel_oops "retirement failure does not fault the kernel"

suite_banner "one unreadable committed superblock is not an older durable anchor"
"$DMRADM" start "$CACHE" "$HDD" --param=flush_period=3600 \
	--param=tier_enable=0 --param=reclaim_cache_free_hwm=1 \
	--param=ckpt_disable=1 || abort "start isolated re-anchor case"
track_dm "$DM"
G0=$(sb_gen "$CACHE" 0)
G1=$(sb_gen "$CACHE" 16384)
[[ "$G0" =~ ^[0-9]+$ && "$G1" =~ ^[0-9]+$ ]] || abort "read active generation"
BAD=0
if [ "$G0" -ge "$G1" ]; then BAD=131072; fi
single_sb_read_error() {
	if [ "$BAD" -gt 0 ]; then
		printf '0 %s linear %s 0\n' "$BAD" "$CACHE_BACKING"
	fi
	printf '%s 8 flakey %s %s 0 1 1 error_reads\n' "$BAD" "$CACHE_BACKING" "$BAD"
	printf '%s %s linear %s %s\n' "$((BAD + 8))" "$((LEN - BAD - 8))" \
		"$CACHE_BACKING" "$((BAD + 8))"
}
single_sb_read_error | dmsetup reload "$FLK" && dmsetup resume "$FLK" || abort "isolate the next log SB read"
dmesg_mark
set_module_param /sys/module/dm_rtier/parameters/tier_debug_flush_primary_fail 1 || abort "arm failure after durable log commit"
write_at "$A" 16384 || abort "dirty the map for re-anchor test"
assert_false "one unreadable log SB fails the flush" fsync_block "$NODE"
assert_contains "a transient log SB read error refuses to reuse the older anchor" \
	"$(dmesg_since)" "no durable metadata set readable - marking device dying"
assert_false "following writes cleanly fail until reload" write_at "$A" 32768
cache_flakey_mode '1 0' || abort "restore both SB reads"
dmsetup remove "$DM" || abort "remove fail-closed target"
"$DMRADM" start "$CACHE" "$HDD" || abort "start from durable log after restoring reads"
assert_true "read the existing migrated payload" read_at "$OUT" 0
assert_true "previously acknowledged payload is intact" cmp -s "$A" "$OUT"
dmsetup remove "$DM" || abort "stop after re-anchor test"
assert_eq "re-anchor error did not leak a module reference" "$BASE" "$(module_refcnt dm_rtier)"
assert_no_kernel_oops "single-superblock read failure does not fault the kernel"

suite_banner "failed SSD write cannot publish a new valid mapping"
"$DMRADM" start "$CACHE" "$HDD" --param=flush_period=3600 \
	--param=tier_enable=0 --param=reclaim_cache_free_hwm=1 \
	--param=ckpt_disable=1 || abort "start SSD write failure case"
track_dm "$DM"
dmesg_mark
cache_flakey_mode '0 1 1 error_writes' || abort "arm SSD write failure"
assert_false "new SSD data write surfaces the lower error" write_at "$A" 65536
assert_contains "new SSD write failure blocks metadata commit" \
	"$(dmesg_since)" "Data write failed during validity update; metadata commit blocked"
cache_flakey_mode '1 0' || abort "restore SSD writes after failed data write"
assert_false "restoring media does not commit the failed validity update" fsync_block "$NODE"
dmsetup remove "$DM" || abort "remove failed SSD data target"
"$DMRADM" start "$CACHE" "$HDD" || abort "reload last durable map"
track_dm "$DM"
assert_true "read previously acknowledged payload after rejected update" read_at "$OUT" 0
assert_true "old data was not replaced by the failed update" cmp -s "$A" "$OUT"
assert_true "read formerly unmapped chunk" read_at "$OUT" 65536
assert_true "a failed data write never became valid" cmp -n 4096 -s /dev/zero "$OUT"
dmsetup remove "$DM" || abort "remove SSD write fault target"
assert_eq "SSD write failure does not leak a module reference" "$BASE" "$(module_refcnt dm_rtier)"
assert_no_kernel_oops "SSD write failure does not fault the kernel"
print_summary "durability and atomic bitmap preparation"
