#!/usr/bin/env bash
# What a `threadsafe func` does (#2175). A named function or a lambda made
# one is held to what a task that calls it is held to, where the value is
# made:
#   compile_fail/borrow/thread_promise_*.iron   rejected with the one error
#       of the .expected file in the three modes;
#   integration/thread_promise/reject_*.iron    the value is made in code
#       that carries no marker (a global's initializer, an unmarked
#       function), or the initializer starts the task itself (#3017):
#       accepted without the checker, rejected with it;
#   and each of them that a task or a second thread runs races when the
#       rule is off: built without its markers under the thread sanitizer,
#       the sanitizer reports a data race (skipped, and said, where a
#       thread-sanitized program cannot be built or run).
# The accepted near misses are borrow_accept/thread_promise_near_misses.iron
# (test_borrow_corpus, and test_borrow_tsan under the thread sanitizer).
# Usage: thread_promise.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
TESTS="$(cd "$2" && pwd)"
fail() { echo "FAIL: $*"; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

rejected=0
for f in "${TESTS}"/compile_fail/borrow/thread_promise_*.iron; do
    want="$(cat "${f%.iron}.expected")"
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        out="$(timeout 120 "${IRONC}" check ${mode} "${f}" 2>&1)" && { echo "${out}"; fail "accepted ${mode}: ${f}"; }
        grep -qF "${want}" <<< "${out}" || { echo "${out}"; fail "not the expected error ${mode}: ${f}"; }
        grep -q 'E0840' <<< "${out}" && { echo "${out}"; fail "reported twice ${mode}: ${f}"; }
    done
    out="$(timeout 120 "${IRONC}" check --borrow-check=off "${f}" 2>&1)"
    [ "$(grep -c '^error' <<< "${out}")" = 1 ] || { echo "${out}"; fail "more than one error: ${f}"; }
    rejected=$((rejected + 1))
done
[ "${rejected}" -gt 0 ] || fail "no rejected fixtures found"

for f in "${TESTS}"/integration/thread_promise/reject_*.iron; do
    want="$(cat "${f%.iron}.expected")"
    out="$(timeout 120 "${IRONC}" check --borrow-check=off "${f}" 2>&1)" || { echo "${out}"; fail "rejected without the checker: ${f}"; }
    for mode in --borrow-check=on --borrow-check=strict; do
        out="$(timeout 120 "${IRONC}" check ${mode} "${f}" 2>&1)" && { echo "${out}"; fail "accepted ${mode}: ${f}"; }
        grep -qF "${want}" <<< "${out}" || { echo "${out}"; fail "not the expected error ${mode}: ${f}"; }
    done
    rejected=$((rejected + 1))
done

# The programs a second thread runs, with the rule off: each one races.
export IRON_CFLAGS="-fsanitize=thread -g -O1"
export TSAN_OPTIONS="halt_on_error=0 exitcode=0 ${TSAN_OPTIONS:-}"
cd "${work}"
cat > probe.iron <<'IRON'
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
if ! timeout 300 "${IRONC}" build --borrow-check=off probe.iron -o probe > probe.build 2>&1; then
    echo "thread_promise OK (${rejected} rejected; the races were not run: no thread-sanitized build here)"
    exit 0
fi
./probe > probe.out 2>&1
if ! grep -q 'WARNING: ThreadSanitizer: data race' probe.out; then
    echo "thread_promise OK (${rejected} rejected; the races were not run: the sanitizer does not report a known race here)"
    exit 0
fi
raced=0
for name in named_argument reads_written lambda val_lambda val_named assigned_var field \
            field_assigned list_element channel enum_payload returned global_val \
            global_val_lambda drop_block; do
    f="${TESTS}/compile_fail/borrow/thread_promise_${name}.iron"
    [ -f "${f}" ] || fail "missing fixture: ${f}"
    grep -v '^//iron:borrow$' "${f}" > "${name}.iron"
    timeout 300 "${IRONC}" build --borrow-check=off "${name}.iron" -o "${name}" > "${name}.build" 2>&1 ||
        { cat "${name}.build"; fail "the program does not build with the rule off: ${f}"; }
    found=0
    for turn in 1 2 3 4 5 6; do
        timeout 120 "./${name}" > "${name}.out" 2>&1
        if grep -q 'WARNING: ThreadSanitizer: data race' "${name}.out"; then found=1; break; fi
    done
    [ "${found}" = 1 ] || fail "no race in six runs of a program the rule rejects: ${f}"
    raced=$((raced + 1))
done
for f in "${TESTS}"/integration/thread_promise/reject_*.iron; do
    name="$(basename "${f}" .iron)"
    timeout 300 "${IRONC}" build --borrow-check=off "${f}" -o "${name}" > "${name}.build" 2>&1 ||
        { cat "${name}.build"; fail "the program does not build without the checker: ${f}"; }
    found=0
    for turn in 1 2 3 4 5 6; do
        timeout 120 "./${name}" > "${name}.out" 2>&1
        if grep -q 'WARNING: ThreadSanitizer: data race' "${name}.out"; then found=1; break; fi
    done
    [ "${found}" = 1 ] || fail "no race in six runs of a program the rule rejects: ${f}"
    raced=$((raced + 1))
done
echo "thread_promise OK (${rejected} rejected, ${raced} of them race with the rule off)"
