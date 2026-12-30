#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# P0 tracepoint integration: instance/session control, two-phase dispatch,
# session filter, decoder and the no-loss final_seq check.
set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
source "$(dirname "$(readlink -f "$0")")/../lib/promotion.sh"
trap common_cleanup EXIT

suite_banner "tracepoint P0"

is_root    || { skip "tracepoint" "requires root"; print_summary "tracepoint P0"; exit 0; }
have_zloop || { skip "tracepoint" "zloop unavailable"; print_summary "tracepoint P0"; exit 0; }
[ -x "$TOOLS_DIR/src/dmrt-trace" ] || {
	skip "tracepoint" "dmrt-trace not built (configure --disable-trace?)"
	print_summary "tracepoint P0"; exit 0
}
[ -d /sys/kernel/debug/dm-rtier/instances ] || {
	skip "tracepoint" "dm_rtier tracefs/debugfs not available"
	print_summary "tracepoint P0"; exit 0
}

# The trace control is a debugfs file, not tracefs. A read-only debugfs mount
# cannot exercise the session protocol; do not remount the host from a test.
if awk '$3 == "debugfs" { print $4 }' /proc/mounts | grep -q '\bro\b'; then
	skip "tracepoint" "debugfs is read-only (mount -o remount,rw /sys/kernel/debug)" \
		"cannot exercise trace control"
	print_summary "tracepoint P0"; exit 0
fi

ZDEV=$(zloop_create 45 1024 64 4) || { fail "create zloop"; print_summary "tracepoint P0"; exit 1; }
CACHE=$(loop_create t45-cache 256M) || { fail "create cache loop"; print_summary "tracepoint P0"; exit 1; }

out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --label=t45-dup-label 2>&1)
assert_eq "format succeeds" 0 $?
DM="dmrt-t45"
dm_create_rtier "$DM" "$CACHE" "$ZDEV" || {
	fail "create rtier target"; print_summary "tracepoint P0"; exit 1
}
sleep 1
dmesg_mark

# Locate this target's debugfs instance by major:minor from dmsetup.
# rtier_trace_ctr() keys the instance by the first underlying device (the
# SSD cache), not by the DM device's own major:minor.
devspec=$(lsblk -dn -o MAJ:MIN "$CACHE" 2>/dev/null | tr -d ' ')
INST=""
for d in /sys/kernel/debug/dm-rtier/instances/*; do
	[ -d "$d" ] || continue
	id=${d##*/}
	dev=$(cat "$d/dev" 2>/dev/null) || continue
	if [ "$dev" = "$devspec" ]; then INST=$id; break; fi
done
[ -n "$INST" ] || { fail "find debugfs instance for $DM"; print_summary "tracepoint P0"; exit 1; }
TRACE="/sys/kernel/debug/dm-rtier/instances/$INST/trace"
assert_eq "instance is active" 1 "$(cat /sys/kernel/debug/dm-rtier/instances/$INST/active)"
assert_contains "trace starts off" "$(cat "$TRACE")" "state off"

# Two active instances with the same label are ambiguous. The kernel dev is
# still the backing cache device, not the DM device, so --target must refuse
# instead of silently returning the first label match. --instance-id is the
# reliable entry point.
ZDEVD=$(zloop_create 47 1024 64 4) || { fail "create duplicate-label zloop"; print_summary "tracepoint P0"; exit 1; }
CACHED=$(loop_create t45-dup-cache 256M) || { fail "create duplicate-label cache"; print_summary "tracepoint P0"; exit 1; }
"$DMRADM" --format "$CACHED" "$ZDEVD" --force --label=t45-dup-label \
	>/dev/null 2>&1 || { fail "format duplicate-label target"; print_summary "tracepoint P0"; exit 1; }
DMDUP="${DM_PREFIX}45dup"
dm_create_rtier "$DMDUP" "$CACHED" "$ZDEVD" || { fail "create duplicate-label target"; print_summary "tracepoint P0"; exit 1; }
sleep 0.6
DUPOUT=$(mktemp -d "$SCRATCH_DIR/t45-dup-out.XXXXXX")
"$TOOLS_DIR/src/dmrt-trace" collect --target t45-dup-label \
	--out "$DUPOUT" --duration 1 >/dev/null 2>&1
