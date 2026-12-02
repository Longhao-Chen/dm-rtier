#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Recovery from the SMR-side mapping mirror.
#
# The acceptance criterion of this feature is: data that reclaim has already
# migrated to the zoned device must still be readable, with an identical
# checksum, after the regular (SSD) device has been destroyed and its metadata
# rebuilt with "dmradm --recover-from-smr". Asserting that the tool exits 0 is
# not enough - a recovery that produced an all-unmapped map would satisfy that.
#
# The payload is therefore written to the raw target (no filesystem, so nothing
# rewrites it behind our back), reclaim is driven until the chunks have been
# migrated to the zoned device, and the checksum of the very same byte range is
# compared after recovery.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "recover from smr"

if ! is_root; then
	skip "recover tests" "requires root"; print_summary "recover from smr"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "recover tests" "dmradm not built"; print_summary "recover from smr"; exit 0
fi
if ! have_zloop; then
	skip "recover tests" "zloop unavailable"; print_summary "recover from smr"; exit 0
fi

DM="${DM_PREFIX}rec"
DATA_MB=64
DATA_IMG="$SCRATCH_DIR/recover-data.bin"
READ_IMG="$SCRATCH_DIR/recover-read.bin"

dmesg_mark

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

# Free cache zones, as reported by the target status ("<free>/<total> cache").
cache_free() {
	dmsetup status "$1" 2>/dev/null | grep -oP '\d+(?=/\d+ cache)'
}

ckpt_state() { dmsetup status "$1" 2>/dev/null | grep -oP 'ckpt \K(on|off)'; }
ckpt_gen()   { dmsetup status "$1" 2>/dev/null | grep -oP 'ckpt \S+ gen \K\d+'; }


# dmsetup remove can transiently fail with EBUSY because udev opens the device
# after the last write. Settle first.
dmr_stop() {
	sync
	udevadm settle >/dev/null 2>&1
	"$DMRADM" --stop "$1" "$2" >/dev/null 2>&1
}

dump_field() {
	"$DMRADM" --dump-ckpt "$ZDEV" 2>/dev/null | grep -oP "$1"
}

# Read the 32-byte label field (offset 68) of a checkpoint slot super block.
# SLOT_A_SB / SLOT_B_SB are device-local 4K block numbers; on the zoned device
# the tertiary zone starts at block 0, so they are also the dd seek offsets.
ckpt_slot_label() {
	dd if="$ZDEV" bs=4096 skip="$1" count=1 status=none |
		dd bs=1 skip=68 count=32 status=none | tr -d '\0'
}
ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; exit 1; }
CACHE=$(loop_create rc-cache 512M) || { fail "create cache device"; exit 1; }

# ---------------------------------------------------------------------------
# Build a target, write known data, migrate it to the zoned device
# ---------------------------------------------------------------------------

assert_true "format the two-device target" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$DM"
assert_true "start the target" "$DMRADM" --start "$CACHE" "$ZDEV"
track_dm "$DM"

# The tiering gate (reclaim_cache_free_hwm, default 20) would block the
# idle reclaim that migrates the payload to the SMR: pin the legacy
# behaviour (0 = gate disabled); common_cleanup restores it on exit.
set_target_param "$DM" reclaim_cache_free_hwm 0

assert_eq "checkpoint mirroring is enabled" "on" "$(ckpt_state "$DM")"

# The DM identity must survive the recovery unchanged, so record it now.
DM_UUID_BEFORE=$(dmsetup info -c --noheadings -o uuid "$DM")
assert_contains "the DM UUID carries the dmr- prefix" "$DM_UUID_BEFORE" "dmr-"

dd if=/dev/urandom of="$DATA_IMG" bs=1M count="$DATA_MB" status=none
SUM_BEFORE=$(sha256sum "$DATA_IMG" | awk '{print $1}')
dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count="$DATA_MB" \
	conv=fsync status=none
ok "wrote ${DATA_MB}MiB of known data to the target"

# Pin that the payload really is on the target before anything else happens, so
# that a later mismatch cannot be blamed on the write itself.
SUM_LIVE=$(dd if="/dev/mapper/$DM" bs=1M count="$DATA_MB" status=none | \
	sha256sum | awk '{print $1}')
assert_eq "the target returns the data it was given" "$SUM_BEFORE" "$SUM_LIVE"

