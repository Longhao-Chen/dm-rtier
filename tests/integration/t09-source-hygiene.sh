#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# Source hygiene: rename completeness and warning-free builds.
#
# The project is a rename of dm-zoned, so a leftover dmz identifier means the
# rename is incomplete and the two implementations could collide. These checks
# need no root and no zoned device.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "source hygiene"

KSRC=("$PROJECT_DIR/kernel/dm-rtier.h" "$PROJECT_DIR/kernel/dm-rtier-internal.h"
      "$PROJECT_DIR/kernel/dm-rtier-target.c" "$PROJECT_DIR/kernel/dm-rtier-metadata.c"
      "$PROJECT_DIR/kernel/dm-rtier-reclaim.c" "$PROJECT_DIR/kernel/dm-rtier-mblock.c"
      "$PROJECT_DIR/kernel/dm-rtier-flush.c" "$PROJECT_DIR/kernel/dm-rtier-ckpt.c"
      "$PROJECT_DIR/kernel/dm-rtier-discard.c" "$PROJECT_DIR/kernel/dm-rtier-load.c"
      "$PROJECT_DIR/kernel/dm-rtier-bitmap.c" "$PROJECT_DIR/kernel/dm-rtier-zone.c"
      "$PROJECT_DIR/kernel/dm-rtier-promote.c"
      "$PROJECT_DIR/kernel/dm-rtier-trace.c"
      "$PROJECT_DIR/kernel/dm-rtier-trace-state.c"
      "$PROJECT_DIR/kernel/dm-rtier-trace-state.h"
      "$PROJECT_DIR/kernel/dm-rtier-trace-events.h"
      "$PROJECT_DIR/shared/dm-rtier-discard-cap.h" "$PROJECT_DIR/shared/dm-rtier-reclaim-hwm.h"
      "$PROJECT_DIR/shared/dm-rtier-tier-ghost.h" "$PROJECT_DIR/shared/dm-rtier-tier-heat.h"
      "$PROJECT_DIR/shared/dm-rtier-tier-shadow.h"
      "$PROJECT_DIR/shared/dm-rtier-lru-throttle.h"
      "$PROJECT_DIR/shared/dm-rtier-migrate-dir.h" "$PROJECT_DIR/shared/dm-rtier-pathb.h"
      "$PROJECT_DIR/shared/dm-rtier-qos.h"
      "$PROJECT_DIR/shared/dm-rtier-trace.h")
USRC=("$TOOLS_DIR/src/dmr.h" "$TOOLS_DIR/src/dmr_internal.h"
      "$TOOLS_DIR/src/dmradm.c"
      "$TOOLS_DIR/src/dmr_dev.c" "$TOOLS_DIR/src/dmr_lib.c"
      "$TOOLS_DIR/src/dmr_format.c" "$TOOLS_DIR/src/dmr_check.c"
      "$TOOLS_DIR/src/dmr_repair.c" "$TOOLS_DIR/src/dmr_recover.c"
      "$TOOLS_DIR/src/dmr_devmapper.c" "$TOOLS_DIR/src/dmr_dump.c"
      "$TOOLS_DIR/src/dmr_dumpfmt.c" "$TOOLS_DIR/src/dmr_status.c"
      "$TOOLS_DIR/src/dmrt_trace.c")

# ---------------------------------------------------------------------------
# Rename completeness
# ---------------------------------------------------------------------------

# Only code is checked, not prose: comments legitimately refer to dm-zoned and
# dmzadm when explaining how this fork relates to upstream. Lines whose first
# non-blank character is '*' or '/' are comment lines and are dropped, which is
# where such prose lives.
code_only() {
	grep -h -v -E '^[[:space:]]*(\*|//|/\*)' "$@" 2>/dev/null
}

for pat in 'dmz_' 'DMZ_' 'dmzadm' 'dm_zoned'; do
	n=$(code_only "${KSRC[@]}" "${USRC[@]}" | grep -o "$pat" | wc -l)
	assert_eq "no '$pat' identifiers remain in code" "0" "$n"
