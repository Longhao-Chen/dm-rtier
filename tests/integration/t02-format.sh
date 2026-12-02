#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# dmradm formatting tests: geometry reporting, on-disk magic, labels, UUIDs,
# option handling and refusal to clobber existing metadata.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "dmradm --format"

if ! is_root; then
	skip "format tests" "requires root"; print_summary "dmradm --format"; exit 0
fi
if [ ! -x "$DMRADM" ]; then
	skip "format tests" "dmradm not built"; print_summary "dmradm --format"; exit 0
fi
if ! have_zloop; then
	skip "format tests" "zloop unavailable"; print_summary "dmradm --format"; exit 0
fi

ZDEV=$(zloop_create 0 2048 64 4) || { fail "create zloop device"; print_summary "dmradm --format"; exit 1; }
CACHE=$(loop_create fmt-cache 512M) || { fail "create cache device"; print_summary "dmradm --format"; exit 1; }
ok "created test devices ($CACHE + $ZDEV)"

# ---------------------------------------------------------------------------
# Basic format
# ---------------------------------------------------------------------------

out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_eq "format succeeds" "0" "$rc"
assert_contains "format reports host-managed device" "$out" "Host-managed"
assert_contains "format reports zone count" "$out" "32 zones"
assert_contains "format reports 4KB blocks" "$out" "16384 4KB data blocks per zone"
assert_contains "format writes primary metadata" "$out" "Writing primary metadata set"
assert_contains "format writes secondary metadata" "$out" "Writing secondary metadata set"
assert_contains "format writes tertiary metadata" "$out" "Writing tertiary metadata"
assert_contains "format completes" "$out" "Done."

# The magic is stored little-endian, so 0x52544952 ('RTIR') appears as RITR.
assert_eq "cache device magic is RITR (LE of RTIR)" "RITR" "$(sb_magic_ascii "$CACHE")"
assert_eq "zoned device magic is RITR (LE of RTIR)" "RITR" "$(sb_magic_ascii "$ZDEV")"

# ---------------------------------------------------------------------------
# Overwrite protection
# ---------------------------------------------------------------------------

# --force guards against clobbering content that libblkid recognises.
#
# dm-rtier's own metadata is not a blkid signature, so re-formatting an
# already formatted device legitimately does not require --force. A stray
# filesystem most realistically turns up on the regular cache device.
if have_cmd mkfs.ext4; then
	mkfs.ext4 -q -F "$CACHE" >/dev/null 2>&1
	if blkid "$CACHE" >/dev/null 2>&1; then
		out=$("$DMRADM" --format "$CACHE" "$ZDEV" 2>&1); rc=$?
		assert_ne "format over a filesystem without --force is refused" "0" "$rc"
		assert_contains "refusal mentions the existing filesystem" \
			"$out" "existing filesystem"
		assert_true "format over a filesystem with --force succeeds" \
			"$DMRADM" --format "$CACHE" "$ZDEV" --force
	else
		skip "overwrite protection" "blkid did not detect the test filesystem"
	fi
else
	skip "overwrite protection" "mkfs.ext4 unavailable"
fi

# ---------------------------------------------------------------------------
# Own-metadata overwrite guard
#
# blkid does not recognise dm-rtier metadata, so --format used to wipe an
# existing pair without --force silently. The magic probe at local block 0
# (primary SB on the regular device, tertiary on the zoned one) closes that
# gap: a device already carrying dm-rtier metadata must refuse.
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label=rtguard >/dev/null 2>&1
out=$("$DMRADM" --format "$CACHE" "$ZDEV" 2>&1); rc=$?
assert_ne "format over dm-rtier metadata without --force is refused" "0" "$rc"
assert_contains "refusal mentions the existing dm-rtier metadata" "$out" \
	"dm-rtier metadata"
assert_true "format over dm-rtier metadata with --force succeeds" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force

# ---------------------------------------------------------------------------
# Labels
# ---------------------------------------------------------------------------

assert_true "format accepts an explicit label" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --label=rtlabel
assert_eq "explicit label is stored on disk" "rtlabel" "$(sb_label "$CACHE")"

# Surrounding quotes that reach the command line literally (the user
# quoted inside the shell word, e.g. --label="'a b'") are stripped only
# when they form a matched pair. A lone leading quote must be kept
# literally - it used to be peeled by an unconditional length -2, which
# silently dropped the last character ('abcd became abc on disk).
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="'rtq'" >/dev/null 2>&1
assert_eq "a matched quote pair is stripped from the label" \
	"rtq" "$(sb_label "$CACHE")"
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="'rtq" >/dev/null 2>&1
assert_eq "a lone leading quote is kept literally (no truncation)" \
	"'rtq" "$(sb_label "$CACHE")"

# Without --label the tool derives one from the device serial or name.
"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
lbl=$(sb_label "$CACHE")
assert_contains "default label uses the dmr- prefix" "$lbl" "dmr-"
assert_not_contains "default label does not use the dmz- prefix" "$lbl" "dmz-"