assert_ne "--target rejects an ambiguous label" 0 "$?"

TOKEN=424242
assert_eq "prepare accepted" 0 "$(printf 'prepare %s sample:1' "$TOKEN" > "$TRACE"; echo $?)"
assert_contains "prepare state" "$(cat "$TRACE")" "state prepared"
assert_eq "second prepare is EBUSY" 1 "$(printf 'prepare 777 sample:1' > "$TRACE"; echo $?)"
assert_eq "activate accepted" 0 "$(printf 'activate %s' "$TOKEN" > "$TRACE"; echo $?)"
assert_contains "active state" "$(cat "$TRACE")" "state active"
assert_eq "stop accepted" 0 "$(printf 'stop %s' "$TOKEN" > "$TRACE"; echo $?)"
assert_contains "stop transitions to drained" "$(cat "$TRACE")" "state drained"
assert_eq "off with wrong owner is EPERM" 1 \
	"$(printf 'off 999999' > "$TRACE"; echo $?)"
assert_eq "off without token is EPERM" 1 \
	"$(printf 'off' > "$TRACE"; echo $?)"
assert_eq "owner off accepted" 0 "$(printf 'off %s' "$TOKEN" > "$TRACE"; echo $?)"
assert_contains "trace off before collector" "$(cat "$TRACE")" "state off"

# Output archives must be exclusive: an existing events.bin is never
# overwritten, and a concurrent/active lock is rejected rather than mixing
# two collectors' events.bin/meta.json.
PRIOR=$(mktemp -d "$SCRATCH_DIR/t45-prior.XXXXXX")
printf 'sentinel\n' > "$PRIOR/events.bin"
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$PRIOR" \
	--duration 1 >/dev/null 2>&1
assert_ne "collector refuses an existing events.bin" 0 "$?"
assert_eq "prior archive is untouched" "sentinel" "$(cat "$PRIOR/events.bin")"

LOCKDIR=$(mktemp -d "$SCRATCH_DIR/t45-lock.XXXXXX")
: > "$LOCKDIR/.dmrt-trace.lock"
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$LOCKDIR" \
	--duration 1 >/dev/null 2>&1
assert_ne "collector refuses an active output lock" 0 "$?"

OUT=$(mktemp -d "$SCRATCH_DIR/t45-out.XXXXXX")
# Known write/read workload: 32 direct 4K writes and 32 reads. The collector
# records the dispatch events; it must not lose the tail (final_seq == records).
(
	"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" \
		--out "$OUT" --mode sample:1 --duration 3 \
		> "$OUT/collect.log" 2>&1
	echo $? > "$OUT/rc"
) &
CPID=$!
sleep 0.7
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$OUT" \
	--duration 1 >/dev/null 2>&1
assert_ne "second collector refuses an in-use output directory" 0 "$?"
dd if=/dev/zero of="/dev/mapper/$DM" bs=4k count=32 oflag=direct status=none 2>/dev/null
dd if="/dev/mapper/$DM" of=/dev/null bs=4k count=32 iflag=direct status=none 2>/dev/null
# Empty write preflush: DM sends it on fsync; it must be recorded as
# EMPTY_FLUSH (status 3), not as a data dispatch.
dd if=/dev/null of="/dev/mapper/$DM" bs=4k count=0 conv=notrunc,fsync \
    status=none 2>/dev/null
wait "$CPID"
assert_eq "collector exits zero" 0 "$(cat "$OUT/rc")"
assert_true "events.bin exists" test -s "$OUT/events.bin"
assert_true "meta.json exists" test -s "$OUT/meta.json"
assert_contains "meta records raw format hash" \
	"$(cat "$OUT/meta.json")" '"format_hash": "0x'
assert_contains "meta records running module srcversion" \
	"$(cat "$OUT/meta.json")" '"srcversion": "'