done

# Nothing user-visible may still say dm-zoned: check string literals only,
# case-insensitively so that "DM-Zoned" (a rename leftover found in kernel log
# strings) is caught as well.
n=$(code_only "${KSRC[@]}" "${USRC[@]}" | grep -oi '"[^"]*dm-zoned[^"]*"' | wc -l)
assert_eq "no dm-zoned text in string literals (any case)" "0" "$n"

# The single-device / multi-SMR layouts and the legacy metadata version
# negotiation are gone: the code must not carry any leftover version
# compatibility or legacy single-device paths.
for pat in 'sb_version > 1' 'sb_version < 2' 'dmr_mod_ver' 'DMR_DM_VER'; do
	n=$(code_only "${KSRC[@]}" "${USRC[@]}" | grep -o "$pat" | wc -l)
	assert_eq "no '$pat' remains in code" "0" "$n"
done

# The header guards must have been renamed too, otherwise including both
# projects' headers in one translation unit silently drops one.
assert_true "kernel header guard renamed" \
	grep -q 'DM_RTIER_H' "$PROJECT_DIR/kernel/dm-rtier.h"
assert_false "old kernel header guard is gone" \
	grep -q 'DM_ZONED_H' "$PROJECT_DIR/kernel/dm-rtier.h"
assert_true "tool header guard renamed" \
	grep -q '__DMR_H__' "$TOOLS_DIR/src/dmr.h"

# Log prefixes must identify this module, not dm-zoned.
prefixes=$(grep -h -o 'DM_MSG_PREFIX[[:space:]]*"[^"]*"' "${KSRC[@]}" | \
	sed 's/.*"\(.*\)"/\1/' | sort -u | tr '\n' ' ')
assert_not_contains "no bare 'zoned' log prefix" " $prefixes" ' zoned '
assert_contains "rtier log prefix present" "$prefixes" "rtier"

# The DM target name must be unique against the in-tree target.
tgt=$(grep -h -oP '^\s*\.name\s+= "\K[^"]+' "$PROJECT_DIR/kernel/dm-rtier-target.c")
assert_eq "target name is rtier" "rtier" "$tgt"

# Workqueue and shrinker names show up in ps/sysfs, so they must not clash.
assert_false "no dmz_ workqueue names" \
	grep -qE '"dmz_(cwq|fwq|rwq)' "$PROJECT_DIR/kernel/dm-rtier-target.c" \
		"$PROJECT_DIR/kernel/dm-rtier-reclaim.c"
assert_true "shrinker name is renamed" \
	grep -q 'dm-rtier-meta' "$PROJECT_DIR/kernel/dm-rtier-metadata.c"

# ---------------------------------------------------------------------------
# Magic consistency between the two halves of the project
# ---------------------------------------------------------------------------