CACHE_BUSY=$(cache_free "$DM")
reclaim_settle "$DM"
CACHE_AFTER=$(cache_free "$DM")
assert_true "reclaim migrated the data off the cache ($CACHE_BUSY -> $CACHE_AFTER)" \
	[ "${CACHE_AFTER:-0}" -gt "${CACHE_BUSY:-0}" ]

assert_true "checkpoint message succeeds" dmsetup message "$DM" 0 ckpt
GEN1=$(ckpt_gen "$DM")
assert_true "the checkpoint generation advanced past the format-time one" \
	[ "${GEN1:-0}" -ge 1 ]

assert_true "stop the target" dmr_stop "$CACHE" "$ZDEV"
CREATED_DM=()

# ---------------------------------------------------------------------------
# dump-ckpt: read-only, and the mirror is not empty
# ---------------------------------------------------------------------------

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1); rc=$?
assert_eq "dump-ckpt succeeds" "0" "$rc"
assert_contains "dump-ckpt reports a valid tertiary SB" "$out" \
	"Tertiary super block: valid"
assert_contains "dump-ckpt reports the CKPT feature" "$out" "CKPT"
assert_contains "dump-ckpt reports a valid checkpoint" "$out" "Checkpoint: valid"
assert_contains "dump-ckpt reports the minimum replacement capacity" "$out" \
	"minimum replacement SSD"

MAPPED=$(printf '%s' "$out" | grep -oP 'chunks: \d+ \(mapped \K\d+')
assert_true "the checkpoint mirrors at least one mapped chunk (got ${MAPPED:-0})" \
	[ "${MAPPED:-0}" -ge 1 ]

NR_MAP_BLOCKS=$(printf '%s' "$out" | grep -oP 'nr_map_blocks \K\d+')
NR_SHADOW_BLOCKS=$(printf '%s' "$out" | grep -oP 'nr_shadow_blocks \K\d+')
assert_true "the checkpoint reports its map size" [ -n "$NR_MAP_BLOCKS" ]
SLOT_A_SB=1
# slot B position: 1 (tertiary) + slot A size (1 SB + map + shadow + CRC).
SLOT_B_SB=$((2 + NR_MAP_BLOCKS + NR_SHADOW_BLOCKS +
	      (NR_MAP_BLOCKS + NR_SHADOW_BLOCKS + 1023) / 1024))

# ---------------------------------------------------------------------------
# Destroy the SSD and recover onto a replacement
# ---------------------------------------------------------------------------

losetup -d "$CACHE" || fail "detach the original cache device"
rm -f "$SCRATCH_DIR/rc-cache.img"
CACHE=""

NEW_CACHE=$(loop_create rc-newcache 512M) || \
	{ fail "create replacement cache"; exit 1; }

out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --dry-run 2>&1); rc=$?
assert_eq "dry-run succeeds" "0" "$rc"
assert_contains "dry-run writes nothing" "$out" "Dry run: nothing written"
assert_contains "dry-run reports the chunk classification" "$out" "recovered,"
assert_contains "dry-run reports the known stale chunk count" "$out" \
	"Known stale chunks"
# A dry run must leave the replacement device untouched.
assert_not_contains "dry-run left no metadata behind" \
	"$("$DMRADM" --check "$NEW_CACHE" "$ZDEV" 2>&1)" "No error detected"

