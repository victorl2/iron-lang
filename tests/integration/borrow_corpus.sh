#!/usr/bin/env bash
# Borrow-check corpora (#954):
#   borrow_accept/  programs every rule accepts under --borrow-check=strict and that run cleanly
#   borrow_stdlib/  programs that import the standard library; no function of
#                   the library may be stamped unverified
#   every fixture the older checks reject (E0369, E0328, E0286) draws no
#                   second error from the borrow rules
# The rejecting corpus is tests/compile_fail/borrow, run by run_tests.sh.
# Usage: borrow_corpus.sh IRONC_BIN TESTS_DIR
set -uo pipefail
IRONC="$1"
TESTS="$2"
fail() { echo "FAIL: $*"; exit 1; }

count=0
for f in "${TESTS}"/integration/borrow_accept/*.iron; do
    out="$("${IRONC}" check "${f}" --borrow-check=strict 2>&1)" || { echo "${out}"; fail "rejected: ${f}"; }
    grep -qE 'E03[78][0-9]|warning\[W0619\]' <<< "${out}" && { echo "${out}"; fail "borrow diagnostic in: ${f}"; }
    if [[ "${f##*/}" == review_*.iron ]]; then
        expected="$(sed -n 's/^-- output: //p' "${f}")"
        [ -n "${expected}" ] || fail "missing expected output: ${f}"
        actual="$("${IRONC}" run "${f}")" || fail "unchecked run failed: ${f}"
        [ "${actual}" = "${expected}" ] || fail "${f}: expected [${expected}], got [${actual}]"
    fi
    count=$((count + 1))
done
[ "${count}" -gt 0 ] || fail "no accepting fixtures found"
python3 "${TESTS}/integration/run_iron_fixtures.py" "${IRONC}" "${TESTS}/integration/borrow_accept" ||
    fail "accepting program failed at run time"

for f in "${TESTS}"/integration/borrow_stdlib/*.iron; do
    out="$("${IRONC}" check "${f}" --report-borrow=json 2>/dev/null)" || fail "check failed: ${f}"
    grep -q '"version": 2' <<< "${out}" || fail "no report for: ${f}"
    bad="$(grep '"group": "stdlib"' <<< "${out}" | grep '"stamp": "unverified"')"
    [ -z "${bad}" ] || { echo "${bad}"; fail "unverified standard library functions (${f})"; }
done

# A store the older checks already reject (a view kept, E0369; a list
# aliased, E0328; a nocopy value captured, E0286) is reported once: the
# borrow rules add nothing to it (#963).
older=0
while IFS= read -r exp; do
    f="${exp%.expected}.iron"
    [ -f "${f}" ] || continue
    out="$("${IRONC}" check "${f}" --borrow-check=on 2>&1)"
    grep -qE 'E0369|E0328|E0286' <<< "${out}" || continue
    grep -qE 'E037[4-9]|E038[01]' <<< "${out}" && { echo "${out}"; fail "reported twice: ${f}"; }
    older=$((older + 1))
done < <(grep -rlE 'E0369|E0328|E0286' "${TESTS}" --include='*.expected')
[ "${older}" -gt 10 ] || fail "only ${older} fixtures of the older checks found"

# A pointer to a local that goes to another thread, by a channel or in a
# task nobody awaits, is the thread rule's (E0379): B4 does not report the
# same store as a long-lived place (E0378), nor the channel as a holder that
# outlives the local (E0376).
for name in longlived_channel_send longlived_unawaited_task thread_send_pointer thread_capture_pointer \
            longlived_global_channel_send longlived_channel_outlives_local; do
    f="${TESTS}/compile_fail/borrow/${name}.iron"
    [ -f "${f}" ] || fail "missing fixture: ${f}"
    out="$("${IRONC}" check "${f}" 2>&1)"
    grep -q 'E0379' <<< "${out}" || { echo "${out}"; fail "not E0379: ${f}"; }
    grep -q 'E0378' <<< "${out}" && { echo "${out}"; fail "reported twice: ${f}"; }
    grep -q 'E0376' <<< "${out}" && { echo "${out}"; fail "reported twice: ${f}"; }
done

# A pointer sent on a channel declared in a task, a closure or a parallel
# loop body stays in it: the loan rule follows the channel as a holder and
# reports it outliving the local (E0376), in every mode; the thread rule
# has nothing to report (#1639).
# The same in a task that a closure starts, with the pointer inside an
# object; and behind a `shared` handle the channel is a `shared` object, so
# the store itself is reported (E0378), as in the body of a function.
for name in channel_task_local_outlives_local channel_lambda_local_outlives_local \
            channel_parallel_local_outlives_local channel_in_nested_task_outlives_local \
            channel_in_task_shared_holds_local; do
    f="${TESTS}/compile_fail/borrow/${name}.iron"
    [ -f "${f}" ] || fail "missing fixture: ${f}"
    want=E0376
    [ "${name}" = channel_in_task_shared_holds_local ] && want=E0378
    for mode in "--borrow-check=off" --borrow-check=on --borrow-check=strict; do
        out="$("${IRONC}" check ${mode} "${f}" 2>&1)" && { echo "${out}"; fail "accepted ${mode}: ${f}"; }
        grep -q "${want}" <<< "${out}" || { echo "${out}"; fail "not ${want} ${mode}: ${f}"; }
        grep -q 'E0379' <<< "${out}" && { echo "${out}"; fail "reported twice ${mode}: ${f}"; }
    done
done

echo "borrow_corpus OK (${count} accepted, ${older} reported once)"