assert_contains "meta records version-mismatch policy" \
	"$(cat "$OUT/meta.json")" '"allow_version_mismatch": false'

decode="$OUT/decoded.csv"
"$TOOLS_DIR/src/dmrt-trace" decode "$OUT/events.bin" > "$decode" 2>"$OUT/decode.err"
assert_eq "decode exits zero" 0 $?
records=$(grep -c '^record,' "$decode" || true)
final_seq=$(sed -n 's/.*"final_seq": \([0-9]*\).*/\1/p' "$OUT/meta.json")
assert_eq "final_seq matches decoded records" "$final_seq" "$records"
write_dispatch=$(grep -c ',op=WRITE,status=OK' "$decode" || true)
read_dispatch=$(grep -c ',op=READ,status=OK' "$decode" || true)
assert_eq "writes dispatch exactly the 32 dd writes" 32 "$write_dispatch"
assert_true "reads produced dispatch events" test "$read_dispatch" -ge 32
flush_dispatch=$(grep -c ',status=EMPTY_FLUSH' "$decode" || true)
assert_true "fsync produced EMPTY_FLUSH dispatch" test "$flush_dispatch" -ge 1
# Short trailing record header: one byte after a valid file must not be
# mistaken for a clean EOF.
cp "$OUT/events.bin" "$OUT/truncated.bin"
printf '\001' >> "$OUT/truncated.bin"
"$TOOLS_DIR/src/dmrt-trace" decode "$OUT/truncated.bin" >/dev/null 2>&1
assert_ne "decode rejects a short trailing record header" 0 "$?"

# Pre-lock sampling: sampled-out bios skip the snapshot/clock/lock, but the
# selected subset must still be emitted and numbered consistently.
OUTSAMP=$(mktemp -d "$SCRATCH_DIR/t45-samp-out.XXXXXX")
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$OUTSAMP" \
	--mode sample:16 --duration 3 > "$OUTSAMP/collect.log" 2>&1 &
CPID_S=$!
sleep 0.5
dd if=/dev/zero of="/dev/mapper/$DM" bs=4k count=256 \
	oflag=direct status=none 2>/dev/null
wait "$CPID_S"
assert_eq "sample collector exits zero" 0 "$?"
"$TOOLS_DIR/src/dmrt-trace" decode "$OUTSAMP/events.bin" \
	> "$OUTSAMP/decoded.csv" 2>"$OUTSAMP/decode.err"
samp_records=$(grep -c '^record,' "$OUTSAMP/decoded.csv" || true)
samp_writes=$(grep -c ',op=WRITE,status=OK' "$OUTSAMP/decoded.csv" || true)
assert_true "sample:16 emitted at least one selected write" test "$samp_writes" -gt 0
assert_true "sample:16 did not emit every write" test "$samp_writes" -lt 256
samp_final=$(sed -n 's/.*"final_seq": \([0-9]*\).*/\1/p' "$OUTSAMP/meta.json")
assert_eq "sample final_seq matches records" "$samp_final" "$samp_records"

# Old stop A must not revoke a newer session B's key. Use the test-only delay
# between publishing STOPPING and revoking the key: A's stop sleeps there,
# A is off'ed and B activates, then the old stop resumes. Fixed I/O after the
# old stop must be delivered to B; final_seq==records alone is insufficient.
KEYDELAY=/sys/module/dm_rtier/parameters/tier_debug_trace_key_delay_ms
set_module_param "$KEYDELAY" 2000 || abort "arm trace key delay"
KEYA=900001
printf 'prepare %s sample:1' "$KEYA" > "$TRACE"
printf 'activate %s' "$KEYA" > "$TRACE"
( printf 'stop %s' "$KEYA" > "$TRACE" ) &
STOP_OLD=$!
sleep 0.1
printf 'off %s' "$KEYA" > "$TRACE"
assert_eq "old A off completes while stop is delayed" 0 "$?"
OUTK2=$(mktemp -d "$SCRATCH_DIR/t45-key-out.XXXXXX")
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$OUTK2" \
	--mode sample:1 --duration 6 > "$OUTK2/collect.log" 2>&1 &
