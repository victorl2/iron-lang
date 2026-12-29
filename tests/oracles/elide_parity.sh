#!/usr/bin/env bash
# Differential oracle for dropping run-time checks (#1133, manual 6.9.16).
#
# Builds every runnable fixture as a release build twice, with every
# run-time check and with --elide-checks, and requires the same behaviour:
# the same output and the same exit status. The compiler is
# ironc_elide_measure, the measurement build, with IRON_ELIDE_FORCE=rules
# (every borrow rule taken as eligible; the function conditions still
# apply), so the oracle exercises the elision pass even while no rule is
# eligible in the compiler that ships.
#
# A fixture whose C is the same in both builds needs no run. A fixture
# that stops at a run-time check in the checked build (the trap fixtures,
# `@expect-panic`) must stop at it in the other build too: if the check was
# dropped, the checker stamped a function fully verified that is not, which
# is a checker bug (or a gap listed in docs/dev/BORROW-CHECK.md, named in
# tests/oracles/elide_parity_known.txt with the gap it shows).
#
# Usage: tests/oracles/elide_parity.sh <ironc_elide_measure> [dir ...]
#   dirs default to tests/integration/v4, tests/algorithms,
#   tests/integration/borrow_accept and tests/composite.
# Env:   PARITY_JOBS (default: online CPUs), PARITY_TIMEOUT seconds per run
#        (default 30), IRON_TEST_TIMEOUT_SCALE (default 1),
#        ELIDE_FORCE (default rules).
# Exit:  0 when every fixture agrees, 1 otherwise.
set -uo pipefail

IRON_BIN=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
shift
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
# shellcheck source=tests/support/borrow_mode.sh
. "$REPO/tests/support/borrow_mode.sh"
export -f borrow_flag
if [ "$#" -eq 0 ]; then
    set -- "$REPO/tests/integration/v4" "$REPO/tests/algorithms" \
           "$REPO/tests/integration/borrow_accept" "$REPO/tests/composite"
fi
JOBS=${PARITY_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}
# The limit of one run of a fixture's program. The programs take
# milliseconds to a few seconds; the limit ends a hang, and a machine
# several times slower than usual does not reach it (#1825).
TIMEOUT=${PARITY_TIMEOUT:-300}
TIMEOUT_SCALE=${IRON_TEST_TIMEOUT_SCALE:-1}
export IRON_ELIDE_FORCE=${ELIDE_FORCE:-rules}
KNOWN="$REPO/tests/oracles/elide_parity_known.txt"
for value in "$JOBS" "$TIMEOUT" "$TIMEOUT_SCALE"; do
    if ! [[ "$value" =~ ^[1-9][0-9]*$ ]]; then
        echo "elide_parity: job and timeout values must be positive integers" >&2
        exit 2
    fi
