#!/bin/bash
# leak_check.sh - run fixtures under a leak detector.
#
# Builds every runnable fixture (<name>.iron with a <name>.expected sibling)
# named directly or contained in the given directories, then runs the binary under `leaks --atExit` on
# macOS or valgrind on Linux, failing when either reports a leak. Fixtures
# that expect a panic are skipped: an aborting process leaks by design.
#
# usage: tests/oracles/leak_check.sh <iron-binary> <fixture-or-dir>...
#
# The runtime's own tracker (IRON_LEAK_CHECK=1) only sees `heap T`
# allocations; the containers (lists, maps, sets, strings) allocate with
# malloc, so an external detector is the oracle for them.
set -u
if [ "${1:-}" != "--one" ]; then
    IRON=$(cd "$(dirname "$1")" && pwd)/$(basename "$1"); shift
    if [ ! -x "$IRON" ]; then echo "leak_check: compiler not found: $IRON" >&2; exit 2; fi
fi

# The borrow audit (docs/dev/BORROW-CHECK.md, "Run-time checks as an
# oracle"): a run that stops at a run-time check in verified code is a
# checker bug, reported as such rather than as a leak.
export IRON_BORROW_AUDIT="${IRON_BORROW_AUDIT:-1}"

detector=""
if [ "$(uname -s)" = Darwin ] && command -v leaks >/dev/null 2>&1; then
    detector=leaks
elif command -v valgrind >/dev/null 2>&1; then
    detector=valgrind
else
    echo "leak_check: no leak detector available (leaks or valgrind); skipping"
    exit 0
fi

# A fixture whose binary is unchanged since the detector last found it
# clean is not run again (#1560, tests/support/result_cache.sh).
self=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
rc_lib=$(dirname "$self")/../support/result_cache.sh
# shellcheck source=tests/support/result_cache.sh
. "$rc_lib"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$rc_lib")/borrow_mode.sh"
if [ -z "${LEAK_CHECK_DETECTOR_ID:-}" ]; then
    if [ "$detector" = leaks ]; then
        LEAK_CHECK_DETECTOR_ID="leaks $(sw_vers -productVersion 2>/dev/null)"
    else
        LEAK_CHECK_DETECTOR_ID=$(valgrind --version 2>/dev/null)
    fi
    export LEAK_CHECK_DETECTOR_ID
    # Decided once, so the workers inherit the answer and the host's name.
    iron_rc_enabled || true
    iron_rc_host > /dev/null
fi

# One fixture: build it, run it under the detector, print one result line
# ("PASS", "SAME" for a fixture not run because nothing it depends on
# changed since it passed, or "FAIL <reason>" followed by the detector's
# report indented). Fixtures run in parallel, so each writes into its own
# directory.
check_one() {
    local borrow src=$1 dir name abs_src d bin out inputs rc_dir=""
    dir=$(dirname "$src"); name=$(basename "$src" .iron)
    abs_src=$(cd "$dir" && pwd)/$(basename "$src")
    borrow=$(borrow_flag "$abs_src")
    d="$work/$name.$$.$RANDOM"; mkdir -p "$d"
    if iron_rc_enabled && iron_rc_deterministic "$abs_src"; then
        inputs=$(iron_rc_inputs "leak_check.sh" "file:$self" "file:$rc_lib" "file:$abs_src" \
            "text:$LEAK_CHECK_DETECTOR_ID" "text:borrow $borrow" "file:${HOME:-/nonexistent}/.valgrindrc" "file:$PWD/.valgrindrc") && rc_dir=$(iron_rc_dir "$inputs") || rc_dir=""
    fi
    if ! (cd "$d" && IRON_BUILD_KEY_FILE="$d/key" IRON_BUILD_KEY_DIR="$rc_dir" \
            "$IRON" build $borrow "$abs_src" >/dev/null 2>"$d/build.log"); then
        echo "[FAIL] ${dir%/}/$name (build failed)"; sed 's/^/    /' "$d/build.log"; return
    fi
    if [ -n "$rc_dir" ] && iron_rc_unlinked "$d/key"; then
        iron_rc_touch "$rc_dir" "$d/key"
        echo "[SAME] ${dir%/}/$name"; return
    fi
    bin="$d/$name"
    if [ "$detector" = leaks ]; then
        out=$(leaks --atExit -- "$bin" 2>&1)
        if echo "$out" | grep -qF "borrow audit:"; then
            echo "[FAIL] ${dir%/}/$name (borrow audit: a run-time check stopped verified code: a checker bug)"
            echo "$out" | grep -B4 "borrow audit:" | head -8 | sed 's/^/    /'
        elif echo "$out" | grep -qE 'Process [0-9]+: 0 leaks for 0 total leaked bytes'; then
            echo "[PASS] ${dir%/}/$name"
            iron_rc_record "$rc_dir" "$d/key"
        else
            echo "[FAIL] ${dir%/}/$name (leaks)"; echo "$out" | grep -E 'leaks for|ROOT LEAK|Iron_' | head -20 | sed 's/^/    /'
        fi
    else
        if valgrind --quiet --leak-check=full --errors-for-leak-kinds=definite,indirect \
                    --error-exitcode=9 "$bin" >/dev/null 2>"$d/vg.log"; then
            echo "[PASS] ${dir%/}/$name"
            iron_rc_record "$rc_dir" "$d/key"
        elif grep -qF "borrow audit:" "$d/vg.log"; then
            echo "[FAIL] ${dir%/}/$name (borrow audit: a run-time check stopped verified code: a checker bug)"
            grep -B4 "borrow audit:" "$d/vg.log" | head -8 | sed 's/^/    /'
        else
            echo "[FAIL] ${dir%/}/$name (valgrind)"; head -40 "$d/vg.log" | sed 's/^/    /'
        fi
    fi
}