kmagic=$(sed -n "/define RTIER_MAGIC/,/))$/p" \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')
umagic=$(sed -n "/define DMR_MAGIC/,/))$/p" \
	"$TOOLS_DIR/src/dmr.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')
assert_eq "kernel and tool magic agree" "$kmagic" "$umagic"
assert_eq "magic is RTIR" "RTIR" "$kmagic"

# The metadata version is the accept gate for on-disk metadata: if the two
# halves diverge, the module and the tool reject each other's metadata.
# The absolute value is pinned too: a synchronized rename on both sides
# would otherwise compare "" == "" and go green.
kmetaver=$(grep -oP '^#define RTIER_META_VER\s+\K[0-9]+' \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h")
umetaver=$(grep -oP '^#define DMR_META_VER\s+\K[0-9]+' "$TOOLS_DIR/src/dmr.h")
assert_eq "metadata version is set" "1" "$kmetaver"
assert_eq "kernel and tool metadata version agree" "$kmetaver" "$umetaver"

# The recovery checkpoint has its own magic, version and feature bit, each
# declared twice (kernel and tool). A silent divergence would make the module
# and the recovery tool disagree about the on-disk checkpoint.
kckpt=$(sed -n "/define RTIER_CKPT_MAGIC/,/))$/p" \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')
uckpt=$(sed -n "/define DMR_CKPT_MAGIC/,/))$/p" \
	"$TOOLS_DIR/src/dmr.h" | grep -o "'.'" | tr -d "'" | tr -d '\n')
assert_eq "kernel and tool checkpoint magic agree" "$kckpt" "$uckpt"
assert_eq "checkpoint magic is RTCK" "RTCK" "$kckpt"
assert_ne "checkpoint magic differs from the metadata magic" "$kmagic" "$kckpt"

kver=$(grep -oP '^#define RTIER_CKPT_VER\s+\K[0-9]+' \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h")
uver=$(grep -oP '^#define DMR_CKPT_VER\s+\K[0-9]+' "$TOOLS_DIR/src/dmr.h")
assert_eq "checkpoint version is set" "1" "$kver"
assert_eq "kernel and tool checkpoint version agree" "$kver" "$uver"

kfeat=$(grep -oP '^#define RTIER_FEAT_CKPT\s+\K.*' \
	"$PROJECT_DIR/kernel/dm-rtier-internal.h" | tr -d ' \t')
ufeat=$(grep -oP '^#define DMR_FEAT_CKPT\s+\K.*' "$TOOLS_DIR/src/dmr.h" | \
	tr -d ' \t')
assert_eq "checkpoint feature bit is (1<<0)" "(1<<0)" "$kfeat"
assert_eq "kernel and tool checkpoint feature bit agree" "$kfeat" "$ufeat"

# The zone-count bound is declared twice (kernel dm-rtier.h, tool dmr.h).
# A divergence would let the tool format a device whose zone count the
# kernel then refuses to load - the same failure class as the magic.
kmaxzones=$(grep -oP '^#define RTIER_MAX_ZONES\s+\K.*' \
	"$PROJECT_DIR/kernel/dm-rtier.h" | tr -d ' \t')
umaxzones=$(grep -oP '^#define DMR_MAX_ZONES\s+\K.*' "$TOOLS_DIR/src/dmr.h" | \
	tr -d ' \t')
assert_eq "zone-count bound is set" "(1U<<20)" "$kmaxzones"
assert_eq "kernel and tool zone-count bound agree" "$kmaxzones" "$umaxzones"

# The heat histogram bucket count is declared twice (shared heat header for
# the kernel/unit builds, dmr_internal.h for dmradm). A drift makes the
# --status parser read the wrong number of heat-hist tokens, which silently
# corrupts the rest of the debug extension.
kheatbuckets=$(grep -oP '^#define RTIER_HEAT_HIST_BUCKETS\s+\K[0-9]+' \
	"$PROJECT_DIR/shared/dm-rtier-tier-heat.h")
uheatbuckets=$(grep -oP '^#define DMR_HEAT_HIST_BUCKETS\s+\K[0-9]+' \
	"$TOOLS_DIR/src/dmr_internal.h")
assert_eq "heat-histogram bucket count is set" "64" "$kheatbuckets"
assert_eq "kernel and tool heat-histogram bucket count agree" \
	"$kheatbuckets" "$uheatbuckets"

# The checkpoint mirror size arithmetic (slot blocks, per-block CRC array
# block count) is duplicated as well: both sides must derive the slot
# addresses the same way or the mirror and the recovery tool address
# different blocks. The only bound is the tertiary zone capacity
# (the CRC array moved out of the 4KB checkpoint SB, which removed the
# old 896-map-block cap).
assert_true "kernel derives the checkpoint CRC block count" \
	grep -q 'rtier_ckpt_nr_crc_blocks' "$PROJECT_DIR/kernel/dm-rtier-ckpt.c"
assert_true "tool derives the checkpoint CRC block count" \
	grep -q 'dmr_ckpt_nr_crc_blocks' "$TOOLS_DIR/src/dmr.h"
# The old cap macro no longer exists on either side: the grep below
# yields empty strings when it is gone, so the assertion must check
# for ABSENCE (a resurrected macro on one side would otherwise pass
# as long as both sides had it).
assert_false "the old 896-map-block cap is gone from the kernel header" \
	grep -q 'RTIER_CKPT_MAX_MAP_BLOCKS' "$PROJECT_DIR/kernel/dm-rtier-internal.h"
assert_false "the old 896-map-block cap is gone from the tool header" \
	grep -q 'DMR_CKPT_MAX_MAP_BLOCKS' "$TOOLS_DIR/src/dmr.h"

# The per-block CRC array block count formula is a third duplicated
# arithmetic: the kernel (dm-rtier-ckpt.c, rounded up from mirror
# blocks x 4 bytes per 4KB page) and the tool (dmr.h) must compute
# the same number or one side addresses the CRC array at the wrong
# offset. Normalize the symbol names away and compare the formula
# text.
kcrc=$(sed -n '/static inline unsigned int rtier_ckpt_nr_crc_blocks/,/^}/p' \
	"$PROJECT_DIR/kernel/dm-rtier-ckpt.c" | tr -d ' \t\n' | \
	sed 's/RTIER_BLOCK_SIZE/X_BLOCK_SIZE/g; s/rtier_/dmr_/g; s/unsignedlonglong/__u64/g')
ucrc=$(sed -n '/static inline unsigned int dmr_ckpt_nr_crc_blocks/,/^}/p' \
	"$TOOLS_DIR/src/dmr.h" | tr -d ' \t\n' | \
	sed 's/DMR_BLOCK_SIZE/X_BLOCK_SIZE/g')
assert_ne "the kernel CRC block count formula was extracted" "" "$kcrc"
assert_ne "the tool CRC block count formula was extracted" "" "$ucrc"
assert_eq "kernel and tool CRC block count formulas agree" "$kcrc" "$ucrc"

# The kernel's per-page CRC addressing constants (1024 entries per 4KB
# page) must exist next to the array: the pages are individually
# allocated and not virtually contiguous, a linear index would write
# past the first page beyond 1024 mirror blocks.
kents=$(grep -oP '^#define RTIER_CKPT_CRC_ENTRIES\s+\K.*' \
	"$PROJECT_DIR/kernel/dm-rtier-ckpt.c" | tr -d ' \t' | \
	sed 's/RTIER_/X_/g')
assert_eq "the per-page CRC entry count is 1024 (4096/4)" \
	"(X_BLOCK_SIZE/sizeof(__le32))" "$kents"

# ---------------------------------------------------------------------------
# Promotion engine isolation
#
# The promotion engine embeds its own copy context (own kcopyd client,
# completion bit and error status): passing the reclaim engine's single-
# flight state (zrc, its KCOPY bit, kc_err or the throttle) would wake
# both waiters on one completion bit and mark data valid while still in
# flight. This is a P0 constraint, so it gets a mechanical source guard:
# none of the identifiers may appear in dm-rtier-promote.c, not even in
# comments (the check runs on the raw file).
# ---------------------------------------------------------------------------

for pat in 'zrc' 'RTIER_RECLAIM_KCOPY' 'kc_err' 'kc_throttle'; do
	n=$(grep -o "$pat" "$PROJECT_DIR/kernel/dm-rtier-promote.c" | wc -l)
	assert_eq "dm-rtier-promote.c never references '$pat'" "0" "$n"
done

# ---------------------------------------------------------------------------
# Super block CRC seed byte order
#
# The generation is the SB CRC seed and must be converted from its
# on-disk __le64 form before being truncated to the u32 seed parameter
# of dmr_crc32(): the raw bytes' low 32 bits are the value's HIGH 32
# bits on big-endian hosts (s390x, ppc64be), where dmr_load_sb() (the
# --start path) used to compute the CRC with seed 0 and reject metadata
# that --check accepted. This host is little-endian so the failure mode
# cannot be exercised here; the mechanical guard is the executable
# check. The kernel (dm-rtier-load.c) and all other tool readers
# (dmr_check/dmr_recover/dmr_dump/dmr_lib) already convert.
# ---------------------------------------------------------------------------

raw=$(grep -o 'dmr_crc32(sb->gen' "$TOOLS_DIR/src"/*.c | wc -l)
assert_eq "no reader passes a raw __le64 generation as the SB CRC seed" \
	"0" "$raw"
conv=$(grep -o 'dmr_crc32(__le64_to_cpu(sb->gen' \
	"$TOOLS_DIR/src/dmr_devmapper.c" | wc -l)
assert_eq "dmr_load_sb() converts the SB generation before the CRC" \
	"1" "$conv"

# ---------------------------------------------------------------------------
# Warning-free builds
# ---------------------------------------------------------------------------

KDIR="/lib/modules/$(uname -r)/build"
# Kernel build notices that kbuild emits regardless of this module's source
# (extend this list when a new environment notice appears - never let a
# filter mask a real module warning). The list must stay a superset of the
# known-noise list in scripts/kernel-compat-probe.sh ("compiler differs",
# "pahole version differs", "counted_by ... attribute"): on Ubuntu kernels
# the kbuild compiler-consistency check fires whenever the build's gcc argv0
# differs from the one CONFIG_CC_VERSION_TEXT recorded, which is an
# environment notice, not a module warning.
KBUILD_NOISE='pahole|BTF|compiler differs|counted_by'
if [ -d "$KDIR" ]; then
	out=$(make -C "$PROJECT_DIR/kernel" clean 2>&1; \
	      make -C "$PROJECT_DIR/kernel" -j"$(nproc)" 2>&1)
	rc=$?
	assert_eq "kernel module builds" "0" "$rc"
	# pahole/BTF notices are emitted by the kernel build system itself and
	# are unrelated to this module's source.
	warn=$(printf '%s' "$out" | grep -i 'warning' | grep -viE "$KBUILD_NOISE" || true)
	if [ -z "$warn" ]; then
		ok "kernel module builds without warnings"
	else
		fail "kernel module builds without warnings" "$warn"
	fi
	make -C "$PROJECT_DIR/kernel" clean >/dev/null 2>&1

	# RTIER_TRACE=n must be a real compile-time removal, not an empty
	# runtime branch: no tracepoint symbols/sections may survive.
	out=$(make -C "$PROJECT_DIR/kernel" clean >/dev/null 2>&1; \
	      make -C "$PROJECT_DIR/kernel" RTIER_TRACE=n \
		-j"$(nproc)" 2>&1)
	rc=$?
	assert_eq "kernel module builds with RTIER_TRACE=n" "0" "$rc"
	warn=$(printf '%s' "$out" | grep -i 'warning' | grep -viE "$KBUILD_NOISE" || true)
	if [ -z "$warn" ]; then
		ok "RTIER_TRACE=n builds without warnings"
	else
		fail "RTIER_TRACE=n builds without warnings" "$warn"
	fi
	if [ -f "$PROJECT_DIR/kernel/dm-rtier.ko" ]; then
		syms=$(nm "$PROJECT_DIR/kernel/dm-rtier.ko" 2>/dev/null | \
			grep -E '__tracepoint_rtier|__SCK__tp_func_rtier|trace_rtier_' || true)
		assert_eq "RTIER_TRACE=n has no tracepoint symbols" "" "$syms"
	fi
	make -C "$PROJECT_DIR/kernel" clean >/dev/null 2>&1
else
	skip "kernel module build" "no kernel build tree at $KDIR"
fi

if have_cmd autoreconf && have_cmd pkg-config; then
	out=$(cd "$TOOLS_DIR" && ./autogen.sh 2>&1 && ./configure -q 2>&1 && \
		make -s -j"$(nproc)" 2>&1)
	rc=$?
	assert_eq "tools build" "0" "$rc"
	warn=$(printf '%s' "$out" | grep -i 'warning' || true)
	if [ -z "$warn" ]; then
		ok "tools build without warnings"
	else
		fail "tools build without warnings" "$warn"
	fi
else
	skip "tools build" "autoreconf or pkg-config unavailable"
fi

# ---------------------------------------------------------------------------
# Unit tests must build and pass
# ---------------------------------------------------------------------------

if [ -f "$TESTS_DIR/unit/Makefile" ]; then
	out=$(make -C "$TESTS_DIR/unit" clean 2>&1; \
	      make -C "$TESTS_DIR/unit" -j"$(nproc)" 2>&1)
	assert_eq "unit tests build" "0" "$?"
	warn=$(printf '%s' "$out" | grep -i 'warning' || true)
	[ -z "$warn" ] \
		&& ok "unit tests build without warnings" \
		|| fail "unit tests build without warnings" "$warn"
	make -C "$TESTS_DIR/unit" clean >/dev/null 2>&1
else
	skip "unit test build" "unit test Makefile missing"
fi

# ---------------------------------------------------------------------------
# Packaging metadata
# ---------------------------------------------------------------------------

assert_file_exists "dkms.conf present" "$PROJECT_DIR/dkms.conf"
dkmsconf=$(cat "$PROJECT_DIR/dkms.conf")
assert_contains "dkms package name is dm-rtier" "$dkmsconf" 'PACKAGE_NAME="dm-rtier"'
assert_contains "dkms builds dm-rtier" "$dkmsconf" 'BUILT_MODULE_NAME[0]="dm-rtier"'
assert_contains "dkms autoinstall enabled" "$dkmsconf" 'AUTOINSTALL="yes"'
assert_not_contains "dkms.conf has no dm-zoned leftovers" "$dkmsconf" "dm-zoned"

# ---------------------------------------------------------------------------
# Documentation structure
#
# A bad edit once replaced half of CONSTRAINTS.md (seven chapters) with a new
# one and nothing caught it: no test looked at the documents. Three mechanical
# guards: every section heading that exists in HEAD must still exist (an
# intentional removal has to update this guard); the code-fence count must
# stay even (a truncated file usually loses its closing fence); and the line
# count must stay within 10% of HEAD's, which also catches a truncation that
# keeps the headings but deletes their bodies.
# ---------------------------------------------------------------------------

if git -C "$PROJECT_DIR" rev-parse --verify -q HEAD >/dev/null 2>&1; then
	for doc in CONSTRAINTS.md AGENTS.md ARCHITECTURE.md; do
		# Internal design documents are export-ignored: a published tree
		# (GitHub release export) legitimately has no copy of them.
		if [ ! -f "$PROJECT_DIR/$doc" ]; then
			skip "documentation structure guard ($doc)" \
				"internal document not present in this tree"
			continue
		fi
		missing=$(comm -23 \
			<(git -C "$PROJECT_DIR" show "HEAD:$doc" 2>/dev/null | \
				grep -E '^#{2,3} ' | sort -u) \
			<(grep -E '^#{2,3} ' "$PROJECT_DIR/$doc" | sort -u) |
			tr '\n' '|')
		assert_eq "$doc keeps every section heading from HEAD" "" "$missing"
		fences=$(grep -cP '^\x60{3}' "$PROJECT_DIR/$doc")
		assert_eq "$doc has an even number of code fences" "0" \
			"$((fences % 2))"
		head_lines=$(git -C "$PROJECT_DIR" show "HEAD:$doc" 2>/dev/null | \
			wc -l)
		cur_lines=$(wc -l < "$PROJECT_DIR/$doc")
		assert_true "$doc is not truncated (>= 90% of HEAD's $head_lines lines)" \
			[ "$cur_lines" -ge $(( head_lines * 90 / 100 )) ]
	done
else
	skip "documentation structure guard" "not a git checkout"
fi

print_summary "source hygiene"