CPIDK2=$!
sleep 0.8
wait "$STOP_OLD"
assert_eq "old delayed stop exits cleanly" 0 "$?"
dd if=/dev/zero of="/dev/mapper/$DM" bs=4k count=16 \
	oflag=direct status=none 2>/dev/null
wait "$CPIDK2"
assert_eq "B collector exits zero after old stop" 0 "$?"
"$TOOLS_DIR/src/dmrt-trace" decode "$OUTK2/events.bin" \
	> "$OUTK2/decoded.csv" 2>"$OUTK2/decode.err"
assert_eq "B decode exits zero" 0 "$?"
key_records=$(grep -c '^record,' "$OUTK2/decoded.csv" || true)
key_writes=$(grep -c ',op=WRITE,status=OK' "$OUTK2/decoded.csv" || true)
assert_true "B emitted events after old stop" test "$key_records" -gt 0
assert_true "B still received fixed I/O after old stop" test "$key_writes" -ge 16
key_final=$(sed -n 's/.*"final_seq": \([0-9]*\).*/\1/p' "$OUTK2/meta.json")
assert_eq "B final_seq matches its records" "$key_final" "$key_records"
echo 0 > "$KEYDELAY"

# KILL (dying path): a flakey-on-cache target is forced dying via the
# documented test hook after a failed metadata flush. The next bio must be
# recorded as dispatch_status=KILL (1) before the target is torn down.
if dmsetup targets 2>/dev/null | grep -q '^flakey'; then
	ZDEV2=$(zloop_create 46 1024 64 4)
	CACHE2=$(loop_create t45-kill-cache 256M)
	FLK="${DM_PREFIX}45flk"
	DM2="${DM_PREFIX}45kill"
	LSZ2=$(blockdev --getsz "$CACHE2")
	echo "0 $LSZ2 flakey $CACHE2 0 1 0" | dmsetup create "$FLK"
	track_dm "$FLK"
	"$DMRADM" --format "/dev/mapper/$FLK" "$ZDEV2" --force >/dev/null 2>&1
	dm_create_rtier "$DM2" "/dev/mapper/$FLK" "$ZDEV2"
	sleep 0.5
	cache_spec=$(lsblk -dn -o MAJ:MIN "/dev/mapper/$FLK" | tr -d ' ')
	INST2=""
	for d in /sys/kernel/debug/dm-rtier/instances/*; do
		[ -d "$d" ] || continue
		[ "$(cat "$d/dev" 2>/dev/null)" = "$cache_spec" ] && INST2=${d##*/}
	done
	if [ -n "$INST2" ]; then
		OUTK=$(mktemp -d "$SCRATCH_DIR/t45-kill.XXXXXX")
		( "$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST2" \
			--out "$OUTK" --mode sample:1 --duration 3 \
			> "$OUTK/collect.log" 2>&1; echo $? > "$OUTK/rc" ) &
		CPIDK=$!
		sleep 0.4
		set_module_param /sys/module/dm_rtier/parameters/tier_debug_bdev_dying 1
		echo "0 $LSZ2 flakey $CACHE2 0 0 1 1 error_writes" | \
			dmsetup reload "$FLK"
		dmsetup resume "$FLK"
		dd if=/dev/null of="/dev/mapper/$DM2" bs=4k count=0 \
			conv=notrunc,fsync status=none 2>/dev/null || true
		sleep 0.6
		dd if=/dev/zero of="/dev/mapper/$DM2" bs=4k count=1 \
			oflag=direct status=none 2>/dev/null || true
		wait "$CPIDK"
		# Disarm immediately: the hook is global and the next target I/O
		# (main DM below) would otherwise be forced dying too.
		echo 0 > /sys/module/dm_rtier/parameters/tier_debug_bdev_dying
		assert_eq "KILL collector exits zero" 0 "$(cat "$OUTK/rc")"
		"$TOOLS_DIR/src/dmrt-trace" decode "$OUTK/events.bin" \
			> "$OUTK/decoded.csv" 2>/dev/null
		kill_dispatch=$(grep -c ',status=KILL' "$OUTK/decoded.csv" || true)
		assert_true "dying target produced KILL dispatch" \
			test "$kill_dispatch" -ge 1
	else
		skip "KILL dispatch construction" "no debugfs instance for flakey target"
	fi