if [ "${1:-}" = "--one" ]; then
    # Worker entry point used by xargs below.
    detector=$2; IRON=$3; work=$4; shift 4
    for src in "$@"; do check_one "$src"; done
    exit 0
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/iron-leaks.XXXXXX")
trap 'rm -rf "$work"' EXIT


# Collect the runnable fixtures. A panicking process leaks by design; a
# few fixtures demonstrate the `leak` keyword or the forgotten-free lint
# and say so.
skipped=0
: > "$work/list"
queue_source() {
    local src=$1 dir name
    [ -e "$src" ] || return 0
    dir=$(dirname "$src")
    name=$(basename "$src" .iron)
    [ -f "$dir/$name.expected" ] || { skipped=$((skipped+1)); return 0; }
    if head -n 10 "$src" | grep -qE '^[[:space:]]*(--|//)[[:space:]]*@(expect-panic|compile-only|leaks-by-design)'; then
        skipped=$((skipped+1)); return 0
    fi
    echo "$src" >> "$work/list"
}
for input in "$@"; do
    if [ -f "$input" ] && [ "${input##*.}" = iron ]; then
        queue_source "$input"
        continue
    fi
    for src in "$input"/*.iron; do
        [ -e "$src" ] || continue
        queue_source "$src"
    done
done

# Half the cores by default: the oracle runs inside ctest next to other
# tests, and a build plus a detector per worker is heavy (a hosted macOS
# runner lost contact with GitHub when every core was taken).
cores=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
# A 3-core hosted macOS runner got one worker and took 2000 to 3000+ s;
# two still leave a core free.
half=$(( cores / 2 )); [ "$cores" -ge 3 ] && [ "$half" -lt 2 ] && half=2; [ "$half" -lt 1 ] && half=1
jobs=${LEAK_CHECK_JOBS:-$half}
tr '\n' '\0' < "$work/list" | xargs -0 -n 8 -P "$jobs" bash "$self" --one "$detector" "$IRON" "$work" > "$work/results" 2>&1
grep -vE '^\[(PASS|SAME)\]' "$work/results" >&2
pass=$(grep -c '^\[PASS\]' "$work/results" || true)
same=$(grep -c '^\[SAME\]' "$work/results" || true)
fail=$(grep -c '^\[FAIL\]' "$work/results" || true)
echo "leak_check ($detector): PASS=$pass FAIL=$fail SKIPPED=$skipped"
# Not run and in no other count; IRON_TEST_NO_RESULT_CACHE=1 runs them.
[ "$same" -gt 0 ] && echo "leak_check ($detector): UNCHANGED=$same (clean before with the same binary; not run)"
[ "$fail" -eq 0 ]
