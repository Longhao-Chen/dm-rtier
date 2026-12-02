#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
#
# dm-rtier test suite runner.
#
# Usage:
#   ./run-tests.sh                 run everything (fast + slow + opt)
#   ./run-tests.sh --unit          only the unit tests (no root needed)
#   ./run-tests.sh --quick         the fast tier + unit (the default gate)
#   ./run-tests.sh --changed       fast tier + the suites the git diff maps to
#   ./run-tests.sh --tier slow     only one tier (fast|slow|opt)
#   ./run-tests.sh t03 t05         run only the matching suites (overrides tiers)
#   ./run-tests.sh --dry-run       print the selection and exit
#   ./run-tests.sh --list          list the suites with tier and last wall time
#
# Environment:
#   SCRATCH_DIR   where loop backing files live (default /tmp/dm-rtier-tests)
#   NO_COLOR      set to disable coloured output
#   SUITE_TIMEOUT per-suite wall-clock timeout in seconds (default 0 = off;
#                 a hung suite is killed instead of stalling the whole run)
#
# Safety: the suite only ever writes to zoned loopback devices (/dev/zloopN)
# and to loop devices backed by files it creates itself. It never touches a
# real block device, and it only removes device-mapper devices carrying its own
# name prefix.

set -u

RUNNER_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
source "$RUNNER_DIR/lib/common.sh"

UNIT_DIR="$RUNNER_DIR/unit"
INT_DIR="$RUNNER_DIR/integration"
TIERS_CONF="$RUNNER_DIR/tiers.conf"
CHANGE_MAP="$RUNNER_DIR/change-map.txt"
TIMES_FILE="$RUNNER_DIR/.suite-times"

# ---------------------------------------------------------------------------
# Suite tiers (tests/tiers.conf)
#
# This replaced the hard-coded SLOW_SUITES prefix list, which had drifted: it
# still skipped t03/t04 (the basic target tests) while running the whole t25
# family, the slowest one. The tier map is data; the wall-clock profile the
# runner appends to .suite-times is what keeps it honest.
# ---------------------------------------------------------------------------
TIER_FAST=""; TIER_SLOW=""; TIER_OPT=""; TIER_PAR=""

load_tiers() {
	local tier suites s
	[ -f "$TIERS_CONF" ] || { log_err "missing $TIERS_CONF"; exit 2; }
	# "|| [ -n ... ]" keeps a final line without a trailing newline from
	# being dropped silently (it cost an empty opt tier once).
	while read -r tier suites || [ -n "$tier" ]; do
		case "$tier" in ''|'#'*) continue ;; esac
		for s in $suites; do
			case "$tier" in
			fast) TIER_FAST="$TIER_FAST $s" ;;
			slow) TIER_SLOW="$TIER_SLOW $s" ;;
			opt)  TIER_OPT="$TIER_OPT $s" ;;
			par)  TIER_PAR="$TIER_PAR $s" ;;
			*) log_err "tiers.conf: unknown tier '$tier'"; exit 2 ;;
			esac
		done
	done < "$TIERS_CONF"
}

# tier_prefix_match <tier-list> <suite>
tier_prefix_match() {
	local p
	for p in $1; do
		case "$2" in "$p"*) return 0 ;; esac
	done
	return 1
}

# tier_of <suite> -> fast|slow|opt. A suite in no tier line defaults to slow.
tier_of() {
	tier_prefix_match "$TIER_FAST" "$1" && { printf 'fast\n'; return; }
	tier_prefix_match "$TIER_OPT" "$1" && { printf 'opt\n'; return; }
	printf 'slow\n'
}

# last_time <suite> -- seconds recorded by the most recent run, or empty.
last_time() {
	[ -f "$TIMES_FILE" ] || return 0
	awk -v n="$1" '$3 == n { t = $2 } END { if (t != "") printf "%s", t }' \
		"$TIMES_FILE"
}

