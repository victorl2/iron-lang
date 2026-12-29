#!/usr/bin/env bash
# What the thread rule accepts must not race (#967): every fixture
# tests/integration/borrow_accept/thread_*.iron is checked with
# --borrow-check=on, built with the thread sanitizer (the program and the
# runtime compiled into it, through IRON_CFLAGS) and run. A report from the
# sanitizer fails the test: either the rule let a race through, or the
# runtime has one.
#
# Where the C compiler cannot build or run a thread-sanitized program (no
# libtsan, a kernel the sanitizer cannot map its shadow on) the test is
# skipped, and says so.
# Each program takes well under a second to run. One that is still running
# after RUN_LIMIT seconds has stalled, and is named (#2713).
# Usage: borrow_tsan.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
TESTS="$(cd "$2" && pwd)"
# shellcheck source=tests/support/borrow_mode.sh
. "$(dirname "$0")/../support/borrow_mode.sh"
build_unchecked
fail() { echo "FAIL: $*"; exit 1; }
RUN_LIMIT="${IRON_TSAN_RUN_LIMIT:-120}"

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

# The sanitizer itself, on a race it must find: without this a toolchain
# that ignores the flag would pass everything.
cat > "${work}/probe.iron" <<'IRON'
var hits = 0

func main() {
    val t = spawn("writer") {
        for i in range(20000) {
            hits = hits + 1
        }
        return 0
    }
    for i in range(20000) {
        hits = hits + 1
    }
    await t
    println("{hits > 0}")
}
IRON

export IRON_CFLAGS="-fsanitize=thread -g -O1"
export TSAN_OPTIONS="halt_on_error=0 exitcode=0 ${TSAN_OPTIONS:-}"

cd "${work}"
if ! "${IRONC}" build probe.iron -o probe > probe.build 2>&1; then
    echo "borrow_tsan SKIP: no thread-sanitized build here"
    sed -n '1,5p' probe.build
    exit 0
fi
./probe > probe.out 2>&1
if ! grep -q 'WARNING: ThreadSanitizer: data race' probe.out; then
    echo "borrow_tsan SKIP: the sanitizer does not report a known race here"
    sed -n '1,5p' probe.out
    exit 0
fi
# The rule rejects the probe, as it must.
probe_check="$("${IRONC}" check probe.iron --borrow-check=on 2>&1)"
grep -q 'E0380' <<< "${probe_check}" || fail "the thread rule accepts the racing probe"

count=0
for f in "${TESTS}"/integration/borrow_accept/thread_*.iron; do
    name="$(basename "${f}" .iron)"
    out="$("${IRONC}" check "${f}" --borrow-check=on 2>&1)" || { echo "${out}"; fail "rejected: ${f}"; }
    "${IRONC}" build "${f}" -o "${work}/${name}" > "${work}/${name}.build" 2>&1 ||
        { cat "${work}/${name}.build"; fail "sanitized build failed: ${f}"; }
    timeout -k 5 "${RUN_LIMIT}" "${work}/${name}" > "${work}/${name}.out" 2>&1
    rc=$?
    if [ "${rc}" -ne 0 ]; then
        cat "${work}/${name}.out"
        [ "${rc}" -ne 124 ] && [ "${rc}" -ne 137 ] || fail "sanitized run did not finish in ${RUN_LIMIT} s: ${f}"
        fail "sanitized run failed (exit ${rc}): ${f}"
    fi
    if grep -q 'WARNING: ThreadSanitizer' "${work}/${name}.out"; then
        grep -A30 'WARNING: ThreadSanitizer' "${work}/${name}.out" | head -80
        fail "the thread sanitizer reports on a program the thread rule accepts: ${f}"
    fi
    count=$((count + 1))
done
[ "${count}" -gt 0 ] || fail "no thread fixtures found"

echo "borrow_tsan OK (${count} programs clean under the thread sanitizer)"