else
	skip "KILL dispatch construction" "dm-flakey unavailable"
fi

# Session filtering: a second collector on the same instance must fail while
# the first session is gone only after stop/off. The collector performed off.
assert_contains "after collector off" "$(cat "$TRACE")" "state off"
assert_eq "prepare after off accepted" 0 "$(printf 'prepare 555 sample:1' "$TOKEN" > "$TRACE"; echo $?)"
printf 'off 555' > "$TRACE"

# Tail-loss detector: the debug knob numbers one event but does not write it
# to the ring; the collector must report final_seq > records and set
# tail_unverified instead of claiming a complete trace.
DROPPARAM=/sys/module/dm_rtier/parameters/tier_debug_trace_drop_last
if [ -w "$DROPPARAM" ]; then
	OUT2=$(mktemp -d "$SCRATCH_DIR/t45-tail.XXXXXX")
	( "$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" \
		--out "$OUT2" --mode sample:1 --duration 2 \
		> "$OUT2/collect.log" 2>&1; echo $? > "$OUT2/rc" ) &
	CPID2=$!
	sleep 0.5
	set_module_param "$DROPPARAM" 1
	dd if=/dev/zero of="/dev/mapper/$DM" bs=4k count=1 oflag=direct status=none 2>/dev/null || true
	wait "$CPID2"
	assert_eq "tail collector exits zero" 0 "$(cat "$OUT2/rc")"
	assert_contains "tail loss sets tail_unverified" \
		"$(cat "$OUT2/meta.json")" '"tail_unverified": true'
else
	skip "tail-loss drop hook" "loaded module has no tier_debug_trace_drop_last"
fi

# Migration events: build a standard 6-cache-zone pair, demote one chunk and
# promote it back through the ghost path while the collector is active. This
# exercises candidate/start/copy-done/retire and ghost submit/start/map-published
# with the same request/session bindings.
MAIN_DM=$DM
MAIN_CACHE=$CACHE
MAIN_ZDEV=$ZDEV
MAIN_INST=$INST
DM=dmrt-t45mig
ZDEV=$(zloop_create 90 1024 64 4) || { fail "create migration zloop"; print_summary "tracepoint P0"; exit 1; }
CACHE=$(loop_create t45mig-cache 512M) || { fail "create migration cache"; print_summary "tracepoint P0"; exit 1; }
start_pair || { fail "create migration target"; print_summary "tracepoint P0"; exit 1; }
sleep 1
set_target_param "$DM" reclaim_cache_free_hwm 0 || fail "pin migration reclaim hwm"
set_target_param "$DM" tier_enable 1 || fail "enable migration"
set_target_param "$DM" tier_promote_ghost 1 || fail "enable ghost promotion"
set_target_param "$DM" tier_promote_heat 0 || fail "disable heat promotion"
set_target_param "$DM" tier_shadow 0 || fail "disable migration shadow"
set_module_param "$GHOST_COOLDOWN_P" 1 || fail "pin ghost cooldown"
set_module_param "$SLICE_P" 0 || fail "clear debug copy slice"
mcache_spec=$(lsblk -dn -o MAJ:MIN "$CACHE" | tr -d ' ')
INSTM=""
for d in /sys/kernel/debug/dm-rtier/instances/*; do
	[ -d "$d" ] || continue
	[ "$(cat "$d/dev" 2>/dev/null)" = "$mcache_spec" ] && INSTM=${d##*/}
done
[ -n "$INSTM" ] || { fail "find migration debugfs instance"; print_summary "tracepoint P0"; exit 1; }
OUTM=$(mktemp -d "$SCRATCH_DIR/t45-migrate-out.XXXXXX")
MTRACE="/sys/kernel/debug/dm-rtier/instances/$INSTM/trace"
( "$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INSTM" \
	--out "$OUTM" --mode sample:1 --duration 25 --rings 512 \
	> "$OUTM/collect.log" 2>&1; echo $? > "$OUTM/rc" ) &