# changed_suites -- the union of the suites tests/change-map.txt maps the
# working-tree diff to. Prints one space-separated line; returns 1 when the
# tree is clean (the caller then falls back to the fast tier).
changed_suites() {
	local paths p line pat out="" unmapped=""

	paths=$( { git -C "$PROJECT_DIR" diff --name-only HEAD 2>/dev/null
		   git -C "$PROJECT_DIR" ls-files --others --exclude-standard 2>/dev/null; } |
		sort -u )
	[ -n "$paths" ] || { log_warn "--changed: the working tree has no changes"; return 1; }

	while IFS= read -r p; do
		[ -n "$p" ] || continue
		local matched=no
		while read -r line || [ -n "$line" ]; do
			case "$line" in ''|'#'*) continue ;; esac
			# read -a, NOT "set -- $line": the latter pathname-
			# expands, so running the runner from a directory where
			# the patterns match real files (the repo root matches
			# "tools/*", "kernel/dm-rtier-*.h", "scripts/*")
			# rewrote the pattern into a filename and the suite list
			# into a directory listing - --changed silently ran the
			# wrong set. The documented "cd tests && ..." invocation
			# never triggered it because those paths do not exist
			# under tests/.
			read -r -a fields <<< "$line"
			pat="${fields[0]}"
			case "$p" in
			$pat) matched=yes; out="$out ${fields[*]:1}" ;;
			esac
		done < "$CHANGE_MAP"
		# A changed suite runs itself. The map covers sources, not
		# the tests, so editing t22-discard-core.sh used to select
		# nothing and the suite you just touched was silently
		# skipped by --changed.
		case "$p" in
		tests/integration/*.sh)
			local base="${p##*/}"
			matched=yes; out="$out ${base%%-*}" ;;
		esac
		# Collected, not warned per file: a test-only or doc-only change
		# would otherwise print one line per changed path.
		[ "$matched" = yes ] || unmapped="$unmapped $p"
	done <<< "$paths"

	[ -z "$unmapped" ] ||
		log_warn "--changed: no suite mapped for:$unmapped"

	printf '%s\n' "$out"
}

# filter_match <suite> -- the explicit command-line filters. An unmatched
# suite is skipped silently (the historical behaviour: a filter selects, it
# does not report the rest as skipped).
filter_match() {
	local want
	[ ${#ONLY[@]} -eq 0 ] && return 0
	for want in "${ONLY[@]}"; do
		case "$1" in *"$want"*) return 0 ;; esac
	done
	return 1
}

# tier_selected <suite> -- the tier rules, in priority order:
#   --changed: fast tier plus the suites the diff maps to;
#   --quick:   fast tier;
#   --tier X:  that tier;
#   otherwise: everything.
# A suite left out by these rules is reported as SKIP, like --quick always
# did, so a narrowed run is visible in the summary.
tier_selected() {
	local name="$1"

	if [ "$CHANGED" = yes ]; then
		[ "$(tier_of "$name")" = fast ] && return 0
		tier_prefix_match "$CHANGED_SUITES" "$name" && return 0
		return 1
	fi
	if [ "$QUICK" = yes ]; then
		[ "$(tier_of "$name")" = fast ] && return 0
		return 1
	fi
	if [ -n "$TIER_SEL" ]; then
		[ "$(tier_of "$name")" = "$TIER_SEL" ] && return 0
		return 1
	fi
	return 0
}

# suite_desc <script> -- the suite's one-line description: the first
# non-empty comment line after the copyright header. The header layout
# varies (some suites put a blank comment line there, some start the
# description right away), so a fixed line number does not work.
suite_desc() {
	sed -n '4,12p' "$1" | sed 's/^# \{0,1\}//' | grep -v '^$' | head -1
}

list_suites() {
	local f tier t
	log "unit:"
	tier=$(tier_of unit); t=$(last_time unit)
	printf '  %-30s %-4s %-7s %s\n' "unit/test_units.c" "$tier" "${t:+${t}s}" \
		"pure logic, no root required"
	log "integration:"
	for f in "$INT_DIR"/t*.sh; do
		[ -e "$f" ] || continue
		tier=$(tier_of "$(basename "$f")"); t=$(last_time "$(basename "$f")")
		printf '  %-30s %-4s %-7s %s\n' "$(basename "$f")" "$tier" \
			"${t:+${t}s}" "$(suite_desc "$f")"
	done
}

usage() { sed -n '3,22p' "$0" | sed 's/^# \{0,1\}//'; }

load_tiers

ONLY=()
RUN_UNIT=yes
RUN_INT=yes
QUICK=no
CHANGED=no
CHANGED_SUITES=""
TIER_SEL=""
DRY_RUN=no
JOBS=1

while [ $# -gt 0 ]; do
	case "$1" in
	-h|--help)  usage; exit 0 ;;
	--list)     list_suites; exit 0 ;;
	--unit)     RUN_INT=no ;;
	--integration) RUN_UNIT=no ;;
	--quick)    QUICK=yes ;;
	--changed)  CHANGED=yes ;;
	--tier)     shift; TIER_SEL="${1:-}" ;;
	--dry-run)  DRY_RUN=yes ;;
	--jobs)     shift; JOBS="${1:-1}" ;;
	-*)         log_err "unknown option: $1"; usage; exit 2 ;;
	*)          ONLY+=("$1") ;;
	esac
	shift
