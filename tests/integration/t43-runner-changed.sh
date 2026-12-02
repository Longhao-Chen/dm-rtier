#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# run-tests.sh --changed mapping. Three properties this suite pins:
#   1. the change-map patterns are matched as globs even when the runner is
#      started from a directory where they match real files (the repo root).
#      The parser used "set -- $line", which pathname-expands: "tools/*"
#      became a file name and the suite list became a directory listing, so
#      --changed silently selected the wrong suites;
#   2. a changed integration suite selects itself;
#   3. headers that were missing from the map (kernel/dm-rtier.h,
#      shared/dm-rtier-meta-gen.h) reach the suites that guard them.
#
# Hermetic: a stub "git" in PATH reports one synthetic changed path, so the
# result does not depend on the working tree or on the host's git state.

set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "--changed mapping"

RUNNER="$PROJECT_DIR/tests/run-tests.sh"
if [ ! -x "$RUNNER" ]; then
	skip "--changed mapping" "run-tests.sh not executable"
	print_summary "--changed mapping"
	exit 0
fi

STUB="$SCRATCH_DIR/changed-stub.$$"
rm -rf "$STUB"
mkdir -p "$STUB" || { fail "create the stub directory"; print_summary "--changed mapping"; exit 1; }
trap 'rm -rf "$STUB"; common_cleanup' EXIT

cat > "$STUB/git" <<'STUBEOF'
#!/bin/bash
# Stub git: the runner asks for the changed paths; report exactly one.
case "$*" in
*"diff --name-only"*) [ -n "${FAKE_CHANGED_PATH:-}" ] && printf '%s\n' "$FAKE_CHANGED_PATH" ;;
esac
exit 0
STUBEOF
chmod +x "$STUB/git"

# selected <synthetic-path> <cwd> -- the dry-run selection for one changed
# path, started from the given directory.
selected() {
	local path="$1" dir="$2"

	( cd "$dir" && FAKE_CHANGED_PATH="$path" PATH="$STUB:$PATH" \
		"$RUNNER" --changed --dry-run 2>&1 )
}

# 1. Glob mapping from the repo root: "shared/dm-rtier-tier-*.h" maps to
#    t25/t31/t36 and none of them is in the fast tier, so their presence in
#    the selection can only come from the pattern actually matching.
out=$(selected shared/dm-rtier-tier-probe.h "$PROJECT_DIR")
assert_contains "a glob pattern matches from the repo root" \
	"$out" "RUN  t25-promotion-errors.sh"
assert_contains "every suite of the glob line is selected" \
	"$out" "RUN  t31-cooldown.sh"
assert_contains "the glob is not rewritten into a file name" \
	"$out" "RUN  t36-heat-swap.sh"

# 2. The documented invocation ("cd tests && ./run-tests.sh --changed")
#    selects the same suites.
out=$(selected shared/dm-rtier-tier-probe.h "$PROJECT_DIR/tests")
assert_contains "the selection is the same from tests/" \
	"$out" "RUN  t25-promotion-errors.sh"

# 3. A changed integration suite runs itself.
out=$(selected tests/integration/t22-discard-core.sh "$PROJECT_DIR")
assert_contains "a changed suite selects itself" \
	"$out" "RUN  t22-discard-core.sh"
out=$(selected tests/integration/t40-completion.sh "$PROJECT_DIR")
assert_contains "a fast-tier suite selects itself too" \
	"$out" "RUN  t40-completion.sh"

# 4. The headers that used to be unmapped reach their guards.
out=$(selected kernel/dm-rtier.h "$PROJECT_DIR")
assert_contains "kernel/dm-rtier.h maps to the unit tests" "$out" "RUN  unit"
assert_contains "kernel/dm-rtier.h maps to t42" "$out" "RUN  t42-hdd-tier.sh"
out=$(selected shared/dm-rtier-meta-gen.h "$PROJECT_DIR")
assert_contains "shared/dm-rtier-meta-gen.h maps to t41" \
	"$out" "RUN  t41-meta-regime.sh"

# 5. An unmapped path is reported instead of silently selecting nothing.
out=$(selected docs/does-not-exist.md "$PROJECT_DIR")
assert_contains "an unmapped change is reported" "$out" "no suite mapped"

assert_no_kernel_oops "--changed mapping does not fault the kernel"
print_summary "--changed mapping"