# A label longer than the on-disk field must never overflow it.
long=$(printf 'x%.0s' $(seq 1 80))
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --label="$long" 2>&1); rc=$?
if [ $rc -ne 0 ]; then
	ok "over-long label is rejected"
else
	# Acceptance is only tolerable as a truncation to the field size:
	# the stored label must be non-empty and a prefix of the input
	# (an empty or unrelated label would be a regression).
	stored=$(sb_label "$CACHE")
	assert_eq "over-long label truncates to the field size" \
		"${long:0:31}" "$stored"
fi

# ---------------------------------------------------------------------------
# Relabel
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label=first >/dev/null 2>&1
assert_eq "label before relabel" "first" "$(sb_label "$CACHE")"
out=$("$DMRADM" --relabel "$CACHE" "$ZDEV" --label=second 2>&1); rc=$?
if [ $rc -eq 0 ]; then
	ok "relabel succeeds"
	assert_eq "relabel takes effect on disk" "second" "$(sb_label "$CACHE")"
else
	fail "relabel succeeds" "rc=$rc" "$out"
fi

# Relabel rewrites all three super blocks, and the tertiary one is the only
# one addressed by an absolute block number (SMR block 0). If it is written
# through the primary/secondary path instead (dmr_write_super() without the
# tertiary flag), the primary set is silently overwritten with a gen=0,
# FEAT_CKPT copy that still passes magic, CRC, version, location and geometry
# checks - "--check" stays green. These are the positive assertions that catch
# it: the primary super block must keep a non-zero generation and no feature
# flags, and the tertiary one must stay at SMR block 0 with the checkpoint bit.
assert_ne "relabel keeps a non-zero primary generation" "0" "$(sb_gen "$CACHE")"
assert_eq "relabel keeps the primary feature flags clear" "0" \
	"$(sb_features "$CACHE")"
# The primary super block is at the first zone of the regular device, which in
# the global block space starts right after the SMR: 32 zones x 16384 blocks.
assert_eq "relabel keeps the primary super block at its own block" \
	"$((32 * 16384))" "$(sb_sb_block "$CACHE")"
assert_eq "the tertiary super block stays at SMR block 0" "0" \
	"$(sb_sb_block "$ZDEV")"
assert_eq "the tertiary super block keeps the checkpoint feature bit" "1" \
	"$(( $(sb_features "$ZDEV") & 1 ))"
assert_true "check passes after relabel" "$DMRADM" --check "$CACHE" "$ZDEV"

# Relabel with a damaged tertiary super block must fail cleanly and
# leave both cache super blocks untouched (a relabel on a device the
# kernel could not mount must never half-rewrite the metadata). Only
# --format rewrites the tertiary super block, so a fresh format
# restores the clean state for the following sections.
"$DMRADM" --format "$CACHE" "$ZDEV" --force --label=first >/dev/null 2>&1
gen0=$(sb_gen "$CACHE")
dd if=/dev/zero of="$ZDEV" bs=4096 count=1 conv=notrunc,fsync status=none
out=$("$DMRADM" --relabel "$CACHE" "$ZDEV" --label=second 2>&1); rc=$?
assert_ne "relabel with a damaged tertiary superblock is refused" "0" "$rc"
assert_contains "the refusal reports the superblock check failure" "$out" \
	"uper block"
assert_eq "the refused relabel leaves the primary label unchanged" \
	"first" "$(sb_label "$CACHE")"
assert_eq "the refused relabel leaves the primary generation unchanged" \
	"$gen0" "$(sb_gen "$CACHE")"
"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1

# ---------------------------------------------------------------------------
# Metadata survives a re-read
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1
first=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1 | grep -o 'generation [0-9]*' | head -1)
assert_true "check reports a generation" [ -n "$first" ]
second=$("$DMRADM" --check "$CACHE" "$ZDEV" 2>&1 | grep -o 'generation [0-9]*' | head -1)
assert_eq "repeated check reads the same generation" "$first" "$second"

# ---------------------------------------------------------------------------
# Device count / type handling
# ---------------------------------------------------------------------------

# A single device is not a valid target: dm-rtier needs exactly two devices.
assert_false "format refuses a lone device" \
	"$DMRADM" --format "$ZDEV" --force
# A single regular device is also refused.
assert_false "format refuses a lone regular device" \
	"$DMRADM" --format "$CACHE" --force

# ---------------------------------------------------------------------------
# Argument handling
# ---------------------------------------------------------------------------

assert_false "no device is an error" "$DMRADM" --format
assert_false "nonexistent device is an error" \
	"$DMRADM" --format /dev/does-not-exist "$ZDEV"
assert_false "unknown operation is an error" "$DMRADM" --frobnicate "$CACHE" "$ZDEV"

# ---------------------------------------------------------------------------
# Option matrix: every "valid only with" refusal and the numeric bounds
# ---------------------------------------------------------------------------