out=$("$DMRADM" --recover-from-smr "$NEW_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "recover succeeds" "0" "$rc"
assert_contains "recover writes the primary metadata set" "$out" \
	"Writing primary metadata set"
assert_contains "recover writes the secondary metadata set" "$out" \
	"Writing secondary metadata set"
assert_contains "recover warns about checksum-based upper layers" "$out" \
	"checksum"
RECOVERED=$(printf '%s' "$out" | grep -oP 'Chunks: \K\d+')
assert_eq "recover restored exactly the mirrored chunks" "$MAPPED" "$RECOVERED"

out=$("$DMRADM" --check "$NEW_CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "check passes after recovery" "0" "$rc"
assert_contains "check reports no errors after recovery" "$out" \
	"No error detected"

out=$("$DMRADM" --start "$NEW_CACHE" "$ZDEV" 2>&1); rc=$?
assert_eq "recovered target starts" "0" "$rc"
track_dm "$DM"

# ---------------------------------------------------------------------------
# The acceptance criterion: migrated data survived, identity unchanged
# ---------------------------------------------------------------------------

assert_eq "the recovered DM device kept its name" "$DM" \
	"$(dmsetup info -c --noheadings -o name "$DM" 2>/dev/null)"
assert_eq "the recovered DM device kept its UUID" "$DM_UUID_BEFORE" \
	"$(dmsetup info -c --noheadings -o uuid "$DM" 2>/dev/null)"

dd if="/dev/mapper/$DM" of="$READ_IMG" bs=1M count="$DATA_MB" status=none
SUM_AFTER=$(sha256sum "$READ_IMG" | awk '{print $1}')
assert_eq "the migrated ${DATA_MB}MiB survived the SSD loss byte for byte" \
	"$SUM_BEFORE" "$SUM_AFTER"

assert_true "the recovered target accepts new writes" \
	dd if=/dev/zero of="/dev/mapper/$DM" bs=1M count=8 conv=fsync status=none

assert_true "stop the recovered target" dmr_stop "$NEW_CACHE" "$ZDEV"
CREATED_DM=()
rm -f "$READ_IMG"

# ---
# ---------------------------------------------------------------------------
# Relabel before the SSD loss must not block the recovery
#
# dmradm relabel rewrites the label of the primary/secondary/tertiary super
# blocks; the two recovery checkpoint slot headers on the zoned device used
# to keep the old label, so --recover-from-smr refused the intact checkpoint
# ("Checkpoint identity does not match the tertiary super block"). Relabel
# now refreshes the slot headers too (uuid-authoritative loader philosophy:
# a stale label with a matching uuid is a warning, never a refusal - the
# second recovery below re-stales the tertiary label to exercise that path).
# ---------------------------------------------------------------------------

relabel_case() {
	local rc out
	local rcache rnew rnew2

	rcache=$(loop_create rc-relabel 512M) || return 1
	"$DMRADM" --format "$rcache" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$rcache" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"

	dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count=16 conv=fsync \
		status=none
	reclaim_settle "$DM"
	dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
	dmr_stop "$rcache" "$ZDEV"
	CREATED_DM=()

	# Relabel the stopped target A -> B. The checkpoint slots were written
	# under label "$DM"; relabel must converge them to the new label.
	out=$("$DMRADM" --relabel "$rcache" "$ZDEV" --label="${DM}r" 2>&1)
	rc=$?
	assert_eq "relabel succeeds before the SSD loss" "0" "$rc"

	# Directly anchor both checkpoint slot headers: relabel must rewrite
	# their label (offset 68) and recompute the full-4K CRC (gen seed at
	# offset 8, crc at offset 16). This is what makes the later recover
	# warning-free, not just rc==0.
	assert_eq "checkpoint slot A label converged" "${DM}r" \
		"$(ckpt_slot_label "$SLOT_A_SB")"
	assert_eq "checkpoint slot B label converged" "${DM}r" \
		"$(ckpt_slot_label "$SLOT_B_SB")"
	if have_cmd python3; then
		python3 - "$ZDEV" "$SLOT_A_SB" "$SLOT_B_SB" "${DM}r" <<'PY'
import os, sys
CRCPOLY = 0xedb88320
def crc32(seed, data):
    c = seed
    for byte in data:
        c ^= byte
        for _ in range(8):
            c = (c >> 1) ^ (CRCPOLY if c & 1 else 0)
    return c & 0xffffffff
dev, a, b, want = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4].encode()
fd = os.open(dev, os.O_RDONLY)
try:
    for name, blk in (("A", a), ("B", b)):
        buf = bytearray(os.pread(fd, 4096, blk * 4096))
        assert bytes(buf[0:4]) == b"KCTR", name + ": bad magic"
        assert int.from_bytes(buf[4:8], "little") == 1, name + ": bad version"
        label = bytes(buf[68:100]).split(b"\0", 1)[0]
        assert label == want, name + ": label " + repr(label)
        seed = int.from_bytes(buf[8:12], "little")
        stored = int.from_bytes(buf[16:20], "little")
        buf[16:20] = b"\0\0\0\0"
        calc = crc32(seed, bytes(buf))
        assert calc == stored, name + ": crc mismatch"
    print("both checkpoint slot headers refreshed and CRC-valid")
finally:
    os.close(fd)
PY
		rc=$?
		assert_eq "checkpoint slot headers are CRC-valid after relabel" "0" "$rc"
	else
		skip "checkpoint slot CRC re-verify" "python3 unavailable"
	fi

	rnew=$(loop_create rc-relabelnew 512M) || return 1
	out=$("$DMRADM" --recover-from-smr "$rnew" "$ZDEV" 2>&1); rc=$?
	assert_eq "recover succeeds after a relabel" "0" "$rc"
	assert_not_contains "the relabelled checkpoint is not refused" "$out" \
		"does not match the tertiary"
	assert_not_contains "relabel leaves no stale-label warning" "$out" \
		"checkpoint label differs"

	# Stale-label tolerance: revert the tertiary super block label to the
	# pre-relabel one (valid CRC) on a copy of the zoned side... the uuid
	# still matches, so recovery must proceed with a warning instead of
	# refusing the intact checkpoint. dmradm relabel has no "downgrade"
	# of a running pair here; patch the tertiary label bytes directly.
	if have_cmd python3; then
		python3 - "$ZDEV" "$DM" <<'PY'
import os, sys
CRCPOLY = 0xedb88320
def crc32(seed, data):
    c = seed
    for byte in data:
        c ^= byte
        for _ in range(8):
            c = (c >> 1) ^ (CRCPOLY if c & 1 else 0)
    return c & 0xffffffff
dev, old = sys.argv[1], sys.argv[2]
fd = os.open(dev, os.O_RDWR)
try:
    sb = bytearray(os.pread(fd, 4096, 0))   # tertiary super block
    # label at offset 48 (32 bytes), crc at offset 44, gen at offset 8
    sb[48:80] = old.encode() + b'\0' * (32 - len(old))
    seed = int.from_bytes(sb[8:12], 'little')
    sb[44:48] = b'\x00\x00\x00\x00'
    sb[44:48] = crc32(seed, bytes(sb)).to_bytes(4, 'little')
    assert os.pwrite(fd, bytes(sb), 0) == 4096
    os.fsync(fd)
finally:
    os.close(fd)
PY
		rc=$?
		if [ $rc -eq 0 ]; then
			rnew2=$(loop_create rc-rnew2 512M) || return 1
			out=$("$DMRADM" --recover-from-smr "$rnew2" "$ZDEV" 2>&1)
			rc=$?
			assert_eq "recover tolerates a stale label (uuid matches)" 				"0" "$rc"
			assert_contains "the stale label is a warning, not a refusal" 				"$out" "uuid matches"
			losetup -d "$rnew2" >/dev/null 2>&1
			rm -f "$SCRATCH_DIR/rc-rnew2.img"
		else
			skip "stale label tolerance" "tertiary label patch failed"
		fi
	fi

	# T4: a damaged tertiary super block must not block repair of the SSD
	# metadata sets (the tertiary copy is redundant), but the skipped
	# tertiary/checkpoint validation must be reported, not silent. Zeroing
	# zoned block 0 is legal here: the checkpoint run advanced the zone
	# write pointer past it (same mechanics as the relabel block above).
	if have_cmd python3; then
		python3 - "$ZDEV" <<'PY'
import os, sys
dev = sys.argv[1]
fd = os.open(dev, os.O_RDWR)
try:
    os.pwrite(fd, b'\0' * 4096, 0)
    os.fsync(fd)
finally:
    os.close(fd)
PY
		rc=$?
		if [ $rc -eq 0 ]; then
			out=$("$DMRADM" --repair "$rcache" "$ZDEV" 2>&1); rc=$?
			assert_eq "repair tolerates a damaged tertiary super block" \
				"0" "$rc"
			assert_contains "repair warns about the skipped tertiary check" \
				"$out" "tertiary super block check failed"
		else
			skip "damaged tertiary repair" "tertiary clobber failed"
		fi
	fi

	losetup -d "$rnew" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/rc-relabelnew.img"
	losetup -d "$rcache" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/rc-relabel.img"
	return 0
}

if relabel_case; then
	ok "relabel-before-loss recovery exercised"
else
	fail "relabel-before-loss recovery setup"
fi

# Torn checkpoint: damaging either slot must fall back to the other
# ---------------------------------------------------------------------------

# Prepare a target whose two slots both hold a real (non-empty) mirror with
# different generations, then damage one slot's super block and recover.
torn_slot_case() {
	local slot_name="$1" slot_block="$2"
	local cache tmp out rc gen_before gen_after

	cache=$(loop_create rc-torn 512M) || return 1
	"$DMRADM" --format "$cache" "$ZDEV" --force --label="$DM" \
		>/dev/null 2>&1 || return 1
	"$DMRADM" --start "$cache" "$ZDEV" >/dev/null 2>&1 || return 1
	track_dm "$DM"

	dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count=16 conv=fsync \
		status=none
	reclaim_settle "$DM"
	dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
	dd if=/dev/urandom of="/dev/mapper/$DM" bs=1M count=8 conv=fsync \
		status=none
	reclaim_settle "$DM"
	dmsetup message "$DM" 0 ckpt >/dev/null 2>&1 || return 1
	dmr_stop "$cache" "$ZDEV"
	CREATED_DM=()
	losetup -d "$cache" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/rc-torn.img"

	gen_before=$(dump_field 'generation \K\d+')

	dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek="$slot_block" \
		conv=notrunc,fsync status=none

	out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1)
	assert_contains "damaging slot $slot_name still leaves a valid checkpoint" \
		"$out" "Checkpoint: valid"
	gen_after=$(printf '%s' "$out" | grep -oP 'generation \K\d+')
	# gen_after must be readable: defaulting it to 0 made the comparison
	# [ 0 -le gen_before ] always true, so a failed parse passed silently.
	assert_true "slot $slot_name: the surviving slot is not the damaged one" \
		[ -n "$gen_after" -a "$gen_after" -le "${gen_before:-0}" ]

	tmp=$(loop_create rc-tmpcache 512M) || return 1
	out=$("$DMRADM" --recover-from-smr "$tmp" "$ZDEV" --force 2>&1); rc=$?
	assert_eq "recover survives a torn slot $slot_name" "0" "$rc"
	assert_true "check passes after recovering from the surviving slot ($slot_name)" \
		"$DMRADM" --check "$tmp" "$ZDEV"
	losetup -d "$tmp" >/dev/null 2>&1
	rm -f "$SCRATCH_DIR/rc-tmpcache.img"
	return 0
}

