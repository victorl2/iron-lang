#!/usr/bin/env bash
# lock_rank.sh: the check of lock order by rank (#3344), a prototype.
#
#   lock_rank/accept.iron    locks taken in the order of their ranks, guards
#                            let go at the end of their scope, two read
#                            guards of one lock, locks without a rank, and
#                            other threads. Runs to its end in a debug and a
#                            --release build, under valgrind and, where a
#                            sanitized program can be built, under the
#                            thread sanitizer.
#   lock_rank/inverted.iron  every way to take one out of order. The debug
#                            build stops with both lines, which the marks
#                            `@take NAME` and `@held NAME` give; the
#                            --release build runs to its end.
#
# A --release build has nothing of the check in the C it compiles.
#
# Usage: lock_rank.sh IRONC_BIN REPO_ROOT
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$2" && pwd)"
SRC="${ROOT}/tests/integration/lock_rank"
WORK="$(mktemp -d -t iron-lock-rank-XXXXXX)"
trap 'rm -rf "${WORK}"' EXIT
cd "${WORK}"
ulimit -c 0
fail=0
note() { echo "FAIL: $*"; fail=1; }

cp "${SRC}/accept.iron" "${SRC}/inverted.iron" .
for mode in off on strict; do
    "${IRONC}" check "--borrow-check=${mode}" accept.iron > check.log 2>&1 && [ ! -s check.log ] ||
        { note "accept: --borrow-check=${mode} reports"; head -20 check.log; }
done
for build in debug release; do
    flag=""; if [ "${build}" = "release" ]; then flag="--release"; fi
    for p in accept inverted; do
        # shellcheck disable=SC2086
        "${IRONC}" build ${flag} "${p}.iron" -o "${WORK}/${p}_${build}" > build.log 2>&1 ||
            { note "${p}: ${build} build"; head -20 build.log; exit 1; }
    done
    "./accept_${build}" > out.txt 2>&1 || note "accept: ${build} exits non-zero"
    diff -u "${SRC}/accept.expected" out.txt || note "accept: ${build} output differs"
done
if command -v valgrind > /dev/null 2>&1; then
    valgrind --quiet --error-exitcode=97 --leak-check=full ./accept_debug > vg.txt 2>&1 ||
        { note "accept: valgrind"; tail -30 vg.txt; }
fi

line_of() { grep -nE -- "-- .*@$1 $2( |\$)" inverted.iron | cut -d: -f1; }
runs=0
for spec in "direct|Mutex|2|Mutex|1" "call|Mutex|2|Mutex|1" "equal|Mutex|1|Mutex|1" \
            "read|RWLock read|5|Mutex|1" "write|RWLock write|5|RWLock read|1" \
            "upgrade|RWLock write|1|RWLock read|1" "unnamed|Mutex|2|Mutex|1" \
            "lowest|Mutex|2|Mutex|1" "task|Mutex|2|Mutex|1" "field|Mutex|2|Mutex|1"; do
    IFS='|' read -r name kind rank held_kind held_rank <<< "${spec}"
    take="$(line_of take "${name}")"; held="$(line_of held "${name}")"
    { echo "iron: ${kind} lock of rank ${rank} taken while this thread holds a lock of rank ${held_rank}"
      echo "  site: inverted.iron:${take}"
      echo "  held: ${held_kind} lock of rank ${held_rank}, taken at inverted.iron:${held}"
      echo "  help: a thread that holds a ranked lock may take only locks of a lower rank"; } > want.txt
    status=0
    bash -c "./inverted_debug ${name} > out.txt 2> err.txt" 2> /dev/null || status=$?
    [ "${status}" != 0 ] || note "${name}: the debug build did not stop"
    [ "$(cat out.txt)" = "before" ] || note "${name}: stdout is not just 'before'"
    diff -u want.txt err.txt || note "${name}: message differs"
    # (upgrade: a release build waits, or fails in the system's lock.)
    if [ "${name}" != "upgrade" ]; then
        "./inverted_release" "${name}" > out.txt 2>&1 || note "${name}: the release build stopped"
        [ "$(wc -l < out.txt)" -eq 2 ] || note "${name}: release output"
    fi
    runs=$((runs + 1))