done

case "$TIER_SEL" in
""|fast|slow|opt) ;;
*) log_err "unknown tier '$TIER_SEL' (fast|slow|opt)"; exit 2 ;;
esac

if [ "$CHANGED" = yes ]; then
	CHANGED_SUITES=$(changed_suites) || CHANGED_SUITES=""
	if [ -z "$CHANGED_SUITES" ]; then
		log_warn "--changed: nothing mapped, falling back to the fast tier"
	else
		log_info "--changed suites:${CHANGED_SUITES}"
	fi
fi

if [ "$JOBS" -gt 1 ] 2>/dev/null && [ -n "$TIER_PAR" ]; then
	log_warn "--jobs $JOBS: only the 'par' suites run concurrently"
fi

mkdir -p "$SCRATCH_DIR"

TOTAL_RUN=0; TOTAL_PASS=0; TOTAL_FAIL=0; TOTAL_SKIP=0
FAILED_SUITES=()
# Per-suite wall-clock seconds, one "name seconds" entry per executed suite.
SUITE_TIMES=()

# harvest <name> <output> <secs> <rc> -- fold one finished suite into the
# run counters. Split out of run_suite so the parallel pool can harvest a
# background suite from the parent shell (a subshell cannot update them).
harvest() {
	local name="$1" out="$2" dt="$3" rc="$4" line r p f s

	SUITE_TIMES+=("$name $dt")

	line=$(printf '%s' "$out" | grep -E '^total [0-9]+, passed' | tail -1)
	if [ -n "$line" ]; then
		r=$(printf '%s' "$line" | sed -E 's/^total ([0-9]+).*/\1/')
		p=$(printf '%s' "$line" | sed -E 's/.*passed ([0-9]+).*/\1/')
		f=$(printf '%s' "$line" | sed -E 's/.*failed ([0-9]+).*/\1/')
		s=$(printf '%s' "$line" | sed -E 's/.*skipped ([0-9]+).*/\1/')
		TOTAL_RUN=$((TOTAL_RUN + r))
		TOTAL_PASS=$((TOTAL_PASS + p))
		TOTAL_FAIL=$((TOTAL_FAIL + f))
		TOTAL_SKIP=$((TOTAL_SKIP + s))
	fi

	if [ "$rc" -ne 0 ]; then
		FAILED_SUITES+=("$name")
	fi
}

# Each suite runs in its own process so a crash cannot take the runner with it
# and so each gets its own cleanup trap.
run_suite() {
	local script="$1" name
	name=$(basename "$script")

	filter_match "$name" || return 0

	if ! tier_selected "$name"; then
		printf '%sSKIP%s %s (tier %s, not selected)\n' \
			"$C_YEL" "$C_OFF" "$name" "$(tier_of "$name")"
		TOTAL_RUN=$((TOTAL_RUN + 1))
		TOTAL_SKIP=$((TOTAL_SKIP + 1))
		return 0
	fi

	if [ "$DRY_RUN" = yes ]; then
		printf 'RUN  %s (tier %s)\n' "$name" "$(tier_of "$name")"
		return 0
	fi

	local out rc t0 t1 dt
	t0=$(date +%s)
	if [ "${SUITE_TIMEOUT:-0}" -gt 0 ] 2>/dev/null; then
		out=$(timeout "$SUITE_TIMEOUT" bash "$script" 2>&1); rc=$?
	else
		out=$(bash "$script" 2>&1); rc=$?
	fi
	t1=$(date +%s)
	dt=$((t1 - t0))
	printf '%s\n' "$out"
	harvest "$name" "$out" "$dt" "$rc"
}

# run_suite_bg <script> <outfile> -- the parallel-pool worker. It runs the
# suite in a subshell, so the totals cannot be folded in here; it writes the
# output and the "rc secs" record next to it for the parent to harvest.
run_suite_bg() {
	local script="$1" out="$2" t0 t1 rc

	t0=$(date +%s)
	if [ "${SUITE_TIMEOUT:-0}" -gt 0 ] 2>/dev/null; then
		timeout "$SUITE_TIMEOUT" bash "$script" >"$out" 2>&1; rc=$?
	else
		bash "$script" >"$out" 2>&1; rc=$?
	fi
	t1=$(date +%s)
	printf '%s %s\n' "$rc" "$((t1 - t0))" > "$out.rc"
}