torn_slot_case A "$SLOT_A_SB" || fail "torn slot A case setup"
torn_slot_case B "$SLOT_B_SB" || fail "torn slot B case setup"

# ---------------------------------------------------------------------------
# Both slots damaged: clean refusal, distinguishable from "never enabled"
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek="$SLOT_A_SB" \
	conv=notrunc,fsync status=none
dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek="$SLOT_B_SB" \
	conv=notrunc,fsync status=none

TMP_CACHE=$(loop_create rc-tmpcache 512M) || \
	{ fail "create loop device for the damaged cases"; exit 1; }

out=$("$DMRADM" --recover-from-smr "$TMP_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_ne "recover fails when both checkpoint slots are damaged" "0" "$rc"
assert_contains "recover reports a damaged checkpoint" "$out" "damaged"

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1); rc=$?
assert_ne "dump-ckpt fails when both slots are damaged" "0" "$rc"
assert_contains "dump-ckpt still reports the tertiary SB as valid" "$out" \
	"Tertiary super block: valid"
assert_contains "dump-ckpt distinguishes damage from 'never enabled'" "$out" \
	"Checkpoint: damaged"

# ---------------------------------------------------------------------------
# Damaged tertiary super block: third state, and the degraded switch
# ---------------------------------------------------------------------------

dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek=0 \
	conv=notrunc,fsync status=none

out=$("$DMRADM" --recover-from-smr "$TMP_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_ne "recover refuses a damaged tertiary SB by default" "0" "$rc"
assert_contains "recover points at --allow-missing-tertiary" "$out" \
	"allow-missing-tertiary"

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1)
assert_contains "dump-ckpt reports the tertiary SB as invalid" "$out" \
	"Tertiary super block: INVALID"

# Both slots are damaged as well here, so the degraded path must still refuse
# rather than proceed on garbage.
out=$("$DMRADM" --recover-from-smr "$TMP_CACHE" "$ZDEV" --force \
	--allow-missing-tertiary 2>&1); rc=$?
assert_ne "the degraded path still refuses damaged slots" "0" "$rc"

# ---------------------------------------------------------------------------
# Degraded recovery on an otherwise healthy device
# ---------------------------------------------------------------------------

DEG_CACHE=$(loop_create rc-degcache 512M) || \
	{ fail "create cache for the degraded case"; exit 1; }
assert_true "reformat for the degraded case" \
	"$DMRADM" --format "$DEG_CACHE" "$ZDEV" --force --label="$DM"
assert_true "start for the degraded case" \
	"$DMRADM" --start "$DEG_CACHE" "$ZDEV"