CPIDM=$!
# Wait for the collector session to reach active before generating the
# demotion: with 512-page rings startup can take longer than a fixed sleep,
# and dispatch events before activate are legitimately not recorded.
for _i in $(seq 1 100); do
	grep -q 'state active' "$MTRACE" 2>/dev/null && break
	sleep 0.1
done
grep -q 'state active' "$MTRACE" 2>/dev/null || \
	fail "migration collector did not activate"
demote_chunk 2 || fail "demote a chunk"
# The reclaim gate is still closed (hwm 0): one read makes the worker
# refuse the ghost promotion; the request must still end with GIVE_UP.
read_chunk4k "$DM" 2
wait_promo "$DM" gated 1 || fail "wait for gate reject"
sleep 2
# A second demoted chunk exercises the -EINTR retry exhaustion path under
# the debug copy slice (one block per round): the fourth -EINTR must
# terminate with GIVE_UP reason=EINTR.
demote_chunk 3 || fail "demote a second chunk"
set_module_param "$SLICE_P" 1 || fail "pin copy slice"
set_target_param "$DM" reclaim_cache_free_hwm 60 || fail "reopen promotion gate"
read_chunk4k "$DM" 3
wait_promo "$DM" cooldowns 2 || fail "wait for EINTR exhaustion give-up"
set_module_param "$SLICE_P" 0 || fail "clear copy slice"
sleep 2
read_chunk4k "$DM" 2
wait_promo "$DM" moved 1 || fail "wait for ghost promotion"
wait "$CPIDM"
assert_eq "migration collector exits zero" 0 "$(cat "$OUTM/rc")"
"$TOOLS_DIR/src/dmrt-trace" decode "$OUTM/events.bin" \
	> "$OUTM/decoded.csv" 2>"$OUTM/decode.err"
assert_eq "migration decode exits zero" 0 "$?"
mig_reclaim=$(grep -c ',reclaim,' "$OUTM/decoded.csv" || true)
mig_promote=$(grep -c ',promote,' "$OUTM/decoded.csv" || true)
assert_true "reclaim emitted reclaim records" test "$mig_reclaim" -ge 1
assert_true "ghost promotion emitted promote records" test "$mig_promote" -ge 1
assert_true "reclaim candidate action is present" \
	grep -q ',reclaim,.*action=CANDIDATE,' "$OUTM/decoded.csv"
assert_true "reclaim start action is present" \
	grep -q ',reclaim,.*action=START,' "$OUTM/decoded.csv"
assert_true "reclaim candidate carries the reclaim reason" \
	grep -q ',reclaim,.*origin=RECLAIM,reason=RECLAIM,' "$OUTM/decoded.csv"
assert_true "promote start action is present" \
	grep -q ',promote,.*action=START,' "$OUTM/decoded.csv"
assert_true "promote map-published action is present" \
	grep -q ',promote,.*action=MAP_PUBLISHED,' "$OUTM/decoded.csv"
assert_true "promote gate-reject action is present" \
	grep -q ',promote,.*action=GATE_REJECT,' "$OUTM/decoded.csv"
assert_true "promote EINTR exhaustion emits GIVE_UP" \
	grep -q ',promote,.*action=GIVE_UP,.*reason=EINTR,' "$OUTM/decoded.csv"
gate_req=$(sed -n 's/.*promote,req=\([0-9]*\),.*action=GATE_REJECT,.*/\1/p' "$OUTM/decoded.csv" | head -1)
assert_true "gate reject carries a request id" [ -n "$gate_req" ]
assert_true "gate reject request ends with GIVE_UP" \
	grep -q ",promote,req=$gate_req,.*action=GIVE_UP," "$OUTM/decoded.csv"
assert_false "migration records carry only non-zero request ids" \
	grep -Eq ',reclaim,req=0,|,promote,req=0,' "$OUTM/decoded.csv"