done
WORK=$(mktemp -d "${TMPDIR:-/tmp}/iron_elide.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
WATCHDOG=$(command -v timeout || command -v gtimeout || true)
# macOS has no timeout(1); the deadline then comes from the same Python
# watchdog opt_parity.sh uses.
if [ -z "$WATCHDOG" ] && ! command -v python3 >/dev/null; then
    echo "elide_parity: a timeout command or python3 is required to enforce fixture deadlines" >&2
    exit 2
fi

# The measurement compiler says so in its report; a plain ironc would make
# this oracle compare two identical builds.
probe="$WORK/probe.iron"
printf 'func main() {\n    println("ok")\n}\n' > "$probe"
probe_report=$(cd "$WORK" && "$IRON_BIN" build --release --elide-checks --report-elided "$probe" 2>&1 >/dev/null)
if [[ "$probe_report" != *"measurement only"* ]]; then
    echo "elide_parity: $IRON_BIN is not the measurement compiler (ironc_elide_measure)" >&2
    exit 2
fi

run_with_timeout() {
    local seconds=$1 output=$2 binary=$3 rc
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
export -f run_with_timeout
export IRON_BIN WORK TIMEOUT TIMEOUT_SCALE REPO WATCHDOG KNOWN

check_one() {
    local f="$1" started=$SECONDS
    local head20 rel
    head20=$(head -n 20 "$f")
    rel=${f#"$REPO"/}
    if echo "$head20" | grep -qE '@compile-only|@expected-pass-after|@skip-no-optimize|@file:'; then
        echo "SKIP $rel"; return 0
    fi
    local name dir fixture_timeout borrow
    borrow=$(borrow_flag "$f")
    name=$(basename "$f" .iron)
    dir="$WORK/$(echo "$rel" | tr '/' '_')"
    mkdir -p "$dir/c" "$dir/e"
    fixture_timeout=$(printf '%s\n' "$head20" | sed -nE 's/^[[:space:]]*--[[:space:]]*@parity-timeout:[[:space:]]*([0-9]+).*/\1/p' | head -1)
    fixture_timeout=$(( ${fixture_timeout:-$TIMEOUT} * TIMEOUT_SCALE ))

    # The C first: when elision changed nothing, the binaries are the same.
    (cd "$dir/c" && "$IRON_BIN" build $borrow --release --emit-c "$f" >/dev/null 2>&1)
    local cc=$?
    (cd "$dir/e" && "$IRON_BIN" build $borrow --release --emit-c --elide-checks --report-elided "$f" \
        >/dev/null 2>"$dir/e.report")
    local ce=$?
    if [ $cc -ne 0 ] && [ $ce -ne 0 ]; then echo "SKIP $rel (does not build)"; return 0; fi
    if [ $cc -ne $ce ]; then echo "BUILD $rel (checked rc=$cc, elided rc=$ce)"; return 0; fi
    if cmp -s "$dir/c/.iron-build/$name.c" "$dir/e/.iron-build/$name.c"; then
        echo "SAME $rel"; return 0
    fi
    local dropped
    dropped=$(sed -nE 's/^note: --report-elided: ([0-9]+) check.*/\1/p' "$dir/e.report")

    (cd "$dir/c" && "$IRON_BIN" build $borrow --release -o "$dir/c/$name" "$f" >/dev/null 2>"$dir/c.err"); cc=$?
    (cd "$dir/e" && "$IRON_BIN" build $borrow --release --elide-checks -o "$dir/e/$name" "$f" >/dev/null 2>"$dir/e.err"); ce=$?
    if [ $cc -ne 0 ] || [ $ce -ne 0 ]; then
        echo "BUILD $rel (checked rc=$cc, elided rc=$ce)"; return 0
    fi
    local rc re
    # Sequentially, from the same directory: a fixture may bind a port.
    rc=$(run_with_timeout "$fixture_timeout" "$dir/c.out" "$dir/c/$name")
    re=$(run_with_timeout "$fixture_timeout" "$dir/e.out" "$dir/e/$name")
    if [ "$rc" = "$re" ] && cmp -s "$dir/c.out" "$dir/e.out"; then
        echo "OK $rel ($dropped dropped)"; return 0
    fi
    if [[ "$rc:$re" == *timeout* ]]; then
        echo "DIFF $rel (exit $rc vs $re, deadline ${fixture_timeout}s)"; return 0
    fi
    if grep -qE "^${rel//./\\.} \|" "$KNOWN" 2>/dev/null; then
        echo "KNOWN $rel ($(grep -E "^${rel//./\\.} \|" "$KNOWN" | head -1 | cut -d'|' -f2- | sed 's/^ //'))"
        return 0
    fi
    # One write: the jobs share results.txt, and another job's line between
    # these would end the block the summary prints.
    printf '%s\n' "DIFF $rel (exit $rc vs $re, $dropped checks dropped)
$( { grep -m3 -E '^elided ' "$dir/e.report"
     diff "$dir/c.out" "$dir/e.out" | head -6; } | sed 's/^/    /')"
}
export -f check_one

abs_dirs=()
for d in "$@"; do abs_dirs+=("$(cd "$d" && pwd)"); done
find "${abs_dirs[@]}" -type f -name '*.iron' | sort \
    | xargs -P "$JOBS" -I{} bash -c 'check_one "$@"' _ {} > "$WORK/results.txt"

same=$(grep -c '^SAME ' "$WORK/results.txt")
ok=$(grep -c '^OK ' "$WORK/results.txt")
known=$(grep -c '^KNOWN ' "$WORK/results.txt")
skip=$(grep -c '^SKIP ' "$WORK/results.txt")
bad=$(grep -cE '^(DIFF|BUILD) ' "$WORK/results.txt")
awk '/^(DIFF|BUILD|KNOWN) /{p=1} /^(OK|SKIP|SAME) /{p=0} p' "$WORK/results.txt"
echo "=== elide parity ($IRON_ELIDE_FORCE): $ok ran the same with checks dropped, $same same C," \
     "$known known gaps, $bad disagree, $skip skipped"
[ "$bad" -eq 0 ]