track_dm "$DM"
dd if="$DATA_IMG" of="/dev/mapper/$DM" bs=1M count=16 conv=fsync status=none
reclaim_settle "$DM"
assert_true "checkpoint the degraded-case target" dmsetup message "$DM" 0 ckpt
assert_true "stop the degraded-case target" dmr_stop "$DEG_CACHE" "$ZDEV"
CREATED_DM=()

# Wreck only the tertiary super block.
dd if=/dev/urandom of="$ZDEV" bs=4096 count=1 seek=0 \
	conv=notrunc,fsync status=none
BACKUP="$SCRATCH_DIR/tertiary.bak"
rm -f "$BACKUP"

out=$("$DMRADM" --recover-from-smr "$DEG_CACHE" "$ZDEV" --force \
	--allow-missing-tertiary --backup-tertiary="$BACKUP" 2>&1); rc=$?
assert_eq "degraded recovery succeeds with --allow-missing-tertiary" "0" "$rc"
assert_contains "degraded recovery warns loudly" "$out" "WARNING"
assert_contains "degraded recovery rebuilds the tertiary SB" "$out" \
	"Rebuilding tertiary super block"
assert_file_exists "the original tertiary block was backed up" "$BACKUP"
assert_true "check passes after a degraded recovery" \
	"$DMRADM" --check "$DEG_CACHE" "$ZDEV"
assert_true "the target starts after a degraded recovery" \
	"$DMRADM" --start "$DEG_CACHE" "$ZDEV"
track_dm "$DM"
assert_eq "checkpoint mirroring is enabled again" "on" "$(ckpt_state "$DM")"
assert_true "stop after the degraded recovery" dmr_stop "$DEG_CACHE" "$ZDEV"
CREATED_DM=()

# ---------------------------------------------------------------------------
# Checkpoint never enabled: must not be reported as damage
# ---------------------------------------------------------------------------

# conv_zones=0: the first zone of the zoned device is sequential, so format
# cannot maintain in-place ping-pong slots and skips the checkpoint entirely.
zloop_destroy 0
ZDEV=$(zloop_create 0 1024 64 0) || { fail "create sequential-only zloop"; exit 1; }
SEQ_CACHE=$(loop_create rc-seqcache 256M) || \
	{ fail "create cache for the sequential-only case"; exit 1; }

out=$("$DMRADM" --format "$SEQ_CACHE" "$ZDEV" --force \
	--label="${DM_PREFIX}seq" 2>&1); rc=$?
assert_eq "format succeeds without a conventional zone 0" "0" "$rc"
assert_contains "format warns that the checkpoint is disabled" "$out" \
	"disabling recovery checkpoint"
assert_true "check passes on a device without a checkpoint" \
	"$DMRADM" --check "$SEQ_CACHE" "$ZDEV"

out=$("$DMRADM" --dump-ckpt "$ZDEV" 2>&1); rc=$?
assert_ne "dump-ckpt fails when the checkpoint was never enabled" "0" "$rc"
assert_contains "dump-ckpt says the checkpoint was never enabled" "$out" \
	"never enabled"
assert_not_contains "'never enabled' is not reported as damage" "$out" "damaged"

out=$("$DMRADM" --recover-from-smr "$SEQ_CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_ne "recover refuses a device without a checkpoint" "0" "$rc"
assert_contains "recover says the checkpoint was never enabled" "$out" \
	"never enabled"

assert_true "the target still starts without a checkpoint" \
	"$DMRADM" --start "$SEQ_CACHE" "$ZDEV"
track_dm "${DM_PREFIX}seq"
assert_eq "checkpoint mirroring is off without a conventional zone 0" "off" \
	"$(ckpt_state "${DM_PREFIX}seq")"
assert_false "the checkpoint message fails when mirroring is off" \
	dmsetup message "${DM_PREFIX}seq" 0 ckpt
assert_true "stop the checkpoint-less target" dmr_stop "$SEQ_CACHE" "$ZDEV"
CREATED_DM=()

# ---------------------------------------------------------------------------
# Kernel health
# ---------------------------------------------------------------------------

assert_no_kernel_oops "no kernel oops during the recovery tests"
assert_true "module reference count is back to zero" wait_module_refcnt dm_rtier 0

print_summary "recover from smr"