done
./inverted_debug order > out.txt 2>&1 || note "order: stopped"
grep -qx "fine 0 0" out.txt || note "order: output"

bash -c "IRON_PANIC_FORMAT=json ./inverted_debug direct > out.txt 2> err.txt" 2> /dev/null
grep -qE '^\{"panic":"lock_order","site":\{.*\},"lock":"Mutex","rank":2,"held_site":\{.*\},"held_lock":"Mutex","held_rank":1\}$' err.txt ||
    { note "JSON"; cat err.txt; }

# What a release build compiles.
"${IRONC}" build --release --emit-c inverted.iron -o "${WORK}/emitted" > emit.log 2>&1
c="$(find . -name '*.c' | head -1)"
if [ -z "${c}" ]; then note "no C written"; head -5 emit.log
elif grep -nE 'rank_taken|rank_released|set_rank' "${c}"; then note "a release build carries the check"; fi

expect_error() {
    printf 'func main() {\n    val m = %s\n}\n' "$1" > bad.iron
    "${IRONC}" check bad.iron > bad.log 2>&1 && note "accepted: $1"
    grep -qF "$2" bad.log || { note "$1: wanted '$2'"; head -3 bad.log; }
}
expect_error 'Mutex(0, "a")' "the rank of a Mutex is an Int, got 'String'"
expect_error 'RWLock(0, 1.5)' "the rank of an RWLock is an Int, got 'Float'"
expect_error 'Mutex(0, 1, 2)' "'Mutex' is constructed with 1 or 2 arguments, got 3"
expect_error 'Channel[Int](1, 2)' "'Channel' is constructed with 1 argument, got 2"

# Under the thread sanitizer: the program above has no report, and a race
# between two threads that each hold a ranked lock of their own is still one
# (the check synchronises nothing). Skipped, and said so, where a sanitized
# program cannot be built or a known race is missed.
# (Few rounds: after some 10000 the thread sanitizer may miss the race when
# the second thread starts late, in a program in C as well.)
cat > race.iron <<'IRON'
var hits = 0
val left = Mutex(0, 1)
val right = Mutex(0, 1)

func main() {
    val t = spawn("writer") {
        for i in range(2000) {
            val g = left.lock()
            hits = hits + 1
        }
    }
    for i in range(2000) {
        val g = right.lock()
        hits = hits + 1
    }
    await t
    println("{hits > 0}")
}
IRON
sed 's/, 1)$/)/' race.iron > race_unranked.iron
export IRON_CFLAGS="-fsanitize=thread -g -O1"
export TSAN_OPTIONS="halt_on_error=0 exitcode=0 ${TSAN_OPTIONS:-}"
TSAN_NOTE="thread sanitizer SKIP"
if "${IRONC}" build --borrow-check=off race_unranked.iron -o race_unranked > tsan.log 2>&1 &&
   ./race_unranked > out.txt 2>&1; grep -q 'ThreadSanitizer: data race' out.txt; then
    TSAN_NOTE="thread sanitizer run"
    "${IRONC}" build --borrow-check=off race.iron -o race > tsan.log 2>&1 && ./race > out.txt 2>&1
    grep -q 'ThreadSanitizer: data race' out.txt || note "a race beside ranked locks is hidden"
    "${IRONC}" build accept.iron -o accept_tsan > tsan.log 2>&1 || { note "accept: sanitized build"; head tsan.log; }
    for run in 1 2 3; do
        ./accept_tsan > out.txt 2>&1 || note "accept: sanitized run ${run}"
        diff -u "${SRC}/accept.expected" out.txt > diff.txt || { note "accept: sanitized run ${run}"; head -60 diff.txt; }
    done
fi

[ "${fail}" = 0 ] || exit 1
echo "lock_rank OK (${runs} inversions, ${TSAN_NOTE})"