# --reserve is format-only; --seq takes a strictly positive count.
out=$("$DMRADM" --check "$CACHE" "$ZDEV" --reserve=3 2>&1); rc=$?
assert_ne "--reserve with --check is refused" "0" "$rc"
assert_contains "the refusal names the option scope" "$out" "valid only"
out=$("$DMRADM" --check "$CACHE" "$ZDEV" --seq=2 2>&1); rc=$?
assert_ne "--seq with --check is refused" "0" "$rc"
assert_contains "the --seq refusal names the option scope" "$out" "valid only"
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --seq=0 2>&1); rc=$?
assert_ne "--seq=0 is refused" "0" "$rc"
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --reserve=51 2>&1); rc=$?
assert_ne "--reserve=51 is refused" "0" "$rc"
assert_contains "the refusal names the maximum" "$out" "max 50"

# A negative --reserve must be refused before the unsigned wrap: it
# used to silently format a 1-chunk layout (the huge wrapped
# percentage was clamped down to "reserve everything but one chunk").
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --reserve=-1 2>&1); rc=$?
assert_ne "--reserve=-1 is refused" "0" "$rc"
assert_contains "the refusal names the maximum" "$out" "max 50"
# The refusal must come before any write: the device keeps its
# previous (non-degenerate) layout.
nr_chunks=$("$DMRADM" --dump "$CACHE" "$ZDEV" 2>/dev/null | \
	grep -oP 'chunks: \K\d+' | head -1)
assert_true "the refused format keeps the chunk count ($nr_chunks)" \
	[ "${nr_chunks:-0}" -gt 1 ]

# --json and --dump-bitmap are dump-only options; unknown options are
# refused outright.
assert_false "--json with --format is refused" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --json
assert_false "an unknown option is refused" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --bogus
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force --bogus 2>&1); rc=$?
assert_ne "the unknown option reports an error" "0" "$rc"

# --reserve=0 is the documented "no headroom" value and must format.
assert_true "--reserve=0 formats" \
	"$DMRADM" --format "$CACHE" "$ZDEV" --force --reserve=0

# --dump-ckpt takes exactly one device and no dump-meta-only options.
assert_false "--dump-ckpt with two devices is refused" \
	"$DMRADM" --dump-ckpt "$CACHE" "$ZDEV"
assert_false "--dump-ckpt with --json is refused" \
	"$DMRADM" --dump-ckpt "$ZDEV" --json
assert_true "--dump-ckpt on the zoned device works" \
	"$DMRADM" --dump-ckpt "$ZDEV" >/dev/null 2>&1
assert_true "--vverbose is accepted by check" \
	"$DMRADM" --check "$CACHE" "$ZDEV" --vverbose

# ---------------------------------------------------------------------------
# Busy / mounted refusal: write operations on a device the kernel or
# a target holds must be refused (the dump alone is allowed to read
# through).
# ---------------------------------------------------------------------------

"$DMRADM" --format "$CACHE" "$ZDEV" --force --label="${DM_PREFIX}2busy" \
	>/dev/null 2>&1
"$DMRADM" --start "$CACHE" "$ZDEV" >/dev/null 2>&1
track_dm "${DM_PREFIX}2busy"
out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force 2>&1); rc=$?
assert_ne "format on the backing device of a live target is refused" "0" "$rc"
assert_contains "the refusal reports the holder" "$out" "in use"
assert_true "the dump still reads through the live target" \
	"$DMRADM" --dump "$CACHE" "$ZDEV" >/dev/null 2>&1
"$DMRADM" --stop "$CACHE" "$ZDEV" >/dev/null 2>&1
CREATED_DM=()

if have_cmd mkfs.ext4; then
	mkfs.ext4 -q -F "$CACHE" >/dev/null 2>&1
	MNT="$SCRATCH_DIR/mnt-t02"
	mkdir -p "$MNT"
	if mount "$CACHE" "$MNT" >/dev/null 2>&1; then
		track_mount "$MNT"
		out=$("$DMRADM" --format "$CACHE" "$ZDEV" --force 2>&1); rc=$?
		assert_ne "format on a mounted device is refused" "0" "$rc"
		assert_contains "the refusal reports the mount" "$out" "mounted"
		umount "$MNT" >/dev/null 2>&1
	else
		skip "mounted-device refusal" "mount failed"
	fi
else
	skip "mounted-device refusal" "mkfs.ext4 unavailable"
fi
"$DMRADM" --format "$CACHE" "$ZDEV" --force >/dev/null 2>&1

out=$("$DMRADM" --version 2>&1)
assert_true "--version exits successfully" "$DMRADM" --version
assert_contains "--version prints a version" "$out" "1.0.0"

out=$("$DMRADM" --help 2>&1 || true)
assert_contains "--help mentions dm-rtier" "$out" "dm-rtier"
# The operation list documents the bare-word form as the default (the
# "--" prefix remains a compatibility alias), so accept either spelling
# in the help text.
assert_contains "--help lists format" "$out" "format"
assert_not_contains "--help does not mention dmzadm" "$out" "dmzadm"

print_summary "dmradm --format"