# The migration target also reclaims an empty zone before the demotion, so
# compare the candidate/start/copy-done/retire records of the demotion
# request (identified by its START), not the first candidate in the file.
demote_start_req=$(sed -n 's/.*reclaim,req=\([0-9]*\),.*action=START,.*/\1/p' "$OUTM/decoded.csv" | tail -1)
promote_map_req=$(sed -n 's/.*promote,req=\([0-9]*\),.*action=MAP_PUBLISHED,.*/\1/p' "$OUTM/decoded.csv" | head -1)
assert_true "reclaim demote candidate shares the start request id" \
	grep -q ",reclaim,req=$demote_start_req,.*action=CANDIDATE," "$OUTM/decoded.csv"
assert_true "reclaim demote copy-done shares the start request id" \
	grep -q ",reclaim,req=$demote_start_req,.*action=COPY_DONE," "$OUTM/decoded.csv"
assert_true "reclaim demote retire shares the start request id" \
	grep -q ",reclaim,req=$demote_start_req,.*action=RETIRE," "$OUTM/decoded.csv"
assert_true "promote map-published request has a START with its id" \
	grep -q ",promote,req=$promote_map_req,.*action=START," "$OUTM/decoded.csv"
# Every reclaim candidate in a complete trace must have a terminal result
# (START/RETIRE/ERROR/etc.) with the same request id; a CANDIDATE-only
# request otherwise looks permanently in flight.
reclaim_candidate_only=0
while read -r req; do
	[ -n "$req" ] || continue
	if ! grep -Eq ",reclaim,req=$req,.*action=(START|COPY_DONE|RETIRE|ERROR|REUSE)," "$OUTM/decoded.csv"; then
		reclaim_candidate_only=1
		break
	fi
done < <(sed -n 's/.*reclaim,req=\([0-9]*\),.*action=CANDIDATE,.*/\1/p' "$OUTM/decoded.csv")
assert_eq "every reclaim candidate has a terminal result" 0 "$reclaim_candidate_only"
# Every promote START in this uninterrupted active-session run must have a
# terminal result (MAP_PUBLISHED or GIVE_UP) with the same request id.
promote_start_only=0
while read -r req; do
	[ -n "$req" ] || continue
	if ! grep -Eq ",promote,req=$req,.*action=(MAP_PUBLISHED|GIVE_UP)," "$OUTM/decoded.csv"; then
		promote_start_only=1
		break
	fi
done < <(sed -n 's/.*promote,req=\([0-9]*\),.*action=START,.*/\1/p' "$OUTM/decoded.csv")
assert_eq "every promote start has a terminal result" 0 "$promote_start_only"
assert_true "migration records carry format hash meta" \
	grep -q '"format_hash": "0x' "$OUTM/meta.json"
dm_remove_safe "$DM"
DM=$MAIN_DM
CACHE=$MAIN_CACHE
ZDEV=$MAIN_ZDEV
INST=$MAIN_INST

# A collector running when the target is suspended must finalize the archive:
# heartbeat fails, but the collector still stops, verifies DRAINED/token/gen,
# disables/drains and writes meta.json. It must not die before the final drain.
OUTS=$(mktemp -d "$SCRATCH_DIR/t45-suspend-out.XXXXXX")
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$OUTS" \
	--mode sample:1 --duration 10 > "$OUTS/collect.log" 2>&1 &
CPIDS=$!
sleep 0.8
dmsetup suspend "$DM" >/dev/null 2>&1
wait "$CPIDS"
assert_eq "collector exits zero when target is suspended" 0 "$?"
assert_true "suspend collector wrote events.bin" test -s "$OUTS/events.bin"
assert_true "suspend collector wrote meta.json" test -s "$OUTS/meta.json"
assert_contains "suspend collector marks early stop" \
	"$(cat "$OUTS/meta.json")" '"early_stop": true'
assert_contains "suspend collector verifies drained final" \
	"$(cat "$OUTS/meta.json")" '"final_verified": true'