# Persist the wall-clock profile: tiers.conf is derived from this file, so it
# must survive the run that produced it (the printed profile alone was lost).
# Bounded: the file is trimmed once per run, not once per suite.
record_times() {
	local entry

	[ "$DRY_RUN" = yes ] && return 0
	[ ${#SUITE_TIMES[@]} -gt 0 ] || return 0
	for entry in "${SUITE_TIMES[@]}"; do
		printf '%s %s %s\n' "$(date +%s)" "${entry##* }" "${entry%% *}" \
			>> "$TIMES_FILE"
	done
	if [ "$(wc -l < "$TIMES_FILE" 2>/dev/null || echo 0)" -gt 4000 ]; then
		tail -n 2000 "$TIMES_FILE" > "$TIMES_FILE.tmp" &&
			mv "$TIMES_FILE.tmp" "$TIMES_FILE"
	fi
}

# ---------------------------------------------------------------------------
# Environment report
# ---------------------------------------------------------------------------

suite_banner "environment"
log "kernel        : $(uname -r)"
log "root          : $(is_root && echo yes || echo no)"
log "zloop         : $(have_zloop && echo available || echo unavailable)"
log "dmradm        : $([ -x "$DMRADM" ] && echo built || echo 'not built')"
log "dm-rtier      : $(module_loaded dm_rtier && echo loaded || echo 'not loaded')"
log "rtier target  : $(rtier_target_registered && echo registered || echo 'not registered')"
log "scratch dir   : $SCRATCH_DIR"

if ! is_root; then
	log_warn "not running as root: only the unit tests will execute"
fi
if is_root && ! have_zloop; then
	log_warn "zloop unavailable: integration suites will skip"
	log_warn "the kernel needs CONFIG_BLK_DEV_ZONED_LOOP for these tests"
fi

# ---------------------------------------------------------------------------
# Module identity preflight: a dkms rebuild replaces the .ko on disk but not an
# already loaded module image, so the kernel can silently keep running old code
# for a whole run (the srcversion self-check dmradm --status does per call is
# per-invocation only). Warn loudly when the loaded image differs from the
# installed module. The run continues: some workflows intentionally test a
# locally built, not-yet-installed image, so a mismatch must not hard-fail.
# ---------------------------------------------------------------------------

if is_root && module_loaded dm_rtier && [ -x "$DMRADM" ]; then
	run_sv=$(cat "/sys/module/dm_rtier/srcversion" 2>/dev/null || true)
	ins_sv=$(modinfo -F srcversion dm_rtier 2>/dev/null || true)
	if [ -n "$run_sv" ] && [ -n "$ins_sv" ] && [ "$run_sv" != "$ins_sv" ]; then
		log_warn "module identity mismatch: running srcversion ${run_sv} != installed ${ins_sv}"
		log_warn "the loaded image is NOT the installed module - results may not match this source"
		log_warn "fix with: modprobe -r dm_rtier && modprobe dm_rtier  (or re-run dkms-install.sh)"
	fi
fi

# ---------------------------------------------------------------------------
# Unit tests
# ---------------------------------------------------------------------------

if [ "$RUN_UNIT" = yes ] && filter_match unit && tier_selected unit; then
	suite_banner "unit tests"
	if [ "$DRY_RUN" = yes ]; then
		printf 'RUN  unit (tier %s)\n' "$(tier_of unit)"
	elif make -C "$UNIT_DIR" >/dev/null 2>&1; then
		u0=$(date +%s)
		out=$("$UNIT_DIR/test_units" 2>&1); rc=$?
		u1=$(date +%s)
		printf '%s\n' "$out" | sed 's/^/  /'
		line=$(printf '%s' "$out" | grep -E '^[0-9]+ tests, [0-9]+ failed' | tail -1)
		if [ -n "$line" ]; then
			r=$(printf '%s' "$line" | awk '{print $1}')
			f=$(printf '%s' "$line" | awk '{print $3}')
			TOTAL_RUN=$((TOTAL_RUN + r))
			TOTAL_FAIL=$((TOTAL_FAIL + f))
			TOTAL_PASS=$((TOTAL_PASS + r - f))
		fi
		[ $rc -ne 0 ] && FAILED_SUITES+=("unit tests")
		SUITE_TIMES+=("unit $((u1 - u0))")
		make -C "$UNIT_DIR" clean >/dev/null 2>&1
	else
		log_err "unit tests failed to build"
		FAILED_SUITES+=("unit tests (build)")
		TOTAL_FAIL=$((TOTAL_FAIL + 1))
		TOTAL_RUN=$((TOTAL_RUN + 1))
	fi
fi

# ---------------------------------------------------------------------------
# Integration tests
# ---------------------------------------------------------------------------

if [ "$RUN_INT" = yes ]; then
	# Parallel pool: only suites matching the 'par' tier are eligible, and
	# only with --jobs > 1. Everything else stays serial. tiers.conf ships
	# with a single par suite (t40: pure userspace, no devices, no module
	# parameters, no dmesg); the prerequisites for widening it are in
	# tests/README.md ("并行执行的前置条件").
	par_jobs=0
	par_files=()
	par_outs=()

	for script in "$INT_DIR"/t*.sh; do
		[ -e "$script" ] || continue
		name=$(basename "$script")
		if [ "$JOBS" -gt 1 ] 2>/dev/null && [ "$DRY_RUN" = no ] && \
		   tier_selected "$name" && tier_prefix_match "$TIER_PAR" "$name"; then
			out="$SCRATCH_DIR/.parout.${BASHPID}.$name"
			run_suite_bg "$script" "$out" &
			par_files+=("$name")
			par_outs+=("$out")
			par_jobs=$((par_jobs + 1))
			if [ "$par_jobs" -ge "$JOBS" ]; then
				wait -n 2>/dev/null || wait
				par_jobs=$((par_jobs - 1))
			fi
		else
			run_suite "$script"
		fi
	done

	wait
	if [ ${#par_files[@]} -gt 0 ]; then
		for i in "${!par_files[@]}"; do
			name="${par_files[i]}"
			out="${par_outs[i]}"
			if [ ! -f "$out.rc" ]; then
				# The worker never recorded a status (killed, OOM, ...):
				# report it as a failure instead of silently dropping the
				# suite from the totals (a false green).
				printf '%sERROR%s %s (parallel worker did not report)\n' \
					"$C_RED" "$C_OFF" "$name"
				cat "$out" 2>/dev/null
				FAILED_SUITES+=("$name (parallel worker died)")
				TOTAL_RUN=$((TOTAL_RUN + 1))
				TOTAL_FAIL=$((TOTAL_FAIL + 1))
				rm -f "$out"
				continue
			fi
			read -r rc secs < "$out.rc"
			suite_banner "$name (parallel)"
			cat "$out"
			harvest "$name" "$(cat "$out")" "$secs" "$rc"
			rm -f "$out" "$out.rc"
		done
	fi
fi

if [ "$DRY_RUN" = yes ]; then
	printf '\n%s%s%s\n' "$C_BLD" "=== dry run: nothing executed ===" "$C_OFF"
	exit 0
fi

# Persist the per-suite wall clock. Kept next to the suite data (and out of
# git) so tiers.conf can be re-derived from measurements.
record_times

# ---------------------------------------------------------------------------
# Wall-clock profile (before the overall result, so a long run's summary
# and its timing land together at the end of the output)
# ---------------------------------------------------------------------------

# Per-suite wall-clock profile, slowest first. This is the data-driven
# hook for the "tests are too slow" optimisation work: run once, read
# the ranking, optimise the top entries.
if [ ${#SUITE_TIMES[@]} -gt 0 ]; then
	printf '\n%s%s%s\n' "$C_BLD" "=== wall-clock profile (slowest first) ===" "$C_OFF"
	printf '%s\n' "${SUITE_TIMES[@]}" | sort -k2 -n -r | \
		awk '{ printf "  %5ds  %s\n", $2, $1 }'
	printf '  (also appended to %s)\n' "$TIMES_FILE"
fi

# ---------------------------------------------------------------------------
# Overall result
# ---------------------------------------------------------------------------

printf '\n%s%s%s\n' "$C_BLD" "=== overall ===" "$C_OFF"
printf 'total %d, %spassed %d%s, %sfailed %d%s, %sskipped %d%s\n' \
	"$TOTAL_RUN" \
	"$C_GRN" "$TOTAL_PASS" "$C_OFF" \
	"$C_RED" "$TOTAL_FAIL" "$C_OFF" \
	"$C_YEL" "$TOTAL_SKIP" "$C_OFF"

# A filter that matches nothing must not report success.
if [ "$TOTAL_RUN" -eq 0 ]; then
	log_err "no tests matched the given filters: ${ONLY[*]}"
	exit 1
fi

if [ ${#FAILED_SUITES[@]} -gt 0 ]; then
	printf '%sfailing suites:%s\n' "$C_RED" "$C_OFF"
	printf '  - %s\n' "${FAILED_SUITES[@]}"
	exit 1
fi

if [ "$TOTAL_FAIL" -gt 0 ]; then
	exit 1
fi

printf '%sall tests passed%s\n' "$C_GRN" "$C_OFF"
exit 0
