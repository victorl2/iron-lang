#!/usr/bin/env bash
# Optimizer parity oracle.
#
# Builds every runnable fixture twice, with the default pipeline and with
# --no-optimize, runs both binaries and compares their output with each
# other. The two pipelines implement the same language, so any difference
# is a compiler bug in one of them, whether or not a .expected file exists.
#
# Usage: tests/oracles/opt_parity.sh <iron-binary> [dir ...]
#   dirs default to tests/integration/v4 and tests/algorithms.
# Env:   PARITY_JOBS (default: online CPUs), PARITY_TIMEOUT seconds per run
#        (default 30), IRON_TEST_TIMEOUT_SCALE (default 1).
# Exit:  0 when every fixture agrees, 1 otherwise. Mismatches are listed
#        with a short diff; skipped fixtures are counted, not listed.
set -uo pipefail

IRON_BIN=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
shift
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tests/support/borrow_mode.sh
. "$REPO/tests/support/borrow_mode.sh"
export -f borrow_flag
if [ "$#" -eq 0 ]; then
    set -- "$REPO/tests/integration/v4" "$REPO/tests/algorithms"
fi
JOBS=${PARITY_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
# The limit of one run of a fixture's program. The programs take
# milliseconds to a few seconds; the limit ends a hang, and a machine
# several times slower than usual does not reach it (#1825).
TIMEOUT=${PARITY_TIMEOUT:-300}
TIMEOUT_SCALE=${IRON_TEST_TIMEOUT_SCALE:-1}
for value in "$JOBS" "$TIMEOUT" "$TIMEOUT_SCALE"; do
    if ! [[ "$value" =~ ^[1-9][0-9]*$ ]]; then
        echo "opt_parity: job and timeout values must be positive integers" >&2
        exit 2
    fi
done
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron_parity.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
WATCHDOG=$(command -v timeout || command -v gtimeout || true)
if [ -z "$WATCHDOG" ] && ! command -v python3 >/dev/null; then
    echo "opt_parity: a timeout command or python3 is required to enforce fixture deadlines" >&2
    exit 2
fi

run_with_timeout() {
    local seconds=$1 output=$2 binary=$3 rc
    # Only a completed program records its own exit status. A program can
    # legitimately return 124, which is also the watchdog's timeout status.
    # The program's own output goes to $output. The shell's, which reports a
    # program killed by a signal, goes elsewhere: macOS sh (bash) names the
    # pid there, which differs between two runs. No core file: an expected
    # panic aborts, and handing a core to the system's crash collector can
    # take seconds on a loaded host, enough to hit the deadline.
    local command=(sh -c 'ulimit -c 0; "$1" >"$3" 2>&1; printf "%s\n" "$?" > "$2"' \
        sh "$binary" "$output.exit" "$output")
    if [ -n "$WATCHDOG" ]; then
        "$WATCHDOG" -k 1 "$seconds" "${command[@]}" >"$output.shell" 2>&1
    else
        python3 "$REPO/tests/benchmarks/benchmark_process.py" --timeout "$seconds" \
            --output "$output.shell" -- "${command[@]}"
    fi
    rc=$?
    if [ "$rc" -eq 0 ] && [ -s "$output.exit" ]; then
        cat "$output.exit"
    elif [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo timeout
    else
        echo "watchdog-error-$rc"
    fi
}
# The borrow audit (docs/dev/BORROW-CHECK.md, "Run-time checks as an
# oracle"): both builds carry the stamp table, and a run that stops at a
# run-time check in verified code is a checker bug even when both agree.
export IRON_BORROW_AUDIT="${IRON_BORROW_AUDIT:-1}"
export -f run_with_timeout
export IRON_BIN WORK TIMEOUT TIMEOUT_SCALE REPO WATCHDOG JOBS

check_one() {
    local f="$1" started=$SECONDS
    local head20
    head20=$(head -n 20 "$f")
    # Fixtures that cannot run here or are parked: skip.
    if echo "$head20" | grep -qE '@compile-only|@expected-pass-after|@expect-panic|@skip-no-optimize|@file:'; then
        echo "SKIP $((SECONDS - started))s $f"; return 0
    fi
    local name dir fixture_timeout borrow
    borrow=$(borrow_flag "$f")
    name=$(basename "$f" .iron)
    dir="$WORK/$(echo "$f" | tr '/' '_')"
    mkdir -p "$dir/o" "$dir/n"
    fixture_timeout=$(printf '%s\n' "$head20" | sed -nE 's/^[[:space:]]*--[[:space:]]*@parity-timeout:[[:space:]]*([0-9]+).*/\1/p' | head -1)
    fixture_timeout=${fixture_timeout:-$TIMEOUT}
    if ! [[ "$fixture_timeout" =~ ^[1-9][0-9]*$ ]]; then
        echo "DIFF $((SECONDS - started))s $f (invalid fixture deadline: $fixture_timeout)"
        return 0
    fi
    fixture_timeout=$((fixture_timeout * TIMEOUT_SCALE))

    # Run the second compiler beside the first only when both slots fit.
    local bo bn po
    (cd "$dir/o" && "$IRON_BIN" build $borrow "$f" >/dev/null 2>"$dir/o.err") & po=$!
    if [ "$JOBS" -eq 1 ]; then wait "$po"; bo=$?; fi
    (cd "$dir/n" && "$IRON_BIN" build $borrow --no-optimize "$f" >/dev/null 2>"$dir/n.err"); bn=$?
    if [ "$JOBS" -gt 1 ]; then wait "$po"; bo=$?; fi
    if [ $bo -ne 0 ] && [ $bn -ne 0 ]; then
        echo "SKIP $((SECONDS - started))s $f (does not build)"; return 0
    fi
    if [ $bo -ne 0 ] || [ $bn -ne 0 ]; then
        echo "BUILD $((SECONDS - started))s $f (optimized rc=$bo, --no-optimize rc=$bn)"
        grep -m1 -E "error" "$dir/o.err" "$dir/n.err" | sed 's/^/    /'
        return 0
    fi
    # Execute the partners sequentially. Some fixtures
    # intentionally bind a fixed port or use another process-wide resource;
    # concurrent variants would race with their own parity partner (#850).
    local ro rn
    ro=$(run_with_timeout "$fixture_timeout" "$dir/o.out" "$dir/o/$name")
    rn=$(run_with_timeout "$fixture_timeout" "$dir/n.out" "$dir/n/$name")
    if [[ "$ro:$rn" == *timeout* || "$ro:$rn" == *watchdog-error* ]]; then
        echo "DIFF $((SECONDS - started))s $f (optimized=$ro, --no-optimize=$rn, deadline=${fixture_timeout}s)"
        return 0
    fi
    if grep -qF "borrow audit:" "$dir/o.out" "$dir/n.out"; then
        echo "DIFF $((SECONDS - started))s $f (borrow audit: a run-time check stopped verified code: a checker bug)"
        grep -h -B4 "borrow audit:" "$dir/o.out" "$dir/n.out" | head -8 | sed 's/^/    /'
        return 0
    fi
    if [ "$ro" != "$rn" ] || ! cmp -s "$dir/o.out" "$dir/n.out"; then
        echo "DIFF $((SECONDS - started))s $f (exit $ro vs $rn, timeout=${fixture_timeout}s)"
        diff "$dir/o.out" "$dir/n.out" | head -6 | sed 's/^/    /'
        return 0
    fi
    echo "OK $((SECONDS - started))s $f"
}
export -f check_one

abs_dirs=()
for d in "$@"; do abs_dirs+=("$(cd "$d" && pwd)"); done
pair_jobs=$((JOBS / 2))
[ "$pair_jobs" -lt 1 ] && pair_jobs=1
find "${abs_dirs[@]}" -type f -name '*.iron' | sort \
    | xargs -P "$pair_jobs" -I{} bash -c 'check_one "$@"' _ {} > "$WORK/results.txt"

ok=$(grep -c '^OK ' "$WORK/results.txt")
skip=$(grep -c '^SKIP ' "$WORK/results.txt")
bad=$(grep -cE '^(DIFF|BUILD) ' "$WORK/results.txt")
awk '/^(DIFF|BUILD) /{p=1} /^(OK|SKIP) /{p=0} p' "$WORK/results.txt"
grep 'does not build' "$WORK/results.txt" | sed 's/^/NOTE /' 
echo "=== slowest optimizer parity fixtures ==="
awk '/^(OK|DIFF|BUILD) / { seconds=$2; sub(/s$/, "", seconds); print seconds, $0 }' "$WORK/results.txt" \
    | sort -nr | head -10 | cut -d' ' -f2-
echo "=== opt parity: $ok agree, $bad disagree, $skip skipped"
[ "$bad" -eq 0 ]