dmsetup resume "$DM" >/dev/null 2>&1

# Suspended instance must not leak a STOPPING session forever: set_active(false)
# leaves the lease armed; after the lease expires it must reclaim the drained
# session even without an off(). This is the reload/suspend -EBUSY guard.
LEASE_TOKEN=888
printf "prepare %s sample:1" "$LEASE_TOKEN" > "$TRACE"
printf "activate %s" "$LEASE_TOKEN" > "$TRACE"
dmsetup suspend "$DM" >/dev/null 2>&1
lease_cleared=0
for _i in $(seq 1 45); do
	if grep -q 'state off' "$TRACE" 2>/dev/null; then
		lease_cleared=1
		break
	fi
	sleep 1
done
dmsetup resume "$DM" >/dev/null 2>&1
assert_eq "lease reclaims a suspended drained session" 1 "$lease_cleared"
assert_contains "suspended session becomes off" "$(cat "$TRACE")" "state off"

# Teardown with an idle control fd: open() must not pin the target's trace
# state. dtr has to drain only in-flight file operations and producers, not
# every idle collector fd. A concurrent heartbeat loop exercises the
# close-entry / rearm race as well.
# A live collector + idle active/trace fds while the target is deleted must not
# block dtr. The collector sees heartbeat/stop/read failures and must still
# drain and archive a partial result marked tail_unverified.
OUTD=$(mktemp -d "$SCRATCH_DIR/t45-delete-out.XXXXXX")
"$TOOLS_DIR/src/dmrt-trace" collect --instance-id "$INST" --out "$OUTD" \
	--mode sample:1 --duration 10 > "$OUTD/collect.log" 2>&1 &
CPIDD=$!
sleep 0.8
exec 8<"${TRACE%/trace}/active"
exec 9<>"$TRACE"
dm_remove_safe "$DM"
removed=$?
wait "$CPIDD"
cpid_rc=$?
assert_eq "target removal with live collector/idle fd succeeds" 0 "$removed"
assert_eq "delete collector exits zero" 0 "$cpid_rc"
assert_true "delete collector wrote meta.json" test -s "$OUTD/meta.json"
assert_contains "delete collector marks tail unverified" \
	"$(cat "$OUTD/meta.json")" '"tail_unverified": true'
assert_contains "delete collector has no trusted final" \
	"$(cat "$OUTD/meta.json")" '"final_verified": false'
exec 9>&-
exec 8<&-
assert_true "removed target no longer exists" \
	test ! -e "/dev/mapper/$DM"

# ENQUEUE_FAIL is an enqueue decision event, not an errno-carrying copy
# outcome: schema status is fixed at 0 and the reject class is in reason.
if have_cmd python3; then
	ENQ="$SCRATCH_DIR/t45-enqueue-fail.bin"
	python3 - "$ENQ" <<'PYEOF'
import struct, sys
path = sys.argv[1]
fh = struct.pack("<IHHIIQQQQQII", 0x54524d44, 1, 64, 0,
		 0x01020304, 1, 2, 3, 100, 200, 256, 0)
rh = struct.pack("<HHIQIIQQ", 2, 82, 0, 150, 0, 0, 1, 1)
body = struct.pack("<QIIIQIiHBBBb", 7, 9, 0xffffffff, 0xffffffff,
		   0, 0, 0, 0, 11, 2, 14, 0)
open(path, "wb").write(fh + rh + body)
PYEOF
	enq_out=$("$TOOLS_DIR/src/dmrt-trace" decode "$ENQ" 2>/dev/null)
	enq_rc=$?
	assert_eq "synthetic ENQUEUE_FAIL decode exits zero" 0 "$enq_rc"
	assert_contains "ENQUEUE_FAIL carries reason and status=0" \
		"$enq_out" "action=ENQUEUE_FAIL,origin=SWAP,reason=OTHER,status=OK"
else
	skip "ENQUEUE_FAIL decode fixture" "python3 unavailable"
fi

assert_no_kernel_oops "no kernel oops"
print_summary "tracepoint P0"
