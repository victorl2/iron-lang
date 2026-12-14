#!/usr/bin/env bash
# What the quick subset would have caught (#1730). For each pull request
# that fixed a bug, build its merge commit with src/ put back to the parent
# commit, so the bug is back and the fix's own regression tests are there,
# and run the quick tests that exist at that commit. The subset catches the
# bug when one of them fails (or no longer compiles) and passes again on the
# merge commit itself.
#
# Usage: scripts/ci/quick_evidence.sh WORK_DIR PR_NUMBER...
#   WORK_DIR   scratch directory: a worktree, one build directory and the
#              compiler's caches live there; results.tsv is the outcome.
#
# One line per pull request in WORK_DIR/results.tsv:
#   PR  COMMIT  VERDICT  DETAIL
#   CAUGHT       quick tests fail without the fix and pass with it (DETAIL: the tests)
#   MISSED       every quick test passes without the fix
#   BUILD        the tree without the fix does not build (DETAIL: the log)
#   UNCLEAR      a quick test fails with the fix as well (DETAIL: the tests)
#   NOSRC        the pull request changes nothing under src/
#
# Beside each verdict, WORK_DIR/prN-fixtures.txt has the fixtures the
# runners reported as failed without the fix, for telling which of them a
# sample of the corpus holds.
#
# Environment:
#   QUICK_JOBS            workers (default 8); one build or run at a time
#   QUICK_EVIDENCE_NAMES  a file of test names to run in place of the
#                         subset of this checkout, for trying out a
#                         candidate subset
set -uo pipefail

[ "$#" -ge 2 ] || { echo "usage: $0 WORK_DIR PR_NUMBER..." >&2; exit 2; }
script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$script_dir/../.." && pwd)
mkdir -p "$1"
work=$(cd "$1" && pwd)
shift
jobs=${QUICK_JOBS:-8}
tree="$work/tree"
build="$work/build"
results="$work/results.tsv"
names_file="$work/quick-names.txt"

# The subset as it is in this checkout, by name.
sed -e 's/#.*$//' -e 's/[[:space:]]//g' -e '/^$/d' \
    "${QUICK_EVIDENCE_NAMES:-$repo/tests/quick/tests.txt}" > "$names_file"
[ -s "$names_file" ] || { echo "no quick tests listed" >&2; exit 2; }
regex="^($(paste -sd'|' "$names_file"))\$"

export IRON_CACHE_DIR="$work/cache"
export IRON_TEST_NO_RESULT_CACHE=1

if [ ! -d "$tree" ]; then
    git -C "$repo" worktree add --detach "$tree" HEAD > /dev/null || exit 2
fi

# Build what the quick tests of the tree need and run them.
# Prints the failed tests, one per line; returns 2 when the build failed.
# A second argument narrows the run to the tests it matches.
run_quick() {
    local log=$1 regex=${2:-$regex}
    cmake -S "$tree" -B "$build" -G Ninja > "$log.configure" 2>&1 || return 2
    ctest --test-dir "$build" -R "$regex" --show-only=json-v1 > "$work/tests.json" || return 2
    python3 "$script_dir/quick_tools.py" targets "$work/tests.json" "$build" \
        > "$work/targets.txt" || return 2
    # shellcheck disable=SC2046
    cmake --build "$build" -j"$jobs" --target $(cat "$work/targets.txt") \
        > "$log.build" 2>&1 || return 2
    ctest --test-dir "$build" -R "$regex" -j"$jobs" --timeout 600 --output-on-failure \
        > "$log" 2>&1
    sed -n 's/^[[:space:]]*[0-9][0-9]* - \([^ ]*\) (.*$/\1/p' "$log" | sort -u
    return 0
}

for pr in "$@"; do
    commit=$(git -C "$repo" log origin/main --format=%H -1 --grep="(#${pr})\$")
    if [ -z "$commit" ]; then
        printf '%s\t-\tNOCOMMIT\t\n' "$pr" >> "$results"
        continue
    fi
    short=${commit:0:9}
    if [ -z "$(git -C "$repo" diff --name-only "$commit^" "$commit" -- src)" ]; then
        printf '%s\t%s\tNOSRC\t\n' "$pr" "$short" >> "$results"
        continue
    fi
    git -C "$tree" checkout -q -f --detach "$commit" && git -C "$tree" clean -q -fd || exit 2
    # Without the fix: src/ as it was in the parent.
    rm -rf "$tree/src"
    git -C "$tree" checkout -q "$commit^" -- src || exit 2
    without=$(run_quick "$work/pr$pr-without.log")
    rc=$?
    if [ "$rc" -ne 0 ]; then
        printf '%s\t%s\tBUILD\t%s\n' "$pr" "$short" "pr$pr-without.log.build" >> "$results"
        echo "PR $pr: BUILD"
        continue
    fi
    grep -E '^\[RUN \] .*\[FAIL\]' "$work/pr$pr-without.log" \
        | sed -E 's/^\[RUN \] ([^ ]+) .*$/\1/' | sort -u > "$work/pr$pr-fixtures.txt"
    if [ -z "$without" ]; then
        printf '%s\t%s\tMISSED\t\n' "$pr" "$short" >> "$results"
        echo "PR $pr: MISSED"
        continue
    fi
    # With the fix: the merge commit as it is.
    rm -rf "$tree/src"
    git -C "$tree" checkout -q -f "$commit" -- src || exit 2
    with=$(run_quick "$work/pr$pr-with.log" "^($(printf '%s' "$without" | paste -sd'|' -))\$")
    rc=$?
    only_without=$(comm -23 <(printf '%s\n' "$without") <(printf '%s\n' "$with") | paste -sd, -)
    if [ "$rc" -ne 0 ] || [ -z "$only_without" ]; then
        printf '%s\t%s\tUNCLEAR\t%s\n' "$pr" "$short" "$(printf '%s' "$without" | paste -sd, -)" >> "$results"
        echo "PR $pr: UNCLEAR"
    else
        printf '%s\t%s\tCAUGHT\t%s\n' "$pr" "$short" "$only_without" >> "$results"
        echo "PR $pr: CAUGHT $only_without"
    fi
done
git -C "$repo" worktree remove --force "$tree" > /dev/null 2>&1 || true
echo "EVIDENCE_DONE"
